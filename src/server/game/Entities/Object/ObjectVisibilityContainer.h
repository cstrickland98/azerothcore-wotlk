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

#ifndef _OBJECTVISIBILITYCONTAINER_H
#define _OBJECTVISIBILITYCONTAINER_H

#include "Common.h"
#include "Errors.h"
#include "ObjectGuid.h"
#include "Opcodes.h"
#include "SpinLock.h"
#include <atomic>
#include <cstddef>
#include <memory>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

class Player;
class WorldObject;

// The visibility diagnostics (the guarded heap below and AssertListedObjectAlive): compiled into map-thread-check
// builds, and into every build while the MAP_THREAD_CHECKS_SV CMake option is ON
#if defined(ACORE_MAP_THREAD_CHECKS) || defined(ACORE_MAP_THREAD_CHECKS_SV)
#define ACORE_VISIBILITY_DIAGNOSTICS
#endif

// Diagnostic for the intra-map heap corruption hunt: the visibility maps keep their nodes in a private heap,
// so a stale write from another container can no longer land in them, and every block carries a guard that
// aborts on a double or foreign free (the second freer's stack is the racing writer).
namespace VisibilityHeap
{
    void* Allocate(std::size_t bytes);
    void Deallocate(void* p, std::size_t bytes);
}

template<typename T>
class VisibilityAllocator
{
public:
    using value_type = T;

    VisibilityAllocator() noexcept = default;
    template<typename U>
    VisibilityAllocator(VisibilityAllocator<U> const&) noexcept { }

    T* allocate(std::size_t n) { return static_cast<T*>(VisibilityHeap::Allocate(n * sizeof(T))); }
    void deallocate(T* p, std::size_t n) noexcept { VisibilityHeap::Deallocate(p, n * sizeof(T)); }

    template<typename U>
    bool operator==(VisibilityAllocator<U> const&) const noexcept { return true; }
    template<typename U>
    bool operator!=(VisibilityAllocator<U> const&) const noexcept { return false; }
};

// The allocator of the visibility maps: the guarded heap while the diagnostics are compiled, the default otherwise
#ifdef ACORE_VISIBILITY_DIAGNOSTICS
template<typename T>
using VisibilityMapAllocator = VisibilityAllocator<T>;
#else
template<typename T>
using VisibilityMapAllocator = std::allocator<T>;
#endif

typedef std::unordered_map<ObjectGuid, WorldObject*, std::hash<ObjectGuid>, std::equal_to<ObjectGuid>,
    VisibilityMapAllocator<std::pair<ObjectGuid const, WorldObject*>>> VisibleWorldObjectsMap;
// A player who can see the object, with the server packets its session takes (WorldSession::GetPacketInterest,
// null: all), copied at link time so a broadcast can skip the player without reading it
struct VisiblePlayer
{
    Player* player;
    OpcodeSet const* packetInterest;
};

typedef std::unordered_map<ObjectGuid, VisiblePlayer, std::hash<ObjectGuid>, std::equal_to<ObjectGuid>,
    VisibilityMapAllocator<std::pair<ObjectGuid const, VisiblePlayer>>> VisiblePlayersMap;

// Class that manages the visibility containers of a worldobject
// Thread safety: with intra-map threading the maps are written from several map threads
// (a link/unlink touches the player's map and the target's map). On a map that updates in
// colour passes every access goes through _lock; with one thread per map nothing else reaches
// the container and the lock is skipped (TakesLocks). A link or unlink holds both containers'
// locks (taken in address order), so a pair is always listed on both sides or on neither:
// one-sided entries become dangling pointers once the unlisted side is destroyed. _lock is a
// link-tier lock (LockTier.h): no lock is held while calling into another object, and
// callbacks of ForEach* run on a copy, outside the lock.
class ObjectVisibilityContainer
{
public:
    ObjectVisibilityContainer(WorldObject* selfObject);
    ~ObjectVisibilityContainer();

    // Creates the _visibleWorldObjectsMap map if we are a player
    void InitForPlayer();

    // Cleans up all visibility references from other worldobjects,
    // this is used before a worldobject is deleted to prevent any dangling references
    void CleanVisibilityReferences();

    // CleanVisibilityReferences for an object leaving the world, and refuse new links until Reopen():
    // a task that still holds the object from an earlier snapshot must not link it again after the cleanup,
    // or the other side keeps a pointer to an object that is about to be deleted
    void CloseForRemoval();
    void Reopen();

    void LinkWorldObjectVisibility(WorldObject* worldObject);
    void UnlinkWorldObjectVisibility(WorldObject* worldObject);

    // Removes player from the players who can see us, and us from the player's visible objects
    void UnlinkVisiblePlayer(Player* player);

    // True if at least one player can see us
    [[nodiscard]] bool HasVisiblePlayers() const;

    // True if we (a player) can see at least one worldobject. Always false for non-players.
    [[nodiscard]] bool HasVisibleWorldObjects() const;

    // True if we (a player) can see the worldobject with this guid. Always false for non-players.
    [[nodiscard]] bool IsWorldObjectVisible(ObjectGuid guid) const;

    // Calls worker(Player*) for all players who can see us.
    // Works on a snapshot taken under the lock, the worker runs without the lock held.
    template<typename Worker>
    void ForEachVisiblePlayer(Worker&& worker) const
    {
        ForEachVisiblePlayerImpl(std::nullopt, std::forward<Worker>(worker));
    }

    // Calls worker(Player*) for the players who can see us and whose session takes packets with this opcode
    // (WorldSession::WantsPacket): a broadcast or object update skips sessions without a client this way.
    template<typename Worker>
    void ForEachVisiblePlayerWanting(uint16 opcode, Worker&& worker) const
    {
        ForEachVisiblePlayerImpl(opcode, std::forward<Worker>(worker));
    }

    // Calls worker(WorldObject*) for all worldobjects we (a player) can see. Does nothing for non-players.
    // Works on a snapshot taken under the lock, the worker runs without the lock held.
    template<typename Worker>
    void ForEachVisibleWorldObject(Worker&& worker) const
    {
        ScratchBuffer<WorldObject> scratch;
        std::vector<WorldObject*>& worldObjects = scratch.Get();
        SnapshotVisibleWorldObjects(worldObjects);

        for (WorldObject* worldObject : worldObjects)
            worker(worldObject);
    }

private:
    // Aborts when `object`, reached through one of our maps under `key`, was destroyed (or its memory reused)
    // while we still listed it: the dangling entry would make us write into freed memory. Does nothing unless the
    // visibility diagnostics are compiled (ACORE_VISIBILITY_DIAGNOSTICS); every caller is in the same file, so the
    // empty version inlines away.
    void AssertListedObjectAlive(WorldObject const* object, ObjectGuid key) const;

    // Aborts when this container was destroyed: a write reached it through a stale pointer.
    void AssertAlive(ObjectGuid key) const;

    void CleanReferences(bool close);

    // Whether accesses to this container take _lock: only when our map updates in colour passes (or we are on no
    // map). A lock section reads it once and keeps the answer until it unlocks.
    [[nodiscard]] bool TakesLocks() const;

    // Copy the map's values under the lock. A map whose node chain was damaged by a stray write would be
    // iterated forever here, allocating until memory runs out: both abort as soon as the walk outgrows size().
    // With an opcode, players whose session does not take it are left out.
    void SnapshotVisiblePlayers(std::vector<Player*>& out, std::optional<uint16> wantedOpcode) const;
    void SnapshotVisibleWorldObjects(std::vector<WorldObject*>& out) const;

    template<typename Worker>
    void ForEachVisiblePlayerImpl(std::optional<uint16> wantedOpcode, Worker&& worker) const
    {
        ScratchBuffer<Player> scratch;
        std::vector<Player*>& players = scratch.Get();
        SnapshotVisiblePlayers(players, wantedOpcode);

        for (Player* player : players)
            worker(player);
    }

    // Per-thread pool of snapshot vectors, so ForEach* does not allocate in steady state
    // and stays safe when a worker re-enters ForEach* (each nesting level takes its own vector).
    template<typename T>
    class ScratchBuffer
    {
    public:
        ScratchBuffer()
        {
            std::vector<std::vector<T*>>& pool = Pool();
            if (!pool.empty())
            {
                _buffer = std::move(pool.back());
                pool.pop_back();
            }
        }

        ~ScratchBuffer()
        {
            _buffer.clear();
            Pool().push_back(std::move(_buffer));
        }

        ScratchBuffer(ScratchBuffer const&) = delete;
        ScratchBuffer& operator=(ScratchBuffer const&) = delete;

        std::vector<T*>& Get() { return _buffer; }

    private:
        static std::vector<std::vector<T*>>& Pool()
        {
            thread_local std::vector<std::vector<T*>> pool;
            return pool;
        }

        std::vector<T*> _buffer;
    };

    // Directly removes visibility reference. This is to be ONLY used as
    // a more efficient method for cleaning up visibility references.
    // Warning: Improper use will leave dangling references and result in crashes.
    void DirectRemoveVisibilityReference(ObjectGuid guid);

    // Directly removes player visibility reference.
    // Warning: Improper use will leave dangling references and result in crashes.
    void DirectRemoveVisiblePlayerReference(ObjectGuid guid);

    WorldObject* _selfObject;

    // ALIVE while the owner exists, DEAD once destroyed: freed memory keeps DEAD until it is reused,
    // so a stale pointer that reaches this container is caught by the writer, not by a later reader.
    static constexpr uint32 ALIVE = 0x4F564341;
    static constexpr uint32 DEAD = 0xDEADDEAD;
    std::atomic<uint32> _aliveMagic;

    // Set by CloseForRemoval, cleared by Reopen; guarded by _lock where TakesLocks()
    bool _closed;

    // Protects _visibleWorldObjectsMap and _visiblePlayersMap where TakesLocks()
    mutable Acore::SpinLock _lock;

    // List of all worldobjects that are visible to us (including other players)
    // Only players contain this map, thus we will only allocate it as needed.
    std::optional<VisibleWorldObjectsMap> _visibleWorldObjectsMap;

    // List of players who are currently able to see this worldobject.
    // All worldobjects will contain this map
    VisiblePlayersMap _visiblePlayersMap;
};

#endif
