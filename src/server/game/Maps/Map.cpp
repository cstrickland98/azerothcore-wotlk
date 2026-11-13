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

#include "Map.h"
#include "Battleground.h"
#include "CellImpl.h"
#include "Chat.h"
#include "CreatureGroups.h"
#include "DisableMgr.h"
#include "DynamicTree.h"
#include "GameTime.h"
#include "Geometry.h"
#include "GridNotifiers.h"
#include "Group.h"
#include "InstanceScript.h"
#include "IVMapMgr.h"
#include "LFGMgr.h"
#include "MapGrid.h"
#include "MapInstanced.h"
#include "MapMgr.h"
#include "MapWorkerPool.h"
#include "Metric.h"
#include "MiscPackets.h"
#include "Object.h"
#include "ObjectAccessor.h"
#include "ObjectMgr.h"
#include "Pet.h"
#include "PoolMgr.h"
#include "ScriptMgr.h"
#include "SpellAuras.h"
#include "TC9Sidecar.h"
#include "Transport.h"
#include "VMapFactory.h"
#include "Vehicle.h"
#include "VMapMgr2.h"
#include "Weather.h"
#include "WeatherMgr.h"
#include <algorithm>
#include <chrono>
#include <exception>
#include <iterator>
#include <numeric>
#include <optional>
#include <random>
#include <type_traits>

#define MAP_INVALID_ZONE        0xFFFFFFFF

ZoneDynamicInfo::ZoneDynamicInfo() : MusicId(0), DefaultWeather(nullptr), WeatherId(WEATHER_STATE_FINE),
                                     WeatherGrade(0.0f), OverrideLightId(0), LightFadeInTime(0) { }

Map::~Map()
{
    // UnloadAll must be called before deleting the map

    // Objects still on this map's retire list: freed now when no map update runs, otherwise by the world drain at the
    // end of this tick, which no longer takes the list from this map. No thread queues on a map that is being destroyed.
    sMapMgr->ForgetRetiringMap(this);
    Acore::MapThreading::ReleaseRetired(_retired);

    _workerPool.reset();

    // Kill all scheduled events without executing them, since the map and its objects are being destroyed.
    // This prevents events from running on invalid or deleted objects during map destruction.
    Events.KillAllEvents(false);

    sScriptMgr->OnDestroyMap(this);

    if (!m_scriptSchedule.empty())
        sScriptMgr->DecreaseScheduledScriptCount(m_scriptSchedule.size());
}

Map::Map(uint32 id, uint32 InstanceId, uint8 SpawnMode, Map* _parent) :
    _mapGridManager(this), i_mapEntry(sMapStore.LookupEntry(id)), _mapCollisionData(*this, _parent),
    i_spawnMode(SpawnMode), i_InstanceId(InstanceId), m_unloadTimer(0),
    m_VisibleDistance(DEFAULT_VISIBILITY_DISTANCE), _instanceResetPeriod(0),
    _transportsUpdateIter(_transports.end()), i_scriptLock(false), _defaultLight(GetDefaultMapLight(id))
{
    m_parentMap = (_parent ? _parent : this);

    _zonePlayerCountMap.clear();
    _updatableObjectListRecheckTimer.SetInterval(UPDATABLE_OBJECT_LIST_RECHECK_TIMER);

    //lets initialize visibility distance for map
    Map::InitVisibilityDistance();

    _weatherUpdateTimer.SetInterval(1 * IN_MILLISECONDS);
    _corpseUpdateTimer.SetInterval(20 * MINUTE * IN_MILLISECONDS);

    _poolData = sPoolMgr->InitPoolsForMap(this);

    // Created up front so that generating a GUID never inserts into _guidGenerators from a map worker
    GetGuidSequenceGenerator<HighGuid::Transport>();
    GetGuidSequenceGenerator<HighGuid::Unit>();
    GetGuidSequenceGenerator<HighGuid::Vehicle>();
    GetGuidSequenceGenerator<HighGuid::Pet>();
    GetGuidSequenceGenerator<HighGuid::GameObject>();
    GetGuidSequenceGenerator<HighGuid::DynamicObject>();
    GetGuidSequenceGenerator<HighGuid::Corpse>();
}

// Hook called after map is created AND after added to map list
void Map::OnCreateMap()
{
    // Instances load all grids by default (both base map and child maps)
    if (GetInstanceId())
        LoadAllGrids();

    sScriptMgr->OnCreateMap(this);
}

void Map::InitVisibilityDistance()
{
    //init visibility for continents
    m_VisibleDistance = World::GetMaxVisibleDistanceOnContinents();

    switch (GetId())
    {
        case MAP_EBON_HOLD: // Scarlet Enclave (DK starting zone)
            m_VisibleDistance = 125.0f;
            break;
        case MAP_SCOTT_TEST: // (box map)
            m_VisibleDistance = 200.0f;
            break;
    }
}

// Template specialization of utility methods
template<class T>
void Map::AddToGrid(T* obj, Cell const& cell)
{
    MapGridType* grid = GetMapGrid(cell.GridX(), cell.GridY());
    grid->AddGridObject<T>(cell.CellX(), cell.CellY(), obj);

    obj->SetCurrentCell(cell);
}

template<>
void Map::AddToGrid(Creature* obj, Cell const& cell)
{
    MapGridType* grid = GetMapGrid(cell.GridX(), cell.GridY());
    grid->AddGridObject(cell.CellX(), cell.CellY(), obj);
    if (obj->IsFarVisible())
        grid->AddFarVisibleObject(cell.CellX(), cell.CellY(), obj);

    obj->SetCurrentCell(cell);
}

template<>
void Map::AddToGrid(GameObject* obj, Cell const& cell)
{
    MapGridType* grid = GetMapGrid(cell.GridX(), cell.GridY());
    grid->AddGridObject(cell.CellX(), cell.CellY(), obj);
    if (obj->IsFarVisible())
        grid->AddFarVisibleObject(cell.CellX(), cell.CellY(), obj);

    obj->SetCurrentCell(cell);
}

template<>
void Map::AddToGrid(Player* obj, Cell const& cell)
{
    MapGridType* grid = GetMapGrid(cell.GridX(), cell.GridY());
    grid->AddGridObject(cell.CellX(), cell.CellY(), obj);
}

template<>
void Map::AddToGrid(Corpse* obj, Cell const& cell)
{
    MapGridType* grid = GetMapGrid(cell.GridX(), cell.GridY());
    // Corpses are a special object type - they can be added to grid via a call to AddToMap
    // or loaded through ObjectGridLoader.
    // Both corpses loaded from database and these freshly generated by Player::CreateCoprse are added to _corpsesByCell
    // ObjectGridLoader loads all corpses from _corpsesByCell even if they were already added to grid before it was loaded
    // so we need to explicitly check it here (Map::AddToGrid is only called from Player::BuildPlayerRepop, not from ObjectGridLoader)
    // to avoid failing an assertion in GridObject::AddToGrid
    if (grid->IsObjectDataLoaded())
        grid->AddGridObject(cell.CellX(), cell.CellY(), obj);
}

template<class T>
void Map::DeleteFromWorld(T* obj)
{
    // Note: In case resurrectable corpse and pet its removed from global lists in own destructor
    ForgetRemovedThisTick(obj);
    // RemoveFromMap has reset the object's map: name the retire list
    Acore::MapThreading::DeferDelete(obj, this);
}

template<>
void Map::DeleteFromWorld(Player* player)
{
    // A player removed from the world in a colour pass stays findable until the end of the tick; not once freed
    ForgetRemovedThisTick(player);
    ObjectAccessor::RemoveObject(player);

    RemoveUpdateObject(player); //TODO: I do not know why we need this, it should be removed in ~Object anyway
    Acore::MapThreading::DeferDelete(player);
}

void Map::EnsureGridCreated(GridCoord const& gridCoord)
{
    _mapGridManager.CreateGrid(gridCoord.x_coord, gridCoord.y_coord);
}

bool Map::EnsureGridLoaded(Cell const& cell)
{
    GridCoord const gridCoord(cell.GridX(), cell.GridY());
    EnsureGridCreated(gridCoord);

    // In a colour pass the grid's objects are loaded at the pass boundary, see FinishPass
    if (MapWorkerScratch* scratch = GetPassScratch())
    {
        if (!IsGridLoaded(gridCoord))
            scratch->gridLoads.push_back(gridCoord);

        return false;
    }

    if (_mapGridManager.LoadGrid(cell.GridX(), cell.GridY()))
    {
        Balance();
        return true;
    }

    return false;
}

MapGridType* Map::GetMapGrid(uint16 const x, uint16 const y)
{
    return _mapGridManager.GetGrid(x, y);
}

bool Map::IsGridLoaded(GridCoord const& gridCoord) const
{
    return _mapGridManager.IsGridLoaded(gridCoord.x_coord, gridCoord.y_coord);
}

bool Map::IsGridCreated(GridCoord const& gridCoord) const
{
    return _mapGridManager.IsGridCreated(gridCoord.x_coord, gridCoord.y_coord);
}

void Map::LoadGrid(float x, float y)
{
    EnsureGridLoaded(Cell(x, y));
}

void Map::LoadAllGrids()
{
    for (uint32 cellX = 0; cellX < TOTAL_NUMBER_OF_CELLS_PER_MAP; cellX++)
        for (uint32 cellY = 0; cellY < TOTAL_NUMBER_OF_CELLS_PER_MAP; cellY++)
            LoadGrid((cellX + 0.5f - CENTER_GRID_CELL_ID) * SIZE_OF_GRID_CELL, (cellY + 0.5f - CENTER_GRID_CELL_ID) * SIZE_OF_GRID_CELL);
}

void Map::LoadGridsInRange(Position const& center, float radius)
{
    if (_mapGridManager.IsGridsFullyLoaded())
        return;

    float const x = center.GetPositionX();
    float const y = center.GetPositionY();

    CellCoord cellCoord(Acore::ComputeCellCoord(x, y));
    if (!cellCoord.IsCoordValid())
        return;

    if (radius > SIZE_OF_GRIDS)
        radius = SIZE_OF_GRIDS;

    CellArea area = Cell::CalculateCellArea(x, y, radius);
    if (!area)
        return;

    for (uint32 x = area.low_bound.x_coord; x <= area.high_bound.x_coord; ++x)
    {
        for (uint32 y = area.low_bound.y_coord; y <= area.high_bound.y_coord; ++y)
        {
            CellCoord cellCoord(x, y);
            Cell cell(cellCoord);
            EnsureGridLoaded(cell);
        }
    }
}

bool Map::AddPlayerToMap(Player* player)
{
    CellCoord cellCoord = Acore::ComputeCellCoord(player->GetPositionX(), player->GetPositionY());
    if (!cellCoord.IsCoordValid())
    {
        LOG_ERROR("maps", "Map::Add: Player ({}) has invalid coordinates X:{} Y:{} grid cell [{}:{}]",
            player->GetGUID().ToString(), player->GetPositionX(), player->GetPositionY(), cellCoord.x_coord, cellCoord.y_coord);
        return false;
    }

    Cell cell(cellCoord);
    LoadGridsInRange(*player, MAX_VISIBILITY_DISTANCE);
    AddToGrid(player, cell);

    // Check if we are adding to correct map
    ASSERT (player->GetMap() == this);
    player->SetMap(this);
    player->AddToWorld();

    SendInitTransports(player);
    SendInitSelf(player);

    player->UpdateObjectVisibility(false);

    if (player->IsAlive())
        ConvertCorpseToBones(player->GetGUID());

    sScriptMgr->OnPlayerEnterMap(this, player);
    return true;
}

template<class T>
void Map::InitializeObject(T* /*obj*/)
{
}

template<>
void Map::InitializeObject(Creature*  /*obj*/)
{
    //obj->_moveState = MAP_OBJECT_CELL_MOVE_NONE;
}

template<>
void Map::InitializeObject(GameObject*  /*obj*/)
{
    //obj->_moveState = MAP_OBJECT_CELL_MOVE_NONE;
}

template<class T>
void Map::FinishAddToMap(T* obj, bool checkTransport)
{
    if (checkTransport)
        if (!(obj->IsGameObject() && obj->ToGameObject()->IsTransport())) // dont add transport to transport ;d
            if (Transport* transport = GetTransportForPos(obj->GetPhaseMask(), obj->GetPositionX(), obj->GetPositionY(), obj->GetPositionZ(), obj))
                transport->AddPassenger(obj, true);

    InitializeObject(obj);

    //something, such as vehicle, needs to be update immediately
    //also, trigger needs to cast spell, if not update, cannot see visual
    obj->UpdateObjectVisibilityOnCreate();

    // Post-visibility so accessories seat after the vehicle's create packet reaches clients.
    if (obj->IsCreature())
        if (Vehicle* vehicle = obj->ToCreature()->GetVehicleKit())
            vehicle->Reset();
}

template<class T>
bool Map::AddToMap(T* obj, bool checkTransport)
{
    //TODO: Needs clean up. An object should not be added to map twice.
    if (obj->IsInWorld())
    {
        // Parked by a grid task: the end of the pass puts it in its grid
        if (obj->GetParkedByTask())
            return true;

        ASSERT(obj->IsInGrid());
        obj->UpdateObjectVisibility(true);
        return true;
    }

    CellCoord cellCoord = Acore::ComputeCellCoord(obj->GetPositionX(), obj->GetPositionY());
    //It will create many problems (including crashes) if an object is not added to grid after creation
    //The correct way to fix it is to make AddToMap return false and delete the object if it is not added to grid
    //But now AddToMap is used in too many places, I will just see how many ASSERT failures it will cause
    ASSERT(cellCoord.IsCoordValid());
    if (!cellCoord.IsCoordValid())
    {
        LOG_ERROR("maps", "Map::AddToMap: Object {} has invalid coordinates X:{} Y:{} grid cell [{}:{}]",
            obj->GetGUID().ToString(), obj->GetPositionX(), obj->GetPositionY(), cellCoord.x_coord, cellCoord.y_coord);
        return false; //Should delete object
    }

    Cell cell(cellCoord);

    // In a colour pass, a creature or gameobject outside the running task's owned area is parked: it enters the world
    // now, so the caller's setup (and a summon's AI init and InitSummon) runs on it as with one thread, but its grid,
    // which another task may be using, is entered at the end of the pass (AddParkedToGrid). Until then no other task
    // can reach it. The caller gets true, as with one thread, so a multi-summon produces every summon.
    if constexpr (std::is_same_v<T, Creature> || std::is_same_v<T, GameObject>)
    {
        if (MapWorkerScratch* scratch = GetPassScratch();
            scratch && !Acore::MapThreading::IsPositionWritable(obj->GetPositionX(), obj->GetPositionY()))
        {
            EnsureGridCreated(GridCoord(cell.GridX(), cell.GridY()));
            scratch->parkedAdds.Park(obj, checkTransport);
            obj->AddToWorld();
            return true;
        }
    }

    if (obj->isActiveObject())
        EnsureGridLoaded(cell);
    else
        EnsureGridCreated(GridCoord(cell.GridX(), cell.GridY()));

    AddToGrid(obj, cell);

    //Must already be set before AddToMap. Usually during obj->Create.
    //obj->SetMap(this);
    obj->AddToWorld();

    FinishAddToMap(obj, checkTransport);
    return true;
}

template<class T>
void Map::AddParkedObjectToGrid(T* obj, bool checkTransport)
{
    // Where it stands now, which may differ from where it was parked. Its grid is loaded, as Map::SummonCreature
    // loads it before the add with one thread; the load was only recorded during the pass.
    Cell cell(obj->GetPositionX(), obj->GetPositionY());
    EnsureGridLoaded(cell);

    // Taken out of the world again during the pass (despawned at once): in its grid only, so that its removal from
    // the map finds it there, as with one thread. Not in the far-visible list: leaving the world already took it
    // out of that list, and nothing would take it out again.
    if (!obj->IsInWorld())
    {
        GetMapGrid(cell.GridX(), cell.GridY())->AddGridObject(cell.CellX(), cell.CellY(), obj);
        obj->SetCurrentCell(cell);
        return;
    }

    AddToGrid(obj, cell);
    FinishAddToMap(obj, checkTransport);
}

void Map::AddParkedToGrid(WorldObject* obj, bool checkTransport)
{
    if (Creature* creature = obj->ToCreature())
        AddParkedObjectToGrid(creature, checkTransport);
    else if (GameObject* go = obj->ToGameObject())
        AddParkedObjectToGrid(go, checkTransport);
}

void Map::ForgetParkedAdd(WorldObject* obj)
{
    MapWorkerScratch* scratch = GetPassScratch();
    if (!scratch || !scratch->parkedAdds.Forget(obj))
        obj->SetParkedByTask(0);
}

template<>
bool Map::AddToMap(Transport* obj, bool /*checkTransport*/)
{
    //TODO: Needs clean up. An object should not be added to map twice.
    if (obj->IsInWorld())
        return true;

    CellCoord cellCoord = Acore::ComputeCellCoord(obj->GetPositionX(), obj->GetPositionY());
    if (!cellCoord.IsCoordValid())
    {
        LOG_ERROR("maps", "Map::Add: Object {} has invalid coordinates X:{} Y:{} grid cell [{}:{}]",
            obj->GetGUID().ToString(), obj->GetPositionX(), obj->GetPositionY(), cellCoord.x_coord, cellCoord.y_coord);
        return false; //Should delete object
    }

    Cell cell(cellCoord);
    EnsureGridLoaded(cell);

    obj->AddToWorld();

    _transports.insert(obj);

    // Broadcast creation to players
    // Skip players that are not in world. Sending the create to their loading client
    // could materialize a lingering transport on whatever map they are teleporting to.
    // They get the correct transport list from SendInitTransports when added to their new map
    for (Map::PlayerList::const_iterator itr = GetPlayers().begin(); itr != GetPlayers().end(); ++itr)
    {
        if (itr->GetSource()->IsInWorld() && itr->GetSource()->GetTransport() != obj)
        {
            UpdateData data;
            obj->BuildCreateUpdateBlockForPlayer(&data, itr->GetSource());
            WorldPacket packet;
            data.BuildPacket(packet);
            itr->GetSource()->SendDirectMessage(&packet);
        }
    }

    return true;
}

void Map::MarkNearbyCellsOf(WorldObject* obj)
{
    // Check for valid position
    if (!obj->IsPositionValid())
        return;

    // Update mobs/objects in ALL visible cells around object!
    CellArea area = Cell::CalculateCellArea(obj->GetPositionX(), obj->GetPositionY(), obj->GetGridActivationRange());
    for (uint32 x = area.low_bound.x_coord; x <= area.high_bound.x_coord; ++x)
    {
        for (uint32 y = area.low_bound.y_coord; y <= area.high_bound.y_coord; ++y)
        {
            // marked cells are those that have been visited
            uint32 cell_id = (y * TOTAL_NUMBER_OF_CELLS_PER_MAP) + x;
            markCell(cell_id);
        }
    }
}

void Map::UpdatePlayerZoneStats(uint32 oldZone, uint32 newZone)
{
    // Nothing to do if no change
    if (oldZone == newZone)
        return;

    std::lock_guard<std::mutex> guard(_zonePlayerCountLock);

    if (oldZone != MAP_INVALID_ZONE)
    {
        uint32& oldZoneCount = _zonePlayerCountMap[oldZone];
        if (oldZoneCount)
            --oldZoneCount;
    }

    if (newZone != MAP_INVALID_ZONE)
        ++_zonePlayerCountMap[newZone];
}

void Map::Update(const uint32 t_diff, const uint32 s_diff, bool  /*thread*/)
{
    // A world map updated in colour passes logs its update time once a minute; with one thread it does so only with
    // the classifier on, so runs can compare maps between one thread per map and colour passes. Otherwise one thread
    // per map logs nothing new.
    if (_logUpdateTime < 0)
        _logUpdateTime = IsWorldMap() &&
            (_colourPasses || sWorld->getBoolConfig(CONFIG_MAP_THREADS_PER_MAP_CLASSIFIER)) ? 1 : 0;

    if (!_logUpdateTime)
    {
        RunUpdate(t_diff, s_diff);
        return;
    }

    std::chrono::steady_clock::time_point const start = std::chrono::steady_clock::now();
    RunUpdate(t_diff, s_diff);
    double const ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();

    ++_updateTime.ticks;
    _updateTime.totalMs += ms;
    _updateTime.longestMs = std::max(_updateTime.longestMs, ms);
    _updateTime.timer += s_diff;
    if (_updateTime.timer >= 60 * IN_MILLISECONDS)
    {
        LOG_INFO("maps.threading", "Map {} update ({} thread(s)): {} ticks, {:.2f} ms/tick, longest {:.2f} ms",
            GetId(), _colourPasses ? _threadsPerMap : 1, _updateTime.ticks, _updateTime.totalMs / _updateTime.ticks,
            _updateTime.longestMs);
        _updateTime = UpdateTime();
    }
}

void Map::RunUpdate(uint32 t_diff, uint32 s_diff)
{
    // Lets checked builds log changes this update makes to another map's objects (ACORE_ASSERT_OWNED); one
    // thread-local store and restore per update
    Acore::MapThreading::ScopedMapUpdate updating(this);

    // Objects this map retired in the previous tick were freed at its end (MapMgr::RunWorldDrain)
    if (_colourPasses)
    {
        UpdateParallel(t_diff, s_diff);
        return;
    }

    if (t_diff)
        _mapCollisionData.GetDynamicTree().update(t_diff);

    // Update world sessions and players
    for (m_mapRefIter = m_mapRefMgr.begin(); m_mapRefIter != m_mapRefMgr.end(); ++m_mapRefIter)
    {
        Player* player = m_mapRefIter->GetSource();
        if (player && player->IsInWorld())
        {
            // Update session
            WorldSession* session = player->GetSession();
            MapSessionFilter updater(session);
            session->Update(s_diff, updater);

            // update players at tick
            if (!t_diff)
                player->Update(s_diff);
        }
    }

    Events.Update(t_diff);

    if (!t_diff)
    {
        HandleDelayedVisibility();
        return;
    }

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
    resetMarkedCells();

    // Update players
    for (m_mapRefIter = m_mapRefMgr.begin(); m_mapRefIter != m_mapRefMgr.end(); ++m_mapRefIter)
    {
        Player* player = m_mapRefIter->GetSource();

        if (!player || !player->IsInWorld())
            continue;

        player->Update(s_diff);

        if (_updatableObjectListRecheckTimer.Passed())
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

    UpdateNonPlayerObjects(t_diff);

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

    HandleDelayedVisibility();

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

void Map::UpdateNonPlayerObjects(uint32 const diff)
{
    for (WorldObject* obj : _pendingAddUpdatableObjectList)
        _AddObjectToUpdateList(obj);
    _pendingAddUpdatableObjectList.clear();

    if (_updatableObjectListRecheckTimer.Passed())
    {
        for (uint32 i = 0; i < _updatableObjectList.size();)
        {
            WorldObject* obj = _updatableObjectList[i];
            if (!obj->IsInWorld())
            {
                ++i;
                continue;
            }

            obj->Update(diff);

            if (!obj->IsUpdateNeeded())
            {
                _RemoveObjectFromUpdateList(obj);
                // Intentional no iteration here, obj is swapped with last element in
                // _updatableObjectList so next loop will update that object at the same index
            }
            else
                ++i;
        }
        _updatableObjectListRecheckTimer.Reset();
    }
    else
    {
        for (uint32 i = 0; i < _updatableObjectList.size(); ++i)
        {
            WorldObject* obj = _updatableObjectList[i];
            if (!obj->IsInWorld())
                continue;

            obj->Update(diff);
        }
    }
}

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

bool Map::GetObjectGridCoord(WorldObject const* obj, int32& gridX, int32& gridY)
{
    if (!obj)
        return false;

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

    if (currentCell)
    {
        gridX = int32(currentCell->GridX());
        gridY = int32(currentCell->GridY());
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

void Map::CountQueued(MapWorkerScratch& scratch, Acore::MapThreading::QueuedKind kind, WorldObject const* target) const
{
    if (!_classifier)
        return;

    ++scratch.classifier.queued[std::size_t(kind)];
    if (kind != Acore::MapThreading::QueuedKind::OwnerOp || !target)
        return;

    // Colours run in order 0 to 3
    Acore::MapThreading::Context const& context = Acore::MapThreading::Current();
    int32 gridX = 0;
    int32 gridY = 0;
    if (context.gridX >= 0 && GetObjectGridCoord(target, gridX, gridY)
        && Acore::MapThreading::GridColourIndex(gridX, gridY)
            > Acore::MapThreading::GridColourIndex(context.gridX, context.gridY))
        ++scratch.classifier.ownerOpsBeforeOwnerRan;
}

void Map::CountReplay(Acore::MapThreading::ReplaySite site, WorldObject const* actor, WorldObject const* target)
{
    using Acore::MapThreading::ReplayCause;

    if (!_classifier)
        return;

    MapWorkerScratch* scratch = GetPassScratch();
    if (!scratch)
        return;

    auto const sideCause = [](WorldObject const* obj, ReplayCause serialLane, ReplayCause notOwned)
    {
        return Acore::MapThreading::IsWritable(obj) ? serialLane : notOwned;
    };

    ReplayCause cause = ReplayCause::SerialAura;
    if (actor && !Acore::MapThreading::CanChange(actor))
        cause = sideCause(actor, ReplayCause::ActorSerialLane, ReplayCause::ActorNotOwned);
    else if (target && !Acore::MapThreading::CanChange(target))
        cause = sideCause(target, ReplayCause::TargetSerialLane, ReplayCause::TargetNotOwned);

    ++scratch->classifier.replays[std::size_t(site)][std::size_t(cause)];
    if (cause != ReplayCause::SerialAura)
        return;

    // Both sides may be changed here, so their own auras may be read
    for (WorldObject const* obj : { actor, target })
        if (Unit const* unit = obj ? obj->ToUnit() : nullptr; unit && unit->HasSerialInteractionAuras())
            for (auto const& [spellId, aura] : unit->GetOwnedAuras())
                if (aura->HasSerialInteractionScripts())
                {
                    ++scratch->classifier.serialAuraSpells[spellId];
                    return;
                }
}

void Map::PushDeferred(MapWorkerScratch& scratch, Acore::MapThreading::QueuedKind kind, std::source_location site,
    WorldObject const* countedTarget, ObjectGuid target, std::function<void(WorldObject*)> fn)
{
    CountQueued(scratch, kind, countedTarget);
    ++scratch.queuedBySite[site.function_name()];
    scratch.deferred.push_back({ target, std::move(fn), site.function_name() });
}

void Map::QueueOnOwner(MapWorkerScratch& scratch, Acore::MapThreading::QueuedKind kind, std::source_location site,
    WorldObject* target, std::function<void(WorldObject*)> fn)
{
    // An object of another map: the end of this pass cannot find it on this map, and its own map may be updating on
    // another thread. Run on the world thread once every map has finished the tick, found again on its map by GUID.
    if (Map* targetMap = target->FindMap(); targetMap && targetMap != this)
    {
        ++scratch.queuedBySite[site.function_name()];
        CountQueued(scratch, Acore::MapThreading::QueuedKind::OtherMap, target);
        sMapMgr->AtTickEnd([targetMapId = targetMap->GetId(), targetInstanceId = targetMap->GetInstanceId(),
            targetGuid = target->GetGUID(), fn = std::move(fn)]()
        {
            Map* map = sMapMgr->FindMap(targetMapId, targetInstanceId);
            if (WorldObject* obj = map ? map->FindObjectForDeferredOp(targetGuid) : nullptr)
                fn(obj);
        });
        return;
    }

    PushDeferred(scratch, kind, site, target, target->GetGUID(), std::move(fn));
}

void Map::QueueOnOwner(MapWorkerScratch& scratch, Acore::MapThreading::QueuedKind kind, std::source_location site,
    WorldObject* target, WorldObject const* other, std::function<void(WorldObject*, WorldObject*)> fn)
{
    ObjectGuid const otherGuid = other ? other->GetGUID() : ObjectGuid::Empty;
    QueueOnOwner(scratch, kind, site, target, [otherGuid, fn = std::move(fn)](WorldObject* obj)
    {
        if (!obj->IsInWorld())
            return;

        WorldObject* deferredOther = nullptr;
        if (Map* map = otherGuid ? obj->FindMap() : nullptr)
            if (WorldObject* found = map->FindObjectForDeferredOp(otherGuid); found && found->IsInWorld())
                deferredOther = found;

        fn(obj, deferredOther);
    });
}

void Map::RunOnOwner(ObjectGuid target, std::function<void(WorldObject*)> fn, std::source_location site)
{
    if (target.IsEmpty() || !fn)
        return;

    MapWorkerScratch* scratch = GetPassScratch();
    WorldObject* obj = FindObjectForDeferredOp(target);
    if (!scratch || (obj && Acore::MapThreading::CanChange(obj)))
    {
        if (obj)
            fn(obj);

        return;
    }

    PushDeferred(*scratch, Acore::MapThreading::QueuedKind::OwnerOp, site, obj, target, std::move(fn));
}

namespace
{
    Unit const* FindControllerRoot(WorldObject const* obj);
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
    }, "Map::LatchLaneReasons" });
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

void Map::AtPassEnd(std::function<void()> fn, std::source_location site)
{
    if (MapWorkerScratch* scratch = GetPassScratch())
        PushDeferred(*scratch, Acore::MapThreading::QueuedKind::PassEnd, site, nullptr, ObjectGuid::Empty,
            [fn = std::move(fn)](WorldObject*) { fn(); });
    else
        fn();
}

WorldObject* Map::FindObjectForDeferredOp(ObjectGuid guid)
{
    WorldObject* obj = nullptr;
    switch (guid.GetHigh())
    {
        case HighGuid::Player:
            obj = ObjectAccessor::GetPlayer(this, guid);
            break;
        case HighGuid::Unit:
        case HighGuid::Vehicle:
            obj = GetCreature(guid);
            break;
        case HighGuid::Pet:
            obj = GetPet(guid);
            break;
        case HighGuid::GameObject:
        case HighGuid::Transport:
        case HighGuid::Mo_Transport:
            obj = GetGameObject(guid);
            break;
        case HighGuid::DynamicObject:
            obj = GetDynamicObject(guid);
            break;
        case HighGuid::Corpse:
            obj = GetCorpse(guid);
            break;
        default:
            break;
    }

    // Only changed in the serial steps, read concurrently by the workers of a colour pass
    if (!obj && !_removedThisTick.empty())
    {
        auto itr = _removedThisTick.find(guid);
        if (itr != _removedThisTick.end())
            obj = itr->second;
    }

    return obj;
}

void Map::NoteRemovedFromWorldDuringPass(WorldObject* obj)
{
    if (MapWorkerScratch* scratch = GetPassScratch())
        scratch->removedThisTick.emplace_back(obj->GetGUID(), obj);
}

void Map::RetireObject(Acore::MapThreading::RetiredObject const& retired)
{
    if (MapWorkerScratch* scratch = GetPassScratch())
    {
        if (_classifier)
            ++scratch->classifier.freed[std::size_t(retired.kind)];

        scratch->retired.Add(retired);
        return;
    }

    std::lock_guard<std::mutex> guard(_retiredLock);
    if (_classifier)
        ++_retiredOutsideTasks[std::size_t(retired.kind)];

    if (_retired.IsEmpty())
        sMapMgr->NoteRetiringMap(this);

    _retired.Add(retired);
}

void Map::TakeRetiredObjects(Acore::MapThreading::RetireList& into)
{
    std::lock_guard<std::mutex> guard(_retiredLock);
    into.Append(_retired);
}

bool Map::FreeRetiredObjects()
{
    Acore::MapThreading::RetireList retired;
    {
        std::lock_guard<std::mutex> guard(_retiredLock);
        if (_retired.IsEmpty())
            return false;

        retired.Swap(_retired);
    }

    // Objects queued while these are unlinked or freed are taken by the next round (UnloadAll loops)
    retired.Drain();
    return true;
}

void Map::ForgetRemovedThisTick(WorldObject* obj)
{
    if (MapWorkerScratch* scratch = GetPassScratch())
    {
        std::erase_if(scratch->removedThisTick, [obj](std::pair<ObjectGuid, WorldObject*> const& entry) { return entry.second == obj; });
        return;
    }

    if (_removedThisTick.empty())
        return;

    auto itr = _removedThisTick.find(obj->GetGUID());
    if (itr != _removedThisTick.end() && itr->second == obj)
        _removedThisTick.erase(itr);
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
        Unit const* const unit = obj->ToUnit();
        if (!unit)
            return nullptr;

        // A unit that never had a controller is its own root; its controller fields are not read
        if (!unit->HasControllerLink())
        {
#ifdef ACORE_MAP_THREAD_CHECKS
            if (ControllerGuid(unit))
                LOG_ERROR("maps", "Map threading: {} has a controller {} but no controller link",
                    unit->GetGUID().ToString(), ControllerGuid(unit).ToString());
#endif
            return nullptr;
        }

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
        Unit const* const unit = obj->ToUnit();
        if (!unit)
            return nullptr;

        // A unit that never had a vehicle kit or rode a vehicle is neither a vehicle nor a passenger; its vehicle
        // fields are not read
        if (!unit->HasVehicleLink())
        {
#ifdef ACORE_MAP_THREAD_CHECKS
            if (unit->GetVehicle() || unit->GetVehicleKit())
                LOG_ERROR("maps", "Map threading: {} is a vehicle or a passenger but has no vehicle link",
                    unit->GetGUID().ToString());
#endif
            return nullptr;
        }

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
        Creature const* const creature = obj->ToCreature();
        if (!creature)
            return nullptr;

        if (!creature->HasFormationLink())
        {
#ifdef ACORE_MAP_THREAD_CHECKS
            if (creature->GetFormation())
                LOG_ERROR("maps", "Map threading: {} is in a formation but has no formation link",
                    creature->GetGUID().ToString());
#endif
            return nullptr;
        }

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

    // The leader of the formation obj follows in, nullptr for a leader or a creature in no formation
    Unit const* FindFormationLeader(WorldObject const* obj)
    {
        Creature const* const creature = obj->ToCreature();
        CreatureGroup const* const formation = FindFormation(obj);
        Creature const* const leader = formation ? formation->GetLeader() : nullptr;
        return leader && leader != creature && leader->IsInWorld() ? leader : nullptr;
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

void Map::NoteSerialLaneGroups(WorldObject const* obj)
{
    Unit const* root = FindControllerRoot(obj);
    _serialLaneGroups.insert(root ? static_cast<void const*>(root) : static_cast<void const*>(obj));

    if (CreatureGroup const* formation = FindFormation(obj))
        _serialLaneGroups.insert(formation);

    if (Unit const* vehicleRoot = FindVehicleRoot(obj))
        _serialVehicles.insert(vehicleRoot);
}

void Map::NoteSerialLaneLeaders(GridPlacement const& placement)
{
    if (placement.root && HasOwnSerialLane(placement.root))
        _serialLaneGroups.insert(placement.root);

    if (placement.formationLeader && HasOwnSerialLane(placement.formationLeader))
        _serialLaneGroups.insert(placement.formation);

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
    placement.formationLeader = FindFormationLeader(obj);
    placement.formation = FindFormation(obj);
    placement.vehicleRoot = FindVehicleRoot(obj);
    placement.hasGrid = GetObjectGridCoord(obj, placement.gridX, placement.gridY);
    placement.laneReasons = obj->GetLaneReasons();
    return placement;
}

uint8 Map::GetFoldedLaneReasons(GridPlacement const& placement) const
{
    if (_serialLaneGroups.empty())
        return 0;

    uint8 folded = 0;
    if (_serialLaneGroups.count(placement.root ? static_cast<void const*>(placement.root)
            : static_cast<void const*>(placement.obj)))
        folded |= Acore::MapThreading::LANE_CONTROLLER_GROUP;

    if (placement.formation && _serialLaneGroups.count(placement.formation))
        folded |= Acore::MapThreading::LANE_FORMATION;

    if (placement.vehicleRoot && !_serialVehicles.empty() && _serialVehicles.count(placement.vehicleRoot))
        folded |= Acore::MapThreading::LANE_VEHICLE;

    return folded;
}

Map::MapGridTask* Map::PlaceObject(GridPlacement const& placement, Unit const* taskRoot)
{
    // A unit too far to run with its root still reads and writes it (spell mods, owner state), so it runs serially,
    // and other tasks queue their work on it
    bool const canFoldIntoRoot = placement.root && CanFoldInto(placement.obj, placement.root);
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
    if (fullTick)
    {
        _serialLaneGroups.clear();
        _serialVehicles.clear();
        _placedPlayers.clear();
        _placedObjects.clear();
        for (MapReference const& ref : m_mapRefMgr)
        {
            Player* player = ref.GetSource();
            if (!player || !player->IsInWorld())
                continue;

            GridPlacement const& placement = _placedPlayers.emplace_back(ReadGridPlacement(player));
            if (placement.laneReasons & ~Acore::MapThreading::LANE_FOLDED)
                NoteSerialLaneGroups(player);

            NoteSerialLaneLeaders(placement);
        }

        for (WorldObject* obj : _updatableObjectList)
        {
            if (!obj->IsInWorld())
                continue;

            GridPlacement const& placement = _placedObjects.emplace_back(ReadGridPlacement(obj));
            if (placement.laneReasons & ~Acore::MapThreading::LANE_FOLDED)
                NoteSerialLaneGroups(obj);

            NoteSerialLaneLeaders(placement);

            // Leader and members read each other's movement and unit state, so members run with the leader's task;
            // a member out of its reach, or a leader or member in a controller group, runs the whole formation serially
            if (Unit const* leader = placement.formationLeader)
                if (Acore::MapThreading::FormationRunsSerially(FindControllerRoot(leader) != nullptr,
                        placement.root != nullptr, CanFoldInto(obj, leader)))
                    _serialLaneGroups.insert(placement.formation);
        }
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

            placePlayer(player, player->IsSerialLane() ? nullptr : GetUpdateTask(player, FindControllerRoot(player)));
        }
    }

    if (fullTick)
    {
        for (GridPlacement const& placement : _placedObjects)
        {
            // Transports have a lane of their own (Acore::MapThreading::LANE_TRANSPORT)
            WorldObject* const obj = placement.obj;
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

        player->Update(s_diff);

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

            obj->Update(t_diff);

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
            else if (WorldObject* obj = FindObjectForDeferredOp(op.target))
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

    // Players with a client update first, alone, in the order one thread updates them: every session, then every
    // player, around the same steps as Map::Update. Their packets reach the handlers as they always did, and their
    // grid tasks and the serial epilogue skip them (ClaimUpdate).
    // Without a client anywhere no player has the real-player lane: the walk over every player, a cache miss each, is
    // skipped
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
        "{} horde), serial per full tick {:.1f} players and {:.1f} objects, deferred ops {} (most from: {}), grid "
        "loads deferred {}, violations: {}",
        GetId(), _threadsPerMap, stats.ticks,
        stats.passMs[0] / ticks, stats.passMs[1] / ticks, stats.passMs[2] / ticks, stats.passMs[3] / ticks,
        stats.serialMs / ticks, stats.heaviestTaskMs, stats.heaviestTaskX, stats.heaviestTaskY,
        stats.heaviestTaskPlayers, stats.heaviestTaskAlliance, stats.heaviestTaskPlayers - stats.heaviestTaskAlliance,
        stats.serialPlayers / fullTicks, stats.serialObjects / fullTicks, stats.deferredOps,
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

void Map::AddObjectToPendingUpdateList(WorldObject* obj)
{
    if (!obj->CanBeAddedToMapUpdateList())
        return;

    UpdatableMapObject* mapUpdatableObject = dynamic_cast<UpdatableMapObject*>(obj);
    if (!mapUpdatableObject)
        return;

    std::unique_lock<std::mutex> guard(_pendingUpdatableLock, std::defer_lock);
    if (InColourPass())
        guard.lock();

    if (mapUpdatableObject->GetUpdateState() != UpdatableMapObject::UpdateState::NotUpdating)
        return;

    _pendingAddUpdatableObjectList.insert(obj);
    mapUpdatableObject->SetUpdateState(UpdatableMapObject::UpdateState::PendingAdd);
}

// Internal use only
void Map::_AddObjectToUpdateList(WorldObject* obj)
{
    UpdatableMapObject* mapUpdatableObject = dynamic_cast<UpdatableMapObject*>(obj);
    ASSERT(mapUpdatableObject && mapUpdatableObject->GetUpdateState() == UpdatableMapObject::UpdateState::PendingAdd);

    mapUpdatableObject->SetUpdateState(UpdatableMapObject::UpdateState::Updating);
    mapUpdatableObject->SetMapUpdateListOffset(_updatableObjectList.size());
    _updatableObjectList.push_back(obj);
}

// Internal use only
void Map::_RemoveObjectFromUpdateList(WorldObject* obj)
{
    UpdatableMapObject* mapUpdatableObject = dynamic_cast<UpdatableMapObject*>(obj);
    ASSERT(mapUpdatableObject && mapUpdatableObject->GetUpdateState() == UpdatableMapObject::UpdateState::Updating);

    if (obj != _updatableObjectList.back())
    {
        dynamic_cast<UpdatableMapObject*>(_updatableObjectList.back())->SetMapUpdateListOffset(mapUpdatableObject->GetMapUpdateListOffset());
        std::swap(_updatableObjectList[mapUpdatableObject->GetMapUpdateListOffset()], _updatableObjectList.back());
    }

    _updatableObjectList.pop_back();
    mapUpdatableObject->SetUpdateState(UpdatableMapObject::UpdateState::NotUpdating);
}

void Map::RemoveObjectFromMapUpdateList(WorldObject* obj)
{
    if (!obj->CanBeAddedToMapUpdateList())
        return;

    UpdatableMapObject* mapUpdatableObject = dynamic_cast<UpdatableMapObject*>(obj);

    std::unique_lock<std::mutex> guard(_pendingUpdatableLock, std::defer_lock);
    if (InColourPass())
        guard.lock();

    if (mapUpdatableObject->GetUpdateState() == UpdatableMapObject::UpdateState::PendingAdd)
        _pendingAddUpdatableObjectList.erase(obj);
    else if (mapUpdatableObject->GetUpdateState() == UpdatableMapObject::UpdateState::Updating)
        _RemoveObjectFromUpdateList(obj);
}

// Used in VisibilityDistanceType::Large and VisibilityDistanceType::Gigantic
void Map::AddWorldObjectToFarVisibleMap(WorldObject* obj)
{
    if (Creature* creature = obj->ToCreature())
    {
        if (!creature->IsInGrid())
            return;

        Cell curr_cell = creature->GetCurrentCell();
        MapGridType* grid = GetMapGrid(curr_cell.GridX(), curr_cell.GridY());
        grid->AddFarVisibleObject(curr_cell.CellX(), curr_cell.CellY(), creature);
    }
    else if (GameObject* go = obj->ToGameObject())
    {
        if (!go->IsInGrid())
            return;

        Cell curr_cell = go->GetCurrentCell();
        MapGridType* grid = GetMapGrid(curr_cell.GridX(), curr_cell.GridY());
        grid->AddFarVisibleObject(curr_cell.CellX(), curr_cell.CellY(), go);
    }
}

void Map::RemoveWorldObjectFromFarVisibleMap(WorldObject* obj)
{
    // An object parked by a grid task (AddToMap) is in no grid, so in no far-visible list, until the end of the pass
    if (Creature* creature = obj->ToCreature())
    {
        if (!creature->IsInGrid())
            return;

        Cell curr_cell = creature->GetCurrentCell();
        MapGridType* grid = GetMapGrid(curr_cell.GridX(), curr_cell.GridY());
        grid->RemoveFarVisibleObject(curr_cell.CellX(), curr_cell.CellY(), creature);
    }
    else if (GameObject* go = obj->ToGameObject())
    {
        if (!go->IsInGrid())
            return;

        Cell curr_cell = go->GetCurrentCell();
        MapGridType* grid = GetMapGrid(curr_cell.GridX(), curr_cell.GridY());
        grid->RemoveFarVisibleObject(curr_cell.CellX(), curr_cell.CellY(), go);
    }
}

// Used in VisibilityDistanceType::Infinite
void Map::AddWorldObjectToZoneWideVisibleMap(uint32 zoneId, WorldObject* obj)
{
    std::unique_lock<std::shared_mutex> guard(_zoneWideVisibleLock);
    _zoneWideVisibleWorldObjectsMap[zoneId].insert(obj);
}

void Map::RemoveWorldObjectFromZoneWideVisibleMap(uint32 zoneId, WorldObject* obj)
{
    std::unique_lock<std::shared_mutex> guard(_zoneWideVisibleLock);
    ZoneWideVisibleWorldObjectsMap::iterator itr = _zoneWideVisibleWorldObjectsMap.find(zoneId);
    if (itr == _zoneWideVisibleWorldObjectsMap.end())
        return;

    itr->second.erase(obj);
}

ZoneWideVisibleWorldObjectsSet const* Map::GetZoneWideVisibleWorldObjectsForZone(uint32 zoneId) const
{
    std::shared_lock<std::shared_mutex> guard(_zoneWideVisibleLock);
    ZoneWideVisibleWorldObjectsMap::const_iterator itr = _zoneWideVisibleWorldObjectsMap.find(zoneId);
    if (itr == _zoneWideVisibleWorldObjectsMap.end())
        return nullptr;

    return &itr->second;
}

void Map::GetZoneWideVisibleWorldObjectsForZone(uint32 zoneId, std::vector<WorldObject*>& objects) const
{
    objects.clear();

    std::shared_lock<std::shared_mutex> guard(_zoneWideVisibleLock);
    ZoneWideVisibleWorldObjectsMap::const_iterator itr = _zoneWideVisibleWorldObjectsMap.find(zoneId);
    if (itr != _zoneWideVisibleWorldObjectsMap.end())
        objects.assign(itr->second.begin(), itr->second.end());
}

void Map::HandleDelayedVisibility()
{
    if (i_objectsForDelayedVisibility.empty())
        return;
    for (std::unordered_set<Unit*>::iterator itr = i_objectsForDelayedVisibility.begin(); itr != i_objectsForDelayedVisibility.end(); ++itr)
        (*itr)->ExecuteDelayedUnitRelocationEvent();
    i_objectsForDelayedVisibility.clear();
}

void Map::ForgetDelayedVisibility(Unit* unit)
{
    // The pointer is only a key here, the deferred erase never dereferences it
    if (GetPassScratch())
    {
        // mt-check: allow MT030 unit is an erase key only, never dereferenced; the map outlives its passes
        AtPassEnd([this, unit]() { i_objectsForDelayedVisibility.erase(unit); });
    }
    else
        i_objectsForDelayedVisibility.erase(unit);
}

void Map::AddUnitToDelayedVisibility(Unit* unit)
{
    if (MapWorkerScratch* scratch = GetPassScratch())
        scratch->delayedVisibility.push_back(unit);
    else
        i_objectsForDelayedVisibility.insert(unit);
}

struct ResetNotifier
{
    template<class T>inline void resetNotify(GridRefMgr<T>& m)
    {
        for (typename GridRefMgr<T>::iterator iter = m.begin(); iter != m.end(); ++iter)
            iter->GetSource()->ResetAllNotifies();
    }
    template<class T> void Visit(GridRefMgr<T>&) {}
    void Visit(CreatureMapType& m) { resetNotify<Creature>(m);}
    void Visit(PlayerMapType& m) { resetNotify<Player>(m);}
};

void Map::RemovePlayerFromMap(Player* player, bool remove)
{
    // With colour passes the delayed visibility set lives across ticks
    if (_colourPasses)
        ForgetDelayedVisibility(player);

    UpdatePlayerZoneStats(player->GetZoneId(), MAP_INVALID_ZONE);

    player->GetThreatMgr().RemoveMeFromThreatLists(); // pussywizard: multithreading crashfix

    player->RemoveFromWorld();
    SendRemoveTransports(player);

    if (player->IsInGrid())
        player->RemoveFromGrid();
    else
        ASSERT(remove); //maybe deleted in logoutplayer when player is not in a map

    sScriptMgr->OnPlayerLeaveMap(this, player);
    if (remove)
    {
        DeleteFromWorld(player);
    }
}

void Map::AfterPlayerUnlinkFromMap()
{
}

template<class T>
void Map::RemoveFromMap(T* obj, bool remove)
{
    if constexpr (std::is_base_of_v<Unit, T>)
        if (_colourPasses)
            ForgetDelayedVisibility(obj);

    obj->RemoveFromWorld();

    // Parked and taken out again before the end of its pass: it never entered a grid
    if (obj->GetParkedByTask())
        ForgetParkedAdd(obj);
    else
        obj->RemoveFromGrid();

    obj->ResetMap();

    if (remove)
    {
        RemoveObjectFromMapUpdateList(obj);
        DeleteFromWorld(obj);
    }
}

template<>
void Map::RemoveFromMap(Transport* obj, bool remove)
{
    obj->RemoveFromWorld();

    Map::PlayerList const& players = GetPlayers();
    if (!players.IsEmpty())
    {
        UpdateData data;
        obj->BuildOutOfRangeUpdateBlock(&data);
        WorldPacket packet;
        data.BuildPacket(packet);
        // Skip players that are not in world
        // Their client already received the destroy from SendRemoveTransports when leaving this map
        for (Map::PlayerList::const_iterator itr = players.begin(); itr != players.end(); ++itr)
            if (itr->GetSource()->IsInWorld() && itr->GetSource()->GetTransport() != obj)
                itr->GetSource()->SendDirectMessage(&packet);
    }

    if (_transportsUpdateIter != _transports.end())
    {
        TransportsContainer::iterator itr = _transports.find(obj);
        if (itr == _transports.end())
            return;
        if (itr == _transportsUpdateIter)
            ++_transportsUpdateIter;
        _transports.erase(itr);
    }
    else
        _transports.erase(obj);

    // A static transport sits in a grid like any gameobject. Its free may wait for the end of the map update, and the
    // grid can unload before that, so it leaves the grid here rather than in its destructor.
    if (obj->GetParkedByTask())
        ForgetParkedAdd(obj);
    else if (obj->IsInGrid())
        obj->RemoveFromGrid();

    obj->ResetMap();

    RemoveObjectFromMapUpdateList(obj);

    if (remove)
    {
        // if option set then object already saved at this moment
        if (!sWorld->getBoolConfig(CONFIG_SAVE_RESPAWN_TIME_IMMEDIATELY))
            obj->SaveRespawnTime();
        DeleteFromWorld(obj);
    }
}

// A player re-derives its terrain status (zone / area / floor / liquid) once it moved this far
// since the last derive, see PlayerRelocation
constexpr float PLAYER_POSITION_DATA_REFRESH_DIST_SQ = 2.0f * 2.0f;

void Map::PlayerRelocation(Player* player, float x, float y, float z, float o)
{
    Cell old_cell(player->GetPositionX(), player->GetPositionY());
    Cell new_cell(x, y);

    bool const cellChanged = old_cell.DiffGrid(new_cell) || old_cell.DiffCell(new_cell);
    if (cellChanged)
    {
        player->RemoveFromGrid();

        if (old_cell.DiffGrid(new_cell))
            EnsureGridLoaded(new_cell);

        AddToGrid(player, new_cell);
    }

    player->Relocate(x, y, z, o);
    if (player->IsVehicle())
        player->GetVehicleKit()->RelocatePassengers();

    // The terrain status is derived lazily, as for creatures: the getters recompute it on demand.
    // A player relocates on every movement packet and, on a spline (bots, charges, taxi), on every
    // sub-step, and the VMAP query behind the derive is the biggest cost of the relocation. Derive
    // eagerly on a cell change or once the player moved far enough for the liquid state to have
    // changed, so the proactive effects of the derive (swim / underwater aura interrupts, mirror
    // timers, liquid auras, the explore and outdoor checks) lag by no more than that distance.
    if (cellChanged || player->GetExactDistSq(player->GetLastPositionDataPos()) >= PLAYER_POSITION_DATA_REFRESH_DIST_SQ)
        player->UpdatePositionData();
    else
        player->SetPositionDataUpdate();

    player->UpdateObjectVisibility(false);
}

void Map::CreatureRelocation(Creature* creature, float x, float y, float z, float o)
{
    Cell old_cell = creature->GetCurrentCell();
    Cell new_cell(x, y);

    bool const cellChanged = old_cell.DiffGrid(new_cell) || old_cell.DiffCell(new_cell);

    if (cellChanged)
    {
        if (old_cell.DiffGrid(new_cell))
            EnsureGridLoaded(new_cell);

        AddCreatureToMoveList(creature);
    }
    else
        RemoveCreatureFromMoveList(creature);

    creature->Relocate(x, y, z, o);
    if (creature->IsVehicle())
        creature->GetVehicleKit()->RelocatePassengers();

    // Terrain status (zone / area / floor / liquid) is derived lazily: the getters recompute it on
    // demand, the same as for GameObjects. GetFullTerrainStatusForPosition() is VMAP-heavy and used to
    // run on every spline sub-step, so a wandering creature that nothing is querying now costs no
    // raycast. Re-derive eagerly here only when the result must be exact immediately and nothing is
    // guaranteed to read it:
    //  - the creature changed grid cell;
    //  - it is in combat or evading home (a mob chasing / returning through water must have the
    //    correct swim state at once);
    //  - it is zone-wide visible (world boss / event NPC) - ProcessPositionDataChanged() moves it
    //    between zone visibility maps only on a real derive, so throttling could hide it from players
    //    after it crosses a zone border.
    // For a plain wandering creature, Creature::Update() keeps the swim / fly / hover flags in step
    // with the terrain it moves over.
    if (cellChanged || creature->IsInCombat() || creature->IsInEvadeMode() || creature->IsZoneWideVisible())
    {
        creature->UpdatePositionData();
    }
    else
        creature->SetPositionDataUpdate();

    creature->UpdateObjectVisibility(false);
}

void Map::GameObjectRelocation(GameObject* go, float x, float y, float z, float o)
{
    Cell old_cell = go->GetCurrentCell();
    Cell new_cell(x, y);

    if (old_cell.DiffGrid(new_cell) || old_cell.DiffCell(new_cell))
    {
        if (old_cell.DiffGrid(new_cell))
            EnsureGridLoaded(new_cell);

        AddGameObjectToMoveList(go);
    }
    else
        RemoveGameObjectFromMoveList(go);

    go->Relocate(x, y, z, o);
    go->UpdateModelPosition();
    go->SetPositionDataUpdate();
    go->UpdateObjectVisibility(false);
}

void Map::DynamicObjectRelocation(DynamicObject* dynObj, float x, float y, float z, float o)
{
    Cell old_cell = dynObj->GetCurrentCell();
    Cell new_cell(x, y);

    if (old_cell.DiffGrid(new_cell) || old_cell.DiffCell(new_cell))
    {
        if (old_cell.DiffGrid(new_cell))
            EnsureGridLoaded(new_cell);

        AddDynamicObjectToMoveList(dynObj);
    }
    else
        RemoveDynamicObjectFromMoveList(dynObj);

    dynObj->Relocate(x, y, z, o);
    dynObj->SetPositionDataUpdate();
    dynObj->UpdateObjectVisibility(false);
}

void Map::AddCreatureToMoveList(Creature* c)
{
    if (c->_moveState == MAP_OBJECT_CELL_MOVE_NONE)
    {
        if (MapWorkerScratch* scratch = GetPassScratch())
            scratch->creaturesToMove.push_back(c);
        else
            _creaturesToMove.push_back(c);
    }
    c->_moveState = MAP_OBJECT_CELL_MOVE_ACTIVE;
}

void Map::RemoveCreatureFromMoveList(Creature* c)
{
    if (c->_moveState == MAP_OBJECT_CELL_MOVE_ACTIVE)
        c->_moveState = MAP_OBJECT_CELL_MOVE_INACTIVE;
}

void Map::AddGameObjectToMoveList(GameObject* go)
{
    if (go->_moveState == MAP_OBJECT_CELL_MOVE_NONE)
    {
        if (MapWorkerScratch* scratch = GetPassScratch())
            scratch->goToMove.push_back(go);
        else
            _gameObjectsToMove.push_back(go);
    }
    go->_moveState = MAP_OBJECT_CELL_MOVE_ACTIVE;
}

void Map::RemoveGameObjectFromMoveList(GameObject* go)
{
    if (go->_moveState == MAP_OBJECT_CELL_MOVE_ACTIVE)
        go->_moveState = MAP_OBJECT_CELL_MOVE_INACTIVE;
}

void Map::AddDynamicObjectToMoveList(DynamicObject* dynObj)
{
    if (dynObj->_moveState == MAP_OBJECT_CELL_MOVE_NONE)
    {
        if (MapWorkerScratch* scratch = GetPassScratch())
            scratch->dynToMove.push_back(dynObj);
        else
            _dynamicObjectsToMove.push_back(dynObj);
    }
    dynObj->_moveState = MAP_OBJECT_CELL_MOVE_ACTIVE;
}

void Map::RemoveDynamicObjectFromMoveList(DynamicObject* dynObj)
{
    if (dynObj->_moveState == MAP_OBJECT_CELL_MOVE_ACTIVE)
        dynObj->_moveState = MAP_OBJECT_CELL_MOVE_INACTIVE;
}

void Map::MoveAllCreaturesInMoveList()
{
    for (std::vector<Creature*>::iterator itr = _creaturesToMove.begin(); itr != _creaturesToMove.end(); ++itr)
    {
        Creature* c = *itr;
        if (c->FindMap() != this)
            continue;

        if (c->_moveState != MAP_OBJECT_CELL_MOVE_ACTIVE)
        {
            c->_moveState = MAP_OBJECT_CELL_MOVE_NONE;
            continue;
        }

        c->_moveState = MAP_OBJECT_CELL_MOVE_NONE;
        if (!c->IsInWorld())
            continue;

        Cell const& old_cell = c->GetCurrentCell();
        Cell new_cell(c->GetPositionX(), c->GetPositionY());
        if (c->IsFarVisible())
        {
            // Removes via GetCurrentCell, added back in AddToGrid
            RemoveWorldObjectFromFarVisibleMap(c);
        }

        c->RemoveFromGrid();
        if (old_cell.DiffGrid(new_cell))
            EnsureGridLoaded(new_cell);
        AddToGrid(c, new_cell);
    }
    _creaturesToMove.clear();
}

void Map::MoveAllGameObjectsInMoveList()
{
    for (std::vector<GameObject*>::iterator itr = _gameObjectsToMove.begin(); itr != _gameObjectsToMove.end(); ++itr)
    {
        GameObject* go = *itr;
        if (go->FindMap() != this)
            continue;

        if (go->_moveState != MAP_OBJECT_CELL_MOVE_ACTIVE)
        {
            go->_moveState = MAP_OBJECT_CELL_MOVE_NONE;
            continue;
        }

        go->_moveState = MAP_OBJECT_CELL_MOVE_NONE;
        if (!go->IsInWorld())
            continue;

        Cell const& old_cell = go->GetCurrentCell();
        Cell new_cell(go->GetPositionX(), go->GetPositionY());

        if (go->IsFarVisible())
        {
            // Removes via GetCurrentCell, added back in AddToGrid
            RemoveWorldObjectFromFarVisibleMap(go);
        }

        go->RemoveFromGrid();
        if (old_cell.DiffGrid(new_cell))
            EnsureGridLoaded(new_cell);
        AddToGrid(go, new_cell);
    }
    _gameObjectsToMove.clear();
}

void Map::MoveAllDynamicObjectsInMoveList()
{
    for (std::vector<DynamicObject*>::iterator itr = _dynamicObjectsToMove.begin(); itr != _dynamicObjectsToMove.end(); ++itr)
    {
        DynamicObject* dynObj = *itr;
        if (dynObj->FindMap() != this)
            continue;

        if (dynObj->_moveState != MAP_OBJECT_CELL_MOVE_ACTIVE)
        {
            dynObj->_moveState = MAP_OBJECT_CELL_MOVE_NONE;
            continue;
        }

        dynObj->_moveState = MAP_OBJECT_CELL_MOVE_NONE;
        if (!dynObj->IsInWorld())
            continue;

        Cell const& old_cell = dynObj->GetCurrentCell();
        Cell new_cell(dynObj->GetPositionX(), dynObj->GetPositionY());

        dynObj->RemoveFromGrid();
        if (old_cell.DiffGrid(new_cell))
            EnsureGridLoaded(new_cell);
        AddToGrid(dynObj, new_cell);
    }
    _dynamicObjectsToMove.clear();
}

bool Map::UnloadGrid(MapGridType& grid)
{
    _mapGridManager.UnloadGrid(grid.GetX(), grid.GetY());

    ASSERT(i_objectsToRemove.empty());
    LOG_DEBUG("maps", "Unloading grid[{}, {}] for map {} finished", grid.GetX(), grid.GetY(), GetId());
    return true;
}

void Map::RemoveAllPlayers()
{
    if (HavePlayers())
    {
        for (MapRefMgr::iterator itr = m_mapRefMgr.begin(); itr != m_mapRefMgr.end(); ++itr)
        {
            Player* player = itr->GetSource();
            if (!player->IsBeingTeleportedFar())
            {
                // this is happening for bg
                LOG_ERROR("maps", "Map::UnloadAll: player {} is still in map {} during unload, this should not happen!", player->GetName(), GetId());
                player->TeleportTo(player->m_homebindMapId, player->m_homebindX, player->m_homebindY, player->m_homebindZ, player->GetOrientation());
            }
        }
    }
}

void Map::UnloadAll()
{
    // clear all delayed moves, useless anyway do this moves before map unload.
    _creaturesToMove.clear();
    _gameObjectsToMove.clear();

    if (_colourPasses)
        i_objectsForDelayedVisibility.clear();

    for (GridRefMgr<MapGridType>::iterator i = GridRefMgr<MapGridType>::begin(); i != GridRefMgr<MapGridType>::end();)
    {
        MapGridType* grid = i->GetSource();
        ++i;
        if (grid)
            UnloadGrid(*grid);
    }

    // pussywizard: crashfix, some npc can be left on transport (not a default passenger)
    if (!AllTransportsEmpty())
        AllTransportsRemovePassengers();

    for (TransportsContainer::iterator itr = _transports.begin(); itr != _transports.end();)
    {
        Transport* transport = *itr;
        ++itr;

        RemoveFromMap<Transport>(transport, true);
    }

    _transports.clear();

    for (auto& cellCorpsePair : _corpsesByGrid)
    {
        for (Corpse* corpse : cellCorpsePair.second)
        {
            corpse->RemoveFromWorld();
            corpse->ResetMap();
            Acore::MapThreading::DeferDelete(corpse, this);
        }
    }

    _corpsesByGrid.clear();
    _corpsesByPlayer.clear();
    _corpseBones.clear();

    // Free what the unload queued while the map is whole: an object's unlink and destructor may still reach its map
    // (a spell event's caster lookup, destroy hooks), and the map is deleted right after this. Freeing can queue more.
    // This map is not updating, and no other map's thread holds its objects.
    while (FreeRetiredObjects())
    {
    }
}

std::shared_ptr<GridTerrainData> Map::GetGridTerrainDataSharedPtr(GridCoord const& gridCoord)
{
    MapGridType* grid = _mapGridManager.GetGrid(gridCoord.x_coord, gridCoord.y_coord);
    ASSERT(grid); // Grid should always exist during this call
    return grid->GetTerrainDataSharedPtr();
}

GridTerrainData* Map::GetGridTerrainData(GridCoord const& gridCoord)
{
    if (!MapGridManager::IsValidGridCoordinates(gridCoord.x_coord, gridCoord.y_coord))
        return nullptr;

    // ensure GridMap is created
    EnsureGridCreated(gridCoord);
    return _mapGridManager.GetGrid(gridCoord.x_coord, gridCoord.y_coord)->GetTerrainData();
}

GridTerrainData* Map::GetGridTerrainData(float x, float y)
{
    GridCoord const gridCoord = Acore::ComputeGridCoord(x, y);
    return GetGridTerrainData(gridCoord);
}

float Map::GetWaterOrGroundLevel(uint32 phasemask, float x, float y, float z, float* ground /*= nullptr*/, bool /*swim = false*/, float collisionHeight) const
{
    // we need ground level (including grid height version) for proper return water level in point
    float ground_z = GetHeight(phasemask, x, y, z + Z_OFFSET_FIND_HEIGHT, true, 50.0f);
    if (ground)
        *ground = ground_z;

    LiquidData const& liquidData = const_cast<Map*>(this)->GetLiquidData(phasemask, x, y, ground_z, collisionHeight, {});
    switch (liquidData.Status)
    {
        case LIQUID_MAP_ABOVE_WATER:
            return std::max<float>(liquidData.Level, ground_z);
        case LIQUID_MAP_NO_WATER:
            return ground_z;
        default:
            return liquidData.Level;
    }

    return VMAP_INVALID_HEIGHT_VALUE;
}

Transport* Map::GetTransportForPos(uint32 phase, float x, float y, float z, WorldObject* worldobject)
{
    G3D::Vector3 v(x, y, z + 2.0f);
    G3D::Ray r(v, G3D::Vector3(0, 0, -1));
    for (TransportsContainer::const_iterator itr = _transports.begin(); itr != _transports.end(); ++itr)
        if ((*itr)->IsInWorld() && (*itr)->GetExactDistSq(x, y, z) < TRANSPORT_SEARCH_DISTANCE * TRANSPORT_SEARCH_DISTANCE && (*itr)->m_model)
        {
            float dist = 30.0f;
            bool hit = (*itr)->m_model->intersectRay(r, dist, false, phase, VMAP::ModelIgnoreFlags::Nothing);
            if (hit)
                return *itr;
        }

    if (worldobject)
        if (GameObject* staticTrans = worldobject->FindNearestGameObjectOfType(GAMEOBJECT_TYPE_TRANSPORT, TRANSPORT_SEARCH_DISTANCE))
            if (staticTrans->m_model)
            {
                float dist = 10.0f;
                bool hit = staticTrans->m_model->intersectRay(r, dist, false, phase, VMAP::ModelIgnoreFlags::Nothing);
                if (hit)
                    if (GetHeight(phase, x, y, z, true, 30.0f) < (v.z - dist + 1.0f))
                        return staticTrans->ToTransport();
            }

    return nullptr;
}

float Map::GetHeight(float x, float y, float z, bool checkVMap /*= true*/, float maxSearchDist /*= DEFAULT_HEIGHT_SEARCH*/) const
{
    // find raw .map surface under Z coordinates
    float mapHeight = VMAP_INVALID_HEIGHT_VALUE;
    float gridHeight = GetGridHeight(x, y);
    if (G3D::fuzzyGe(z, gridHeight - GROUND_HEIGHT_TOLERANCE))
        mapHeight = gridHeight;

    float vmapHeight = VMAP_INVALID_HEIGHT_VALUE;
    if (checkVMap)
        vmapHeight = _mapCollisionData.GetStaticTree().getHeight(x, y, z, maxSearchDist); // look from a bit higher pos to find the floor

    // mapHeight set for any above raw ground Z or <= INVALID_HEIGHT
    // vmapheight set for any under Z value or <= INVALID_HEIGHT
    if (vmapHeight > INVALID_HEIGHT)
    {
        if (mapHeight > INVALID_HEIGHT)
        {
            // we have mapheight and vmapheight and must select more appropriate

            // we are already under the surface or vmap height above map heigt
            // or if the distance of the vmap height is less the land height distance
            if (vmapHeight > mapHeight || std::fabs(mapHeight - z) > std::fabs(vmapHeight - z))
                return vmapHeight;
            else
                return mapHeight;                           // better use .map surface height
        }
        else
            return vmapHeight;                              // we have only vmapHeight (if have)
    }

    return mapHeight;                               // explicitly use map data
}

float Map::GetGridHeight(float x, float y) const
{
    if (GridTerrainData* gmap = const_cast<Map*>(this)->GetGridTerrainData(x, y))
        return gmap->getHeight(x, y);

    return INVALID_HEIGHT;
}

float Map::GetMinHeight(float x, float y) const
{
    if (GridTerrainData const* grid = const_cast<Map*>(this)->GetGridTerrainData(x, y))
        return grid->getMinHeight(x, y);

    return MIN_HEIGHT;
}

static inline bool IsInWMOInterior(uint32 mogpFlags)
{
    return (mogpFlags & 0x2000) != 0;
}

bool Map::GetAreaInfo(uint32 phaseMask, float x, float y, float z, uint32& flags, int32& adtId, int32& rootId, int32& groupId) const
{
    float check_z = z;
    VMAP::AreaAndLiquidData vdata;
    VMAP::AreaAndLiquidData ddata;

    bool hasVmapAreaInfo = _mapCollisionData.GetStaticTree().GetAreaAndLiquidData(x, y, z, {}, vdata) && vdata.areaInfo.has_value();
    bool hasDynamicAreaInfo = _mapCollisionData.GetDynamicTree().GetAreaAndLiquidData(x, y, z, phaseMask, {}, ddata) && ddata.areaInfo.has_value();
    auto useVmap = [&] { check_z = vdata.floorZ; groupId = vdata.areaInfo->groupId; adtId = vdata.areaInfo->adtId; rootId = vdata.areaInfo->rootId; flags = vdata.areaInfo->mogpFlags; };
    auto useDyn = [&] { check_z = ddata.floorZ; groupId = ddata.areaInfo->groupId; adtId = ddata.areaInfo->adtId; rootId = ddata.areaInfo->rootId; flags = ddata.areaInfo->mogpFlags; };
    if (hasVmapAreaInfo)
    {
        if (hasDynamicAreaInfo && ddata.floorZ > vdata.floorZ)
            useDyn();
        else
            useVmap();
    }
    else if (hasDynamicAreaInfo)
    {
        useDyn();
    }

    if (hasVmapAreaInfo || hasDynamicAreaInfo)
    {
        // check if there's terrain between player height and object height
        if (GridTerrainData* gmap = const_cast<Map*>(this)->GetGridTerrainData(x, y))
        {
            float mapHeight = gmap->getHeight(x, y);
            // z + 2.0f condition taken from GetHeight(), not sure if it's such a great choice...
            if (z + 2.0f > mapHeight && mapHeight > check_z)
                return false;
        }

        return true;
    }

    return false;
}

uint32 Map::GetAreaId(uint32 phaseMask, float x, float y, float z) const
{
    uint32 mogpFlags;
    int32 adtId, rootId, groupId;
    float vmapZ = z;
    bool hasVmapArea = GetAreaInfo(phaseMask, x, y, vmapZ, mogpFlags, adtId, rootId, groupId);

    uint32 gridAreaId    = 0;
    float  gridMapHeight = INVALID_HEIGHT;
    if (GridTerrainData* gmap = const_cast<Map*>(this)->GetGridTerrainData(x, y))
    {
        gridAreaId    = gmap->getArea(x, y);
        gridMapHeight = gmap->getHeight(x, y);
    }

    uint16 areaId = 0;

    // floor is the height we are closer to (but only if above)
    if (hasVmapArea && G3D::fuzzyGe(z, vmapZ - GROUND_HEIGHT_TOLERANCE) && (G3D::fuzzyLt(z, gridMapHeight - GROUND_HEIGHT_TOLERANCE) || vmapZ > gridMapHeight))
    {
        // wmo found
        if (WMOAreaTableEntry const* wmoEntry = GetWMOAreaTableEntryByTripple(rootId, adtId, groupId))
            areaId = wmoEntry->areaId;

        if (!areaId)
            areaId = gridAreaId;
    }
    else
        areaId = gridAreaId;

    if (!areaId)
        areaId = i_mapEntry->linked_zone;

    return areaId;
}

uint32 Map::GetZoneId(uint32 phaseMask, float x, float y, float z) const
{
    uint32 areaId = GetAreaId(phaseMask, x, y, z);
    if (AreaTableEntry const* area = sAreaTableStore.LookupEntry(areaId))
        if (area->zone)
            return area->zone;

    return areaId;
}

void Map::GetZoneAndAreaId(uint32 phaseMask, uint32& zoneid, uint32& areaid, float x, float y, float z) const
{
    areaid = zoneid = GetAreaId(phaseMask, x, y, z);
    if (AreaTableEntry const* area = sAreaTableStore.LookupEntry(areaid))
        if (area->zone)
            zoneid = area->zone;
}

LiquidData const Map::GetLiquidData(uint32 phaseMask, float x, float y, float z, float collisionHeight, Optional<uint8> ReqLiquidType)
{
   LiquidData liquidData;
   liquidData.Status = LIQUID_MAP_NO_WATER;

    VMAP::AreaAndLiquidData vmapData;
    bool useGridLiquid = true;
    if (_mapCollisionData.GetStaticTree().GetAreaAndLiquidData(x, y, z, ReqLiquidType, vmapData) && vmapData.liquidInfo)
    {
        useGridLiquid = !vmapData.areaInfo || !IsInWMOInterior(vmapData.areaInfo->mogpFlags);
        LOG_DEBUG("maps", "GetLiquidStatus(): vmap liquid level: {} ground: {} type: {}", vmapData.liquidInfo->level, vmapData.floorZ, vmapData.liquidInfo->type);
        // Check water level and ground level
        if (vmapData.liquidInfo->level > vmapData.floorZ && G3D::fuzzyGe(z, vmapData.floorZ - GROUND_HEIGHT_TOLERANCE))
        {
            // hardcoded in client like this
            if (GetId() == MAP_OUTLAND && vmapData.liquidInfo->type == 2)
                vmapData.liquidInfo->type = 15;

            uint32 liquidFlagType = 0;
            if (LiquidTypeEntry const* liq = sLiquidTypeStore.LookupEntry(vmapData.liquidInfo->type))
                liquidFlagType = liq->Type;

            if (vmapData.liquidInfo->type && vmapData.liquidInfo->type < 21)
            {
                if (AreaTableEntry const* area = sAreaTableStore.LookupEntry(GetAreaId(phaseMask, x, y, z)))
                {
                    uint32 overrideLiquid = area->LiquidTypeOverride[liquidFlagType];
                    if (!overrideLiquid && area->zone)
                    {
                        area = sAreaTableStore.LookupEntry(area->zone);
                        if (area)
                            overrideLiquid = area->LiquidTypeOverride[liquidFlagType];
                    }

                    if (LiquidTypeEntry const* liq = sLiquidTypeStore.LookupEntry(overrideLiquid))
                    {
                        vmapData.liquidInfo->type = overrideLiquid;
                        liquidFlagType = liq->Type;
                    }
                }
            }

            liquidData.Level = vmapData.liquidInfo->level;
            liquidData.DepthLevel = vmapData.floorZ;
            liquidData.Entry = vmapData.liquidInfo->type;
            liquidData.Flags = 1 << liquidFlagType;
        }

        float delta = vmapData.liquidInfo->level - z;

        // Get position delta
        if (delta > collisionHeight)
            liquidData.Status = LIQUID_MAP_UNDER_WATER;
        else if (delta > 0.0f)
            liquidData.Status = LIQUID_MAP_IN_WATER;
        else if (delta > -0.1f)
            liquidData.Status = LIQUID_MAP_WATER_WALK;
        else
            liquidData.Status = LIQUID_MAP_ABOVE_WATER;
    }

    if (useGridLiquid)
    {
        if (GridTerrainData* gmap = const_cast<Map*>(this)->GetGridTerrainData(x, y))
        {
            LiquidData const& map_data = gmap->GetLiquidData(x, y, z, collisionHeight, ReqLiquidType);
            // Not override LIQUID_MAP_ABOVE_WATER with LIQUID_MAP_NO_WATER:
            if (map_data.Status != LIQUID_MAP_NO_WATER && (map_data.Level > vmapData.floorZ))
            {
                // hardcoded in client like this
                uint32 liquidEntry = map_data.Entry;
                if (GetId() == MAP_OUTLAND && liquidEntry == 2)
                    liquidEntry = 15;

                liquidData = map_data;
                liquidData.Entry = liquidEntry;
            }
        }
    }

   return liquidData;
}

void Map::GetFullTerrainStatusForPosition(uint32 phaseMask, float x, float y, float z, float collisionHeight, PositionFullTerrainStatus& data, Optional<uint8> reqLiquidType)
{
    GridTerrainData* gmap = GetGridTerrainData(x, y);

    VMAP::AreaAndLiquidData vmapData;
    VMAP::AreaAndLiquidData dynData;
    VMAP::AreaAndLiquidData* wmoData = nullptr;
    _mapCollisionData.GetStaticTree().GetAreaAndLiquidData(x, y, z, reqLiquidType, vmapData);
    _mapCollisionData.GetDynamicTree().GetAreaAndLiquidData(x, y, z, phaseMask, reqLiquidType, dynData);

    uint32 gridAreaId = 0;
    float gridMapHeight = INVALID_HEIGHT;
    if (gmap)
    {
        gridAreaId = gmap->getArea(x, y);
        gridMapHeight = gmap->getHeight(x, y);
    }

    bool useGridLiquid = true;

    // floor is the height we are closer to (but only if above)
    data.floorZ = VMAP_INVALID_HEIGHT;
    if (gridMapHeight > INVALID_HEIGHT && G3D::fuzzyGe(z, gridMapHeight - GROUND_HEIGHT_TOLERANCE))
        data.floorZ = gridMapHeight;

    if (vmapData.floorZ > VMAP_INVALID_HEIGHT && G3D::fuzzyGe(z, vmapData.floorZ - GROUND_HEIGHT_TOLERANCE) &&
        (G3D::fuzzyLt(z, gridMapHeight - GROUND_HEIGHT_TOLERANCE) || vmapData.floorZ > gridMapHeight))
    {
        data.floorZ = vmapData.floorZ;
        wmoData = &vmapData;
    }

    // NOTE: Objects will not detect a case when a wmo providing area/liquid despawns from under them
    // but this is fine as these kind of objects are not meant to be spawned and despawned a lot
    // example: Lich King platform
    if (dynData.floorZ > VMAP_INVALID_HEIGHT && G3D::fuzzyGe(z, dynData.floorZ - GROUND_HEIGHT_TOLERANCE) &&
        (G3D::fuzzyLt(z, gridMapHeight - GROUND_HEIGHT_TOLERANCE) || dynData.floorZ > gridMapHeight) &&
        (G3D::fuzzyLt(z, vmapData.floorZ - GROUND_HEIGHT_TOLERANCE) || dynData.floorZ > vmapData.floorZ))
    {
        data.floorZ = dynData.floorZ;
        wmoData = &dynData;
    }

    if (wmoData)
    {
        if (wmoData->areaInfo)
        {
            // wmo found
            WMOAreaTableEntry const* wmoEntry = GetWMOAreaTableEntryByTripple(wmoData->areaInfo->rootId, wmoData->areaInfo->adtId, wmoData->areaInfo->groupId);
            data.outdoors = (wmoData->areaInfo->mogpFlags & 0x8) != 0;
            if (wmoEntry)
            {
                data.areaId = wmoEntry->areaId;
                if (wmoEntry->Flags & 4)
                    data.outdoors = true;
                else if (wmoEntry->Flags & 2)
                    data.outdoors = false;
            }

            if (!data.areaId)
                data.areaId = gridAreaId;

            useGridLiquid = !IsInWMOInterior(wmoData->areaInfo->mogpFlags);
        }
    }
    else
    {
        data.outdoors = true;
        data.areaId = gridAreaId;
        if (AreaTableEntry const* areaEntry = sAreaTableStore.LookupEntry(data.areaId))
            data.outdoors = (areaEntry->flags & (AREA_FLAG_INSIDE | AREA_FLAG_OUTSIDE)) != AREA_FLAG_INSIDE;
    }

    if (!data.areaId)
        data.areaId = i_mapEntry->linked_zone;

    AreaTableEntry const* areaEntry = sAreaTableStore.LookupEntry(data.areaId);

    // liquid processing
    if (wmoData && wmoData->liquidInfo && wmoData->liquidInfo->level > wmoData->floorZ)
    {
        uint32 liquidType = wmoData->liquidInfo->type;
        if (GetId() == MAP_OUTLAND && liquidType == 2) // gotta love blizzard hacks
            liquidType = 15;

        uint32 liquidFlagType = 0;
        if (LiquidTypeEntry const* liquidData = sLiquidTypeStore.LookupEntry(liquidType))
            liquidFlagType = liquidData->Type;

        if (liquidType && liquidType < 21 && areaEntry)
        {
            uint32 overrideLiquid = areaEntry->LiquidTypeOverride[liquidFlagType];
            if (!overrideLiquid && areaEntry->zone)
            {
                AreaTableEntry const* zoneEntry = sAreaTableStore.LookupEntry(areaEntry->zone);
                if (zoneEntry)
                    overrideLiquid = zoneEntry->LiquidTypeOverride[liquidFlagType];
            }

            if (LiquidTypeEntry const* overrideData = sLiquidTypeStore.LookupEntry(overrideLiquid))
            {
                liquidType = overrideLiquid;
                liquidFlagType = overrideData->Type;
            }
        }

        data.liquidInfo.Level = wmoData->liquidInfo->level;
        data.liquidInfo.DepthLevel = wmoData->floorZ;
        data.liquidInfo.Entry = liquidType;
        data.liquidInfo.Flags = 1 << liquidFlagType;

        // Get position delta
        float delta = wmoData->liquidInfo->level - z;

        if (delta > collisionHeight)
            data.liquidInfo.Status = LIQUID_MAP_UNDER_WATER;
        else if (delta > 0.0f)
            data.liquidInfo.Status = LIQUID_MAP_IN_WATER;
        else if (delta > -0.1f)
            data.liquidInfo.Status = LIQUID_MAP_WATER_WALK;
        else
            data.liquidInfo.Status = LIQUID_MAP_ABOVE_WATER;
    }

    // look up liquid data from grid map
    if (gmap && useGridLiquid)
    {
        LiquidData const& gridLiquidData = gmap->GetLiquidData(x, y, z, collisionHeight, reqLiquidType);
        if (gridLiquidData.Status != LIQUID_MAP_NO_WATER && (!wmoData || gridLiquidData.Level > wmoData->floorZ))
        {
            uint32 liquidEntry = gridLiquidData.Entry;
            if (GetId() == MAP_OUTLAND && liquidEntry == 2)
                liquidEntry = 15;

            data.liquidInfo = gridLiquidData;
            data.liquidInfo.Entry = liquidEntry;
        }
    }
}

float Map::GetWaterLevel(float x, float y) const
{
    if (GridTerrainData* gmap = const_cast<Map*>(this)->GetGridTerrainData(x, y))
        return gmap->getLiquidLevel(x, y);

    return INVALID_HEIGHT;
}

bool Map::isInLineOfSight(float x1, float y1, float z1, float x2, float y2, float z2, uint32 phasemask, LineOfSightChecks checks, VMAP::ModelIgnoreFlags ignoreFlags) const
{
    if (!sWorld->getBoolConfig(CONFIG_VMAP_BLIZZLIKE_PVP_LOS))
    {
        if (IsBattlegroundOrArena())
        {
            ignoreFlags = VMAP::ModelIgnoreFlags::Nothing;
        }
    }

    if (!sWorld->getBoolConfig(CONFIG_VMAP_BLIZZLIKE_LOS_OPEN_WORLD))
    {
        if (IsWorldMap())
        {
            ignoreFlags = VMAP::ModelIgnoreFlags::Nothing;
        }
    }

    if ((checks & LINEOFSIGHT_CHECK_VMAP) && !_mapCollisionData.GetStaticTree().isInLineOfSight(x1, y1, z1, x2, y2, z2, ignoreFlags))
    {
        return false;
    }

    if (sWorld->getBoolConfig(CONFIG_CHECK_GOBJECT_LOS) && (checks & LINEOFSIGHT_CHECK_GOBJECT_ALL))
    {
        ignoreFlags = VMAP::ModelIgnoreFlags::Nothing;
        if (!(checks & LINEOFSIGHT_CHECK_GOBJECT_M2))
        {
            ignoreFlags = VMAP::ModelIgnoreFlags::M2;
        }

        if (!_mapCollisionData.GetDynamicTree().isInLineOfSight(x1, y1, z1, x2, y2, z2, phasemask, ignoreFlags))
        {
            return false;
        }
    }

    return true;
}

float Map::GetHeight(uint32 phasemask, float x, float y, float z, bool vmap/*=true*/, float maxSearchDist /*= DEFAULT_HEIGHT_SEARCH*/) const
{
    float h1, h2;
    h1 = GetHeight(x, y, z, vmap, maxSearchDist);
    h2 = _mapCollisionData.GetDynamicTree().getHeight(x, y, z, maxSearchDist, phasemask);
    return std::max<float>(h1, h2);
}

bool Map::IsInWater(uint32 phaseMask, float x, float y, float pZ, float collisionHeight) const
{
    LiquidData const& liquidData = const_cast<Map*>(this)->GetLiquidData(phaseMask, x, y, pZ, collisionHeight, {});
    return (liquidData.Status & MAP_LIQUID_STATUS_SWIMMING) != 0;
}

bool Map::IsUnderWater(uint32 phaseMask, float x, float y, float z, float collisionHeight) const
{
    LiquidData const& liquidData = const_cast<Map*>(this)->GetLiquidData(phaseMask, x, y, z, collisionHeight, MAP_LIQUID_TYPE_WATER | MAP_LIQUID_TYPE_OCEAN);
    return liquidData.Status == LIQUID_MAP_UNDER_WATER;
}

bool Map::HasEnoughWater(WorldObject const* searcher, float x, float y, float z) const
{
    LiquidData const& liquidData = const_cast<Map*>(this)->GetLiquidData(
        searcher->GetPhaseMask(), x, y, z, searcher->GetCollisionHeight(), MAP_ALL_LIQUIDS);

    if ((liquidData.Status & MAP_LIQUID_STATUS_SWIMMING) == 0)
        return false;

    float minHeightInWater = searcher->GetMinHeightInWater();
    return liquidData.Level > INVALID_HEIGHT &&
           liquidData.Level > liquidData.DepthLevel &&
           liquidData.Level - liquidData.DepthLevel >= minHeightInWater;
}

char const* Map::GetMapName() const
{
    return i_mapEntry ? i_mapEntry->name[sWorld->GetDefaultDbcLocale()] : "UNNAMEDMAP\x0";
}

void Map::SendInitSelf(Player* player)
{
    LOG_DEBUG("maps", "Creating player data for himself {}", player->GetGUID().ToString());

    WorldPacket packet;
    UpdateData data;

    // attach to player data current transport data
    if (Transport* transport = player->GetTransport())
        transport->BuildCreateUpdateBlockForPlayer(&data, player);

    // build data for self presence in world at own client (one time for map)
    player->BuildCreateUpdateBlockForPlayer(&data, player);

    // build and send self update packet before sending to player his own auras
    data.BuildPacket(packet);
    player->SendDirectMessage(&packet);

    // send to player his own auras (this is needed here for timely initialization of some fields on client)
    player->GetAurasForTarget(player, true);

    // clean buffers for further work
    packet.clear();
    data.Clear();

    // build other passengers at transport also (they always visible and marked as visible and will not send at visibility update at add to map
    if (Transport* transport = player->GetTransport())
        for (Transport::PassengerSet::const_iterator itr = transport->GetPassengers().begin(); itr != transport->GetPassengers().end(); ++itr)
            if (player != (*itr) && player->HaveAtClient(*itr))
                (*itr)->BuildCreateUpdateBlockForPlayer(&data, player);

    data.BuildPacket(packet);
    player->SendDirectMessage(&packet);
}

void Map::UpdateExpiredCorpses(uint32 const diff)
{
    _corpseUpdateTimer.Update(diff);
    if (!_corpseUpdateTimer.Passed())
        return;

    RemoveOldCorpses();

    _corpseUpdateTimer.Reset();
}

void Map::SendInitTransports(Player* player)
{
    if (_transports.empty())
        return;

    // Hack to send out transports
    UpdateData transData;
    for (TransportsContainer::const_iterator itr = _transports.begin(); itr != _transports.end(); ++itr)
        if (*itr != player->GetTransport() && (!sToCloud9Sidecar->ClusterModeEnabled() || player->InSamePhase(*itr)))
            (*itr)->BuildCreateUpdateBlockForPlayer(&transData, player);

    if (!transData.HasData())
        return;

    WorldPacket packet;
    transData.BuildPacket(packet);
    player->SendDirectMessage(&packet);
}

void Map::SendRemoveTransports(Player* player)
{
    if (_transports.empty())
        return;

    // Hack to send out transports
    UpdateData transData;
    for (TransportsContainer::const_iterator itr = _transports.begin(); itr != _transports.end(); ++itr)
        if (*itr != player->GetTransport())
            (*itr)->BuildOutOfRangeUpdateBlock(&transData);

    if (!transData.HasData())
        return;

    WorldPacket packet;
    transData.BuildPacket(packet);
    player->SendDirectMessage(&packet);
}

void Map::SendObjectUpdates()
{
    UpdateDataMapType update_players;

    // BuildUpdate adds nothing (the object's update flag is still set), so the loop ends after about the objects
    // present at entry; a runaway here (a corrupted set, an object re-adding itself) grows update_players until
    // memory is exhausted minutes later, so it is stopped with a usable crash report instead
    size_t processed = 0;
    size_t limit = 0;
    while (true)
    {
        Object* obj = nullptr;
        {
            std::lock_guard<Acore::SpinLock> guard(_updateObjectsLock);
            if (_updateObjects.empty())
                break;

            if (!limit)
                limit = _updateObjects.size() * 2 + 10000;

            obj = *_updateObjects.begin();
            _updateObjects.erase(_updateObjects.begin());
        }

        ASSERT(obj->IsInWorld());
        ASSERT(++processed <= limit, "Map::SendObjectUpdates runaway on map %u: %zu objects processed, last %s",
            GetId(), processed, obj->GetGUID().ToString().c_str());
        obj->BuildUpdate(update_players);
    }

    WorldPacket packet;                                     // here we allocate a std::vector with a size of 0x10000
    for (UpdateDataMapType::iterator iter = update_players.begin(); iter != update_players.end(); ++iter)
    {
        if (!sScriptMgr->CanSendObjectUpdatesToPlayer(this, iter->first))
        {
            iter->second.Clear();
            continue;
        }

        iter->second.BuildPacket(packet);
        iter->first->SendDirectMessage(&packet);
        packet.clear();                                     // clean the string
    }
}

uint32 Map::ApplyDynamicModeRespawnScaling(WorldObject const* obj, uint32 respawnDelay) const
{
    ASSERT(obj->GetMap() == this);

    float rate = sWorld->getFloatConfig(obj->IsGameObject() ? CONFIG_RESPAWN_DYNAMICRATE_GAMEOBJECT : CONFIG_RESPAWN_DYNAMICRATE_CREATURE);

    if (rate == 1.0f)
        return respawnDelay;

    // No instanced maps (dungeons, battlegrounds, arenas etc.)
    if (obj->GetMap()->Instanceable())
        return respawnDelay;

    if (Creature const* creature = obj->ToCreature())
    {
        // Temporary spawns (no DB spawn id, e.g. summons / battlefield-spawned
        // creatures such as Wintergrasp turrets) are not part of the respawn system.
        if (!creature->GetSpawnId())
            return respawnDelay;

        // No quest givers or world bosses
        if (creature->IsQuestGiver() || creature->isWorldBoss()
            || (creature->GetCreatureTemplate()->rank == CREATURE_ELITE_RARE)
            || (creature->GetCreatureTemplate()->rank == CREATURE_ELITE_RAREELITE))
            return respawnDelay;
    }
    // Temporary gameobjects (no DB spawn id) are likewise excluded.
    else if (GameObject const* go = obj->ToGameObject())
    {
        if (!go->GetSpawnId())
            return respawnDelay;
    }

    uint32 const playerCount = GetPlayerCountInZone(obj->GetZoneId());
    if (!playerCount)
        return respawnDelay;
    double const adjustFactor =  rate / playerCount;
    if (adjustFactor >= 1.0) // nothing to do here
        return respawnDelay;
    uint32 const timeMinimum = sWorld->getIntConfig(obj->IsGameObject() ? CONFIG_RESPAWN_DYNAMICMINIMUM_GAMEOBJECT : CONFIG_RESPAWN_DYNAMICMINIMUM_CREATURE);
    if (respawnDelay <= timeMinimum)
        return respawnDelay;

    return std::max<uint32>(std::ceil(respawnDelay * adjustFactor), timeMinimum);
}

void Map::DelayedUpdate(const uint32 t_diff)
{
    for (_transportsUpdateIter = _transports.begin(); _transportsUpdateIter != _transports.end();)
    {
        Transport* transport = *_transportsUpdateIter;
        ++_transportsUpdateIter;

        if (!transport->IsInWorld())
            continue;

        transport->DelayedUpdate(t_diff);
    }

    RemoveAllObjectsInRemoveList();
}

void Map::AddObjectToRemoveList(WorldObject* obj)
{
    ASSERT(obj->GetMapId() == GetId() && obj->GetInstanceId() == GetInstanceId());

    obj->CleanupsBeforeDelete(false);                            // remove or simplify at least cross referenced links

    if (MapWorkerScratch* scratch = GetPassScratch())
        scratch->removeList.push_back(obj);
    else
        i_objectsToRemove.insert(obj);
    //LOG_DEBUG("maps", "Object ({}) added to removing list.", obj->GetGUID().ToString());
}

void Map::RemoveAllObjectsInRemoveList()
{
    while (!i_objectsToRemove.empty())
    {
        std::unordered_set<WorldObject*>::iterator itr = i_objectsToRemove.begin();
        WorldObject* obj = *itr;
        i_objectsToRemove.erase(itr);

        switch (obj->GetTypeId())
        {
            case TYPEID_CORPSE:
                {
                    Corpse* corpse = ObjectAccessor::GetCorpse(*obj, obj->GetGUID());
                    if (!corpse)
                        LOG_ERROR("maps", "Tried to delete corpse/bones {} that is not in map.", obj->GetGUID().ToString());
                    else
                        RemoveFromMap(corpse, true);
                    break;
                }
            case TYPEID_DYNAMICOBJECT:
                RemoveFromMap((DynamicObject*)obj, true);
                break;
            case TYPEID_GAMEOBJECT:
                if (Transport* transport = obj->ToGameObject()->ToTransport())
                    RemoveFromMap(transport, true);
                else
                    RemoveFromMap(obj->ToGameObject(), true);
                break;
            case TYPEID_UNIT:
                // in case triggered sequence some spell can continue casting after prev CleanupsBeforeDelete call
                // make sure that like sources auras/etc removed before destructor start
                obj->ToCreature()->CleanupsBeforeDelete();
                RemoveFromMap(obj->ToCreature(), true);
                break;
            default:
                LOG_ERROR("maps", "Non-grid object (TypeId: {}) is in grid object remove list, ignored.", obj->GetTypeId());
                break;
        }
    }
}

uint32 Map::GetPlayersCountExceptGMs(bool aliveOnly /*= false*/) const
{
    uint32 count = 0;
    for (auto const& ref : m_mapRefMgr)
        if (Player* player = ref.GetSource())
            if (!player->IsGameMaster() && (!aliveOnly || (player->IsAlive() && !player->HasSpiritOfRedemptionAura())))
                ++count;
    return count;
}

void Map::StartPlayersRedirectKickTimer()
{
    for (MapRefMgr::iterator itr = m_mapRefMgr.begin(); itr != m_mapRefMgr.end(); ++itr)
        itr->GetSource()->SendSystemMessage("Preparing to enter parallel dimension... One minute!\nAccelerate transfer: Teleport or type \"/ready\" in chat.");

    _redirectKickTimer.Reset(60 * SECOND * IN_MILLISECONDS);
    _lastAnnounceRedirectKickTimer.Reset(55 * SECOND * IN_MILLISECONDS);

    _lastAnnounceRedirectKickTimer.Update(1);

}

void Map::StopPlayersRedirectKickTimer()
{
    _redirectKickTimer.Reset(0);
    _lastAnnounceRedirectKickTimer.Reset(0);
}

void Map::UpdatePlayersRedirectKickEvent(uint32 diff)
{
    if (_redirectKickTimer.Passed())
        return;

    _redirectKickTimer.Update(diff);

    if (_redirectKickTimer.Passed())
    {
        auto emptyPacket = WorldPacket();
        for (MapRefMgr::iterator itr = m_mapRefMgr.begin(); itr != m_mapRefMgr.end(); ++itr)
            itr->GetSource()->GetSession()->HandleTC9PrepareForRedirect(emptyPacket);

        return;
    }

    if (_lastAnnounceRedirectKickTimer.Passed())
        return;

    _lastAnnounceRedirectKickTimer.Update(diff);

    if (_lastAnnounceRedirectKickTimer.Passed())
        for (MapRefMgr::iterator itr = m_mapRefMgr.begin(); itr != m_mapRefMgr.end(); ++itr)
            itr->GetSource()->SendSystemMessage("Dimensional shift incoming! Prepare to transition in 5 seconds...");
}

void Map::SendToPlayers(WorldPacket const* data) const
{
    for (MapRefMgr::const_iterator itr = m_mapRefMgr.begin(); itr != m_mapRefMgr.end(); ++itr)
        itr->GetSource()->SendDirectMessage(data);
}

template bool Map::AddToMap(Corpse*, bool);
template bool Map::AddToMap(Creature*, bool);
template bool Map::AddToMap(GameObject*, bool);
template bool Map::AddToMap(DynamicObject*, bool);

template void Map::RemoveFromMap(Corpse*, bool);
template void Map::RemoveFromMap(Creature*, bool);
template void Map::RemoveFromMap(GameObject*, bool);
template void Map::RemoveFromMap(DynamicObject*, bool);

/* ******* Dungeon Instance Maps ******* */

InstanceMap::InstanceMap(uint32 id, uint32 InstanceId, uint8 SpawnMode, Map* _parent)
    : Map(id, InstanceId, SpawnMode, _parent),
      m_resetAfterUnload(false), m_unloadWhenEmpty(false),
      instance_data(nullptr), i_script_id(0)
{
    //lets initialize visibility distance for dungeons
    InstanceMap::InitVisibilityDistance();

    // the timer is started by default, and stopped when the first player joins
    // this make sure it gets unloaded if for some reason no player joins
    m_unloadTimer = std::max(sWorld->getIntConfig(CONFIG_INSTANCE_UNLOAD_DELAY), (uint32)MIN_UNLOAD_DELAY);

    // pussywizard:
    if (IsRaid())
        if (time_t resetTime = sInstanceSaveMgr->GetResetTimeFor(id, Difficulty(SpawnMode)))
            if (time_t extendedResetTime = sInstanceSaveMgr->GetExtendedResetTimeFor(id, Difficulty(SpawnMode)))
                _instanceResetPeriod = extendedResetTime - resetTime;
}

InstanceMap::~InstanceMap()
{
    delete instance_data;
    instance_data = nullptr;
    sInstanceSaveMgr->DeleteInstanceSaveIfNeeded(GetInstanceId(), true);
}

void InstanceMap::InitVisibilityDistance()
{
    //init visibility distance for instances
    m_VisibleDistance = World::GetMaxVisibleDistanceInInstances();

    // pussywizard: this CAN NOT exceed MAX_VISIBILITY_DISTANCE
    switch (GetId())
    {
        case 429: // Dire Maul
        case 550: // The Eye
        case 578: // The Nexus: The Oculus
            m_VisibleDistance = 175.0f;
            break;
        case 649: // Trial of the Crusader
        case 650: // Trial of the Champion
        case 595: // Culling of Startholme
        case 658: // Pit of Saron
            m_VisibleDistance = 150.0f;
            break;
        case 615: // Obsidian Sanctum
        case 616: // Eye of Eternity
        case 603: // Ulduar
        case 668: // Halls of Reflection
        case 631: // Icecrown Citadel
        case 724: // Ruby Sanctum
            m_VisibleDistance = 200.0f;
            break;
        case 531: // Ahn'Qiraj Temple
            m_VisibleDistance = 300.0f;
            break;
    }
}

/*
    Do map specific checks to see if the player can enter
*/
Map::EnterState InstanceMap::CannotEnter(Player* player, bool loginCheck)
{
    if (!loginCheck && player->GetMapRef().getTarget() == this)
    {
        LOG_ERROR("maps", "InstanceMap::CanEnter - player {} ({}) already in map {}, {}, {}!",
            player->GetName(), player->GetGUID().ToString(), GetId(), GetInstanceId(), GetSpawnMode());

        return CANNOT_ENTER_ALREADY_IN_MAP;
    }

    // allow GM's to enter
    if (player->IsGameMaster())
        return Map::CannotEnter(player, loginCheck);

    // cannot enter if the instance is full (player cap), GMs don't count
    uint32 maxPlayers = GetMaxPlayers();
    if (GetPlayersCountExceptGMs() >= (loginCheck ? maxPlayers + 1 : maxPlayers))
    {
        LOG_DEBUG("maps", "MAP: Instance '{}' of map '{}' cannot have more than '{}' players. Player '{}' rejected", GetInstanceId(), GetMapName(), maxPlayers, player->GetName());
        player->SendTransferAborted(GetId(), TRANSFER_ABORT_MAX_PLAYERS);
        return CANNOT_ENTER_MAX_PLAYERS;
    }

    // cannot enter while an encounter is in progress on raids
    bool checkProgress = (IsRaid() || GetId() == 668 /*HoR*/);
    if (checkProgress && GetInstanceScript() && GetInstanceScript()->IsEncounterInProgress())
    {
        player->SendTransferAborted(GetId(), TRANSFER_ABORT_ZONE_IN_COMBAT);
        return CANNOT_ENTER_ZONE_IN_COMBAT;
    }

    // xinef: dont allow LFG Group to enter other instance that is selected
    if (Group* group = player->GetGroup())
        if (group->isLFGGroup())
            if (!sLFGMgr->inLfgDungeonMap(group->GetGUID(), GetId(), GetDifficulty()))
            {
                player->SendTransferAborted(GetId(), TRANSFER_ABORT_MAP_NOT_ALLOWED);
                return CANNOT_ENTER_UNSPECIFIED_REASON;
            }

    // cannot enter if instance is in use by another party/soloer that have a permanent save in the same instance id
    PlayerList const& playerList = GetPlayers();
    if (!playerList.IsEmpty())
        for (PlayerList::const_iterator i = playerList.begin(); i != playerList.end(); ++i)
            if (Player* iPlayer = i->GetSource())
            {
                if (iPlayer == player) // login case, player already added to map
                    continue;
                if (iPlayer->IsGameMaster()) // bypass GMs
                    continue;
                if (!player->GetGroup()) // player has not group and there is someone inside, deny entry
                {
                    player->SendTransferAborted(GetId(), TRANSFER_ABORT_MAX_PLAYERS);
                    return CANNOT_ENTER_INSTANCE_BIND_MISMATCH;
                }
                // player inside instance has no group or his groups is different to entering player's one, deny entry
                if (!iPlayer->GetGroup() || iPlayer->GetGroup() != player->GetGroup())
                {
                    player->SendTransferAborted(GetId(), TRANSFER_ABORT_MAX_PLAYERS);
                    return CANNOT_ENTER_INSTANCE_BIND_MISMATCH;
                }
                break;
            }

    return Map::CannotEnter(player, loginCheck);
}

/*
    Do map specific checks and add the player to the map if successful.
*/
bool InstanceMap::AddPlayerToMap(Player* player)
{
    if (m_resetAfterUnload) // this instance has been reset, it's not meant to be used anymore
        return false;

    if (IsDungeon())
    {
        Group* group = player->GetGroup();

        // get an instance save for the map
        InstanceSave* mapSave = sInstanceSaveMgr->GetInstanceSave(GetInstanceId());
        if (!mapSave)
        {
            LOG_ERROR("maps", "InstanceMap::Add: InstanceSave does not exist for map {} spawnmode {} with instance id {}", GetId(), GetSpawnMode(), GetInstanceId());
            return false;
        }

        // check for existing instance binds
        InstancePlayerBind* playerBind = sInstanceSaveMgr->PlayerGetBoundInstance(player->GetGUID(), GetId(), Difficulty(GetSpawnMode()));
        if (playerBind && playerBind->perm)
        {
            if (playerBind->save != mapSave)
            {
                LOG_ERROR("maps", "InstanceMap::Add: player {} ({}) is permanently bound to instance {}, {}, {}, {} but he is being put into instance {}, {}, {}, {}",
                    player->GetName(), player->GetGUID().ToString(), playerBind->save->GetMapId(), playerBind->save->GetInstanceId(), playerBind->save->GetDifficulty(),
                    playerBind->save->CanReset(), mapSave->GetMapId(), mapSave->GetInstanceId(), mapSave->GetDifficulty(), mapSave->CanReset());
                return false;
            }
        }
        else if (player->GetSession()->PlayerLoading() && playerBind && playerBind->save != mapSave)
        {
            // Prevent "Convert to Raid" exploit to reset instances
            return false;
        }
        else
        {
            playerBind = sInstanceSaveMgr->PlayerBindToInstance(player->GetGUID(), mapSave, false, player);
            // pussywizard: bind lider also if not yet bound
            if (Group* g = player->GetGroup())
                if (g->GetLeaderGUID() != player->GetGUID())
                    if (!sInstanceSaveMgr->PlayerGetBoundInstance(g->GetLeaderGUID(), mapSave->GetMapId(), mapSave->GetDifficulty()))
                    {
                        sInstanceSaveMgr->PlayerCreateBoundInstancesMaps(g->GetLeaderGUID());
                        sInstanceSaveMgr->PlayerBindToInstance(g->GetLeaderGUID(), mapSave, false, ObjectAccessor::FindConnectedPlayer(g->GetLeaderGUID()));
                    }
        }

        // increase current instances (hourly limit)
        // xinef: specific instances are still limited
        if (!group || !group->isLFGGroup() || !group->IsLfgRandomInstance())
            player->AddInstanceEnterTime(GetInstanceId(), GameTime::GetGameTime().count());

        if (!playerBind->perm && !mapSave->CanReset() && group && !group->isLFGGroup() && !group->IsLfgRandomInstance())
        {
            WorldPacket data(SMSG_INSTANCE_LOCK_WARNING_QUERY, 9);
            data << uint32(60000);
            data << uint32(instance_data ? instance_data->GetCompletedEncounterMask() : 0);
            data << uint8(0);
            player->SendDirectMessage(&data);
            player->SetPendingBind(mapSave->GetInstanceId(), 60000);
        }
    }

    // initialize unload state
    m_unloadTimer = 0;
    m_resetAfterUnload = false;
    m_unloadWhenEmpty = false;

    // this will acquire the same mutex so it cannot be in the previous block
    Map::AddPlayerToMap(player);

    if (instance_data)
        instance_data->OnPlayerEnter(player);

    return true;
}

void InstanceMap::Update(const uint32 t_diff, const uint32 s_diff, bool /*thread*/)
{
    Map::Update(t_diff, s_diff);

    if (t_diff)
        if (instance_data)
            instance_data->Update(t_diff);
}

void InstanceMap::RemovePlayerFromMap(Player* player, bool remove)
{
    if (instance_data)
        instance_data->OnPlayerLeave(player);
    // pussywizard: moved m_unloadTimer to InstanceMap::AfterPlayerUnlinkFromMap(), in this function if 2 players run out at the same time the instance won't close
    //if (!m_unloadTimer && m_mapRefMgr.getSize() == 1)
    //    m_unloadTimer = m_unloadWhenEmpty ? MIN_UNLOAD_DELAY : std::max(sWorld->getIntConfig(CONFIG_INSTANCE_UNLOAD_DELAY), (uint32)MIN_UNLOAD_DELAY);
    Map::RemovePlayerFromMap(player, remove);

    // If remove == true - player already deleted.
    if (!remove)
        player->SetPendingBind(0, 0);
}

void InstanceMap::AfterPlayerUnlinkFromMap()
{
    if (!m_unloadTimer && !HavePlayers())
        m_unloadTimer = m_unloadWhenEmpty ? MIN_UNLOAD_DELAY : std::max(sWorld->getIntConfig(CONFIG_INSTANCE_UNLOAD_DELAY), (uint32)MIN_UNLOAD_DELAY);
    Map::AfterPlayerUnlinkFromMap();
}

void InstanceMap::CreateInstanceScript(bool load, std::string data, uint32 completedEncounterMask)
{
    if (instance_data)
    {
        return;
    }

    bool isOtherAI = false;

    sScriptMgr->OnBeforeCreateInstanceScript(this, &instance_data, load, data, completedEncounterMask);

    if (instance_data)
        isOtherAI = true;

    // if ALE AI was fetched succesfully we should not call CreateInstanceData nor set the unused scriptID
    if (!isOtherAI)
    {
        InstanceTemplate const* mInstance = sObjectMgr->GetInstanceTemplate(GetId());
        if (mInstance)
        {
            i_script_id = mInstance->ScriptId;
            instance_data = sScriptMgr->CreateInstanceScript(this);
        }
    }

    if (!instance_data)
        return;

    // use mangos behavior if we are dealing with ALE AI
    // initialize should then be called only if load is false
    if (!isOtherAI || !load)
    {
        instance_data->Initialize();
    }

    if (load)
    {
        instance_data->SetCompletedEncountersMask(completedEncounterMask, false);
        if (data != "")
            instance_data->Load(data.c_str());
    }

    instance_data->LoadInstanceSavedGameobjectStateData();
}

/*
    Returns true if there are no players in the instance
*/
bool InstanceMap::Reset(uint8 method, GuidList* globalResetSkipList)
{
    if (method == INSTANCE_RESET_GLOBAL)
    {
        // pussywizard: teleport out immediately
        for (MapRefMgr::iterator itr = m_mapRefMgr.begin(); itr != m_mapRefMgr.end(); ++itr)
        {
            // teleport players that are no longer bound (can be still bound if extended id)
            if (!globalResetSkipList || std::find(globalResetSkipList->begin(), globalResetSkipList->end(), itr->GetSource()->GetGUID()) == globalResetSkipList->end())
                itr->GetSource()->RepopAtGraveyard();
        }

        // reset map only if noone is bound
        if (!globalResetSkipList || globalResetSkipList->empty())
        {
            // pussywizard: setting both m_unloadWhenEmpty and m_unloadTimer intended, in case RepopAtGraveyard failed
            if (HavePlayers())
                m_unloadWhenEmpty = true;
            m_unloadTimer = MIN_UNLOAD_DELAY;
            m_resetAfterUnload = true;
        }

        return m_mapRefMgr.IsEmpty();
    }

    if (HavePlayers())
    {
        if (method == INSTANCE_RESET_ALL || method == INSTANCE_RESET_CHANGE_DIFFICULTY)
        {
            for (MapRefMgr::iterator itr = m_mapRefMgr.begin(); itr != m_mapRefMgr.end(); ++itr)
                itr->GetSource()->SendResetFailedNotify(GetId());
        }
    }
    else
    {
        m_unloadTimer = MIN_UNLOAD_DELAY;
        m_resetAfterUnload = true;
    }

    return m_mapRefMgr.IsEmpty();
}

std::string const& InstanceMap::GetScriptName() const
{
    return sObjectMgr->GetScriptName(i_script_id);
}

void InstanceMap::PermBindAllPlayers()
{
    if (!IsDungeon())
        return;

    InstanceSave* save = sInstanceSaveMgr->GetInstanceSave(GetInstanceId());
    if (!save)
    {
        LOG_ERROR("maps", "Cannot bind players because no instance save is available for instance map (Name: {}, Entry: {}, InstanceId: {})!", GetMapName(), GetId(), GetInstanceId());
        return;
    }

    Player* player;
    Group* group;
    // group members outside the instance group don't get bound
    for (MapRefMgr::iterator itr = m_mapRefMgr.begin(); itr != m_mapRefMgr.end(); ++itr)
    {
        player = itr->GetSource();
        group = player->GetGroup();

        // players inside an instance cannot be bound to other instances
        // some players may already be permanently bound, in this case nothing happens
        InstancePlayerBind* bind = sInstanceSaveMgr->PlayerGetBoundInstance(player->GetGUID(), save->GetMapId(), save->GetDifficulty());

        if (!bind || !bind->perm)
        {
            WorldPacket data(SMSG_INSTANCE_SAVE_CREATED, 4);
            data << uint32(0);
            player->SendDirectMessage(&data);
            sInstanceSaveMgr->PlayerBindToInstance(player->GetGUID(), save, true, player);
        }

        // Xinef: Difficulty change prevention
        if (group)
            group->SetDifficultyChangePrevention(DIFFICULTY_PREVENTION_CHANGE_BOSS_KILLED);
    }
}

void InstanceMap::UnloadAll()
{
    ASSERT(!HavePlayers());

    if (m_resetAfterUnload)
    {
        DeleteRespawnTimes();
        DeleteCorpseData();
    }

    Map::UnloadAll();
}

void InstanceMap::SendResetWarnings(uint32 timeLeft) const
{
    for (MapRefMgr::const_iterator itr = m_mapRefMgr.begin(); itr != m_mapRefMgr.end(); ++itr)
        itr->GetSource()->SendInstanceResetWarning(GetId(), itr->GetSource()->GetDifficulty(IsRaid()), timeLeft, false);
}

MapDifficulty const* Map::GetMapDifficulty() const
{
    return GetMapDifficultyData(GetId(), GetDifficulty());
}

uint32 InstanceMap::GetMaxPlayers() const
{
    MapDifficulty const* mapDiff = GetMapDifficulty();
    if (mapDiff && mapDiff->maxPlayers)
        return mapDiff->maxPlayers;

    return GetEntry()->maxPlayers;
}

uint32 InstanceMap::GetMaxResetDelay() const
{
    MapDifficulty const* mapDiff = GetMapDifficulty();
    return mapDiff ? mapDiff->resetTime : 0;
}

/* ******* Battleground Instance Maps ******* */

BattlegroundMap::BattlegroundMap(uint32 id, uint32 InstanceId, Map* _parent, uint8 spawnMode)
    : Map(id, InstanceId, spawnMode, _parent), m_bg(nullptr)
{
    //lets initialize visibility distance for BG/Arenas
    BattlegroundMap::InitVisibilityDistance();
}

BattlegroundMap::~BattlegroundMap()
{
    if (m_bg)
    {
        //unlink to prevent crash, always unlink all pointer reference before destruction
        m_bg->SetBgMap(nullptr);
        m_bg = nullptr;
    }
}

void BattlegroundMap::InitVisibilityDistance()
{
    //init visibility distance for BG/Arenas
    m_VisibleDistance = World::GetMaxVisibleDistanceInBGArenas();

    if (IsBattleArena()) // pussywizard: start with 30yd visibility range on arenas to ensure players can't get informations about the opponents in any way
        m_VisibleDistance = 30.0f;
}

Map::EnterState BattlegroundMap::CannotEnter(Player* player, bool loginCheck)
{
    if (!loginCheck && player->GetMapRef().getTarget() == this)
    {
        LOG_ERROR("maps", "BGMap::CanEnter - player {} is already in map!", player->GetGUID().ToString());
        ABORT();
        return CANNOT_ENTER_ALREADY_IN_MAP;
    }

    if (player->GetBattlegroundId() != GetInstanceId())
        return CANNOT_ENTER_INSTANCE_BIND_MISMATCH;

    // pussywizard: no need to check player limit here, invitations are limited by Battleground::GetFreeSlotsForTeam

    return Map::CannotEnter(player, loginCheck);
}

bool BattlegroundMap::AddPlayerToMap(Player* player)
{
    player->m_InstanceValid = true;
    if (IsBattleArena())
        player->CastSpell(player, 100102, true);
    return Map::AddPlayerToMap(player);
}

void BattlegroundMap::RemovePlayerFromMap(Player* player, bool remove)
{
    if (Battleground* bg = GetBG())
    {
        bg->RemovePlayerAtLeave(player);
        if (IsBattleArena())
            bg->RemoveSpectator(player);
    }
    if (IsBattleArena())
        player->RemoveAura(100102);
    Map::RemovePlayerFromMap(player, remove);
}

void BattlegroundMap::SetUnload()
{
    m_unloadTimer = MIN_UNLOAD_DELAY;
}

void BattlegroundMap::RemoveAllPlayers()
{
    if (HavePlayers())
        for (MapRefMgr::iterator itr = m_mapRefMgr.begin(); itr != m_mapRefMgr.end(); ++itr)
            if (Player* player = itr->GetSource())
                if (!player->IsBeingTeleportedFar())
                    player->TeleportTo(player->GetEntryPoint());
}

std::unique_lock<std::shared_mutex> Map::LockObjectsStoreForWrite() const
{
    std::unique_lock<std::shared_mutex> guard(_objectsStoreLock, std::defer_lock);
    if (InColourPass())
        guard.lock();

    return guard;
}

std::shared_lock<std::shared_mutex> Map::LockObjectsStoreForRead() const
{
    std::shared_lock<std::shared_mutex> guard(_objectsStoreLock, std::defer_lock);
    if (InColourPass())
        guard.lock();

    return guard;
}

Corpse* Map::GetCorpse(ObjectGuid const& guid)
{
    auto guard = LockObjectsStoreForRead();
    return _objectsStore.Find<Corpse>(guid);
}

Creature* Map::GetCreature(ObjectGuid const& guid)
{
    auto guard = LockObjectsStoreForRead();
    return _objectsStore.Find<Creature>(guid);
}

GameObject* Map::GetGameObject(ObjectGuid const& guid)
{
    auto guard = LockObjectsStoreForRead();
    return _objectsStore.Find<GameObject>(guid);
}

Pet* Map::GetPet(ObjectGuid const& guid)
{
    auto guard = LockObjectsStoreForRead();
    return dynamic_cast<Pet*>(_objectsStore.Find<Creature>(guid));
}

Transport* Map::GetTransport(ObjectGuid const& guid)
{
    if (guid.GetHigh() != HighGuid::Mo_Transport && guid.GetHigh() != HighGuid::Transport)
        return nullptr;

    GameObject* go = GetGameObject(guid);
    return go ? go->ToTransport() : nullptr;
}

DynamicObject* Map::GetDynamicObject(ObjectGuid const& guid)
{
    auto guard = LockObjectsStoreForRead();
    return _objectsStore.Find<DynamicObject>(guid);
}

void Map::UpdateIteratorBack(Player* player)
{
    if (m_mapRefIter == player->GetMapRef())
        m_mapRefIter = m_mapRefIter->nocheck_prev();
}

void Map::SaveCreatureRespawnTime(ObjectGuid::LowType spawnId, time_t& respawnTime)
{
    if (!respawnTime)
    {
        // Delete only
        RemoveCreatureRespawnTime(spawnId);
        return;
    }

    time_t now = GameTime::GetGameTime().count();
    if (GetInstanceResetPeriod() > 0 && respawnTime - now + 5 >= GetInstanceResetPeriod())
        respawnTime = now + YEAR;

    {
        std::lock_guard<std::mutex> guard(_respawnLock);

        // Remove old queue entry if updating an existing respawn time
        auto itr = _creatureRespawnTimes.find(spawnId);
        if (itr != _creatureRespawnTimes.end())
            _respawnQueue.erase({itr->second, SPAWN_TYPE_CREATURE, spawnId});

        _creatureRespawnTimes[spawnId] = respawnTime;
        _respawnQueue.insert({respawnTime, SPAWN_TYPE_CREATURE, spawnId});
    }

    CharacterDatabasePreparedStatement* stmt = CharacterDatabase.GetPreparedStatement(CHAR_REP_CREATURE_RESPAWN);
    stmt->SetData(0, spawnId);
    stmt->SetData(1, uint32(respawnTime));
    stmt->SetData(2, GetId());
    stmt->SetData(3, GetInstanceId());
    CharacterDatabase.Execute(stmt);
}

void Map::RemoveCreatureRespawnTime(ObjectGuid::LowType spawnId)
{
    {
        std::lock_guard<std::mutex> guard(_respawnLock);
        auto itr = _creatureRespawnTimes.find(spawnId);
        if (itr != _creatureRespawnTimes.end())
        {
            _respawnQueue.erase({itr->second, SPAWN_TYPE_CREATURE, spawnId});
            _creatureRespawnTimes.erase(itr);
        }
    }

    CharacterDatabasePreparedStatement* stmt = CharacterDatabase.GetPreparedStatement(CHAR_DEL_CREATURE_RESPAWN);
    stmt->SetData(0, spawnId);
    stmt->SetData(1, GetId());
    stmt->SetData(2, GetInstanceId());
    CharacterDatabase.Execute(stmt);
}

void Map::ForceCreatureRespawn(ObjectGuid::LowType spawnId)
{
    time_t now = GameTime::GetGameTime().count();
    SaveCreatureRespawnTime(spawnId, now);

    std::lock_guard<std::mutex> guard(_respawnLock);
    _forcedCreatureRespawns.insert(spawnId);
}

void Map::SaveGORespawnTime(ObjectGuid::LowType spawnId, time_t& respawnTime)
{
    if (!respawnTime)
    {
        // Delete only
        RemoveGORespawnTime(spawnId);
        return;
    }

    time_t now = GameTime::GetGameTime().count();
    if (GetInstanceResetPeriod() > 0 && respawnTime - now + 5 >= GetInstanceResetPeriod())
        respawnTime = now + YEAR;

    {
        std::lock_guard<std::mutex> guard(_respawnLock);

        // Remove old queue entry if updating an existing respawn time
        auto itr = _goRespawnTimes.find(spawnId);
        if (itr != _goRespawnTimes.end())
            _respawnQueue.erase({itr->second, SPAWN_TYPE_GAMEOBJECT, spawnId});

        _goRespawnTimes[spawnId] = respawnTime;
        _respawnQueue.insert({respawnTime, SPAWN_TYPE_GAMEOBJECT, spawnId});
    }

    CharacterDatabasePreparedStatement* stmt = CharacterDatabase.GetPreparedStatement(CHAR_REP_GO_RESPAWN);
    stmt->SetData(0, spawnId);
    stmt->SetData(1, uint32(respawnTime));
    stmt->SetData(2, GetId());
    stmt->SetData(3, GetInstanceId());
    CharacterDatabase.Execute(stmt);
}

void Map::RemoveGORespawnTime(ObjectGuid::LowType spawnId)
{
    {
        std::lock_guard<std::mutex> guard(_respawnLock);
        auto itr = _goRespawnTimes.find(spawnId);
        if (itr != _goRespawnTimes.end())
        {
            _respawnQueue.erase({itr->second, SPAWN_TYPE_GAMEOBJECT, spawnId});
            _goRespawnTimes.erase(itr);
        }
    }

    CharacterDatabasePreparedStatement* stmt = CharacterDatabase.GetPreparedStatement(CHAR_DEL_GO_RESPAWN);
    stmt->SetData(0, spawnId);
    stmt->SetData(1, GetId());
    stmt->SetData(2, GetInstanceId());
    CharacterDatabase.Execute(stmt);
}

void Map::LoadRespawnTimes()
{
    CharacterDatabasePreparedStatement* stmt = CharacterDatabase.GetPreparedStatement(CHAR_SEL_CREATURE_RESPAWNS);
    stmt->SetData(0, GetId());
    stmt->SetData(1, GetInstanceId());
    if (PreparedQueryResult result = CharacterDatabase.Query(stmt))
    {
        do
        {
            Field* fields = result->Fetch();
            ObjectGuid::LowType lowguid = fields[0].Get<uint32>();
            time_t respawnTime = time_t(fields[1].Get<uint32>());

            _creatureRespawnTimes[lowguid] = respawnTime;
            _respawnQueue.insert({respawnTime, SPAWN_TYPE_CREATURE, lowguid});
        } while (result->NextRow());
    }

    stmt = CharacterDatabase.GetPreparedStatement(CHAR_SEL_GO_RESPAWNS);
    stmt->SetData(0, GetId());
    stmt->SetData(1, GetInstanceId());
    if (PreparedQueryResult result = CharacterDatabase.Query(stmt))
    {
        do
        {
            Field* fields = result->Fetch();
            ObjectGuid::LowType lowguid = fields[0].Get<uint32>();
            time_t respawnTime = time_t(fields[1].Get<uint32>());

            _goRespawnTimes[lowguid] = respawnTime;
            _respawnQueue.insert({respawnTime, SPAWN_TYPE_GAMEOBJECT, lowguid});
        } while (result->NextRow());
    }
}

void Map::DeleteRespawnTimes()
{
    {
        std::lock_guard<std::mutex> guard(_respawnLock);
        _creatureRespawnTimes.clear();
        _goRespawnTimes.clear();
        _respawnQueue.clear();
    }

    DeleteRespawnTimesInDB(GetId(), GetInstanceId());
}

void Map::DeleteRespawnTimesInDB(uint16 mapId, uint32 instanceId)
{
    CharacterDatabasePreparedStatement* stmt = CharacterDatabase.GetPreparedStatement(CHAR_DEL_CREATURE_RESPAWN_BY_INSTANCE);
    stmt->SetData(0, mapId);
    stmt->SetData(1, instanceId);
    CharacterDatabase.Execute(stmt);

    stmt = CharacterDatabase.GetPreparedStatement(CHAR_DEL_GO_RESPAWN_BY_INSTANCE);
    stmt->SetData(0, mapId);
    stmt->SetData(1, instanceId);
    CharacterDatabase.Execute(stmt);
}

bool Map::IsSpawnGroupActive(uint32 groupId) const
{
    SpawnGroupTemplateData const* data = sObjectMgr->GetSpawnGroupData(groupId);
    if (!data)
        return false;

    // System groups are always active
    if (data->flags & SPAWNGROUP_FLAG_SYSTEM)
        return true;

    // Per-map toggled state: XOR with default.
    // MANUAL_SPAWN groups default to inactive; toggling makes them active.
    // Non-MANUAL groups default to active; toggling makes them inactive.
    bool toggled = false;
    {
        std::lock_guard<std::mutex> guard(_respawnLock);
        toggled = _toggledSpawnGroupIds.count(groupId) != 0;
    }
    bool defaultActive = !(data->flags & SPAWNGROUP_FLAG_MANUAL_SPAWN);
    return toggled != defaultActive; // XOR: toggled flips the default
}

bool Map::SpawnGroupSpawn(uint32 groupId, bool ignoreRespawn /*= false*/, bool force /*= false*/)
{
    SpawnGroupTemplateData const* groupData = sObjectMgr->GetSpawnGroupData(groupId);
    if (!groupData || (groupData->flags & SPAWNGROUP_FLAG_SYSTEM))
    {
        LOG_ERROR("maps", "Tried to spawn non-existing (or system) spawn group {}. Blocked.", groupId);
        return false;
    }

    if (groupData->mapId != SPAWNGROUP_MAP_UNSET && groupData->mapId != GetId())
    {
        LOG_ERROR("maps", "Tried to spawn group {} on map {}, but group has map {}. Blocked.",
            groupId, GetId(), groupData->mapId);
        return false;
    }

    // The group's spawns can lie anywhere on the map: from a grid task they are added after the pass
    if (GetPassScratch())
    {
        AtPassEnd([this, groupId, ignoreRespawn, force]() { SpawnGroupSpawn(groupId, ignoreRespawn, force); });
        return true;
    }

    // Mark group as active on this map (toggle to active state)
    {
        std::lock_guard<std::mutex> guard(_respawnLock);
        if (groupData->flags & SPAWNGROUP_FLAG_MANUAL_SPAWN)
            _toggledSpawnGroupIds.insert(groupId);
        else
            _toggledSpawnGroupIds.erase(groupId);
    }

    auto range = sObjectMgr->GetSpawnDataForGroup(groupId);
    for (auto it = range.first; it != range.second; ++it)
    {
        SpawnData const* data = it->second;
        ObjectGuid::LowType spawnId = data->spawnId;

        // Check if there's already an alive instance
        if (!force)
        {
            if (data->type == SPAWN_TYPE_CREATURE)
            {
                bool alive = false;
                {
                    auto guard = LockObjectsStoreForRead();
                    auto bounds = _creatureBySpawnIdStore.equal_range(spawnId);
                    for (auto itr = bounds.first; itr != bounds.second; ++itr)
                        if (itr->second->IsAlive())
                            alive = true;
                }
                if (alive)
                    continue;
            }
            else if (data->type == SPAWN_TYPE_GAMEOBJECT)
            {
                bool spawned = false;
                {
                    auto guard = LockObjectsStoreForRead();
                    spawned = _gameobjectBySpawnIdStore.count(spawnId) != 0;
                }
                if (spawned)
                    continue;
            }
        }

        time_t respawnTime = GetRespawnTime(data->type, spawnId);
        if (respawnTime && respawnTime > GameTime::GetGameTime().count())
        {
            if (!force && !ignoreRespawn)
                continue;
            RemoveRespawnTime(data->type, spawnId);
        }

        // Don't spawn if grid isn't loaded (will be handled in grid loader)
        if (!IsGridLoaded(data->posX, data->posY))
            continue;

        switch (data->type)
        {
            case SPAWN_TYPE_CREATURE:
            {
                Creature* creature = new Creature();
                if (!creature->LoadCreatureFromDB(spawnId, this, true, true))
                    delete creature;
                break;
            }
            case SPAWN_TYPE_GAMEOBJECT:
            {
                GameObject* gameobject = new GameObject();
                if (!gameobject->LoadGameObjectFromDB(spawnId, this, true))
                    delete gameobject;
                break;
            }
            default:
                break;
        }
    }

    return true;
}

bool Map::SpawnGroupDespawn(uint32 groupId, bool deleteRespawnTimes /*= false*/)
{
    SpawnGroupTemplateData const* groupData = sObjectMgr->GetSpawnGroupData(groupId);
    if (!groupData || (groupData->flags & SPAWNGROUP_FLAG_SYSTEM))
    {
        LOG_ERROR("maps", "Tried to despawn non-existing (or system) spawn group {}. Blocked.", groupId);
        return false;
    }

    if (groupData->mapId != SPAWNGROUP_MAP_UNSET && groupData->mapId != GetId())
    {
        LOG_ERROR("maps", "Tried to despawn group {} on map {}, but group has map {}. Blocked.",
            groupId, GetId(), groupData->mapId);
        return false;
    }

    // The group's spawns can lie anywhere on the map: from a grid task they are removed after the pass
    if (GetPassScratch())
    {
        AtPassEnd([this, groupId, deleteRespawnTimes]() { SpawnGroupDespawn(groupId, deleteRespawnTimes); });
        return true;
    }

    // Mark group as inactive on this map (toggle to inactive state)
    {
        std::lock_guard<std::mutex> guard(_respawnLock);
        if (groupData->flags & SPAWNGROUP_FLAG_MANUAL_SPAWN)
            _toggledSpawnGroupIds.erase(groupId);
        else
            _toggledSpawnGroupIds.insert(groupId);
    }

    std::vector<WorldObject*> toUnload;
    auto range = sObjectMgr->GetSpawnDataForGroup(groupId);
    for (auto it = range.first; it != range.second; ++it)
    {
        SpawnData const* data = it->second;
        ObjectGuid::LowType spawnId = data->spawnId;

        if (deleteRespawnTimes)
            RemoveRespawnTime(data->type, spawnId);

        auto guard = LockObjectsStoreForRead();
        switch (data->type)
        {
            case SPAWN_TYPE_CREATURE:
            {
                auto bounds = _creatureBySpawnIdStore.equal_range(spawnId);
                for (auto itr = bounds.first; itr != bounds.second; ++itr)
                    toUnload.emplace_back(itr->second);
                break;
            }
            case SPAWN_TYPE_GAMEOBJECT:
            {
                auto bounds = _gameobjectBySpawnIdStore.equal_range(spawnId);
                for (auto itr = bounds.first; itr != bounds.second; ++itr)
                    toUnload.emplace_back(itr->second);
                break;
            }
            default:
                break;
        }
    }

    for (WorldObject* obj : toUnload)
        obj->AddObjectToRemoveList();

    return true;
}

void Map::ProcessRespawns()
{
    time_t now = GameTime::GetGameTime().count();

    // Process due respawns from the time-ordered queue.
    // Entries are sorted by respawnTime — once we hit a future time, we're done.
    while (!_respawnQueue.empty())
    {
        auto it = _respawnQueue.begin();
        if (it->respawnTime > now)
            break; // nothing else is due this tick

        SpawnObjectType type = it->type;
        ObjectGuid::LowType spawnId = it->spawnId;

        // Remove from queue first — handlers below call Remove*RespawnTime()
        // which also erases from queue, so we must pop before processing.
        _respawnQueue.erase(it);

        if (type == SPAWN_TYPE_CREATURE)
            ProcessCreatureRespawn(spawnId);
        else if (type == SPAWN_TYPE_GAMEOBJECT)
            ProcessGameObjectRespawn(spawnId);
    }
}

void Map::ProcessCreatureRespawn(ObjectGuid::LowType spawnId)
{
    // Consumed by every attempt, or a mark set on a continent would never go away
    bool const forced = _forcedCreatureRespawns.erase(spawnId) != 0;

    // Pool members are handled entirely by the pool system on this map's pool data
    if (uint32 poolId = sPoolMgr->IsPartOfAPool<Creature>(spawnId))
    {
        sPoolMgr->UpdatePool<Creature>(GetPoolData(), poolId, spawnId);
        RemoveCreatureRespawnTime(spawnId);
        return;
    }

    CreatureData const* data = sObjectMgr->GetCreatureData(spawnId);
    if (!data)
    {
        RemoveCreatureRespawnTime(spawnId);
        return;
    }

    // Compat-mode creatures handle their own respawn in-place — don't interfere.
    // Clean up the stale respawn time entry since the legacy system manages these.
    SpawnGroupTemplateData const* groupData = sObjectMgr->GetSpawnGroupData(data->spawnGroupId);
    if (!groupData || (groupData->flags & SPAWNGROUP_FLAG_COMPATIBILITY_MODE))
    {
        RemoveCreatureRespawnTime(spawnId);
        return;
    }

    // Don't respawn if the spawn group is not active
    if (!IsSpawnGroupActive(data->spawnGroupId))
    {
        // Re-queue — will be checked again next ProcessRespawns() tick
        _respawnQueue.insert({GameTime::GetGameTime().count() + 5, SPAWN_TYPE_CREATURE, spawnId});
        return;
    }

    // Skip if grid isn't loaded (will be handled in grid loader)
    if (!IsGridLoaded(data->posX, data->posY))
    {
        _respawnQueue.insert({GameTime::GetGameTime().count() + 5, SPAWN_TYPE_CREATURE, spawnId});
        return;
    }

    // Skip if already alive
    auto bounds = _creatureBySpawnIdStore.equal_range(spawnId);
    for (auto itr = bounds.first; itr != bounds.second; ++itr)
    {
        if (itr->second->IsAlive())
        {
            RemoveCreatureRespawnTime(spawnId);
            return;
        }
    }

    // A spawn whose BossAI bound it to a DONE encounter stays down, as BossAI::CanRespawn keeps
    // compat-mode spawns down. The expired row is kept so a reload still loads the boss dead, and
    // the check repeats like an inactive group's. A forced Respawn() passes, as force does in compat mode.
    if (InstanceMap* instanceMap = ToInstanceMap())
        if (InstanceScript* script = instanceMap->GetInstanceScript())
            if (!forced && script->IsBossSpawnDone(spawnId))
            {
                _respawnQueue.insert({GameTime::GetGameTime().count() + 5, SPAWN_TYPE_CREATURE, spawnId});
                return;
            }

    // Check linked_respawn: don't spawn if the master creature is still dead.
    // This mirrors the check in Creature::Respawn() for compat-mode creatures:
    // hard-reset creatures and forced respawns bypass it (the former despawn on
    // evade and must always come back), and a creature linked to itself never auto-respawns.
    ObjectGuid dbtableHighGuid = ObjectGuid::Create<HighGuid::Unit>(data->id, spawnId);
    time_t linkedRespawntime = GetLinkedRespawnTime(dbtableHighGuid);
    CreatureTemplate const* cInfo = sObjectMgr->GetCreatureTemplate(data->id);
    if (linkedRespawntime && !forced && !(cInfo && cInfo->HasFlagsExtra(CREATURE_FLAG_EXTRA_HARD_RESET)))
    {
        time_t now = GameTime::GetGameTime().count();
        time_t newRespawnTime;
        if (sObjectMgr->GetLinkedRespawnGuid(dbtableHighGuid) == dbtableHighGuid)
            newRespawnTime = now + DAY; // if linking self, never respawn (check delayed to next day)
        else
            newRespawnTime = (now > linkedRespawntime ? now : linkedRespawntime) + urand(5, MINUTE); // master is still dead; re-queue at the master's respawn time + a small offset
        SaveCreatureRespawnTime(spawnId, newRespawnTime);
        return;
    }

    // Remove respawn time BEFORE LoadFromDB, otherwise the creature
    // reads it back and loads as DEAD instead of ALIVE
    RemoveCreatureRespawnTime(spawnId);

    Creature* creature = new Creature();
    if (!creature->LoadCreatureFromDB(spawnId, this, true, true))
        delete creature;
}

void Map::ProcessGameObjectRespawn(ObjectGuid::LowType spawnId)
{
    // Pool members are handled entirely by the pool system on this map's pool data
    if (uint32 poolId = sPoolMgr->IsPartOfAPool<GameObject>(spawnId))
    {
        sPoolMgr->UpdatePool<GameObject>(GetPoolData(), poolId, spawnId);
        RemoveGORespawnTime(spawnId);
        return;
    }

    GameObjectData const* data = sObjectMgr->GetGameObjectData(spawnId);
    if (!data)
    {
        RemoveGORespawnTime(spawnId);
        return;
    }

    // Compat-mode gameobjects handle their own respawn — don't interfere.
    // Clean up the stale respawn time entry since the legacy system manages these.
    SpawnGroupTemplateData const* groupData = sObjectMgr->GetSpawnGroupData(data->spawnGroupId);
    if (!groupData || (groupData->flags & SPAWNGROUP_FLAG_COMPATIBILITY_MODE))
    {
        RemoveGORespawnTime(spawnId);
        return;
    }

    // Don't respawn if the spawn group is not active
    if (!IsSpawnGroupActive(data->spawnGroupId))
    {
        _respawnQueue.insert({GameTime::GetGameTime().count() + 5, SPAWN_TYPE_GAMEOBJECT, spawnId});
        return;
    }

    // Skip if grid isn't loaded (will be handled in grid loader)
    if (!IsGridLoaded(data->posX, data->posY))
    {
        _respawnQueue.insert({GameTime::GetGameTime().count() + 5, SPAWN_TYPE_GAMEOBJECT, spawnId});
        return;
    }

    if (_gameobjectBySpawnIdStore.count(spawnId))
    {
        RemoveGORespawnTime(spawnId);
        return;
    }

    // Remove respawn time BEFORE LoadFromDB, otherwise the GO
    // reads it back and loads as despawned
    RemoveGORespawnTime(spawnId);

    GameObject* gameobject = new GameObject();
    if (!gameobject->LoadGameObjectFromDB(spawnId, this, true))
        delete gameobject;
}

void Map::UpdateEncounterState(EncounterCreditType type, uint32 creditEntry, Unit* source)
{
    Difficulty difficulty_fixed = (IsSharedDifficultyMap(GetId()) ? Difficulty(GetDifficulty() % 2) : GetDifficulty());
    DungeonEncounterList const* encounters;
    // 631 : ICC - 724 : Ruby Sanctum --- For heroic difficulties, for some reason, we don't have an encounter list, so we get the encounter list from normal diff. We shouldn't change difficulty_fixed variable.
    if ((GetId() == 631 || GetId() == 724) && IsHeroic())
    {
        encounters = sObjectMgr->GetDungeonEncounterList(GetId(), !Is25ManRaid() ? RAID_DIFFICULTY_10MAN_NORMAL : RAID_DIFFICULTY_25MAN_NORMAL);
    }
    else
    {
        encounters = sObjectMgr->GetDungeonEncounterList(GetId(), difficulty_fixed);
    }

    if (!encounters)
    {
        return;
    }

    uint32 dungeonId = 0;
    bool updated = false;

    for (DungeonEncounterList::const_iterator itr = encounters->begin(); itr != encounters->end(); ++itr)
    {
        DungeonEncounter const* encounter = *itr;
        if (encounter->creditType == type && encounter->creditEntry == creditEntry)
        {
            if (source)
                if (InstanceScript* instanceScript = source->GetInstanceScript())
                {
                    uint32 prevMask = instanceScript->GetCompletedEncounterMask();
                    instanceScript->SetCompletedEncountersMask((1 << encounter->dbcEntry->encounterIndex) | instanceScript->GetCompletedEncounterMask(), true);
                    if (prevMask != instanceScript->GetCompletedEncounterMask())
                        updated = true;
                }

            if (encounter->lastEncounterDungeon)
            {
                dungeonId = encounter->lastEncounterDungeon;
                break;
            }
        }
    }

    // pussywizard:
    LogEncounterFinished(type, creditEntry);

    sScriptMgr->OnAfterUpdateEncounterState(this, type, creditEntry, source, difficulty_fixed, encounters, dungeonId, updated);

    if (dungeonId)
    {
        Map::PlayerList const& players = GetPlayers();
        for (Map::PlayerList::const_iterator i = players.begin(); i != players.end(); ++i)
        {
            if (Player* player = i->GetSource())
                if (Group* grp = player->GetGroup())
                    if (grp->isLFGGroup())
                    {
                        sLFGMgr->FinishDungeon(grp->GetGUID(), dungeonId, this);
                        return;
                    }
        }
    }
}

void Map::LogEncounterFinished(EncounterCreditType type, uint32 creditEntry)
{
    if (!IsRaid() || !GetEntry() || GetEntry()->Expansion() < 2) // only for wotlk raids, because logs take up tons of mysql memory
        return;
    InstanceMap* map = ToInstanceMap();
    if (!map)
        return;
    std::string playersInfo;
    char buffer[16384], buffer2[255];
    Map::PlayerList const& pl = map->GetPlayers();
    for (Map::PlayerList::const_iterator itr = pl.begin(); itr != pl.end(); ++itr)
        if (Player* p = itr->GetSource())
        {
            std::string auraStr;
            Unit::AuraApplicationMap const& a = p->GetAppliedAuras();
            for (auto iterator = a.begin(); iterator != a.end(); ++iterator)
            {
                snprintf(buffer2, 255, "%u(%u) ", iterator->first, iterator->second->GetEffectMask());
                auraStr += buffer2;
            }

            snprintf(buffer, 16384, "%s (%s, acc: %u, ip: %s, guild: %u), xyz: (%.1f, %.1f, %.1f), auras: %s\n",
                p->GetName().c_str(), p->GetGUID().ToString().c_str(), p->GetSession()->GetAccountId(), p->GetSession()->GetRemoteAddress().c_str(), p->GetGuildId(), p->GetPositionX(), p->GetPositionY(), p->GetPositionZ(), auraStr.c_str());
            playersInfo += buffer;
        }
    CleanStringForMysqlQuery(playersInfo);
    CharacterDatabase.Execute("INSERT INTO log_encounter VALUES(NOW(), {}, {}, {}, {}, '{}')", GetId(), (uint32)GetDifficulty(), type, creditEntry, playersInfo);
}

bool Map::AllTransportsEmpty() const
{
    for (TransportsContainer::const_iterator itr = _transports.begin(); itr != _transports.end(); ++itr)
        if (!(*itr)->GetPassengers().empty())
            return false;

    return true;
}

void Map::AllTransportsRemovePassengers()
{
    for (TransportsContainer::const_iterator itr = _transports.begin(); itr != _transports.end(); ++itr)
        while (!(*itr)->GetPassengers().empty())
            (*itr)->RemovePassenger(*((*itr)->GetPassengers().begin()), true);
}

time_t Map::GetLinkedRespawnTime(ObjectGuid guid) const
{
    ObjectGuid linkedGuid = sObjectMgr->GetLinkedRespawnGuid(guid);
    switch (linkedGuid.GetHigh())
    {
        case HighGuid::Unit:
            return GetCreatureRespawnTime(linkedGuid.GetCounter());
        case HighGuid::GameObject:
            return GetGORespawnTime(linkedGuid.GetCounter());
        default:
            break;
    }

    return time_t(0);
}

void Map::AddCorpse(Corpse* corpse)
{
    corpse->SetMap(this);

    GridCoord const gridCoord = Acore::ComputeGridCoord(corpse->GetPositionX(), corpse->GetPositionY());
    std::lock_guard<std::mutex> guard(_corpseLock);
    _corpsesByGrid[gridCoord.GetId()].insert(corpse);
    if (corpse->GetType() != CORPSE_BONES)
        _corpsesByPlayer[corpse->GetOwnerGUID()] = corpse;
    else
        _corpseBones.insert(corpse);
}

void Map::RemoveCorpse(Corpse* corpse)
{
    ASSERT(corpse);
    GridCoord const gridCoord = Acore::ComputeGridCoord(corpse->GetPositionX(), corpse->GetPositionY());

    corpse->DestroyForVisiblePlayers();
    if (corpse->IsInGrid())
        RemoveFromMap(corpse, false);
    else
    {
        corpse->RemoveFromWorld();
        corpse->ResetMap();
    }

    std::lock_guard<std::mutex> guard(_corpseLock);
    _corpsesByGrid[gridCoord.GetId()].erase(corpse);
    if (corpse->GetType() != CORPSE_BONES)
        _corpsesByPlayer.erase(corpse->GetOwnerGUID());
    else
        _corpseBones.erase(corpse);
}

Corpse* Map::ConvertCorpseToBones(ObjectGuid const& ownerGuid, bool insignia /*= false*/)
{
    Corpse* corpse = GetCorpseByPlayer(ownerGuid);
    if (!corpse)
        return nullptr;

    // From a grid task, a corpse the task does not own is converted in the end of the pass; the
    // caller sees no bones then
    if (GetPassScratch() && !Acore::MapThreading::IsPositionWritable(corpse->GetPositionX(), corpse->GetPositionY()))
    {
        AtPassEnd([this, ownerGuid, insignia]() { ConvertCorpseToBones(ownerGuid, insignia); });
        return nullptr;
    }

    RemoveCorpse(corpse);

    // remove corpse from DB
    CharacterDatabaseTransaction trans = CharacterDatabase.BeginTransaction();
    corpse->DeleteFromDB(trans);
    CharacterDatabase.CommitTransaction(trans);

    Corpse* bones = NULL;

    // create the bones only if the map and the grid is loaded at the corpse's location
    // ignore bones creating option in case insignia
    if ((insignia ||
        (IsBattlegroundOrArena() ? sWorld->getBoolConfig(CONFIG_DEATH_BONES_BG_OR_ARENA) : sWorld->getBoolConfig(CONFIG_DEATH_BONES_WORLD))) &&
        IsGridLoaded(corpse->GetPositionX(), corpse->GetPositionY()))
    {
        // Create bones, don't change Corpse
        bones = new Corpse();
        bones->Create(corpse->GetGUID().GetCounter());

        for (uint8 i = OBJECT_FIELD_TYPE + 1; i < CORPSE_END; ++i)                    // don't overwrite guid and object type
            bones->SetUInt32Value(i, corpse->GetUInt32Value(i));

        bones->SetCellCoord(corpse->GetCellCoord());
        bones->Relocate(corpse->GetPositionX(), corpse->GetPositionY(), corpse->GetPositionZ(), corpse->GetOrientation());
        bones->SetPhaseMask(corpse->GetPhaseMask(), false);

        bones->SetUInt32Value(CORPSE_FIELD_FLAGS, CORPSE_FLAG_UNK2 | CORPSE_FLAG_BONES);
        bones->SetGuidValue(CORPSE_FIELD_OWNER, corpse->GetOwnerGUID());

        for (uint8 i = 0; i < EQUIPMENT_SLOT_END; ++i)
            if (corpse->GetUInt32Value(CORPSE_FIELD_ITEM + i))
                bones->SetUInt32Value(CORPSE_FIELD_ITEM + i, 0);

        AddCorpse(bones);

        bones->UpdatePositionData();

        // add bones in grid store if grid loaded where corpse placed
        AddToMap(bones);
    }

    // all references to the corpse should be removed at this point
    DeleteCorpse(corpse);

    return bones;
}

void Map::DeleteCorpse(Corpse* corpse)
{
    if (MapWorkerScratch* scratch = GetPassScratch())
    {
        scratch->corpsesToDelete.push_back(corpse);
        return;
    }

    ForgetRemovedThisTick(corpse);
    Acore::MapThreading::DeferDelete(corpse, this);
}

void Map::RemoveOldCorpses()
{
    time_t now = GameTime::GetGameTime().count();

    std::vector<ObjectGuid> corpses;
    {
        std::lock_guard<std::mutex> guard(_corpseLock);
        corpses.reserve(_corpsesByPlayer.size());

        for (auto const& p : _corpsesByPlayer)
            if (p.second->IsExpired(now))
                corpses.push_back(p.first);
    }

    for (ObjectGuid const& ownerGuid : corpses)
        ConvertCorpseToBones(ownerGuid);

    std::vector<Corpse*> expiredBones;
    {
        std::lock_guard<std::mutex> guard(_corpseLock);
        for (Corpse* bones : _corpseBones)
            if (bones->IsExpired(now))
                expiredBones.push_back(bones);
    }

    for (Corpse* bones : expiredBones)
    {
        RemoveCorpse(bones);
        DeleteCorpse(bones);
    }
}

void Map::ScheduleCreatureRespawn(ObjectGuid creatureGuid, Milliseconds respawnTimer, Position pos)
{
    if (GetPassScratch())
    {
        AtPassEnd([this, creatureGuid, respawnTimer, pos]()
        {
            ScheduleCreatureRespawn(creatureGuid, respawnTimer, pos);
        });
        return;
    }

    Events.AddEventAtOffset([this, creatureGuid, pos]()
    {
        if (Creature* creature = GetCreature(creatureGuid))
            creature->Respawn();
        else
            SummonCreature(creatureGuid.GetEntry(), pos);
    }, respawnTimer);
}

/// Send a packet to all players (or players selected team) in the zone (except self if mentioned)
bool Map::SendZoneMessage(uint32 zone, WorldPacket const* packet, WorldSession const* self, TeamId teamId) const
{
    bool foundPlayerToSend = false;

    for (MapReference const& ref : GetPlayers())
    {
        Player* player = ref.GetSource();
        if (player->IsInWorld() &&
            player->GetZoneId() == zone &&
            player->GetSession() != self &&
            (teamId == TEAM_NEUTRAL || player->GetTeamId() == teamId))
        {
            player->SendDirectMessage(packet);
            foundPlayerToSend = true;
        }
    }

    return foundPlayerToSend;
}

/// Send a System Message to all players in the zone (except self if mentioned)
void Map::SendZoneText(uint32 zoneId, char const* text, WorldSession const* self, TeamId teamId) const
{
    WorldPacket data;
    ChatHandler::BuildChatPacket(data, CHAT_MSG_SYSTEM, LANG_UNIVERSAL, nullptr, nullptr, text);
    SendZoneMessage(zoneId, &data, self, teamId);
}

void Map::SendZoneDynamicInfo(uint32 zoneId, Player* player) const
{
    std::lock_guard<std::recursive_mutex> guard(_zoneDynamicInfoLock);
    ZoneDynamicInfoMap::const_iterator itr = _zoneDynamicInfo.find(zoneId);
    if (itr == _zoneDynamicInfo.end())
        return;

    if (uint32 music = itr->second.MusicId)
        player->SendDirectMessage(WorldPackets::Misc::PlayMusic(music).Write());

    SendZoneWeather(itr->second, player);

    if (uint32 overrideLight = itr->second.OverrideLightId)
    {
        WorldPacket data(SMSG_OVERRIDE_LIGHT, 4 + 4 + 4);
        data << uint32(_defaultLight);
        data << uint32(overrideLight);
        data << uint32(itr->second.LightFadeInTime);
        player->SendDirectMessage(&data);
    }
}

void Map::SendZoneWeather(uint32 zoneId, Player* player) const
{
    std::lock_guard<std::recursive_mutex> guard(_zoneDynamicInfoLock);
    ZoneDynamicInfoMap::const_iterator itr = _zoneDynamicInfo.find(zoneId);
    if (itr == _zoneDynamicInfo.end())
        return;

    SendZoneWeather(itr->second, player);
}

void Map::SendZoneWeather(ZoneDynamicInfo const& zoneDynamicInfo, Player* player) const
{
    if (WeatherState weatherId = zoneDynamicInfo.WeatherId)
    {
        WorldPackets::Misc::Weather weather(weatherId, zoneDynamicInfo.WeatherGrade);
        player->SendDirectMessage(weather.Write());
    }
    else if (zoneDynamicInfo.DefaultWeather)
        zoneDynamicInfo.DefaultWeather->SendWeatherUpdateToPlayer(player);
    else
        Weather::SendFineWeatherUpdateToPlayer(player);
}

void Map::UpdateWeather(uint32 const diff)
{
    _weatherUpdateTimer.Update(diff);
    if (!_weatherUpdateTimer.Passed())
        return;

    std::lock_guard<std::recursive_mutex> guard(_zoneDynamicInfoLock);
    for (auto&& zoneInfo : _zoneDynamicInfo)
        if (zoneInfo.second.DefaultWeather && !zoneInfo.second.DefaultWeather->Update(_weatherUpdateTimer.GetInterval()))
            zoneInfo.second.DefaultWeather.reset();

    _weatherUpdateTimer.Reset();
}

void Map::PlayDirectSoundToMap(uint32 soundId, uint32 zoneId)
{
    Map::PlayerList const& players = GetPlayers();
    if (!players.IsEmpty())
    {
        WorldPacket data(SMSG_PLAY_SOUND, 4);
        data << uint32(soundId);

        for (Map::PlayerList::const_iterator itr = players.begin(); itr != players.end(); ++itr)
            if (Player* player = itr->GetSource())
                if (!zoneId || player->GetZoneId() == zoneId)
                    player->SendDirectMessage(&data);
    }
}

void Map::SetZoneMusic(uint32 zoneId, uint32 musicId)
{
    {
        std::lock_guard<std::recursive_mutex> guard(_zoneDynamicInfoLock);
        _zoneDynamicInfo[zoneId].MusicId = musicId;
    }

    WorldPackets::Misc::PlayMusic playMusic(musicId);
    SendZoneMessage(zoneId, WorldPackets::Misc::PlayMusic(musicId).Write());
}

Weather* Map::GetOrGenerateZoneDefaultWeather(uint32 zoneId)
{
    WeatherData const* weatherData = WeatherMgr::GetWeatherData(zoneId);
    if (!weatherData)
        return nullptr;

    std::lock_guard<std::recursive_mutex> guard(_zoneDynamicInfoLock);
    ZoneDynamicInfo& info = _zoneDynamicInfo[zoneId];

    if (!info.DefaultWeather)
    {
        info.DefaultWeather = std::make_unique<Weather>(this, zoneId, weatherData);
        info.DefaultWeather->ReGenerate();
        // The zone broadcast reads every player on the map and refreshes their cached zone, which a grid task may
        // not do to players outside its area; the caller sends the weather to its own player meanwhile.
        AtPassEnd([this, zoneId]()
        {
            std::lock_guard<std::recursive_mutex> passEndGuard(_zoneDynamicInfoLock);
            auto const itr = _zoneDynamicInfo.find(zoneId);
            if (itr != _zoneDynamicInfo.end() && itr->second.DefaultWeather)
                itr->second.DefaultWeather->UpdateWeather();
        });
    }

    return info.DefaultWeather.get();
}

void Map::SetZoneWeather(uint32 zoneId, WeatherState weatherId, float weatherGrade)
{
    {
        std::lock_guard<std::recursive_mutex> guard(_zoneDynamicInfoLock);
        ZoneDynamicInfo& info = _zoneDynamicInfo[zoneId];
        info.WeatherId = weatherId;
        info.WeatherGrade = weatherGrade;
    }

    SendZoneMessage(zoneId, WorldPackets::Misc::Weather(weatherId, weatherGrade).Write());
}

void Map::SetZoneOverrideLight(uint32 zoneId, uint32 lightId, Milliseconds fadeInTime)
{
    {
        std::lock_guard<std::recursive_mutex> guard(_zoneDynamicInfoLock);
        ZoneDynamicInfo& info = _zoneDynamicInfo[zoneId];
        info.OverrideLightId = lightId;
        info.LightFadeInTime = static_cast<uint32>(fadeInTime.count());
    }

    WorldPacket data(SMSG_OVERRIDE_LIGHT, 4 + 4 + 4);
    data << uint32(_defaultLight);
    data << uint32(lightId);
    data << uint32(static_cast<uint32>(fadeInTime.count()));
    SendZoneMessage(zoneId, &data);
}

void Map::DoForAllPlayers(std::function<void(Player*)> exec)
{
    if (Acore::MapThreading::InCheckedPass())
        Acore::MapThreading::CheckAllPlayers("Map::DoForAllPlayers");

    for (auto const& it : GetPlayers())
    {
        if (Player* player = it.GetSource())
        {
            exec(player);
        }
    }
}

/**
 * @brief Check if a given source can reach a specific point following a path
 * and normalize the coords. Use this method for long paths, otherwise use the
 * overloaded method with the start coords when you need to do a quick check on small segments
 *
 */
bool Map::CanReachPositionAndGetValidCoords(WorldObject const* source, PathGenerator *path, float &destX, float &destY, float &destZ, bool failOnCollision, bool failOnSlopes) const
{
    G3D::Vector3 prevPath = path->GetStartPosition();
    for (auto& vector : path->GetPath())
    {
        float x = vector.x;
        float y = vector.y;
        float z = vector.z;

        if (!CanReachPositionAndGetValidCoords(source, prevPath.x, prevPath.y, prevPath.z, x, y, z, failOnCollision, failOnSlopes))
        {
            destX = x;
            destY = y;
            destZ = z;
            return false;
        }

        prevPath = vector;
    }

    destX = prevPath.x;
    destY = prevPath.y;
    destZ = prevPath.z;

    return true;
}

/**
 * @brief validate the new destination and set reachable coords
 * Check if a given unit can reach a specific point on a segment
 * and set the correct dest coords
 * NOTE: use this method with small segments.
 *
 * @param failOnCollision if true, the methods will return false when a collision occurs
 * @param failOnSlopes if true, the methods will return false when a non walkable slope is found
 *
 * @return true if the destination is valid, false otherwise
 *
 **/

bool Map::CanReachPositionAndGetValidCoords(WorldObject const* source, float& destX, float& destY, float& destZ, bool failOnCollision, bool failOnSlopes) const
{
    return CanReachPositionAndGetValidCoords(source, source->GetPositionX(), source->GetPositionY(), source->GetPositionZ(), destX, destY, destZ, failOnCollision, failOnSlopes);
}

bool Map::CanReachPositionAndGetValidCoords(WorldObject const* source, float startX, float startY, float startZ, float &destX, float &destY, float &destZ, bool failOnCollision, bool failOnSlopes) const
{
    if (!CheckCollisionAndGetValidCoords(source, startX, startY, startZ, destX, destY, destZ, failOnCollision))
    {
        return false;
    }

    Unit const* unit = source->ToUnit();
    // if it's not an unit (Object) then we do not have to continue
    // with walkable checks
    if (!unit)
    {
        return true;
    }

    /*
     * Walkable checks
     */
    bool isWaterNext = HasEnoughWater(unit, destX, destY, destZ);
    Creature const* creature = unit->ToCreature();
    bool cannotEnterWater = isWaterNext && (creature && !creature->CanEnterWater());
    bool cannotWalkOrFly = !isWaterNext && !source->ToPlayer() && !unit->CanFly() && (creature && !creature->CanWalk());
    if (cannotEnterWater || cannotWalkOrFly ||
        (failOnSlopes && !PathGenerator::IsWalkableClimb(startX, startY, startZ, destX, destY, destZ, source->GetCollisionHeight())))
    {
        return false;
    }

    return true;
}

/**
 * @brief validate the new destination and set coords
 * Check if a given unit can face collisions in a specific segment
 *
 * @return true if the destination is valid, false otherwise
 *
 **/
bool Map::CheckCollisionAndGetValidCoords(WorldObject const* source, float startX, float startY, float startZ, float &destX, float &destY, float &destZ, bool failOnCollision) const
{
    // Prevent invalid coordinates here, position is unchanged
    if (!Acore::IsValidMapCoord(startX, startY, startZ) || !Acore::IsValidMapCoord(destX, destY, destZ))
    {
        LOG_FATAL("maps", "Map::CheckCollisionAndGetValidCoords invalid coordinates startX: {}, startY: {}, startZ: {}, destX: {}, destY: {}, destZ: {}", startX, startY, startZ, destX, destY, destZ);
        return false;
    }

    bool isWaterNext = IsInWater(source->GetPhaseMask(), destX, destY, destZ, source->GetCollisionHeight());

    PathGenerator path(source);

    // Use a detour raycast to get our first collision point
    path.SetUseRaycast(true);
    bool result = path.CalculatePath(startX, startY, startZ, destX, destY, destZ, false);

    Unit const* unit = source->ToUnit();
    bool notOnGround = path.GetPathType() & PATHFIND_NOT_USING_PATH
        || isWaterNext || (unit && unit->IsFlying());

    // Check for valid path types before we proceed
    if (!result || (!notOnGround && path.GetPathType() & ~(PATHFIND_NORMAL | PATHFIND_SHORTCUT | PATHFIND_INCOMPLETE | PATHFIND_FARFROMPOLY_END)))
    {
        return false;
    }

    G3D::Vector3 endPos = path.GetPath().back();
    destX = endPos.x;
    destY = endPos.y;
    destZ = endPos.z;

    // collision check
    bool collided = false;

    // check static LOS
    float halfHeight = source->GetCollisionHeight() * 0.5f;

    // Unit is not on the ground, check for potential collision via vmaps
    if (notOnGround)
    {
        bool col = _mapCollisionData.GetStaticTree().GetObjectHitPos(startX, startY, startZ + halfHeight,
            destX, destY, destZ + halfHeight,
            destX, destY, destZ, -CONTACT_DISTANCE);

        destZ -= halfHeight;

        // Collided with static LOS object, move back to collision point
        if (col)
        {
            collided = true;
        }
    }

    // check dynamic collision
    bool col = _mapCollisionData.GetDynamicTree().GetObjectHitPos(source->GetPhaseMask(),
        startX, startY, startZ + halfHeight,
        destX, destY, destZ + halfHeight,
        destX, destY, destZ, -CONTACT_DISTANCE);

    destZ -= halfHeight;

    // Collided with a gameobject, move back to collision point
    if (col)
    {
        collided = true;
    }

    float groundZ = VMAP_INVALID_HEIGHT_VALUE;
    source->UpdateAllowedPositionZ(destX, destY, destZ, &groundZ);

    // position has no ground under it (or is too far away)
    if (groundZ <= INVALID_HEIGHT && unit && !unit->CanFly())
    {
        // fall back to gridHeight if any
        float gridHeight = GetGridHeight(destX, destY);
        if (gridHeight > INVALID_HEIGHT)
        {
            destZ = gridHeight + unit->GetHoverHeight();
        }
        else
        {
            return false;
        }
    }

    return !failOnCollision || !collided;
}

void Map::LoadCorpseData()
{
    CharacterDatabasePreparedStatement* stmt = CharacterDatabase.GetPreparedStatement(CHAR_SEL_CORPSES);
    stmt->SetData(0, GetId());
    stmt->SetData(1, GetInstanceId());

    //        0     1     2     3            4      5          6          7       8       9        10     11        12    13          14          15         16
    // SELECT posX, posY, posZ, orientation, mapId, displayId, itemCache, bytes1, bytes2, guildId, flags, dynFlags, time, corpseType, instanceId, phaseMask, guid FROM corpse WHERE mapId = ? AND instanceId = ?
    PreparedQueryResult result = CharacterDatabase.Query(stmt);
    if (!result)
        return;

    do
    {
        Field* fields = result->Fetch();
        CorpseType type = CorpseType(fields[13].Get<uint8>());
        uint32 guid = fields[16].Get<uint32>();
        if (type >= MAX_CORPSE_TYPE || type == CORPSE_BONES)
        {
            LOG_ERROR("maps", "Corpse (guid: {}) have wrong corpse type ({}), not loading.", guid, type);
            continue;
        }

        Corpse* corpse = new Corpse(type);

        if (!corpse->LoadCorpseFromDB(GenerateLowGuid<HighGuid::Corpse>(), fields))
        {
            delete corpse;
            continue;
        }

        AddCorpse(corpse);

        corpse->UpdatePositionData();
    } while (result->NextRow());
}

void Map::DeleteCorpseData()
{
    // DELETE FROM corpse WHERE mapId = ? AND instanceId = ?
    CharacterDatabasePreparedStatement* stmt = CharacterDatabase.GetPreparedStatement(CHAR_DEL_CORPSES_FROM_MAP);
    stmt->SetData(0, GetId());
    stmt->SetData(1, GetInstanceId());
    CharacterDatabase.Execute(stmt);
}

std::string Map::GetDebugInfo() const
{
    std::stringstream sstr;
    sstr << std::boolalpha
        << "Id: " << GetId() << " InstanceId: " << GetInstanceId() << " Difficulty: " << std::to_string(GetDifficulty())
        << " HasPlayers: " << HavePlayers();
    return sstr.str();
}

uint32 Map::GetCreatedGridsCount()
{
    return _mapGridManager.GetCreatedGridsCount();
}

uint32 Map::GetLoadedGridsCount()
{
    return _mapGridManager.GetLoadedGridsCount();
}

uint32 Map::GetCreatedCellsInGridCount(uint16 const x, uint16 const y)
{
    return _mapGridManager.GetCreatedCellsInGridCount(x, y);
}

uint32 Map::GetCreatedCellsInMapCount()
{
    return _mapGridManager.GetCreatedCellsInMapCount();
}

std::string InstanceMap::GetDebugInfo() const
{
    std::stringstream sstr;
    sstr << Map::GetDebugInfo() << "\n"
        << std::boolalpha
        << "ScriptId: " << GetScriptId() << " ScriptName: " << GetScriptName();
    return sstr.str();
}
