/*
 * This file is part of the AzerothCore Project. See AUTHORS file for Copyright information
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License for
 * more details.
 *
 * You should have received a copy of the GNU General Public License along
 * with this program. If not, see <http://www.gnu.org/licenses/>.
 */

#include "ObjectVisibilityContainer.h"
#include "LockTier.h"
#include "Map.h"
#include "MapThreading.h"
#include "Object.h"
#include "Player.h"
#include "WorldSession.h"
#include <cstring>
#include <functional>

#ifdef ACORE_VISIBILITY_DIAGNOSTICS
#ifdef _WIN32
#include <windows.h>
#else
#include <cstdlib>
#endif
#endif

namespace
{
#ifdef ACORE_VISIBILITY_DIAGNOSTICS
    // Each block starts with this guard; the node handed to the container follows it (16 bytes keep the alignment)
    struct alignas(16) BlockGuard
    {
        uint64 magic;
        uint64 bytes;
    };

    constexpr uint64 BLOCK_LIVE = 0x5649534C49564521ULL;    // "VISLIVE!"
    constexpr uint64 BLOCK_FREED = 0x564953465245452EULL;   // "VISFREE."

#ifdef _WIN32
    HANDLE GetVisibilityHeap()
    {
        static HANDLE const heap = []
        {
            HANDLE created = HeapCreate(0, 0, 0);
            ASSERT(created, "VisibilityHeap: HeapCreate failed");
            return created;
        }();
        return heap;
    }
#endif
#endif

    // Takes a container lock only when the caller says the containers can be reached from several threads (see
    // ObjectVisibilityContainer::TakesLocks). The answer is fixed when the guard is built, so lock and unlock pair up.
    // The link tier is recorded either way, so checked builds verify the lock order with one thread per map too.
    class ConditionalLock
    {
    public:
        ConditionalLock(Acore::SpinLock& lock, bool take) : _tier(Acore::LockTier::Link),
            _lock(take ? &lock : nullptr)
        {
            if (_lock)
                _lock->lock();
        }

        ~ConditionalLock()
        {
            if (_lock)
                _lock->unlock();
        }

        ConditionalLock(ConditionalLock const&) = delete;
        ConditionalLock& operator=(ConditionalLock const&) = delete;

    private:
        Acore::LockTierGuard _tier;
        Acore::SpinLock* _lock;
    };

    // Both locks of a link or unlink, taken as one unit in address order so two pairs sharing a container cannot
    // deadlock, or neither of them (same rule as ConditionalLock).
    class ConditionalPairLock
    {
    public:
        ConditionalPairLock(Acore::SpinLock& a, Acore::SpinLock& b, bool take) : _tier(Acore::LockTier::Link),
            _first(nullptr), _second(nullptr)
        {
            if (!take)
                return;

            bool const aFirst = std::less<Acore::SpinLock*>()(&a, &b);
            _first = aFirst ? &a : &b;
            _second = aFirst ? &b : &a;
            _first->lock();
            _second->lock();
        }

        ~ConditionalPairLock()
        {
            if (!_first)
                return;

            _second->unlock();
            _first->unlock();
        }

        ConditionalPairLock(ConditionalPairLock const&) = delete;
        ConditionalPairLock& operator=(ConditionalPairLock const&) = delete;

        // Whether both locks were taken
        [[nodiscard]] bool IsHeld() const { return _first != nullptr; }

    private:
        Acore::LockTierGuard _tier;
        Acore::SpinLock* _first;
        Acore::SpinLock* _second;
    };
}

#ifdef ACORE_VISIBILITY_DIAGNOSTICS
void* VisibilityHeap::Allocate(std::size_t bytes)
{
#ifdef _WIN32
    void* raw = HeapAlloc(GetVisibilityHeap(), 0, sizeof(BlockGuard) + bytes);
#else
    void* raw = std::malloc(sizeof(BlockGuard) + bytes);
#endif
    if (!raw)
        throw std::bad_alloc();

    BlockGuard* guard = static_cast<BlockGuard*>(raw);
    guard->magic = BLOCK_LIVE;
    guard->bytes = bytes;
    return guard + 1;
}

void VisibilityHeap::Deallocate(void* p, std::size_t bytes)
{
    if (!p)
        return;

    BlockGuard* guard = static_cast<BlockGuard*>(p) - 1;
    if (guard->magic != BLOCK_LIVE || guard->bytes != bytes)
        ABORT("VisibilityHeap: freeing block {} of {} bytes whose guard is {:#x} / {} bytes ({})", p, bytes, guard->magic, guard->bytes,
            guard->magic == BLOCK_FREED ? "already freed" : "overwritten");

    guard->magic = BLOCK_FREED;
    std::memset(p, 0xDB, bytes);
#ifdef _WIN32
    HeapFree(GetVisibilityHeap(), 0, guard);
#else
    std::free(guard);
#endif
}
#endif

/*
* Some implementation notes:
* Non-player worldobjects do not have any concept of 'visibility', thus,
* the most important and mainly used map is 'VisibleWorldObjectsMap'
* which is only accessible for player objects. The 'VisiblePlayersMap'
* map is simply for managing the references so we can use direct pointers.
*/

ObjectVisibilityContainer::ObjectVisibilityContainer(WorldObject* selfObject) :
    _selfObject(selfObject), _aliveMagic(ALIVE), _closed(false)
{
}

ObjectVisibilityContainer::~ObjectVisibilityContainer()
{
    ASSERT(_visiblePlayersMap.empty());
    if (_visibleWorldObjectsMap)
        ASSERT((*_visibleWorldObjectsMap).empty());
    _aliveMagic.store(DEAD, std::memory_order_relaxed);
}

void ObjectVisibilityContainer::AssertListedObjectAlive([[maybe_unused]] WorldObject const* object,
    [[maybe_unused]] ObjectGuid key) const
{
#ifdef ACORE_VISIBILITY_DIAGNOSTICS
    if (object->GetObjectVisibilityContainer()._aliveMagic.load(std::memory_order_relaxed) != ALIVE)
        ABORT("ObjectVisibilityContainer: {} lists {} at {}, which was destroyed", _selfObject->GetGUID().ToString(), key.ToString(), static_cast<void const*>(object));
    if (object->GetGUID() != key)
        ABORT("ObjectVisibilityContainer: {} lists {} at {}, whose memory now holds {}", _selfObject->GetGUID().ToString(), key.ToString(), static_cast<void const*>(object), object->GetGUID().ToString());
#endif
}

void ObjectVisibilityContainer::AssertAlive(ObjectGuid key) const
{
    if (_aliveMagic.load(std::memory_order_relaxed) != ALIVE)
        ABORT("ObjectVisibilityContainer: write for {} into the destroyed container at {}", key.ToString(), static_cast<void const*>(this));
}

bool ObjectVisibilityContainer::TakesLocks() const
{
    // Only a map that updates in colour passes lets two threads reach the same container. The answer is a per-map
    // constant fixed at creation; an object without a map is not on any map thread, so it locks to stay safe.
    Map const* map = _selfObject->FindMap();
    return !map || map->UpdatesInColourPasses();
}

void ObjectVisibilityContainer::InitForPlayer()
{
    _visibleWorldObjectsMap.emplace();
}

void ObjectVisibilityContainer::CleanVisibilityReferences()
{
    CleanReferences(false);
}

void ObjectVisibilityContainer::CloseForRemoval()
{
    CleanReferences(true);
}

void ObjectVisibilityContainer::Reopen()
{
    ConditionalLock guard(_lock, TakesLocks());
    _closed = false;
}

void ObjectVisibilityContainer::CleanReferences(bool close)
{
    // Take our references out under the lock, then clean the other containers without holding it
    VisiblePlayersMap visiblePlayers;
    VisibleWorldObjectsMap visibleWorldObjects;
    {
        ConditionalLock guard(_lock, TakesLocks());
        if (close)
            _closed = true;
        visiblePlayers.swap(_visiblePlayersMap);
        if (_visibleWorldObjectsMap)
            visibleWorldObjects.swap(*_visibleWorldObjectsMap);
    }

    ObjectGuid const selfGuid = _selfObject->GetGUID();

    for (auto const& kvPair : visiblePlayers)
    {
        AssertListedObjectAlive(kvPair.second.player, kvPair.first);
        kvPair.second.player->GetObjectVisibilityContainer().DirectRemoveVisibilityReference(selfGuid);
    }

    for (auto const& kvPair : visibleWorldObjects)
    {
        AssertListedObjectAlive(kvPair.second, kvPair.first);
        kvPair.second->GetObjectVisibilityContainer().DirectRemoveVisiblePlayerReference(selfGuid);
    }
}

void ObjectVisibilityContainer::LinkWorldObjectVisibility(WorldObject* worldObject)
{
    // Do not link self
    if (worldObject == _selfObject)
        return;

    // Transports are special and should not be added to our visibility map
    if (worldObject->IsGameObject() && worldObject->ToGameObject()->IsTransport())
        return;

    // Only players can link visibility (set once at construction time, no lock needed for the check)
    if (!_visibleWorldObjectsMap)
        return;

    ObjectVisibilityContainer& other = worldObject->GetObjectVisibilityContainer();
    AssertAlive(worldObject->GetGUID());
    other.AssertAlive(_selfObject->GetGUID());

    Player* self = _selfObject->ToPlayer();
    VisiblePlayer const visiblePlayer{self, self->GetSession()->GetPacketInterest()};

    ConditionalPairLock guard(_lock, other._lock, TakesLocks() || other.TakesLocks());
    if (_closed || other._closed)
        return;

    // Both sides are written under both locks, which makes the link safe from any task: the ownership check lets it
    // pass then. Without the locks (no map updating in colour passes) it checks as usual, and holds no lock to report.
    ACORE_PAIR_LOCKED_WRITE_SCOPE(guard.IsHeld());
    ACORE_ASSERT_OWNED(_selfObject);

    _visibleWorldObjectsMap->insert(std::make_pair(worldObject->GetGUID(), worldObject));
    other._visiblePlayersMap.insert(std::make_pair(_selfObject->GetGUID(), visiblePlayer));
}

void ObjectVisibilityContainer::UnlinkWorldObjectVisibility(WorldObject* worldObject)
{
    // Only players can unlink visibility (set once at construction time, no lock needed for the check)
    if (!_visibleWorldObjectsMap || worldObject == _selfObject)
        return;

    ObjectVisibilityContainer& other = worldObject->GetObjectVisibilityContainer();
    AssertAlive(worldObject->GetGUID());
    other.AssertAlive(_selfObject->GetGUID());

    ConditionalPairLock guard(_lock, other._lock, TakesLocks() || other.TakesLocks());
    // Under both locks the unlink is safe from any task (see LinkWorldObjectVisibility)
    ACORE_PAIR_LOCKED_WRITE_SCOPE(guard.IsHeld());
    ACORE_ASSERT_OWNED(_selfObject);

    other._visiblePlayersMap.erase(_selfObject->GetGUID());
    _visibleWorldObjectsMap->erase(worldObject->GetGUID());
}

void ObjectVisibilityContainer::UnlinkVisiblePlayer(Player* player)
{
    if (player == _selfObject)
        return;

    ObjectVisibilityContainer& other = player->GetObjectVisibilityContainer();
    AssertAlive(player->GetGUID());
    other.AssertAlive(_selfObject->GetGUID());
    ASSERT(other._visibleWorldObjectsMap);

    ConditionalPairLock guard(_lock, other._lock, TakesLocks() || other.TakesLocks());
    // Under both locks the unlink is safe from any task (see LinkWorldObjectVisibility)
    ACORE_PAIR_LOCKED_WRITE_SCOPE(guard.IsHeld());
    ACORE_ASSERT_OWNED(player);

    _visiblePlayersMap.erase(player->GetGUID());
    other._visibleWorldObjectsMap->erase(_selfObject->GetGUID());
}

void ObjectVisibilityContainer::SnapshotVisiblePlayers(std::vector<Player*>& out, std::optional<uint16> wantedOpcode) const
{
    ConditionalLock guard(_lock, TakesLocks());
    std::size_t const count = _visiblePlayersMap.size();
    ASSERT(count < 1000000, "ObjectVisibilityContainer: {} visible players on {}", count, _selfObject->GetGUID().ToString());
    out.reserve(count);
    std::size_t visited = 0;
    for (auto const& kvPair : _visiblePlayersMap)
    {
        if (++visited > count)
            ABORT("ObjectVisibilityContainer: the visible players of {} (in world: {}) iterate past their size {}", _selfObject->GetGUID().ToString(), _selfObject->IsInWorld(), count);

        VisiblePlayer const& visiblePlayer = kvPair.second;
        if (wantedOpcode && !IsPacketWanted(visiblePlayer.packetInterest, *wantedOpcode))
            continue;

        AssertListedObjectAlive(visiblePlayer.player, kvPair.first);
        out.push_back(visiblePlayer.player);
    }
}

void ObjectVisibilityContainer::SnapshotVisibleWorldObjects(std::vector<WorldObject*>& out) const
{
    ConditionalLock guard(_lock, TakesLocks());
    if (!_visibleWorldObjectsMap)
        return;

    std::size_t const count = _visibleWorldObjectsMap->size();
    ASSERT(count < 1000000, "ObjectVisibilityContainer: {} visible objects on {}", count, _selfObject->GetGUID().ToString());
    out.reserve(count);
    for (auto const& kvPair : *_visibleWorldObjectsMap)
    {
        if (out.size() >= count)
            ABORT("ObjectVisibilityContainer: the visible objects of {} (in world: {}) iterate past their size {}", _selfObject->GetGUID().ToString(), _selfObject->IsInWorld(), count);
        AssertListedObjectAlive(kvPair.second, kvPair.first);
        out.push_back(kvPair.second);
    }
}

bool ObjectVisibilityContainer::HasVisiblePlayers() const
{
    ConditionalLock guard(_lock, TakesLocks());
    return !_visiblePlayersMap.empty();
}

bool ObjectVisibilityContainer::HasVisibleWorldObjects() const
{
    ConditionalLock guard(_lock, TakesLocks());
    return _visibleWorldObjectsMap && !_visibleWorldObjectsMap->empty();
}

bool ObjectVisibilityContainer::IsWorldObjectVisible(ObjectGuid guid) const
{
    ConditionalLock guard(_lock, TakesLocks());
    return _visibleWorldObjectsMap && _visibleWorldObjectsMap->find(guid) != _visibleWorldObjectsMap->end();
}

void ObjectVisibilityContainer::DirectRemoveVisibilityReference(ObjectGuid guid)
{
    AssertAlive(guid);
    ASSERT(_visibleWorldObjectsMap);
    ACORE_ASSERT_OWNED(_selfObject);
    ConditionalLock guard(_lock, TakesLocks());
    _visibleWorldObjectsMap->erase(guid);
}

void ObjectVisibilityContainer::DirectRemoveVisiblePlayerReference(ObjectGuid guid)
{
    AssertAlive(guid);
    ConditionalLock guard(_lock, TakesLocks());
    _visiblePlayersMap.erase(guid);
}
