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
#include "Errors.h"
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
#include "Optional.h"
#include "Player.h"
#include "ScriptMgr.h"
#include "SmartScriptMgr.h"
#include "SpellInfo.h"
#include "SpellMgr.h"
#include "StringConvert.h"
#include "StringFormat.h"
#include "TC9Sidecar.h"
#include "Tokenize.h"
#include "Transport.h"
#include "World.h"
#include "WorldPacket.h"
#include <algorithm>
#include <cctype>
#include <chrono>
#include <exception>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace
{
    // A grid task owns its grid and strictly less than half a grid around it (Acore::MapThreading::IsPositionWritable),
    // so code that changes objects this far or farther from the object it runs for can change an object that another
    // task owns at the same moment
    constexpr float WRITE_REACH_LIMIT = SIZE_OF_GRIDS / 2.0f;

    // A refused map's report lists this many far reaches, then counts the rest
    constexpr std::size_t FAR_REACHES_LOGGED_PER_MAP = 10;

    // A continent's record keeps this many culprits of its fallback (MapMgr::ThreadsPerMapStatus)
    constexpr std::size_t THREADS_PER_MAP_CULPRITS_KEPT = 10;

    // Culprits named by each periodic fallback warning
    constexpr std::size_t THREADS_PER_MAP_CULPRITS_WARNED = 3;

    // How often the world thread repeats the warning for continents left on one thread
    constexpr uint32 THREADS_PER_MAP_WARN_INTERVAL = 30 * MINUTE * IN_MILLISECONDS;

    // Timed action lists started by other timed action lists are followed this deep
    constexpr uint32 ACTION_LIST_DEPTH = 2;

    // A random-range timed action list call is followed for at most this many ids
    constexpr uint32 ACTION_LIST_RANGE_FOLLOWED = 64;

    // How far code running for one object changes other objects directly (not through Map::RunOnOwner), and the
    // config option or data row the distance comes from
    struct WriteReach
    {
        std::string source;
        float yards = 0.0f;
    };

    bool LeavesOwnedArea(float yards)
    {
        return !(yards < WRITE_REACH_LIMIT);
    }

    // Config distances at which code changes other objects directly. Read and classified as not counting:
    // - ListenRange.Say, ListenRange.Yell, ListenRange.TextEmote: broadcasts, which only queue packets into each
    //   receiver's locked packet sink;
    // - CreatureFamilyFleeAssistanceRadius: the fleeing creature only reads where a helper stands and moves itself;
    //   helpers join through CreatureFamilyAssistanceRadius once it arrives;
    // - CreatureLeashRadius: a distance from the creature's own home, it changes only the creature;
    // - MaxRecruitAFriendBonusDistance: decides only the rewarded player's own bonus;
    // - Visibility.Distance.*: visibility links change both sides under the pair locks, and World caps the range at
    //   MAX_VISIBILITY_DISTANCE, inside the owned area anyway;
    // - Rate.Creature.Aggro: scales the aggro range, which the sight range (MonsterSight) still bounds.
    std::vector<WriteReach> GetConfigWriteReaches()
    {
        return
        {
            // creatures found in this radius join the caller's fight (AssistDelayEvent)
            { "CreatureFamilyAssistanceRadius", sWorld->getFloatConfig(CONFIG_CREATURE_FAMILY_ASSISTANCE_RADIUS) },
            // a creature reacts to the units it sees this far away (MoveInLineOfSight): it attacks them and runs its
            // sight events, changing itself while the task of the unit that moved runs
            { "MonsterSight", sWorld->getFloatConfig(CONFIG_SIGHT_MONSTER) },
            // a finished escort credits the group members this close directly (SmartAI::EndPath)
            { "MaxGroupXPDistance", sWorld->getFloatConfig(CONFIG_GROUP_XP_DISTANCE) }
        };
    }

    // Adds the SmartAI rows whose distance leaves the owned area, following the timed action lists the rows start
    // (they run on creatures of the same map). Counted:
    // - SMART_ACTION_CALL_FOR_HELP: creatures within the range join the fight;
    // - SMART_ACTION_SET_SIGHT_DIST: how far the creature reacts to the units it sees, as MonsterSight.
    // Not counted: SMART_ACTION_SET_COMBAT_DISTANCE adds to the aggro range, which sight still bounds. A row's targets
    // are changed by its action, which the allowlist (MapThreadingAllowlist.h) judges per action type: certified
    // actions make their far changes on the target's grid task.
    void CollectFarSmartRows(SmartAIEventList const& rows, uint32 depth, std::vector<WriteReach>& farReaches)
    {
        auto const followList = [depth, &farReaches](uint32 id)
        {
            if (id && depth < ACTION_LIST_DEPTH)
                CollectFarSmartRows(sSmartScriptMgr->GetScript(int32(id), SMART_SCRIPT_TYPE_TIMED_ACTIONLIST),
                    depth + 1, farReaches);
        };

        for (SmartScriptHolder const& row : rows)
        {
            char const* parameter = nullptr;
            float yards = 0.0f;
            switch (row.GetActionType())
            {
                case SMART_ACTION_CALL_FOR_HELP:
                    parameter = "SMART_ACTION_CALL_FOR_HELP range";
                    yards = float(row.action.callHelp.range);
                    break;
                case SMART_ACTION_SET_SIGHT_DIST:
                    parameter = "SMART_ACTION_SET_SIGHT_DIST distance";
                    yards = float(row.action.sightDistance.dist);
                    break;
                case SMART_ACTION_CALL_TIMED_ACTIONLIST:
                    followList(row.action.timedActionList.id);
                    break;
                case SMART_ACTION_CALL_RANDOM_TIMED_ACTIONLIST:
                    for (uint32 const id : row.action.randTimedActionList.actionLists)
                        followList(id);
                    break;
                case SMART_ACTION_CALL_RANDOM_RANGE_TIMED_ACTIONLIST:
                {
                    uint32 const idMin = row.action.randRangeTimedActionList.idMin;
                    uint32 const idMax = row.action.randRangeTimedActionList.idMax;
                    for (uint32 id = idMin; id <= idMax && id - idMin < ACTION_LIST_RANGE_FOLLOWED; ++id)
                        followList(id);
                    break;
                }
                default:
                    break;
            }

            if (parameter && LeavesOwnedArea(yards))
                farReaches.push_back({ Acore::StringFormat("smart_scripts row (entryorguid {}, source_type {}, id {}) "
                    "{} = {:.1f}", row.entryOrGuid, row.GetScriptType(), row.event_id, parameter, yards), yards });
        }
    }

    // A creature template's far reaches: its SmartAI rows by entry, or the sight that ArcherAI and TurretAI give it
    std::vector<WriteReach> CollectFarCreatureTemplateReaches(CreatureTemplate const& creatureTemplate)
    {
        std::vector<WriteReach> farReaches;
        if (creatureTemplate.AIName == "SmartAI")
            CollectFarSmartRows(sSmartScriptMgr->GetScript(int32(creatureTemplate.Entry),
                SMART_SCRIPT_TYPE_CREATURE), 0, farReaches);
        else if (creatureTemplate.AIName == "ArcherAI" || creatureTemplate.AIName == "TurretAI")
        {
            // both set the creature's sight to the range of its first spell
            if (SpellInfo const* spellInfo = sSpellMgr->GetSpellInfo(creatureTemplate.spells[0]))
            {
                float const yards = spellInfo->GetMaxRange(false);
                if (LeavesOwnedArea(yards))
                    farReaches.push_back({ Acore::StringFormat("{} sight = range of spell {} = {:.1f}",
                        creatureTemplate.AIName, spellInfo->Id, yards), yards });
            }
        }

        return farReaches;
    }

    // The far data-driven reaches of every creature and gameobject spawn, by map. Built once, when MapMgr::Initialize
    // or a later CreateBaseMap decides the first continent: the world has loaded spawns, spells and SmartAI rows by
    // then.
    std::unordered_map<uint32, std::vector<WriteReach>> CollectFarDataWriteReaches()
    {
        std::unordered_map<uint32, std::vector<WriteReach>> byMap;

        std::unordered_map<uint32, std::vector<WriteReach>> creatureTemplates;     // by entry, each read once
        for (auto const& [spawnId, data] : sObjectMgr->GetAllCreatureData())
        {
            for (uint32 const entry : { data.id, data.id2, data.id3 })
            {
                CreatureTemplate const* creatureTemplate = entry ? sObjectMgr->GetCreatureTemplate(entry) : nullptr;
                if (!creatureTemplate)
                    continue;

                std::vector<WriteReach> farReaches;
                bool useTemplate = true;
                if (creatureTemplate->AIName == "SmartAI")
                {
                    // a spawn's own rows replace its template's, as SmartScript::GetScript reads them
                    SmartAIEventList const spawnRows = sSmartScriptMgr->GetScript(-int32(spawnId),
                        SMART_SCRIPT_TYPE_CREATURE);
                    CollectFarSmartRows(spawnRows, 0, farReaches);
                    useTemplate = spawnRows.empty()
                        || creatureTemplate->HasFlagsExtra(CREATURE_FLAG_EXTRA_DONT_OVERRIDE_ENTRY_SAI);
                }

                if (useTemplate)
                {
                    auto itr = creatureTemplates.find(entry);
                    if (itr == creatureTemplates.end())
                        itr = creatureTemplates.emplace(entry,
                            CollectFarCreatureTemplateReaches(*creatureTemplate)).first;

                    farReaches.insert(farReaches.end(), itr->second.begin(), itr->second.end());
                }

                for (WriteReach const& reach : farReaches)
                    byMap[data.mapid].push_back({ Acore::StringFormat("creature {} (entry {}): {}", spawnId, entry,
                        reach.source), reach.yards });
            }
        }

        std::unordered_map<uint32, std::vector<WriteReach>> gameObjectTemplates;   // by entry, each read once
        for (auto const& [spawnId, data] : sObjectMgr->GetAllGOData())
        {
            GameObjectTemplate const* goTemplate = sObjectMgr->GetGameObjectTemplate(data.id);
            if (!goTemplate || goTemplate->AIName != "SmartGameObjectAI")
                continue;

            std::vector<WriteReach> farReaches;
            SmartAIEventList const spawnRows = sSmartScriptMgr->GetScript(-int32(spawnId),
                SMART_SCRIPT_TYPE_GAMEOBJECT);
            if (!spawnRows.empty())
                CollectFarSmartRows(spawnRows, 0, farReaches);
            else
            {
                auto itr = gameObjectTemplates.find(data.id);
                if (itr == gameObjectTemplates.end())
                {
                    std::vector<WriteReach> templateFar;
                    CollectFarSmartRows(sSmartScriptMgr->GetScript(int32(data.id), SMART_SCRIPT_TYPE_GAMEOBJECT), 0,
                        templateFar);
                    itr = gameObjectTemplates.emplace(data.id, std::move(templateFar)).first;
                }

                farReaches = itr->second;
            }

            for (WriteReach const& reach : farReaches)
                byMap[data.mapid].push_back({ Acore::StringFormat("gameobject {} (entry {}): {}", spawnId, data.id,
                    reach.source), reach.yards });
        }

        return byMap;
    }

    // Every write reach of the map that leaves a grid task's owned area, each described with its source and value
    std::vector<WriteReach> FindFarWriteReaches(uint32 mapId)
    {
        std::vector<WriteReach> farReaches;
        for (WriteReach const& reach : GetConfigWriteReaches())
            if (LeavesOwnedArea(reach.yards))
                farReaches.push_back({ Acore::StringFormat("{} = {:.1f}", reach.source, reach.yards), reach.yards });

        // Read once, by the first map that would update in colour passes, no earlier than MapMgr::Initialize. Spawns
        // added and SmartAI rows reloaded later are not read again; a SmartAI reload logs that
        // (WarnThreadedDataReload).
        static std::unordered_map<uint32, std::vector<WriteReach>> const dataReaches = CollectFarDataWriteReaches();
        if (auto itr = dataReaches.find(mapId); itr != dataReaches.end())
            farReaches.insert(farReaches.end(), itr->second.begin(), itr->second.end());

        return farReaches;
    }

    // Sets a continent's threads: MapUpdate.ThreadsPerMap, or one thread emulating the colour passes
    // (MapUpdate.ThreadsPerMap.Emulate), limited to the continents listed in MapUpdate.ThreadsPerMap.Maps when that
    // list is set. Logs the outcome once per continent, so the startup log says how each map updates, and why, and
    // returns it for MapMgr's per-continent record; nothing while colour passes are not configured.
    Optional<MapMgr::ThreadsPerMapStatus> SetThreadsPerMapFor(Map* map, uint32 mapId, char const* mapName)
    {
        uint32 const threads = std::max<uint32>(sWorld->getIntConfig(CONFIG_MAP_THREADS_PER_MAP), 1);
        bool const emulate = sWorld->getBoolConfig(CONFIG_MAP_THREADS_PER_MAP_EMULATE);
        if (threads == 1 && !emulate)
            return {};

        MapMgr::ThreadsPerMapStatus status;
        status.mapId = mapId;
        status.mapName = mapName;
        status.configuredThreads = threads;
        status.effectiveThreads = 1;
        auto const addCulprit = [&status](std::string culprit)
        {
            if (status.culprits.size() < THREADS_PER_MAP_CULPRITS_KEPT)
                status.culprits.push_back(std::move(culprit));

            ++status.culpritCount;
        };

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
                status.reason = MapMgr::ThreadsPerMapReason::NotListed;
                addCulprit(Acore::StringFormat("MapUpdate.ThreadsPerMap.Maps = \"{}\"", listed));
                return status;
            }
        }

        // A map whose code changes objects beyond a grid task's owned area cannot update in colour passes
        std::vector<WriteReach> const farReaches = FindFarWriteReaches(mapId);
        if (!farReaches.empty())
        {
            for (std::size_t i = 0; i < farReaches.size() && i < FAR_REACHES_LOGGED_PER_MAP; ++i)
                LOG_ERROR("maps.threading", "Map {} ({}): 1 thread: {} yd changes objects that far away directly, "
                    "beyond a grid task's owned area (under {:.1f} yd)", mapId, mapName, farReaches[i].source,
                    WRITE_REACH_LIMIT);

            if (farReaches.size() > FAR_REACHES_LOGGED_PER_MAP)
                LOG_ERROR("maps.threading", "Map {} ({}): {} more reaches beyond a grid task's owned area", mapId,
                    mapName, farReaches.size() - FAR_REACHES_LOGGED_PER_MAP);

            status.reason = MapMgr::ThreadsPerMapReason::FarWriteReach;
            for (WriteReach const& reach : farReaches)
                addCulprit(reach.source);

            return status;
        }

        // A server-wide script hook that can fire inside a colour pass, without a certified allowlist entry, could run
        // on several threads of any continent at once. Emulation runs every pass on one thread, so it stays allowed.
        if (!emulate && sScriptMgr->HasUncertifiedColourPassScripts())
        {
            status.reason = MapMgr::ThreadsPerMapReason::UncertifiedScripts;
            std::string scripts;
            for (std::string const& name : sScriptMgr->GetUncertifiedColourPassScripts())
            {
                scripts += Acore::StringFormat("{}'{}'", scripts.empty() ? "" : ", ", name);
                addCulprit(Acore::StringFormat("script '{}'", name));
            }

            LOG_ERROR("maps.threading", "Map {} ({}): 1 thread: these scripts enable hooks that can run in a colour "
                "pass without a certified allowlist entry (MapThreadingAllowlist.cpp): {}", mapId, mapName, scripts);
            return status;
        }

        if (emulate)
        {
            LOG_WARN("maps.threading", "Map {} ({}): colour passes emulated on 1 thread "
                "(MapUpdate.ThreadsPerMap.Emulate)", mapId, mapName);
            status.reason = MapMgr::ThreadsPerMapReason::Emulated;
            addCulprit("MapUpdate.ThreadsPerMap.Emulate = 1");
        }
        else
        {
            LOG_WARN("maps.threading", "Map {} ({}): {} threads (MapUpdate.ThreadsPerMap)", mapId, mapName, threads);
            status.reason = MapMgr::ThreadsPerMapReason::Granted;
            status.effectiveThreads = threads;
        }

        map->SetThreadsPerMap(threads, emulate);
        return status;
    }

    char const* DescribeThreadsPerMapReason(MapMgr::ThreadsPerMapReason reason)
    {
        switch (reason)
        {
            case MapMgr::ThreadsPerMapReason::Granted:
                return "granted";
            case MapMgr::ThreadsPerMapReason::Emulated:
                return "emulated (MapUpdate.ThreadsPerMap.Emulate)";
            case MapMgr::ThreadsPerMapReason::NotListed:
                return "not listed in MapUpdate.ThreadsPerMap.Maps";
            case MapMgr::ThreadsPerMapReason::FarWriteReach:
                return "far write reach beyond a grid task's owned area";
            case MapMgr::ThreadsPerMapReason::UncertifiedScripts:
                return "uncertified colour-pass scripts";
        }

        return "unknown";
    }

    // Configured for more than one thread, left on one by code or data rather than by MapUpdate.ThreadsPerMap.Maps
    // or MapUpdate.ThreadsPerMap.Emulate
    bool IsThreadsPerMapFallback(MapMgr::ThreadsPerMapStatus const& status)
    {
        return status.reason == MapMgr::ThreadsPerMapReason::FarWriteReach
            || status.reason == MapMgr::ThreadsPerMapReason::UncertifiedScripts;
    }

    // "Map <id> (<name>): configured=N effective=N reason=<reason>", then up to culpritsShown culprits. Worded unlike
    // the decision lines above ("1 thread:", "N threads"), so a search for those finds only the decisions.
    std::string DescribeThreadsPerMapStatus(MapMgr::ThreadsPerMapStatus const& status, std::size_t culpritsShown)
    {
        std::string line = Acore::StringFormat("Map {} ({}): configured={} effective={} reason={}", status.mapId,
            status.mapName, status.configuredThreads, status.effectiveThreads,
            DescribeThreadsPerMapReason(status.reason));

        std::size_t const shown = std::min(culpritsShown, status.culprits.size());
        for (std::size_t i = 0; i < shown; ++i)
            line += Acore::StringFormat("{}{}", i ? "; " : ": ", status.culprits[i]);

        if (shown && status.culpritCount > shown)
            line += Acore::StringFormat(" (+{} more)", status.culpritCount - shown);

        return line;
    }
}

MapMgr::MapMgr() : _worldThreadId(std::thread::id()), _mapsUpdating(false), _colourPassMaps(false),
    _testMapUpdate(false), _threadsPerMapFallback(false)
{
    i_timer[3].SetInterval(sWorld->getIntConfig(CONFIG_INTERVAL_MAPUPDATE));
    _threadsPerMapWarnTimer.SetInterval(THREADS_PER_MAP_WARN_INTERVAL);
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

    std::lock_guard<std::mutex> guard(Lock);
    _threadsPerMapDecidable = true;
    for (auto const& [id, map] : i_maps)
        if (MapEntry const* entry = sMapStore.LookupEntry(id))
            DecideThreadsPerMap(map, entry);
}

void MapMgr::DecideThreadsPerMap(Map* map, MapEntry const* entry)
{
    if (!entry->IsWorldMap())
        return;

    if (Optional<ThreadsPerMapStatus> status = SetThreadsPerMapFor(map, entry->MapID, entry->name[0]))
        RecordThreadsPerMap(std::move(*status));

    if (map->UpdatesInColourPasses())
        _colourPassMaps.store(true, std::memory_order_relaxed);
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
                if (_threadsPerMapDecidable)
                    DecideThreadsPerMap(map, entry);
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
    // deferred to a point no thread of the tick can reach. From the configuration too, not only the continents made so
    // far: a continent created during the tick may already run its colour passes in it.
    bool const deferFrees = _colourPassMaps.load(std::memory_order_relaxed)
        || Acore::MapThreading::ColourPassesConfigured();
    if (deferFrees)
        Acore::MapThreading::BeginMapUpdate();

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

    // Measured for the per-minute tick-end report only while some map updates in colour passes
    using Clock = std::chrono::steady_clock;
    Clock::time_point tickEndStart;
    std::size_t tickEndOps = 0;
    if (deferFrees)
    {
        tickEndStart = Clock::now();
        std::lock_guard<std::mutex> guard(_tickEndLock);
        tickEndOps = _tickEndWork.size();
    }

    // Before DelayedUpdate, so objects removed from the world this tick are still allocated
    RunTickEndWork();
    double const tickEndMs = deferFrees
        ? std::chrono::duration<double, std::milli>(Clock::now() - tickEndStart).count() : 0.0;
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
    Clock::time_point const drainStart = deferFrees ? Clock::now() : Clock::time_point();
    RunWorldDrain();

    if (deferFrees)
        Acore::MapThreading::RecordTickEnd(tickEndOps, tickEndMs,
            std::chrono::duration<double, std::milli>(Clock::now() - drainStart).count(), diff);

    if (deferFrees)
    {
        Acore::MapThreading::EndMapUpdate();

        // A continent left on one thread is easy to miss once the startup log has scrolled away
        if (_threadsPerMapFallback.load(std::memory_order_relaxed))
        {
            _threadsPerMapWarnTimer.Update(diff);
            if (_threadsPerMapWarnTimer.Passed())
            {
                _threadsPerMapWarnTimer.Reset();
                LogThreadsPerMapFallbacks();
            }
        }
    }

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

    // Work queued by tick-end work runs at its call: every map has finished, and waiting a tick would run it after
    // the world drain has freed what this tick retired
    if (IsWorldThreadBetweenMapUpdates() || (IsWorldThread() && _runningTickEndWork))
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

std::vector<std::string> MapMgr::DescribeThreadingViolations() const
{
    return Acore::MapThreading::DescribeViolationTotals();
}

void MapMgr::RecordThreadsPerMap(ThreadsPerMapStatus status)
{
    bool const fallback = IsThreadsPerMapFallback(status);
    {
        std::lock_guard<std::mutex> guard(_threadsPerMapLock);
        _threadsPerMap[status.mapId] = std::move(status);
    }

    if (fallback)
        _threadsPerMapFallback.store(true, std::memory_order_relaxed);
}

std::vector<std::string> MapMgr::DescribeThreadsPerMap(std::size_t culpritsShown) const
{
    std::vector<std::string> lines;
    std::lock_guard<std::mutex> guard(_threadsPerMapLock);
    lines.reserve(_threadsPerMap.size());
    for (auto const& [mapId, status] : _threadsPerMap)
        lines.push_back(DescribeThreadsPerMapStatus(status, culpritsShown));

    return lines;
}

void MapMgr::LogThreadsPerMapSummary() const
{
    uint32 const threads = sWorld->getIntConfig(CONFIG_MAP_THREADS_PER_MAP);
    if (threads <= 1)
        return;

    std::vector<std::string> const lines = DescribeThreadsPerMap(0);
    // server.loading, so the default logging shows it
    LOG_INFO("server.loading", "Threads per map (MapUpdate.ThreadsPerMap = {}), {} continents created so far:",
        threads, lines.size());
    for (std::string const& line : lines)
        LOG_INFO("server.loading", "  {}", line);
}

void MapMgr::WarnThreadedDataReload(std::string_view what) const
{
    std::lock_guard<std::mutex> guard(_threadsPerMapLock);
    for (auto const& [mapId, status] : _threadsPerMap)
    {
        if (status.reason != ThreadsPerMapReason::Granted && status.reason != ThreadsPerMapReason::Emulated)
            continue;

        LOG_ERROR("maps.threading", "{} reloaded while map {} ({}) runs colour passes: the startup check for "
            "changes beyond a grid task's owned area is not repeated for the new rows; restart the server to check "
            "them", what, mapId, status.mapName);
        return;
    }
}

void MapMgr::LogThreadsPerMapFallbacks() const
{
    std::lock_guard<std::mutex> guard(_threadsPerMapLock);
    for (auto const& [mapId, status] : _threadsPerMap)
        if (IsThreadsPerMapFallback(status))
            LOG_ERROR("maps.threading", "Still on one thread: {}",
                DescribeThreadsPerMapStatus(status, THREADS_PER_MAP_CULPRITS_WARNED));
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
            Acore::MapThreading::BeginMapUpdate();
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
        Acore::MapThreading::EndMapUpdate();
        _testMapUpdate = false;
    }
}

void MapMgr::RetireToWorldDrain(Acore::MapThreading::RetiredObject const& retired)
{
    std::lock_guard<std::mutex> guard(_worldDrainLock);
    _worldDrain.Add(retired);
}

void MapMgr::RetireToWorldDrain(Acore::MapThreading::RetireList& retired)
{
    std::lock_guard<std::mutex> guard(_worldDrainLock);
    _worldDrain.Append(retired);
}

void MapMgr::NoteRetiringMap(Map* map)
{
    std::lock_guard<std::mutex> guard(_worldDrainLock);
    _retiringMaps.push_back(map);
}

void MapMgr::ForgetRetiringMap(Map* map)
{
    std::lock_guard<std::mutex> guard(_worldDrainLock);
    std::erase(_retiringMaps, map);
}

void MapMgr::RunWorldDrain()
{
    Acore::MapThreading::CountWorldDrain();

    Acore::MapThreading::RetireList drain;
    {
        std::lock_guard<std::mutex> guard(_worldDrainLock);
        drain.Swap(_worldDrain);
    }

    // And the retire list of every map that queued something: no map updates now, so no thread still holds these
    // objects, and their unlinks may write units of any map
    std::vector<Map*> retiringMaps;
    {
        std::lock_guard<std::mutex> guard(_worldDrainLock);
        retiringMaps.swap(_retiringMaps);
    }

    for (Map* map : retiringMaps)
        map->TakeRetiredObjects(drain);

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

    // A throwing closure aborts below, so the flag never needs resetting on an exception
    _runningTickEndWork = true;

    // As a throwing grid task, a throwing closure stops the server: the closures after it would be lost and the
    // objects they were queued for left half changed
    for (std::size_t i = 0; i < work.size(); ++i)
    {
        try
        {
            work[i]();
        }
        catch (std::exception const& e)
        {
            ABORT("Tick-end work {} of {} threw ({})", i + 1, work.size(), e.what());
        }
        catch (...)
        {
            ABORT("Tick-end work {} of {} threw (unknown exception)", i + 1, work.size());
        }
    }

    _runningTickEndWork = false;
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
