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

#include "MapMgr.h"
#include "Chat.h"
#include "DatabaseEnv.h"
#include "GridDefines.h"
#include "GridTerrainLoader.h"
#include "Group.h"
#include "InstanceSaveMgr.h"
#include "LFGMgr.h"
#include "Language.h"
#include "Log.h"
#include "MapInstanced.h"
#include "ObjectAccessor.h"
#include "ObjectMgr.h"
#include "Opcodes.h"
#include "Player.h"
#include "ScriptMgr.h"
#include "StringConvert.h"
#include "TC9Sidecar.h"
#include "Tokenize.h"
#include "Transport.h"
#include "World.h"
#include "WorldPacket.h"
#include <algorithm>
#include <cctype>
#include <thread>

namespace
{
    // Sets a continent's threads: MapUpdate.ThreadsPerMap, or one thread emulating the colour passes
    // (MapUpdate.ThreadsPerMap.Emulate), limited to the continents listed in MapUpdate.ThreadsPerMap.Maps when that
    // list is set. Logs the outcome once per continent, so the startup log says how each map updates, and why.
    void SetThreadsPerMapFor(Map* map, uint32 mapId, char const* mapName)
    {
        uint32 const threads = std::max<uint32>(sWorld->getIntConfig(CONFIG_MAP_THREADS_PER_MAP), 1);
        bool const emulate = sWorld->getBoolConfig(CONFIG_MAP_THREADS_PER_MAP_EMULATE);
        if (threads == 1 && !emulate)
            return;

        std::string_view const listed = sWorld->getStringConfig(CONFIG_MAP_THREADS_PER_MAP_MAPS);
        if (!listed.empty())
        {
            bool found = false;
            for (std::string_view token : Acore::Tokenize(listed, ',', false))
            {
                while (!token.empty() && std::isspace(static_cast<unsigned char>(token.front())))
                    token.remove_prefix(1);
                while (!token.empty() && std::isspace(static_cast<unsigned char>(token.back())))
                    token.remove_suffix(1);

                if (Optional<uint32> id = Acore::StringTo<uint32>(token); id && *id == mapId)
                {
                    found = true;
                    break;
                }
            }

            if (!found)
            {
                LOG_WARN("maps.threading", "Map {} ({}): 1 thread (not listed in MapUpdate.ThreadsPerMap.Maps)", mapId,
                    mapName);
                return;
            }
        }

        if (emulate)
            LOG_WARN("maps.threading", "Map {} ({}): colour passes emulated on 1 thread "
                "(MapUpdate.ThreadsPerMap.Emulate)", mapId, mapName);
        else
            LOG_WARN("maps.threading", "Map {} ({}): {} threads (MapUpdate.ThreadsPerMap)", mapId, mapName, threads);

        map->SetThreadsPerMap(threads, emulate);
    }
}

MapMgr::MapMgr() : _worldThreadId(std::thread::id()), _mapsUpdating(false), _colourPassMaps(false),
    _testMapUpdate(false)
{
    i_timer[3].SetInterval(sWorld->getIntConfig(CONFIG_INTERVAL_MAPUPDATE));
    mapUpdateStep = 0;
    _nextInstanceId = 0;
}

MapMgr::~MapMgr()
{
}

MapMgr* MapMgr::instance()
{
    static MapMgr instance;
    return &instance;
}

void MapMgr::Initialize()
{
    _worldThreadId.store(std::this_thread::get_id(), std::memory_order_release);

    int num_threads(sWorld->getIntConfig(CONFIG_NUMTHREADS));

    // Start mtmaps if needed
    if (num_threads > 0)
        m_updater.activate(num_threads);
}

void MapMgr::InitializeVisibilityDistanceInfo()
{
    for (MapMapType::iterator iter = i_maps.begin(); iter != i_maps.end(); ++iter)
        (*iter).second->InitVisibilityDistance();
}

Map* MapMgr::CreateBaseMap(uint32 id)
{
    Map* map = FindBaseMap(id);

    if (!map)
    {
        std::lock_guard<std::mutex> guard(Lock);

        map = FindBaseMap(id);
        if (!map) // pussywizard: check again after acquiring mutex
        {
            MapEntry const* entry = sMapStore.LookupEntry(id);
            ASSERT(entry);

            if (entry->Instanceable())
                map = new MapInstanced(id);
            else
            {
                map = new Map(id, 0, REGULAR_DIFFICULTY);
                if (entry->IsWorldMap())
                {
                    SetThreadsPerMapFor(map, id, entry->name[0]);
                    if (map->UpdatesInColourPasses())
                        _colourPassMaps.store(true, std::memory_order_relaxed);
                }
            }

            i_maps[id] = map;

            if (!entry->Instanceable())
            {
                map->LoadRespawnTimes();
                map->LoadCorpseData();
            }

            map->OnCreateMap();
        }
    }

    ASSERT(map);
    return map;
}

Map* MapMgr::FindBaseNonInstanceMap(uint32 mapId) const
{
    Map* map = FindBaseMap(mapId);
    if (map && map->Instanceable())
        return nullptr;
    return map;
}

Map* MapMgr::CreateMap(uint32 id, Player* player)
{
    Map* m = CreateBaseMap(id);

    if (m && m->Instanceable())
        m = ((MapInstanced*)m)->CreateInstanceForPlayer(id, player);

    return m;
}

Map* MapMgr::FindMap(uint32 mapid, uint32 instanceId) const
{
    Map* map = FindBaseMap(mapid);
    if (!map)
        return nullptr;

    if (!map->Instanceable())
        return instanceId == 0 ? map : nullptr;

    return ((MapInstanced*)map)->FindInstanceMap(instanceId);
}

Map::EnterState MapMgr::PlayerCannotEnter(uint32 mapid, Player* player, bool loginCheck)
{
    MapEntry const* entry = sMapStore.LookupEntry(mapid);
    if (!entry)
        return Map::CANNOT_ENTER_NO_ENTRY;

    if (!entry->IsDungeon())
        return Map::CAN_ENTER;

    InstanceTemplate const* instance = sObjectMgr->GetInstanceTemplate(mapid);
    if (!instance)
        return Map::CANNOT_ENTER_UNINSTANCED_DUNGEON;

    Difficulty targetDifficulty, requestedDifficulty;
    targetDifficulty = requestedDifficulty = player->GetDifficulty(entry->IsRaid());
    // Get the highest available difficulty if current setting is higher than the instance allows
    MapDifficulty const* mapDiff = GetDownscaledMapDifficultyData(entry->MapID, targetDifficulty);
    if (!mapDiff)
    {
        player->SendTransferAborted(mapid, TRANSFER_ABORT_DIFFICULTY, requestedDifficulty);
        return Map::CANNOT_ENTER_DIFFICULTY_UNAVAILABLE;
    }

    //Bypass checks for GMs
    if (player->IsGameMaster())
        return Map::CAN_ENTER;

    char const* mapName = entry->name[player->GetSession()->GetSessionDbcLocale()];

    if (!sScriptMgr->OnPlayerCanEnterMap(player, entry, instance, mapDiff, loginCheck))
        return Map::CANNOT_ENTER_UNSPECIFIED_REASON;

    Group* group = player->GetGroup();
    if (entry->IsRaid())
    {
        // can only enter in a raid group
        if ((!group || !group->isRaidGroup()) && !sWorld->getBoolConfig(CONFIG_INSTANCE_IGNORE_RAID))
        {
            // probably there must be special opcode, because client has this string constant in GlobalStrings.lua
            /// @todo: this is not a good place to send the message
            player->GetSession()->SendAreaTriggerMessage(LANG_INSTANCE_RAID_GROUP_ONLY, mapName);
            LOG_DEBUG("maps", "MAP: Player '{}' must be in a raid group to enter instance '{}'", player->GetName(), mapName);
            return Map::CANNOT_ENTER_NOT_IN_RAID;
        }
    }

    // xinef: dont allow LFG Group to enter other instance that is selected
    if (group)
        if (group->isLFGGroup())
            if (!sLFGMgr->inLfgDungeonMap(group->GetGUID(), mapid, targetDifficulty))
            {
                player->SendTransferAborted(mapid, TRANSFER_ABORT_MAP_NOT_ALLOWED);
                return Map::CANNOT_ENTER_UNSPECIFIED_REASON;
            }

    if (!player->IsAlive())
    {
        if (player->HasCorpse())
        {
            // let enter in ghost mode in instance that connected to inner instance with corpse
            uint32 corpseMap = player->GetCorpseLocation().GetMapId();
            do
            {
                if (corpseMap == mapid)
                    break;

                InstanceTemplate const* corpseInstance = sObjectMgr->GetInstanceTemplate(corpseMap);
                corpseMap = corpseInstance ? corpseInstance->Parent : 0;
            } while (corpseMap);

            if (!corpseMap)
            {
                WorldPacket data(SMSG_CORPSE_NOT_IN_INSTANCE, 0);
                player->SendDirectMessage(&data);
                LOG_DEBUG("maps", "MAP: Player '{}' does not have a corpse in instance '{}' and cannot enter.", player->GetName(), mapName);
                return Map::CANNOT_ENTER_CORPSE_IN_DIFFERENT_INSTANCE;
            }
            LOG_DEBUG("maps", "MAP: Player '{}' has corpse in instance '{}' and can enter.", player->GetName(), mapName);
        }
        else
        {
            LOG_DEBUG("maps", "Map::PlayerCannotEnter - player '{}' is dead but does not have a corpse!", player->GetName());
            return Map::CANNOT_ENTER_CORPSE_IN_DIFFERENT_INSTANCE;
        }
    }

    // if map exists - check for being full, etc.
    if (!loginCheck) // for login this is done by the calling function
    {
        uint32 destInstId = sInstanceSaveMgr->PlayerGetDestinationInstanceId(player, mapid, targetDifficulty);
        if (destInstId)
            if (Map* boundMap = FindMap(mapid, destInstId))
                if (Map::EnterState denyReason = boundMap->CannotEnter(player, loginCheck))
                    return denyReason;
    }

    // players are only allowed to enter 5 instances per hour
    if (entry->IsNonRaidDungeon() && (!group || !group->isLFGGroup() || !group->IsLfgRandomInstance()))
    {
        uint32 instaceIdToCheck = 0;
        if (InstanceSave* save = sInstanceSaveMgr->PlayerGetInstanceSave(player->GetGUID(), mapid, player->GetDifficulty(entry->IsRaid())))
            instaceIdToCheck = save->GetInstanceId();

        // instaceIdToCheck can be 0 if save not found - means no bind so the instance is new
        if (!player->CheckInstanceCount(instaceIdToCheck))
        {
            player->SendTransferAborted(mapid, TRANSFER_ABORT_TOO_MANY_INSTANCES);
            return Map::CANNOT_ENTER_TOO_MANY_INSTANCES;
        }
    }

    //Other requirements
    return player->Satisfy(sObjectMgr->GetAccessRequirement(mapid, targetDifficulty), mapid, true) ? Map::CAN_ENTER : Map::CANNOT_ENTER_UNSPECIFIED_REASON;
}

void MapMgr::Update(uint32 diff)
{
    // The thread that runs Update is the world thread, also when Initialize ran elsewhere or not at all
    std::thread::id const thisThread = std::this_thread::get_id();
    if (_worldThreadId.load(std::memory_order_relaxed) != thisThread)
        _worldThreadId.store(thisThread, std::memory_order_release);

    for (uint8 i = 0; i < 4; ++i)
        i_timer[i].Update(diff);

    // From before the LFG and map updates are scheduled until after the world drain, so every free of the tick is
    // deferred to a point no thread of the tick can reach. Read once: a continent created during the tick changes
    // nothing until the next one.
    bool const deferFrees = _colourPassMaps.load(std::memory_order_relaxed);
    if (deferFrees)
        MapThreading::BeginMapUpdate();

    // From before the LFG update is scheduled, so LFG work that calls AtTickEnd queues instead of running on its
    // worker thread
    _mapsUpdating.store(true, std::memory_order_release);

    // pussywizard: lfg compatibles update, schedule before maps so it is processed from the very beginning
    //if (mapUpdateStep == 0)
    {
        if (m_updater.activated())
        {
            m_updater.schedule_lfg_update(diff);
        }
        else
        {
            sLFGMgr->Update(diff, 1);
        }
    }

    MapMapType::iterator iter = i_maps.begin();
    for (; iter != i_maps.end(); ++iter)
    {
        bool full = mapUpdateStep < 3 && ((mapUpdateStep == 0 && !iter->second->IsBattlegroundOrArena() && !iter->second->IsDungeon()) || (mapUpdateStep == 1 && iter->second->IsBattlegroundOrArena()) || (mapUpdateStep == 2 && iter->second->IsDungeon()));
        if (m_updater.activated())
            m_updater.schedule_update(*iter->second, uint32(full ? i_timer[mapUpdateStep].GetCurrent() : 0), diff);
        else
            iter->second->Update(uint32(full ? i_timer[mapUpdateStep].GetCurrent() : 0), diff);
    }

    if (m_updater.activated())
        m_updater.wait();

    // Before DelayedUpdate, so objects removed from the world this tick are still allocated
    RunTickEndWork();
    _mapsUpdating.store(false, std::memory_order_release);

    // Map exits before the remove lists, as one thread would have left the map during its update
    RunPendingMapExits();

    if (mapUpdateStep < 3)
    {
        for (iter = i_maps.begin(); iter != i_maps.end(); ++iter)
        {
            bool full = ((mapUpdateStep == 0 && !iter->second->IsBattlegroundOrArena() && !iter->second->IsDungeon()) || (mapUpdateStep == 1 && iter->second->IsBattlegroundOrArena()) || (mapUpdateStep == 2 && iter->second->IsDungeon()));
            if (full)
                iter->second->DelayedUpdate(uint32(i_timer[mapUpdateStep].GetCurrent()));
        }

        i_timer[mapUpdateStep].SetCurrent(0);
        ++mapUpdateStep;
    }

    // After the remove lists: cross-map objects freed this tick
    RunWorldDrain();

    if (deferFrees)
        MapThreading::EndMapUpdate();

    if (mapUpdateStep == 3 && i_timer[3].Passed())
    {
        mapUpdateStep = 0;
        i_timer[3].SetCurrent(0);
    }
}

void MapMgr::DoDelayedMovesAndRemoves()
{
}

void MapMgr::AtTickEnd(std::function<void()> fn)
{
    if (!fn)
        return;

    if (IsWorldThreadBetweenMapUpdates())
    {
        fn();
        return;
    }

    std::lock_guard<std::mutex> guard(_tickEndLock);
    _tickEndWork.push_back(std::move(fn));
}

bool MapMgr::IsWorldThread() const
{
    return std::this_thread::get_id() == _worldThreadId.load(std::memory_order_acquire);
}

bool MapMgr::IsWorldThreadBetweenMapUpdates() const
{
    // _mapsUpdating is written by the world thread only, so the world thread reads it exactly; any other thread
    // gets false whatever it says
    return IsWorldThread() && !_mapsUpdating.load(std::memory_order_acquire);
}

void MapMgr::QueueMapExit(ObjectGuid playerGuid)
{
    std::lock_guard<std::mutex> guard(_mapExitLock);
    _pendingMapExits.push_back(playerGuid);
}

void MapMgr::RunPendingMapExits()
{
    std::vector<ObjectGuid> exits;
    {
        std::lock_guard<std::mutex> guard(_mapExitLock);
        exits.swap(_pendingMapExits);
    }

    for (ObjectGuid const& guid : exits)
    {
        // A player that logged out carried out its exit first; one whose exit a later near teleport cancelled, or
        // that left already, has none
        // mt-check: allow MT031 the player is still on its old map, in the world or not; no map update runs
        if (Player* player = ObjectAccessor::FindConnectedPlayer(guid))
            player->CarryOutPendingMapExit();
    }
}

void MapMgr::LogRunningGridTasks() const
{
    // Maps are added only under Lock by a running tick and never removed; the tick is stuck, so the container
    // is not changing under this read
    for (auto const& [mapId, map] : i_maps)
    {
        if (!map || !map->UpdatesInColourPasses())
            continue;

        std::string const running = map->DescribeRunningGridTasks();
        if (!running.empty())
            LOG_ERROR("maps.threading", "Map {} ({}) grid tasks still running:{}", mapId, map->GetMapName(), running);
    }
}

void MapMgr::SetWorldThreadForTest()
{
    _worldThreadId.store(std::this_thread::get_id(), std::memory_order_release);
}

void MapMgr::SetMapsUpdatingForTest(bool updating)
{
    if (updating)
    {
        if (!_testMapUpdate)
        {
            MapThreading::BeginMapUpdate();
            _testMapUpdate = true;
        }

        _mapsUpdating.store(true, std::memory_order_release);
        return;
    }

    RunTickEndWork();
    _mapsUpdating.store(false, std::memory_order_release);
    RunPendingMapExits();
    RunWorldDrain();

    if (_testMapUpdate)
    {
        MapThreading::EndMapUpdate();
        _testMapUpdate = false;
    }
}

void MapMgr::RetireToWorldDrain(MapThreading::RetiredObject const& retired)
{
    std::lock_guard<std::mutex> guard(_worldDrainLock);
    _worldDrain.Add(retired);
}

void MapMgr::RetireToWorldDrain(MapThreading::RetireList& retired)
{
    std::lock_guard<std::mutex> guard(_worldDrainLock);
    _worldDrain.Append(retired);
}

void MapMgr::RunWorldDrain()
{
    MapThreading::RetireList drain;
    {
        std::lock_guard<std::mutex> guard(_worldDrainLock);
        drain.Swap(_worldDrain);
    }

    drain.UnlinkAll();

    // Every deferred body of the tick has run: objects removed from the world during it are no longer looked up.
    // Only continents fill the index, and they are base maps.
    for (auto const& [mapId, map] : i_maps)
        map->ClearRemovedThisTick();

    // Objects queued while these are unlinked or freed wait for the next tick's drain
    drain.FreeAll();
}

void MapMgr::DrainDeferredFrees()
{
    for (auto const& [mapId, map] : i_maps)
    {
        if (MapInstanced* mapInstanced = map->ToMapInstanced())
            for (auto const& [instanceId, instance] : mapInstanced->GetInstancedMaps())
                instance->FreeRetiredObjects();

        map->FreeRetiredObjects();
    }

    RunWorldDrain();
}

void MapMgr::RunTickEndWork()
{
    std::vector<std::function<void()>> work;
    {
        std::lock_guard<std::mutex> guard(_tickEndLock);
        work.swap(_tickEndWork);
    }

    for (std::function<void()>& fn : work)
        fn();
}

bool MapMgr::ExistMapAndVMap(uint32 mapid, float x, float y)
{
    GridCoord p = Acore::ComputeGridCoord(x, y);
    return GridTerrainLoader::ExistMap(mapid, p.x_coord, p.y_coord) && GridTerrainLoader::ExistVMap(mapid, p.x_coord, p.y_coord);
}

bool MapMgr::IsValidMAP(uint32 mapid, bool startUp)
{
    MapEntry const* mEntry = sMapStore.LookupEntry(mapid);

    if (startUp)
    {
        return mEntry != nullptr;
    }
    else
    {
        return mEntry && (!mEntry->IsDungeon() || sObjectMgr->GetInstanceTemplate(mapid));
    }

    /// @todo: add check for battleground template
}

void MapMgr::UnloadAll()
{
    for (MapMapType::iterator iter = i_maps.begin(); iter != i_maps.end();)
    {
        iter->second->UnloadAll();
        delete iter->second;
        i_maps.erase(iter++);
    }

    if (m_updater.activated())
        m_updater.deactivate();
}

void MapMgr::GetNumInstances(uint32& dungeons, uint32& battlegrounds, uint32& arenas)
{
    for (MapMapType::iterator itr = i_maps.begin(); itr != i_maps.end(); ++itr)
    {
        Map* map = itr->second;
        if (!map->Instanceable())
            continue;
        MapInstanced::InstancedMaps& maps = ((MapInstanced*)map)->GetInstancedMaps();
        for (MapInstanced::InstancedMaps::iterator mitr = maps.begin(); mitr != maps.end(); ++mitr)
        {
            if (mitr->second->IsDungeon()) dungeons++;
            else if (mitr->second->IsBattleground()) battlegrounds++;
            else if (mitr->second->IsBattleArena()) arenas++;
        }
    }
}

void MapMgr::GetNumPlayersInInstances(uint32& dungeons, uint32& battlegrounds, uint32& arenas, uint32& spectators)
{
    for (MapMapType::iterator itr = i_maps.begin(); itr != i_maps.end(); ++itr)
    {
        Map* map = itr->second;
        if (!map->Instanceable())
            continue;
        MapInstanced::InstancedMaps& maps = ((MapInstanced*)map)->GetInstancedMaps();
        for (MapInstanced::InstancedMaps::iterator mitr = maps.begin(); mitr != maps.end(); ++mitr)
        {
            if (mitr->second->IsDungeon()) dungeons += ((InstanceMap*)mitr->second)->GetPlayers().getSize();
            else if (mitr->second->IsBattleground()) battlegrounds += ((InstanceMap*)mitr->second)->GetPlayers().getSize();
            else if (mitr->second->IsBattleArena())
            {
                uint32 spect = 0;
                if (BattlegroundMap* bgmap = mitr->second->ToBattlegroundMap())
                    if (Battleground* bg = bgmap->GetBG())
                        spect = bg->GetSpectators().size();

                arenas += ((InstanceMap*)mitr->second)->GetPlayers().getSize() - spect;
                spectators += spect;
            }
        }
    }
}

void MapMgr::InitInstanceIds()
{
    _nextInstanceId = 1;

    QueryResult result = CharacterDatabase.Query("SELECT MAX(id) FROM instance");
    if (result)
    {
        uint32 maxId = (*result)[0].Get<uint32>();
        _instanceIds.resize(maxId + 1);
    }
}

void MapMgr::RegisterInstanceId(uint32 instanceId)
{
    // Allocation was done in InitInstanceIds()
    _instanceIds[instanceId] = true;

    // Instances are pulled in ascending order from db and _nextInstanceId is initialized with 1,
    // so if the instance id is used, increment
    if (_nextInstanceId == instanceId)
        ++_nextInstanceId;
}

uint32 MapMgr::GenerateInstanceId()
{
    if (sToCloud9Sidecar->ClusterModeEnabled())
        return sToCloud9Sidecar->GenerateInstanceGuid();

    uint32 newInstanceId = _nextInstanceId;

    // find the lowest available id starting from the current _nextInstanceId
    while (_nextInstanceId < 0xFFFFFFFF && ++_nextInstanceId < _instanceIds.size() && _instanceIds[_nextInstanceId]);

    if (_nextInstanceId == 0xFFFFFFFF)
    {
        LOG_ERROR("server.worldserver", "Instance ID overflow!! Can't continue, shutting down server. ");
        World::StopNow(ERROR_EXIT_CODE);
    }

    return newInstanceId;
}
