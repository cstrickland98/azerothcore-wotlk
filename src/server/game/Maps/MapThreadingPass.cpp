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

// Map's update in colour passes (MapUpdate.ThreadsPerMap > 1, see MapThreading.h): building the grid tasks and the
// serial lane, running the passes, merging the workers' scratch at each pass end, and the per-minute reports

#include "Map.h"
#include "CreatureGroups.h"
#include "DynamicObject.h"
#include "Errors.h"
#include "GameObject.h"
#include "Log.h"
#include "MapMgr.h"
#include "MapReference.h"
#include "MapWorkerPool.h"
#include "Metric.h"
#include "ObjectAccessor.h"
#include "Player.h"
#include "ScriptMgr.h"
#include "StringFormat.h"
#include "TemporarySummon.h"
#include "Vehicle.h"
#include "World.h"
#include "WorldSession.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <exception>
#include <iterator>
#include <numeric>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

void Map::SetThreadsPerMap(uint32 threads, bool emulate)
{
    ASSERT(!_workerPool);
    threads = std::max<uint32>(threads, 1);
    _colourPasses = threads > 1 || emulate;
    _threadsPerMap = emulate ? 1 : threads;
    _mapCollisionData.SetWorkerCount(_threadsPerMap);
}

std::string Map::DescribeRunningGridTasks() const
{
    std::string running;
    for (std::size_t worker = 0; worker < _scratch.size(); ++worker)
    {
        int32 const current = _scratch[worker].currentTask.load(std::memory_order_relaxed);
        if (current < 0)
            continue;

        running += Acore::StringFormat(" worker {} grid ({}, {});", worker, current % MAX_NUMBER_OF_GRIDS,
            current / MAX_NUMBER_OF_GRIDS);
    }

    return running;
}

#ifdef ACORE_MAP_THREAD_CHECKS
namespace
{
    std::atomic<uint32> GridMirrorMismatches{0};
}

void Map::CheckGridMirror(WorldObject const* obj, uint16 grid)
{
    // The grid of obj's current cell when it is a creature, game object or dynamic object in a grid, as the mirror
    // should hold it
    Cell const* currentCell = nullptr;
    if (Creature const* creature = obj->ToCreature())
    {
        if (creature->IsInGrid())
            currentCell = &creature->GetCurrentCell();
    }
    else if (GameObject const* go = obj->ToGameObject())
    {
        if (go->IsInGrid())
            currentCell = &go->GetCurrentCell();
    }
    else if (DynamicObject const* dynObj = obj->ToDynObject())
    {
        if (dynObj->IsInGrid())
            currentCell = &dynObj->GetCurrentCell();
    }

    uint16 const fromCell = currentCell ? uint16((currentCell->GridX() << 8) | currentCell->GridY())
        : WorldObject::NO_GRID;
    if (fromCell != grid && GridMirrorMismatches.fetch_add(1, std::memory_order_relaxed) < 20)
        LOG_ERROR("maps.threading", "Map threading: {} grid mirror {:#06x}, current cell's grid {:#06x}",
            obj->GetGUID().ToString(), grid, fromCell);
}
#endif

bool Map::GetObjectGridCoord(WorldObject const* obj, int32& gridX, int32& gridY)
{
    if (!obj)
        return false;

    // A creature, game object or dynamic object in a grid: its current cell's grid, mirrored next to its lanes
    uint16 const grid = obj->GetGridMirror();
#ifdef ACORE_MAP_THREAD_CHECKS
    CheckGridMirror(obj, grid);
#endif
    if (grid != WorldObject::NO_GRID)
    {
        gridX = int32(grid >> 8);
        gridY = int32(grid & 0xFF);
        return true;
    }

    // Another task may be moving obj: read the position it publishes
    GridCoord const gridCoord = Acore::ComputeGridCoord(obj->GetPublishedPositionX(), obj->GetPublishedPositionY());
    if (!gridCoord.IsCoordValid())
        return false;

    gridX = int32(gridCoord.x_coord);
    gridY = int32(gridCoord.y_coord);
    return true;
}

Map::MapGridTask* Map::GetOrCreateGridTask(int32 gridX, int32 gridY)
{
    if (gridX < 0 || gridY < 0 || gridX >= MAX_NUMBER_OF_GRIDS || gridY >= MAX_NUMBER_OF_GRIDS)
        return nullptr;

    int32& index = _gridTaskIndex[gridY * MAX_NUMBER_OF_GRIDS + gridX];
    if (index < 0)
    {
        if (_gridTaskCount == _gridTasks.size())
            _gridTasks.emplace_back();

        MapGridTask& task = _gridTasks[_gridTaskCount];
        task.x = uint16(gridX);
        task.y = uint16(gridY);
        task.weight = 0;

        index = int32(_gridTaskCount);
        _colourTasks[Acore::MapThreading::GridColourIndex(gridX, gridY)].push_back(_gridTaskCount);
        ++_gridTaskCount;
    }

    return &_gridTasks[index];
}

namespace
{
    // Longest chain followed from a unit to its controller group root; a longer one stops at the last unit reached
    constexpr uint32 MaxControllerChain = 4;

    // unit's charmer, else its owner, else its summoner
    ObjectGuid ControllerGuid(Unit const* unit)
    {
        ObjectGuid guid = unit->GetCharmerGUID();
        if (!guid)
            guid = unit->GetOwnerGUID();

        if (!guid)
            if (TempSummon const* summon = unit->ToTempSummon())
                guid = summon->GetSummonerGUID();

        return guid;
    }

    // The unit one step up unit's controller group: its charmer, else its owner, else its summoner. nullptr for a
    // root: a vehicle base and a vehicle passenger are their own roots, and a unit not on unit's map ends the chain.
    Unit* NextControllerUp(Unit const* unit)
    {
        if (unit->GetVehicleKit() || unit->GetVehicle())
            return nullptr;

        ObjectGuid const guid = ControllerGuid(unit);
        if (!guid || !guid.IsUnit() || guid == unit->GetGUID())
            return nullptr;

        Unit* next = ObjectAccessor::GetUnit(*unit, guid);
        return next && next->IsInWorld() ? next : nullptr;
    }

    // The root of obj's controller group, nullptr when obj is its own root or not a unit
    Unit const* FindControllerRoot(WorldObject const* obj)
    {
        // A unit that never had a controller is its own root; its controller fields are not read. The link sits next to
        // the lanes, so most objects are done without reading their type.
        if (!obj->HasControllerLink())
        {
#ifdef ACORE_MAP_THREAD_CHECKS
            if (Unit const* const unit = obj->ToUnit(); unit && ControllerGuid(unit))
                LOG_ERROR("maps", "Map threading: {} has a controller {} but no controller link",
                    unit->GetGUID().ToString(), ControllerGuid(unit).ToString());
#endif
            return nullptr;
        }

        Unit const* const unit = obj->ToUnit();
        if (!unit)
            return nullptr;

        Unit const* root = nullptr;
        Unit const* current = unit;
        for (uint32 step = 0; step < MaxControllerChain; ++step)
        {
            Unit const* const next = NextControllerUp(current);
            if (!next || next == unit)
                break;

            root = next;
            current = next;
        }

        return root;
    }

    // The outermost base of obj's vehicle: obj itself for a vehicle no other vehicle carries, nullptr when obj is
    // neither a vehicle nor a passenger
    Unit const* FindVehicleRoot(WorldObject const* obj)
    {
        // A unit that never had a vehicle kit or rode a vehicle is neither a vehicle nor a passenger; its vehicle
        // fields are not read
        if (!obj->HasVehicleLink())
        {
#ifdef ACORE_MAP_THREAD_CHECKS
            if (Unit const* const unit = obj->ToUnit(); unit && (unit->GetVehicle() || unit->GetVehicleKit()))
                LOG_ERROR("maps", "Map threading: {} is a vehicle or a passenger but has no vehicle link",
                    unit->GetGUID().ToString());
#endif
            return nullptr;
        }

        Unit const* const unit = obj->ToUnit();
        if (!unit)
            return nullptr;

        if (!unit->GetVehicle() && !unit->GetVehicleKit())
            return nullptr;

        Unit const* root = unit;
        for (uint32 step = 0; step < MaxControllerChain; ++step)
        {
            Unit const* const base = root->GetVehicleBase();
            if (!base || base == unit)
                break;

            root = base;
        }

        return root;
    }

    // obj's formation, nullptr when obj is no creature or in no formation. A creature that never was in one is in
    // none; its formation field is not read.
    CreatureGroup const* FindFormation(WorldObject const* obj)
    {
        if (!obj->HasFormationLink())
        {
#ifdef ACORE_MAP_THREAD_CHECKS
            if (Creature const* const creature = obj->ToCreature(); creature && creature->GetFormation())
                LOG_ERROR("maps", "Map threading: {} is in a formation but has no formation link",
                    creature->GetGUID().ToString());
#endif
            return nullptr;
        }

        Creature const* const creature = obj->ToCreature();
        if (!creature)
            return nullptr;

        return creature->GetFormation();
    }

    // Whether unit has a serial lane of its own, not only one folded in from its groups
    bool HasOwnSerialLane(Unit const* unit)
    {
        return (unit->GetLaneReasons() & ~Acore::MapThreading::LANE_FOLDED) != 0;
    }

    // Whether a passenger of vehicle, or of a vehicle it carries, has a serial lane of its own
    bool CarriesOwnSerialLane(Unit const* vehicle, uint32 depth)
    {
        Vehicle const* const kit = vehicle->GetVehicleKit();
        if (!kit || depth >= MaxControllerChain)
            return false;

        for (auto const& seat : kit->Seats)
        {
            if (seat.second.IsEmpty())
                continue;

            Unit const* const passenger = ObjectAccessor::GetUnit(*vehicle, seat.second.Passenger.Guid);
            if (passenger && passenger != vehicle &&
                (HasOwnSerialLane(passenger) || CarriesOwnSerialLane(passenger, depth + 1)))
                return true;
        }

        return false;
    }

    // The leader of formation, obj's formation (FindFormation), when obj follows it; nullptr for a leader or a
    // creature in no formation
    Unit const* FindFormationLeader(WorldObject const* obj, CreatureGroup const* formation)
    {
        Creature const* const leader = formation ? formation->GetLeader() : nullptr;
        return leader && leader != obj && leader->IsInWorld() ? leader : nullptr;
    }

    // Whether obj can run with root's grid task: in root's grid, or in its owned area far enough inside for obj's own
    // searches to stay in it
    bool CanFoldInto(WorldObject const* obj, Unit const* root)
    {
        int32 gridX = 0;
        int32 gridY = 0;
        int32 rootX = 0;
        int32 rootY = 0;
        if (!Map::GetObjectGridCoord(obj, gridX, gridY) || !Map::GetObjectGridCoord(root, rootX, rootY))
            return false;

        return (rootX == gridX && rootY == gridY)
            || Acore::MapThreading::IsInOwnedArea(obj, rootX, rootY, Acore::MapThreading::FOLDED_UNIT_SEARCH_REACH);
    }
}

void Map::LatchLaneReasons(WorldObject* obj, uint8 mask, uint8 reasons)
{
    MapWorkerScratch* scratch = GetPassScratch();
    if (!scratch)
    {
        obj->ApplyLaneReasons(mask, reasons);
        FoldSerialControllerRoot(obj);
        return;
    }

    obj->NoteLatchedLaneReasons(mask, reasons);
    scratch->deferred.push_back({ obj->GetGUID(), [this, mask, reasons](WorldObject* target)
    {
        target->ApplyLatchedLaneReasons(mask, reasons);
        FoldSerialControllerRoot(target);
    }, "Map::LatchLaneReasons", true });
}

void Map::FoldSerialControllerRoot(WorldObject* obj)
{
    if (!_colourPasses || !obj->IsSerialLane() || !obj->IsInWorld())
        return;

    Unit const* const root = FindControllerRoot(obj);
    if (!root || root->IsSerialLane())
        return;

    if (WorldObject* const rootObj = FindObjectForDeferredOp(root->GetGUID()))
        rootObj->ApplyLaneReasons(Acore::MapThreading::LANE_CONTROLLER_GROUP,
            Acore::MapThreading::LANE_CONTROLLER_GROUP);
}

void Map::NoteSerialLaneGroups(GridPlacement const& placement)
{
    NoteSerialGroup(placement.root ? static_cast<void const*>(placement.root)
        : static_cast<void const*>(placement.obj));

    if (placement.formation)
        NoteSerialGroup(placement.formation);

    if (placement.vehicleRoot)
        _serialVehicles.insert(placement.vehicleRoot);
}

void Map::NoteSerialLaneLeaders(GridPlacement const& placement)
{
    // A controlled unit too far to run with its root runs serially, and the root, which writes it (pet and guardian
    // bookkeeping, auras, spell mods), with it
    if (placement.root && (!placement.canFoldIntoRoot || HasOwnSerialLane(placement.root)))
        NoteSerialGroup(placement.root);

    if (placement.formationLeader && HasOwnSerialLane(placement.formationLeader))
        NoteSerialGroup(placement.formation);

    // Any unit of the vehicle makes all of it serial: its outermost base, a vehicle it carries, or a passenger at any
    // depth, each of which may be off the update list while another member is on it
    Unit const* const vehicleRoot = placement.vehicleRoot;
    if (vehicleRoot && !_serialVehicles.count(vehicleRoot) &&
        ((vehicleRoot != placement.obj && HasOwnSerialLane(vehicleRoot)) || CarriesOwnSerialLane(vehicleRoot, 0)))
        _serialVehicles.insert(vehicleRoot);
}

Map::GridPlacement Map::ReadGridPlacement(WorldObject* obj)
{
    GridPlacement placement;
    placement.obj = obj;
    placement.root = FindControllerRoot(obj);
    placement.formation = FindFormation(obj);
    placement.formationLeader = FindFormationLeader(obj, placement.formation);
    placement.vehicleRoot = FindVehicleRoot(obj);
    placement.hasGrid = GetObjectGridCoord(obj, placement.gridX, placement.gridY);
    placement.laneReasons = obj->GetLaneReasons();
    placement.canFoldIntoRoot = placement.root && CanFoldInto(obj, placement.root);
    // Leader and members read each other's movement and unit state, so members run with the leader's task; a member
    // out of its reach, or a leader or member in a controller group, runs the whole formation serially
    if (Unit const* leader = placement.formationLeader)
        placement.formationRunsSerially = Acore::MapThreading::FormationRunsSerially(
            FindControllerRoot(leader) != nullptr, placement.root != nullptr, CanFoldInto(obj, leader));
    return placement;
}

void Map::ReadPlacements(std::vector<WorldObject*> const& sources, std::vector<GridPlacement>& placements,
    std::vector<uint32>& noted)
{
    // Reads only: nothing changes these objects while the tasks are built, so the workers can share the list. Each
    // result lands at its object's index and each chunk keeps its own noted indices, so the sweeps after it see the
    // order one thread would.
    constexpr std::size_t Chunk = 256;
    // The read waits on memory for each object; the objects this far ahead are asked for meanwhile
    constexpr std::size_t PrefetchAhead = 8;
    std::size_t const count = sources.size();
    std::size_t const chunks = (count + Chunk - 1) / Chunk;
    placements.resize(count);
    noted.clear();
    if (_placementChunkNotes.size() < chunks)
        _placementChunkNotes.resize(chunks);

    auto const readChunk = [this, &sources, &placements, count](std::size_t chunk)
    {
        std::vector<uint32>& chunkNotes = _placementChunkNotes[chunk];
        chunkNotes.clear();
        std::size_t const begin = chunk * Chunk;
        std::size_t const end = std::min(begin + Chunk, count);
        for (std::size_t i = begin; i < std::min(begin + PrefetchAhead, end); ++i)
            sources[i]->PrefetchPlacementFields();

        for (std::size_t i = begin; i < end; ++i)
        {
            if (i + PrefetchAhead < end)
                sources[i + PrefetchAhead]->PrefetchPlacementFields();

            WorldObject* const obj = sources[i];
            GridPlacement& placement = placements[i];
            placement = obj->IsInWorld() ? ReadGridPlacement(obj) : GridPlacement();
            if (placement.obj && NeedsSerialNotes(placement))
                chunkNotes.push_back(uint32(i));
        }
    };

    if (!_workerPool || _degraded || count < 4 * Chunk)
    {
        for (std::size_t chunk = 0; chunk < chunks; ++chunk)
            readChunk(chunk);
    }
    else
    {
        std::atomic<std::size_t> next{0};
        _workerPool->Run([&next, chunks, &readChunk](uint32 /*workerIndex*/)
        {
            for (std::size_t chunk = next.fetch_add(1, std::memory_order_relaxed); chunk < chunks;
                chunk = next.fetch_add(1, std::memory_order_relaxed))
                readChunk(chunk);
        });
    }

    for (std::size_t chunk = 0; chunk < chunks; ++chunk)
        noted.insert(noted.end(), _placementChunkNotes[chunk].begin(), _placementChunkNotes[chunk].end());
}

bool Map::NeedsSerialNotes(GridPlacement const& placement)
{
    // NotePlacement's conditions; a formation that runs serially has a leader
    return (placement.laneReasons & ~Acore::MapThreading::LANE_FOLDED) || placement.root
        || placement.formationLeader || placement.vehicleRoot;
}

void Map::NotePlacement(GridPlacement const& placement)
{
    if (placement.laneReasons & ~Acore::MapThreading::LANE_FOLDED)
        NoteSerialLaneGroups(placement);

    NoteSerialLaneLeaders(placement);
    if (placement.formationRunsSerially)
        NoteSerialGroup(placement.formation);

    if (placement.vehicleRoot)
    {
        // A vehicle unit is the root of its own controller group (NextControllerUp)
        _vehicleMembers.emplace_back(placement.obj, placement.vehicleRoot);
        // The base is its own controller root, and may be off the update list while a passenger is on it
        _vehicleMembers.emplace_back(placement.vehicleRoot, placement.vehicleRoot);
    }
}

void Map::LinkSerialVehicleGroups()
{
    // A vehicle and the controller group of each of its units run serially together. A summon too far from the base
    // makes the base's group serial, and the passengers still write the base when they leave it; a passenger serial
    // with its vehicle is written by its pets and summons, which run with their root. Each step only adds, so the loop
    // ends.
    for (bool changed = true; changed;)
    {
        changed = false;
        for (auto const& [group, vehicle] : _vehicleMembers)
        {
            bool const vehicleSerial = _serialVehicles.count(vehicle) != 0;
            if (vehicleSerial == IsSerialGroup(group))
                continue;

            if (vehicleSerial)
                NoteSerialGroup(group);
            else
                _serialVehicles.insert(vehicle);

            changed = true;
        }
    }
}

namespace
{
    std::size_t SerialGroupBit(void const* group)
    {
        std::uintptr_t const bits = reinterpret_cast<std::uintptr_t>(group);
        return ((bits >> 4) ^ (bits >> 16)) & 4095;
    }
}

void Map::NoteSerialGroup(void const* group)
{
    _serialLaneGroups.insert(group);
    _serialGroupFilter.set(SerialGroupBit(group));
}

bool Map::IsSerialGroup(void const* group) const
{
    return _serialGroupFilter.test(SerialGroupBit(group)) && _serialLaneGroups.count(group);
}

#ifdef ACORE_MAP_THREAD_CHECKS
void Map::CheckSerialNotes()
{
    std::unordered_set<void const*> const groups = std::move(_serialLaneGroups);
    std::unordered_set<Unit const*> const vehicles = std::move(_serialVehicles);
    _serialLaneGroups.clear();
    _serialVehicles.clear();
    _vehicleMembers.clear();
    for (std::vector<GridPlacement> const* placements : { &_placedPlayers, &_placedObjects })
        for (GridPlacement const& placement : *placements)
            if (placement.obj)
                NotePlacement(placement);

    LinkSerialVehicleGroups();

    // Placement goes on with the full result either way
    if (groups != _serialLaneGroups || vehicles != _serialVehicles)
        LOG_ERROR("maps.threading", "Map {}: noting {} of {} placements found {} serial groups and {} vehicles, "
            "noting all of them {} and {}", GetId(), _notedPlayers.size() + _notedObjects.size(),
            _placedPlayers.size() + _placedObjects.size(), groups.size(), vehicles.size(), _serialLaneGroups.size(),
            _serialVehicles.size());
}
#endif

bool Map::HasFarControlledUnit(Player const* player) const
{
    for (Unit const* controlled : player->m_Controlled)
        if (controlled->IsInWorld() && controlled->FindMap() == this && !CanFoldInto(controlled, player))
            return true;

    return false;
}

uint8 Map::GetFoldedLaneReasons(GridPlacement const& placement) const
{
    if (_serialLaneGroups.empty())
        return 0;

    uint8 folded = 0;
    if (IsSerialGroup(placement.root ? static_cast<void const*>(placement.root)
            : static_cast<void const*>(placement.obj)))
        folded |= Acore::MapThreading::LANE_CONTROLLER_GROUP;

    if (placement.formation && IsSerialGroup(placement.formation))
        folded |= Acore::MapThreading::LANE_FORMATION;

    if (placement.vehicleRoot && !_serialVehicles.empty() && _serialVehicles.count(placement.vehicleRoot))
        folded |= Acore::MapThreading::LANE_VEHICLE;

    return folded;
}

Map::MapGridTask* Map::PlaceObject(GridPlacement const& placement, Unit const* taskRoot)
{
    // A unit too far to run with its root still reads and writes it (spell mods, owner state), so it runs serially,
    // and other tasks queue their work on it
    bool const canFoldIntoRoot = placement.canFoldIntoRoot;
    uint8 const folded = GetFoldedLaneReasons(placement)
        | Acore::MapThreading::ControlledUnitFoldedLane(placement.root != nullptr, canFoldIntoRoot);
    uint8 const reasons = uint8((placement.laneReasons & ~Acore::MapThreading::LANE_FOLDED) | folded);
    if (reasons != placement.laneReasons)
        placement.obj->ApplyLaneReasons(Acore::MapThreading::LANE_FOLDED, folded);

    if (reasons || !placement.hasGrid)
        return nullptr;

    // GetUpdateTask: with the root's task when it can fold into it, else its own grid's
    int32 rootX = 0;
    int32 rootY = 0;
    bool const canFold = taskRoot == placement.root ? canFoldIntoRoot : CanFoldInto(placement.obj, taskRoot);
    if (taskRoot && canFold && GetObjectGridCoord(taskRoot, rootX, rootY))
        return GetOrCreateGridTask(rootX, rootY);

    return GetOrCreateGridTask(placement.gridX, placement.gridY);
}

Map::MapGridTask* Map::GetUpdateTask(WorldObject const* obj, Unit const* root)
{
    int32 gridX = 0;
    int32 gridY = 0;
    if (!GetObjectGridCoord(obj, gridX, gridY))
        return nullptr;

    // A pet, guardian, totem, summon or charmed unit runs with its root, so their writes to each other stay inside
    // one task. Write permission stays positional: it joins the root's task only when it stands in that task's owned
    // area, and the task checks that again when it reaches it (Acore::MapThreading::ClaimUpdate). It must stand far
    // enough inside that area for its own searches to stay in it. Farther away it runs serially (BuildGridTasks).
    int32 rootX = 0;
    int32 rootY = 0;
    if (root && CanFoldInto(obj, root) && GetObjectGridCoord(root, rootX, rootY))
        return GetOrCreateGridTask(rootX, rootY);

    return GetOrCreateGridTask(gridX, gridY);
}

void Map::CountLane(WorldObject const* obj)
{
    Acore::MapThreading::ClassifierStats& stats = _classifierStats;
    uint8 const reasons = obj->GetLaneReasons();
    if (!reasons)
    {
        ++stats.parallelObjects;
        return;
    }

    ++stats.serialObjects;
    for (std::size_t bit = 0; bit < stats.laneReasons.size(); ++bit)
        if (reasons & (1u << bit))
            ++stats.laneReasons[bit];

    if (obj->IsCreature() || obj->IsGameObject())
        ++stats.serialByEntry[(uint64(obj->GetTypeId()) << 32) | obj->GetEntry()];
}

void Map::BuildGridTasks(bool fullTick)
{
    for (uint32 i = 0; i < _gridTaskCount; ++i)
    {
        MapGridTask& task = _gridTasks[i];
        _gridTaskIndex[task.y * MAX_NUMBER_OF_GRIDS + task.x] = -1;
        task.players.clear();
        task.objects.clear();
        task.delayedVisibility.clear();
    }

    _gridTaskCount = 0;
    for (std::vector<uint32>& colourTasks : _colourTasks)
        colourTasks.clear();

    _serialPlayers.clear();
    _serialUpdatables.clear();
    _serialDelayedVisibility.clear();

    int32 gridX = 0;
    int32 gridY = 0;

    // A controller group, formation or vehicle with a member in the serial lane runs serially as a whole, so it is
    // found before any member is placed. The tasks are built before the first pass, so the folded lanes take effect at
    // a pass boundary. Between full ticks only players update, with the lanes the last full tick gave them.
    std::chrono::steady_clock::time_point const sweepStart = std::chrono::steady_clock::now();
    std::chrono::steady_clock::time_point placeStart = sweepStart;
    if (fullTick)
    {
        _serialLaneGroups.clear();
        _serialVehicles.clear();
        _vehicleMembers.clear();
        _serialGroupFilter.reset();
        _placementPlayers.clear();
        for (MapReference const& ref : m_mapRefMgr)
            if (Player* player = ref.GetSource(); player && player->IsInWorld())
                _placementPlayers.push_back(player);

        // Only the placements NeedsSerialNotes picked are noted: the rest add nothing
        ReadPlacements(_placementPlayers, _placedPlayers, _notedPlayers);
        std::chrono::steady_clock::time_point const objectsStart = std::chrono::steady_clock::now();
        ReadPlacements(_updatableObjectList, _placedObjects, _notedObjects);
        std::chrono::steady_clock::time_point const notesStart = std::chrono::steady_clock::now();
        for (uint32 index : _notedPlayers)
            NotePlacement(_placedPlayers[index]);

        for (uint32 index : _notedObjects)
            NotePlacement(_placedObjects[index]);

        LinkSerialVehicleGroups();

#ifdef ACORE_MAP_THREAD_CHECKS
        if (_threadingStats.fullTicks % 64 == 0)
            CheckSerialNotes();
#endif

        placeStart = std::chrono::steady_clock::now();
        _threadingStats.placementReadMs += std::chrono::duration<double, std::milli>(placeStart - sweepStart).count();
        _threadingStats.placementPlayersMs += std::chrono::duration<double, std::milli>(objectsStart - sweepStart)
            .count();
        _threadingStats.placementObjectsMs += std::chrono::duration<double, std::milli>(notesStart - objectsStart)
            .count();
        _threadingStats.placementNotesMs += std::chrono::duration<double, std::milli>(placeStart - notesStart).count();
    }

    auto const placePlayer = [this, fullTick](Player* player, MapGridTask* task)
    {
        if (task)
        {
            task->players.push_back(player);
            task->weight += 4;
        }
        else
        {
            _serialPlayers.push_back(player);
            if (fullTick)
                ++_threadingStats.serialPlayers;
        }

        if (fullTick && _classifier)
            CountLane(player);
    };

    if (fullTick)
    {
        // A charmed player too far from its charmer runs serially, like a controlled creature
        for (GridPlacement const& placement : _placedPlayers)
            placePlayer(static_cast<Player*>(placement.obj), PlaceObject(placement, placement.root));
    }
    else
    {
        for (MapReference const& ref : m_mapRefMgr)
        {
            Player* player = ref.GetSource();
            if (!player || !player->IsInWorld())
                continue;

            // The lanes are from the last full tick, but the player may have moved away from a pet since
            placePlayer(player, player->IsSerialLane() || HasFarControlledUnit(player) ? nullptr
                : GetUpdateTask(player, FindControllerRoot(player)));
        }
    }

    if (fullTick)
    {
        for (GridPlacement const& placement : _placedObjects)
        {
            // Transports have a lane of their own (Acore::MapThreading::LANE_TRANSPORT)
            WorldObject* const obj = placement.obj;
            if (!obj)
                continue;

            MapGridTask* task = PlaceObject(placement, placement.root ? placement.root : placement.formationLeader);
            if (task)
            {
                task->objects.push_back(obj);
                ++task->weight;
            }
            else
            {
                _serialUpdatables.push_back(obj);
                ++_threadingStats.serialObjects;
            }

            if (_classifier)
                CountLane(obj);
        }

        ++_threadingStats.fullTicks;
        _threadingStats.placementPlaceMs += std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - placeStart).count();
        if (_classifier)
            ++_classifierStats.fullTicks;
    }

    // Units registered for delayed visibility before this tick run in their grid's task. A serial-lane unit's runs in
    // the serial epilogue: it calls the unit's own AI for every unit it now sees.
    for (Unit* unit : i_objectsForDelayedVisibility)
    {
        MapGridTask* task = nullptr;
        if (unit->IsInWorld() && unit->FindMap() == this && !unit->IsSerialLane()
            && GetObjectGridCoord(unit, gridX, gridY))
            task = GetOrCreateGridTask(gridX, gridY);

        if (task)
            task->delayedVisibility.push_back(unit);
        else
            _serialDelayedVisibility.push_back(unit);
    }

    i_objectsForDelayedVisibility.clear();
}

void Map::UpdatePlayerSessions(std::vector<Player*> const& players, uint32 t_diff, uint32 s_diff)
{
    for (Player* player : players)
    {
        if (!player->IsInWorld() || player->FindMap() != this)
            continue;

        WorldSession* session = player->GetSession();
        MapSessionFilter updater(session);
        session->Update(s_diff, updater);

        if (!t_diff)
            player->Update(s_diff);
    }
}

void Map::UpdatePlayers(std::vector<Player*> const& players, uint32 s_diff, bool recheck)
{
    for (Player* player : players)
    {
        if (!player->IsInWorld() || player->FindMap() != this)
            continue;

        {
            Acore::MapThreading::ScopedUpdatingObject const updating(player);
            player->Update(s_diff);
        }

        if (recheck)
        {
            MarkNearbyCellsOf(player);

            // If player is using far sight, update viewpoint
            if (WorldObject* viewPoint = player->GetViewpoint())
            {
                if (Creature* viewCreature = viewPoint->ToCreature())
                    MarkNearbyCellsOf(viewCreature);
                else if (DynamicObject* viewObject = viewPoint->ToDynObject())
                    MarkNearbyCellsOf(viewObject);
            }
        }
    }
}

void Map::RunGridTask(MapGridTask& task, uint32 workerIndex, uint32 t_diff, uint32 s_diff, bool recheck)
{
    using Clock = std::chrono::steady_clock;

    bool const inColourPass = InColourPass();
    Clock::time_point const start = Clock::now();

    Acore::MapThreading::Context& context = Acore::MapThreading::Current();
    if (inColourPass)
    {
        context.map = this;
        context.workerIndex = workerIndex;
        context.gridX = int32(task.x);
        context.gridY = int32(task.y);
        context.task = Acore::MapThreading::NewTaskToken();

        MapWorkerScratch& scratch = _scratch[workerIndex];
        uint32 const gridIndex = task.y * MAX_NUMBER_OF_GRIDS + task.x;
        scratch.currentTask.store(int32(gridIndex), std::memory_order_relaxed);
        scratch.taskMarks.push_back({ gridIndex, scratch.deferred.size(), scratch.parkedAdds.Size() });
    }

    // Claimed before any of them runs, so a player's session and update stay in one task. The loops below skip the
    // players that are not on this map.
    std::erase_if(task.players, [this, workerIndex](Player* player)
    {
        if (!player->IsInWorld() || player->FindMap() != this)
            return false;

        switch (Acore::MapThreading::ClaimUpdate(player, _updateTick))
        {
            case Acore::MapThreading::TaskUpdate::Skip:
                return true;
            case Acore::MapThreading::TaskUpdate::Epilogue:
                _scratch[workerIndex].epiloguePlayers.push_back(player);
                return true;
            default:
                return false;
        }
    });

    UpdatePlayerSessions(task.players, t_diff, s_diff);

    if (t_diff)
    {
        UpdatePlayers(task.players, s_diff, recheck);

        for (WorldObject* obj : task.objects)
        {
            if (!obj->IsInWorld())
                continue;

            Acore::MapThreading::TaskUpdate const claim = Acore::MapThreading::ClaimUpdate(obj, _updateTick);
            if (claim != Acore::MapThreading::TaskUpdate::Run)
            {
                if (claim == Acore::MapThreading::TaskUpdate::Epilogue)
                    _scratch[workerIndex].epilogueObjects.push_back(obj);

                continue;
            }

            {
                Acore::MapThreading::ScopedUpdatingObject const updating(obj);
                obj->Update(t_diff);
            }

            // Removed after the colour passes, once every player marked its cells
            if (recheck && !obj->IsUpdateNeeded())
            {
                if (inColourPass)
                    _scratch[workerIndex].updatableRemove.push_back(obj);
                else
                    _updatableRemovals.push_back(obj);
            }
        }
    }

    int32 gridX = 0;
    int32 gridY = 0;
    // In the serial step instead: a unit that left the task's grid, one whose relocation searches reach beyond the
    // owned area (a visibility distance override above half a grid), and one that shares its vision, whose event
    // updates what those players see from wherever they look
    for (Unit* unit : task.delayedVisibility)
    {
        if (!inColourPass || (unit->IsInWorld() && unit->FindMap() == this && GetObjectGridCoord(unit, gridX, gridY)
            && gridX == int32(task.x) && gridY == int32(task.y) && !unit->HasSharedVision()
            && Acore::MapThreading::IsSearchInOwnedArea(*this, unit->GetPositionX(), unit->GetPositionY(),
                unit->GetVisibilityRange())))
            unit->ExecuteDelayedUnitRelocationEvent();
        else
            _scratch[workerIndex].delayedVisibilitySerial.push_back(unit);
    }

    if (inColourPass)
    {
        context.map = nullptr;
        context.workerIndex = 0;
        context.gridX = -1;
        context.gridY = -1;
        context.task = 0;
        _scratch[workerIndex].currentTask.store(-1, std::memory_order_relaxed);

        double const ms = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
        MapWorkerScratch& scratch = _scratch[workerIndex];
        scratch.passBusyMs += ms;
        if (ms > scratch.heaviestTaskMs)
        {
            scratch.heaviestTaskMs = ms;
            scratch.heaviestTaskX = task.x;
            scratch.heaviestTaskY = task.y;
            scratch.heaviestTaskPlayers = uint32(task.players.size());
            scratch.heaviestTaskAlliance = uint32(std::count_if(task.players.begin(), task.players.end(),
                [](Player const* player) { return player->GetTeamId() == TEAM_ALLIANCE; }));
        }
    }
}

namespace
{
    // A colour pass running longer than this is reported as a probable hang
    constexpr std::chrono::milliseconds SlowPassThreshold = std::chrono::seconds(30);

    template<class T>
    void AppendTo(std::vector<T>& target, std::vector<T> const& source)
    {
        target.insert(target.end(), source.begin(), source.end());
    }
}

void Map::FinishPass(uint32 shuffleSeed)
{
    // A member, so the merge reuses its capacity instead of growing a new vector in every pass
    std::vector<MapWorkerScratch::DeferredOp>& deferred = _passDeferred;
    deferred.clear();
    std::vector<GridCoord> gridLoads;
    std::vector<Corpse*> corpsesToDelete;
    Acore::MapThreading::ParkedAdds parkedAdds;

    // The queued work of the pass merges task by task in grid-index order, so its order does not depend on which
    // worker ran which task
    struct MergedTask
    {
        uint32 gridIndex;
        uint32 workerIndex;
        std::size_t mark;
    };

    std::vector<MergedTask> tasks;
    for (uint32 workerIndex = 0; workerIndex < _scratch.size(); ++workerIndex)
        for (std::size_t mark = 0; mark < _scratch[workerIndex].taskMarks.size(); ++mark)
            tasks.push_back({ _scratch[workerIndex].taskMarks[mark].gridIndex, workerIndex, mark });

    // Grown once while still empty, instead of moving every op merged so far each time a busier pass outgrows it
    std::size_t deferredCount = 0;
    for (MapWorkerScratch const& scratch : _scratch)
        deferredCount += scratch.deferred.size();

    deferred.reserve(deferredCount);

    if (shuffleSeed)
        std::shuffle(tasks.begin(), tasks.end(), std::mt19937(shuffleSeed));
    else
        std::sort(tasks.begin(), tasks.end(), [](MergedTask const& a, MergedTask const& b)
        {
            return a.gridIndex < b.gridIndex;
        });

    for (MergedTask const& task : tasks)
    {
        MapWorkerScratch& scratch = _scratch[task.workerIndex];
        std::vector<MapWorkerScratch::TaskMark> const& marks = scratch.taskMarks;

        // [begin, end) of the task's entries in a list of size size; the first task also takes anything queued
        // before it, and the bounds are clamped to the list
        auto const range = [&marks, &task](std::size_t MapWorkerScratch::TaskMark::* field, std::size_t size)
        {
            std::size_t const begin = task.mark ? std::min(marks[task.mark].*field, size) : 0;
            std::size_t const end = task.mark + 1 < marks.size() ? std::min(marks[task.mark + 1].*field, size) : size;
            return std::make_pair(begin, std::max(begin, end));
        };

        auto const [deferredBegin, deferredEnd] = range(&MapWorkerScratch::TaskMark::deferredBegin,
            scratch.deferred.size());
        auto const first = scratch.deferred.begin();
        deferred.insert(deferred.end(), std::make_move_iterator(first + std::ptrdiff_t(deferredBegin)),
            std::make_move_iterator(first + std::ptrdiff_t(deferredEnd)));

        auto const [parkedBegin, parkedEnd] = range(&MapWorkerScratch::TaskMark::parkedAddsBegin,
            scratch.parkedAdds.Size());
        parkedAdds.Append(scratch.parkedAdds, parkedBegin, parkedEnd);
    }

    for (uint32 workerIndex : _mergeOrder)
    {
        MapWorkerScratch& scratch = _scratch[workerIndex];

        // Replayed in call order without dereferencing: a removed object may be freed already
        {
            std::lock_guard<Acore::SpinLock> guard(_updateObjectsLock);
            for (auto const& [obj, added] : scratch.updateObjectLog)
            {
                if (added)
                    _updateObjects.insert(obj);
                else
                    _updateObjects.erase(obj);
            }
        }

        i_objectsToRemove.insert(scratch.removeList.begin(), scratch.removeList.end());
        _removedThisTick.insert(scratch.removedThisTick.begin(), scratch.removedThisTick.end());
        i_objectsForDelayedVisibility.insert(scratch.delayedVisibility.begin(), scratch.delayedVisibility.end());
        AppendTo(_serialDelayedVisibility, scratch.delayedVisibilitySerial);
        AppendTo(_creaturesToMove, scratch.creaturesToMove);
        AppendTo(_gameObjectsToMove, scratch.goToMove);
        AppendTo(_dynamicObjectsToMove, scratch.dynToMove);
        AppendTo(_updatableRemovals, scratch.updatableRemove);
        AppendTo(gridLoads, scratch.gridLoads);
        AppendTo(corpsesToDelete, scratch.corpsesToDelete);
        AppendTo(_serialPlayers, scratch.epiloguePlayers);
        AppendTo(_serialUpdatables, scratch.epilogueObjects);

        if (!scratch.retired.IsEmpty())
        {
            // Another map's thread may queue on this map's list at the same time
            std::lock_guard<std::mutex> guard(_retiredLock);
            if (_retired.IsEmpty())
                sMapMgr->NoteRetiringMap(this);

            _retired.Append(scratch.retired);
        }

        for (auto const& [site, count] : scratch.queuedBySite)
            _threadingStats.queuedBySite[site] += count;

        scratch.queuedBySite.clear();

        if (scratch.heaviestTaskMs > _threadingStats.heaviestTaskMs)
        {
            _threadingStats.heaviestTaskMs = scratch.heaviestTaskMs;
            _threadingStats.heaviestTaskX = scratch.heaviestTaskX;
            _threadingStats.heaviestTaskY = scratch.heaviestTaskY;
            _threadingStats.heaviestTaskPlayers = scratch.heaviestTaskPlayers;
            _threadingStats.heaviestTaskAlliance = scratch.heaviestTaskAlliance;
        }

        scratch.updateObjectLog.clear();
        scratch.removeList.clear();
        scratch.removedThisTick.clear();
        scratch.delayedVisibility.clear();
        scratch.delayedVisibilitySerial.clear();
        scratch.creaturesToMove.clear();
        scratch.goToMove.clear();
        scratch.dynToMove.clear();
        scratch.updatableRemove.clear();
        scratch.gridLoads.clear();
        scratch.deferred.clear();
        scratch.parkedAdds.Clear();
        scratch.taskMarks.clear();
        scratch.corpsesToDelete.clear();
        scratch.epiloguePlayers.clear();
        scratch.epilogueObjects.clear();
        scratch.heaviestTaskMs = 0.0;
    }

    // Apply the collision tree changes queued during the pass before the deferred ops, which may free models
    // that a queued change still references (GameObject::UpdateModel)
    Balance();

    // Parked adds enter their grids before the queued work, which may look for them or move them
    parkedAdds.Drain([this](WorldObject* obj, bool checkTransport) { AddParkedToGrid(obj, checkTransport); });

    _threadingStats.deferredOps += deferred.size();
    for (MapWorkerScratch::DeferredOp const& op : deferred)
        ++(op.target.IsEmpty() ? _passMetrics.passEndOps : _passMetrics.ownerOps);

    // As a throwing grid task, a throwing op stops the server: the ops after it would be lost and the objects they
    // were queued for left half changed. The guard costs nothing when no exception is thrown.
    for (std::size_t i = 0; i < deferred.size(); ++i)
    {
        MapWorkerScratch::DeferredOp& op = deferred[i];
        try
        {
            if (op.target.IsEmpty())
                op.fn(nullptr);
            else if (WorldObject* obj = FindObjectForDeferredOp(op.target);
                obj && (op.evenOutOfWorld || obj->IsInWorld()))
                op.fn(obj);
        }
        catch (std::exception const& e)
        {
            ABORT("Map {} ({}) pass end: deferred op {} of {} queued by {} for {} threw ({})", GetId(), GetMapName(),
                i + 1, deferred.size(), op.site, op.target.ToString(), e.what());
        }
        catch (...)
        {
            ABORT("Map {} ({}) pass end: deferred op {} of {} queued by {} for {} threw (unknown exception)", GetId(),
                GetMapName(), i + 1, deferred.size(), op.site, op.target.ToString());
        }
    }

    // After the deferred ops, which may still find them through _removedThisTick
    for (Corpse* corpse : corpsesToDelete)
        DeleteCorpse(corpse);

    _threadingStats.gridLoadsDeferred += gridLoads.size();
    for (GridCoord const& gridCoord : gridLoads)
        _mapGridManager.LoadGrid(gridCoord.x_coord, gridCoord.y_coord);

    _mapCollisionData.LoadPendingTiles();
    Balance();

    // Frees what the ops captured, where the local list did; the capacity stays for the next pass
    deferred.clear();
}

void Map::RunGridTaskForTest(int32 gridX, int32 gridY, std::function<void()> const& body)
{
    if (_scratch.empty())
        _scratch = std::vector<MapWorkerScratch>(1);

    MapWorkerScratch& scratch = _scratch[0];
    scratch.taskMarks.push_back({ uint32(gridY * MAX_NUMBER_OF_GRIDS + gridX), scratch.deferred.size(),
        scratch.parkedAdds.Size() });
    _inColourPass.store(true, std::memory_order_relaxed);
    {
        Acore::MapThreading::ScopedColourPass pass(this, Acore::MapThreading::GridColourIndex(gridX, gridY), gridX,
            gridY);
        body();
    }
    _inColourPass.store(false, std::memory_order_relaxed);
    FinishPass(0);
}

void Map::UpdateParallel(uint32 t_diff, uint32 s_diff)
{
    using Clock = std::chrono::steady_clock;

    if (!_workerPool)
    {
        _scratch = std::vector<MapWorkerScratch>(_threadsPerMap);
        _mergeOrder.resize(_threadsPerMap);
        std::iota(_mergeOrder.begin(), _mergeOrder.end(), 0);
        _gridTaskIndex.assign(MAX_NUMBER_OF_GRIDS * MAX_NUMBER_OF_GRIDS, -1);
        _workerPool = std::make_unique<MapWorkerPool>(_threadsPerMap - 1);
        _shuffleSeed = sWorld->getIntConfig(CONFIG_MAP_THREADS_PER_MAP_SHUFFLE_SEED);
        _classifier = sWorld->getBoolConfig(CONFIG_MAP_THREADS_PER_MAP_CLASSIFIER);
        LOG_INFO("maps.threading", "Map {} ({}) updates in colour passes on {} thread(s){}", GetId(), GetMapName(),
            _threadsPerMap, _shuffleSeed ? Acore::StringFormat(", order shuffled with seed {}", _shuffleSeed) : "");
    }

    // A broken threading rule in Degrade mode: the rest of the run stays on this thread. The passes, queues and
    // checks keep running, so the map's state stays consistent with how it was updated so far
    if (!_degraded && _degradeRequested.load(std::memory_order_relaxed))
    {
        _degraded = true;
        LOG_ERROR("maps.threading", "Map {} ({}) now updates on one thread: a threading rule was broken and "
            "MapUpdate.ThreadsPerMap.OnViolation is Degrade (logged above)", GetId(), GetMapName());
    }

    // Every grid task, and the serial epilogue, claims an object's update against this number (ClaimUpdate)
    _updateTick = Acore::MapThreading::NewUpdateTick();

    // Seeded per tick, so a run with the same seed and the same load shuffles the same way
    std::optional<std::mt19937> shuffle;
    if (_shuffleSeed)
    {
        shuffle.emplace(_shuffleSeed + _shuffledTicks++);
        std::shuffle(_mergeOrder.begin(), _mergeOrder.end(), *shuffle);
    }

    if (t_diff)
        _mapCollisionData.GetDynamicTree().update(t_diff);

    Balance();

    // Players with the real-player lane (a client, or a headless session taking every packet) update first, alone, in
    // the order one thread updates them: every session, then every player, around the same steps as Map::Update.
    // Their packets reach the handlers as they always did, and their grid tasks and the serial epilogue skip them
    // (ClaimUpdate).
    // Without such a player anywhere no player has the real-player lane: the walk over every player, a cache miss
    // each, is skipped
    _prologuePlayers.clear();
    if (Player::AnyHasClient())
    {
        for (MapReference const& ref : m_mapRefMgr)
            if (Player* player = ref.GetSource(); player && player->IsInWorld()
                && (player->GetLaneReasons() & Acore::MapThreading::LANE_REAL_PLAYER)
                && Acore::MapThreading::ClaimUpdate(player, _updateTick) == Acore::MapThreading::TaskUpdate::Run)
                _prologuePlayers.push_back(player);
    }

    // Timed only for the classifier
    Clock::time_point prologueStart = _classifier ? Clock::now() : Clock::time_point();
    UpdatePlayerSessions(_prologuePlayers, t_diff, s_diff);
    if (_classifier)
    {
        _classifierStats.prologuePlayers += _prologuePlayers.size();
        _classifierStats.prologueMs += std::chrono::duration<double, std::milli>(Clock::now() - prologueStart).count();
    }

    bool const fullTick = t_diff != 0;
    bool recheck = false;
    if (fullTick)
    {
        /// Process any due respawns (non-compatibility mode spawns)
        if (!sWorld->getBoolConfig(CONFIG_RESPAWN_FORCE_COMPATIBILITY_MODE))
        {
            if (_respawnCheckTimer <= t_diff)
            {
                ProcessRespawns();
                _respawnCheckTimer = 5000; // Check every 5 seconds
            }
            else
                _respawnCheckTimer -= t_diff;
        }

        _updatableObjectListRecheckTimer.Update(t_diff);
        recheck = _updatableObjectListRecheckTimer.Passed();
        resetMarkedCells();

        for (WorldObject* obj : _pendingAddUpdatableObjectList)
            _AddObjectToUpdateList(obj);
        _pendingAddUpdatableObjectList.clear();

        prologueStart = _classifier ? Clock::now() : Clock::time_point();
        UpdatePlayers(_prologuePlayers, s_diff, recheck);
        if (_classifier)
            _classifierStats.prologueMs += std::chrono::duration<double, std::milli>(Clock::now() - prologueStart)
                .count();
    }

    // After the prologue, so a unit a player took control of in it runs in that player's lane this tick
    BuildGridTasks(fullTick);

    for (uint8 colour = 0; colour < 4; ++colour)
    {
        std::vector<uint32>& colourTasks = _colourTasks[colour];
        if (colourTasks.empty())
            continue;

        if (shuffle)
            std::shuffle(colourTasks.begin(), colourTasks.end(), *shuffle);
        else
            std::sort(colourTasks.begin(), colourTasks.end(), [this](uint32 a, uint32 b)
            {
                return _gridTasks[a].weight > _gridTasks[b].weight;
            });

        Clock::time_point const passStart = Clock::now();
        std::atomic<std::size_t> nextTask{0};

        // A query rebuilds an unbalanced tree in place, so the tree is balanced before tasks share it
        Balance();
        _mapCollisionData.GetDynamicTree().SetDeferWrites(true);
        Acore::MapThreading::ArmChecks();
        _inColourPass.store(true, std::memory_order_relaxed);

        // Names the grids still running when helpers outlast the threshold, before a freeze detector kills the process
        auto const reportStall = [this, colour]()
        {
            std::string const running = DescribeRunningGridTasks();
            LOG_ERROR("maps.threading", "Map {} colour {} pass still running after {} ms:{}", GetId(), colour,
                SlowPassThreshold.count(), running.empty() ? std::string(" no task in progress") : running);
        };

        auto const runTasks = [&](uint32 workerIndex)
        {
            for (;;)
            {
                std::size_t const i = nextTask.fetch_add(1, std::memory_order_relaxed);
                if (i >= colourTasks.size())
                    break;

                RunGridTask(_gridTasks[colourTasks[i]], workerIndex, t_diff, s_diff, recheck);
            }
        };

        try
        {
            if (_degraded)
                runTasks(0);
            else
                _workerPool->Run(runTasks, reportStall, SlowPassThreshold);
        }
        catch (...)
        {
            // Every helper is done here. A grid task stopped halfway: its queued work and per-worker scratch are
            // undefined, so the server stops with a dump instead of carrying on with a half-updated map
            Acore::MapThreading::Context const context = Acore::MapThreading::Current();
            Acore::MapThreading::Current() = Acore::MapThreading::Context();
            _inColourPass.store(false, std::memory_order_relaxed);
            _mapCollisionData.GetDynamicTree().SetDeferWrites(false);

            std::string what = "unknown exception";
            try
            {
                throw;
            }
            catch (std::exception const& e)
            {
                what = e.what();
            }
            catch (...)
            {
            }

            ABORT("Map {} ({}) colour {} pass: a grid task threw ({}); update thread was on grid [{},{}], helper "
                "grids are logged above", GetId(), GetMapName(), colour, what, context.gridX, context.gridY);
        }

        _inColourPass.store(false, std::memory_order_relaxed);
        _mapCollisionData.GetDynamicTree().SetDeferWrites(false);

        double const passMs = std::chrono::duration<double, std::milli>(Clock::now() - passStart).count();
        _threadingStats.passMs[colour] += passMs;
        RecordPassLoad(passMs);

        // Also covers a stuck worker 0, which the stall report cannot see while it is the one running the task
        if (passMs > double(SlowPassThreshold.count()))
        {
            MapWorkerScratch const* heaviest = &_scratch.front();
            for (MapWorkerScratch const& scratch : _scratch)
                if (scratch.heaviestTaskMs > heaviest->heaviestTaskMs)
                    heaviest = &scratch;

            LOG_ERROR("maps.threading", "Map {} colour {} pass took {:.0f} ms; heaviest task grid ({}, {}) {:.0f} ms, "
                "{} players", GetId(), colour, passMs, heaviest->heaviestTaskX, heaviest->heaviestTaskY,
                heaviest->heaviestTaskMs, heaviest->heaviestTaskPlayers);
        }

        Clock::time_point const passEndStart = Clock::now();
        // Seeded from the tick's shuffle, so the queued work merges in a shuffled task order too
        FinishPass(shuffle ? std::uniform_int_distribution<uint32>(1)(*shuffle) : 0);
        _passMetrics.passEndMs += std::chrono::duration<double, std::milli>(Clock::now() - passEndStart).count();
    }

    // Players and objects without a valid grid, and those that left their task's owned area before it ran, update
    // alone, outside the colour passes, with this tick's diff
    if (!_serialPlayers.empty() || !_serialUpdatables.empty())
    {
        MapGridTask serialTask;
        serialTask.players.swap(_serialPlayers);
        serialTask.objects.swap(_serialUpdatables);
        Clock::time_point const serialTaskStart = _classifier ? Clock::now() : Clock::time_point();
        RunGridTask(serialTask, 0, t_diff, s_diff, recheck);
        if (_classifier)
        {
            _classifierStats.serialTaskObjects += serialTask.players.size() + serialTask.objects.size();
            _classifierStats.serialTaskMs += std::chrono::duration<double, std::milli>(Clock::now()
                - serialTaskStart).count();
        }
        _serialPlayers.swap(serialTask.players);
        _serialUpdatables.swap(serialTask.objects);
    }

    if (recheck)
    {
        for (WorldObject* obj : _updatableRemovals)
        {
            UpdatableMapObject* mapUpdatableObject = dynamic_cast<UpdatableMapObject*>(obj);
            if (mapUpdatableObject && mapUpdatableObject->GetUpdateState() == UpdatableMapObject::UpdateState::Updating
                && !obj->IsUpdateNeeded())
                _RemoveObjectFromUpdateList(obj);
        }

        _updatableObjectListRecheckTimer.Reset();
    }

    _updatableRemovals.clear();

    Clock::time_point const serialStart = Clock::now();

    Events.Update(t_diff);

    if (fullTick)
    {
        SendObjectUpdates();

        ///- Process necessary scripts
        if (!m_scriptSchedule.empty())
        {
            i_scriptLock = true;
            ScriptsProcess();
            i_scriptLock = false;
        }

        MoveAllCreaturesInMoveList();
        MoveAllGameObjectsInMoveList();
        MoveAllDynamicObjectsInMoveList();
    }

    // Units registered during this tick wait in i_objectsForDelayedVisibility for the next tick's grid tasks
    for (Unit* unit : _serialDelayedVisibility)
        unit->ExecuteDelayedUnitRelocationEvent();
    _serialDelayedVisibility.clear();

    if (fullTick)
    {
        UpdatePlayersRedirectKickEvent(t_diff);

        UpdateWeather(t_diff);
        UpdateExpiredCorpses(t_diff);

        sScriptMgr->OnMapUpdate(this, t_diff);

        METRIC_VALUE("map_creatures", uint64(GetObjectsStore().Size<Creature>()),
            METRIC_TAG("map_id", std::to_string(GetId())),
            METRIC_TAG("map_instanceid", std::to_string(GetInstanceId())));

        METRIC_VALUE("map_gameobjects", uint64(GetObjectsStore().Size<GameObject>()),
            METRIC_TAG("map_id", std::to_string(GetId())),
            METRIC_TAG("map_instanceid", std::to_string(GetInstanceId())));
    }

    // _removedThisTick stays filled until MapMgr::Update's world drain, so the tick-end work and the remove lists
    // still find the objects removed during the colour passes

    _threadingStats.serialMs += std::chrono::duration<double, std::milli>(Clock::now() - serialStart).count();
    ++_threadingStats.ticks;

    _threadingStatsTimer += s_diff;
    if (_threadingStatsTimer >= 60 * IN_MILLISECONDS)
    {
        LogThreadingStats();
        _threadingStatsTimer = 0;
    }
}

void Map::LogThreadingStats()
{
    MapThreadingStats const& stats = _threadingStats;
    double const ticks = stats.ticks ? double(stats.ticks) : 1.0;
    Acore::MapThreading::ViolationCounts const violations = Acore::MapThreading::TakeViolationCounts(this);

    double const fullTicks = stats.fullTicks ? double(stats.fullTicks) : 1.0;

    // The functions that queued the most work, merged by name (a function can queue from several lines)
    std::unordered_map<std::string_view, uint64> bySite;
    for (auto const& [site, count] : stats.queuedBySite)
        bySite[Acore::MapThreading::ShortFunctionName(site)] += count;

    std::vector<std::pair<std::string_view, uint64>> sites(bySite.begin(), bySite.end());
    std::size_t const shown = std::min<std::size_t>(sites.size(), 5);
    std::partial_sort(sites.begin(), sites.begin() + shown, sites.end(),
        [](auto const& a, auto const& b) { return a.second > b.second; });
    std::string topSites;
    for (std::size_t i = 0; i < shown; ++i)
        topSites += Acore::StringFormat("{}{} {}", topSites.empty() ? "" : ", ", sites[i].first, sites[i].second);

    LOG_INFO("maps.threading", "Map {} ({} threads): {} ticks, colour pass ms/tick {:.2f} / {:.2f} / {:.2f} / {:.2f}, "
        "serial epilogue ms/tick {:.2f}, heaviest grid {:.2f} ms at [{},{}] with {} players ({} alliance, "
        "{} horde), serial per full tick {:.1f} players and {:.1f} objects, task placement ms/full tick read {:.2f} "
        "(players {:.2f}, objects {:.2f}, notes {:.2f}) place {:.2f}, deferred ops {} (most from: {}), grid loads "
        "deferred {}, violations: {}",
        GetId(), _threadsPerMap, stats.ticks,
        stats.passMs[0] / ticks, stats.passMs[1] / ticks, stats.passMs[2] / ticks, stats.passMs[3] / ticks,
        stats.serialMs / ticks, stats.heaviestTaskMs, stats.heaviestTaskX, stats.heaviestTaskY,
        stats.heaviestTaskPlayers, stats.heaviestTaskAlliance, stats.heaviestTaskPlayers - stats.heaviestTaskAlliance,
        stats.serialPlayers / fullTicks, stats.serialObjects / fullTicks, stats.placementReadMs / fullTicks,
        stats.placementPlayersMs / fullTicks, stats.placementObjectsMs / fullTicks, stats.placementNotesMs / fullTicks,
        stats.placementPlaceMs / fullTicks, stats.deferredOps,
        topSites.empty() ? "none" : topSites, stats.gridLoadsDeferred, violations.summary);

    LogPassMetrics(violations);
    if (_classifier)
        LogClassifierStats();

    _threadingStats = MapThreadingStats();
}

void Map::LogClassifierStats()
{
    Acore::MapThreading::ClassifierStats& stats = _classifierStats;
    Acore::MapThreading::ClassifierCounts counts = stats.counts;
    for (MapWorkerScratch& scratch : _scratch)
    {
        counts.Add(scratch.classifier);
        scratch.classifier = Acore::MapThreading::ClassifierCounts();
    }

    {
        std::lock_guard<std::mutex> guard(_retiredLock);
        for (std::size_t i = 0; i < counts.freed.size(); ++i)
            counts.freed[i] += _retiredOutsideTasks[i];

        _retiredOutsideTasks.fill(0);
    }

    double const ticks = _threadingStats.ticks ? double(_threadingStats.ticks) : 1.0;
    double const fullTicks = stats.fullTicks ? double(stats.fullTicks) : 1.0;
    uint64 const placed = stats.parallelObjects + stats.serialObjects;

    static constexpr char const* LaneNames[8] = { "scripted", "smart rows", "real player", "zone script",
        "transport", "vehicle", "controller group", "formation" };
    std::string lanes;
    for (std::size_t bit = 0; bit < stats.laneReasons.size(); ++bit)
        if (stats.laneReasons[bit])
            lanes += Acore::StringFormat("{}{} {:.1f}", lanes.empty() ? "" : ", ", LaneNames[bit],
                stats.laneReasons[bit] / fullTicks);

    std::string queued;
    for (std::size_t i = 0; i < counts.queued.size(); ++i)
        queued += Acore::StringFormat("{}{} {}", queued.empty() ? "" : ", ",
            Acore::MapThreading::GetQueuedKindName(Acore::MapThreading::QueuedKind(i)), counts.queued[i]);

    std::string freed;
    for (std::size_t i = 0; i < counts.freed.size(); ++i)
        if (counts.freed[i])
            freed += Acore::StringFormat("{}{} {}", freed.empty() ? "" : ", ",
                Acore::MapThreading::GetRetiredKindName(Acore::MapThreading::RetiredKind(i)), counts.freed[i]);

    std::string replays;
    for (std::size_t site = 0; site < counts.replays.size(); ++site)
    {
        std::string causes;
        for (std::size_t cause = 0; cause < counts.replays[site].size(); ++cause)
            if (counts.replays[site][cause])
                causes += Acore::StringFormat("{}{} {}", causes.empty() ? "" : ", ",
                    Acore::MapThreading::GetReplayCauseName(Acore::MapThreading::ReplayCause(cause)),
                    counts.replays[site][cause]);

        if (!causes.empty())
            replays += Acore::StringFormat("{}{}: {}", replays.empty() ? "" : "; ",
                Acore::MapThreading::GetReplaySiteName(Acore::MapThreading::ReplaySite(site)), causes);
    }

    std::vector<std::pair<uint32, uint64>> auraSpells(counts.serialAuraSpells.begin(), counts.serialAuraSpells.end());
    std::size_t const auraSpellsShown = std::min<std::size_t>(auraSpells.size(), 10);
    std::partial_sort(auraSpells.begin(), auraSpells.begin() + auraSpellsShown, auraSpells.end(),
        [](auto const& a, auto const& b) { return a.second > b.second; });
    std::string topAuraSpells;
    for (std::size_t i = 0; i < auraSpellsShown; ++i)
        topAuraSpells += Acore::StringFormat("{}{} x{}", topAuraSpells.empty() ? "" : ", ", auraSpells[i].first,
            auraSpells[i].second);

    // The entries that keep the most objects serial, busiest first
    std::vector<std::pair<uint64, uint64>> entries(stats.serialByEntry.begin(), stats.serialByEntry.end());
    std::size_t const shown = std::min<std::size_t>(entries.size(), 10);
    std::partial_sort(entries.begin(), entries.begin() + shown, entries.end(),
        [](auto const& a, auto const& b) { return a.second > b.second; });
    std::string topEntries;
    for (std::size_t i = 0; i < shown; ++i)
        topEntries += Acore::StringFormat("{}{} {} x{:.1f}", topEntries.empty() ? "" : ", ",
            (entries[i].first >> 32) == TYPEID_GAMEOBJECT ? "go" : "creature", uint32(entries[i].first),
            entries[i].second / fullTicks);

    LOG_INFO("maps.threading", "Map {} classifier: objects per full tick {:.1f} in grid tasks, {:.1f} serial "
        "({:.1f}%), serial by reason: {}; serial entries: {}; prologue {:.1f} players, {:.2f} ms/tick; serial "
        "epilogue {:.1f} objects, {:.2f} ms/tick; queued: {}, owner ops before their owner ran {}; freed: {}; "
        "replays by cause: {}; serial aura spells: {}", GetId(),
        stats.parallelObjects / fullTicks, stats.serialObjects / fullTicks,
        placed ? 100.0 * double(stats.serialObjects) / double(placed) : 0.0, lanes.empty() ? "none" : lanes,
        topEntries.empty() ? "none" : topEntries, stats.prologuePlayers / ticks, stats.prologueMs / ticks,
        stats.serialTaskObjects / ticks, stats.serialTaskMs / ticks, queued, counts.ownerOpsBeforeOwnerRan,
        freed.empty() ? "none" : freed, replays.empty() ? "none" : replays,
        topAuraSpells.empty() ? "none" : topAuraSpells);

    _classifierStats = Acore::MapThreading::ClassifierStats();
}

void Map::RecordPassLoad(double passMs)
{
    // A degraded map runs every task on its own thread
    uint32 const threads = _degraded ? 1 : _threadsPerMap;

    double busyMs = 0.0;
    double busiestMs = 0.0;
    double heaviestTaskMs = 0.0;
    for (MapWorkerScratch& scratch : _scratch)
    {
        busyMs += scratch.passBusyMs;
        busiestMs = std::max(busiestMs, scratch.passBusyMs);
        heaviestTaskMs = std::max(heaviestTaskMs, scratch.heaviestTaskMs);
        scratch.passBusyMs = 0.0;
    }

    ++_passMetrics.passes;
    _passMetrics.busyMs += busyMs;
    _passMetrics.capacityMs += passMs * threads;
    _passMetrics.busiestWorkerMs += busiestMs;
    _passMetrics.meanWorkerMs += busyMs / threads;
    _passMetrics.heaviestTaskMs += heaviestTaskMs;
}

void Map::LogPassMetrics(Acore::MapThreading::ViolationCounts const& violations)
{
    Acore::MapThreading::PassMetrics const& metrics = _passMetrics;
    double const ticks = _threadingStats.ticks ? double(_threadingStats.ticks) : 1.0;

    // Utilisation: the share of the threads' pass time spent in grid tasks. Imbalance: how much longer the busiest
    // worker of a pass ran than the average one; 1 is an even spread.
    double const utilisation = metrics.capacityMs > 0.0 ? metrics.busyMs / metrics.capacityMs : 0.0;
    double const imbalance = metrics.meanWorkerMs > 0.0 ? metrics.busiestWorkerMs / metrics.meanWorkerMs : 1.0;
    double const passes = metrics.passes ? double(metrics.passes) : 1.0;
    double passMs = 0.0;
    for (double colourMs : _threadingStats.passMs)
        passMs += colourMs;

    std::string byRule;
    for (auto const& [rule, count] : violations.byRule)
        byRule += Acore::StringFormat("{}{}={}", byRule.empty() ? "" : ", ", rule, count);

    // A pass cannot end before its longest grid task: when that is most of the pass, more threads do not help
    LOG_INFO("maps.threading", "Map {} colour passes: {} passes, mean pass {:.2f} ms, longest grid task per pass "
        "{:.2f} ms, utilisation {:.0f}%, imbalance {:.2f}, end-of-pass ms/tick {:.2f}, replayed: owner ops {}, pass-end "
        "ops {} (deferred spell targets among them), violations by ID: {}", GetId(),
        metrics.passes, passMs / passes, metrics.heaviestTaskMs / passes, utilisation * 100.0, imbalance,
        metrics.passEndMs / ticks, metrics.ownerOps, metrics.passEndOps, byRule.empty() ? "none" : byRule);

    std::string const mapId = std::to_string(GetId());
    std::string const instanceId = std::to_string(GetInstanceId());
    METRIC_VALUE("map_threading_utilisation", utilisation, METRIC_TAG("map_id", mapId),
        METRIC_TAG("map_instanceid", instanceId));
    METRIC_VALUE("map_threading_imbalance", imbalance, METRIC_TAG("map_id", mapId),
        METRIC_TAG("map_instanceid", instanceId));
    METRIC_VALUE("map_threading_heaviest_grid_ms", _threadingStats.heaviestTaskMs, METRIC_TAG("map_id", mapId),
        METRIC_TAG("map_instanceid", instanceId));
    METRIC_VALUE("map_threading_pass_end_ms", metrics.passEndMs / ticks, METRIC_TAG("map_id", mapId),
        METRIC_TAG("map_instanceid", instanceId));
    METRIC_VALUE("map_threading_owner_ops", metrics.ownerOps, METRIC_TAG("map_id", mapId),
        METRIC_TAG("map_instanceid", instanceId));
    METRIC_VALUE("map_threading_pass_end_ops", metrics.passEndOps, METRIC_TAG("map_id", mapId),
        METRIC_TAG("map_instanceid", instanceId));
    for (auto const& [rule, count] : violations.byRule)
    {
        METRIC_VALUE("map_threading_violations", count, METRIC_TAG("map_id", mapId),
            METRIC_TAG("map_instanceid", instanceId), METRIC_TAG("rule", rule));
    }

    _passMetrics = Acore::MapThreading::PassMetrics();
}
