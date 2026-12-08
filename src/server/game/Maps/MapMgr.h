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

#ifndef ACORE_MAPMANAGER_H
#define ACORE_MAPMANAGER_H

#include "Common.h"
#include "Define.h"
#include "Map.h"
#include "MapInstanced.h"
#include "MapUpdater.h"
#include "Object.h"
#include "Timer.h"
#include <atomic>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

class Transport;
class StaticTransport;
class MotionTransport;
struct TransportCreatureProto;

class MapMgr
{
public:
    static MapMgr* instance();

    Map* CreateBaseMap(uint32 mapId);
    Map* FindBaseNonInstanceMap(uint32 mapId) const;
    Map* CreateMap(uint32 mapId, Player* player);
    Map* FindMap(uint32 mapId, uint32 instanceId) const;

    Map* FindBaseMap(uint32 mapId) const // pussywizard: need this public for movemaps (mmaps)
    {
        MapMapType::const_iterator iter = i_maps.find(mapId);
        return (iter == i_maps.end() ? nullptr : iter->second);
    }

    [[nodiscard]] uint32 GetAreaId(uint32 phaseMask, uint32 mapid, float x, float y, float z) const
    {
        Map const* m = const_cast<MapMgr*>(this)->CreateBaseMap(mapid);
        return m->GetAreaId(phaseMask, x, y, z);
    }
    [[nodiscard]] uint32 GetAreaId(uint32 phaseMask, uint32 mapid, Position const& pos) const { return GetAreaId(phaseMask, mapid, pos.GetPositionX(), pos.GetPositionY(), pos.GetPositionZ()); }
    [[nodiscard]] uint32 GetAreaId(uint32 phaseMask, WorldLocation const& loc) const { return GetAreaId(phaseMask, loc.GetMapId(), loc); }

    [[nodiscard]] uint32 GetZoneId(uint32 phaseMask, uint32 mapid, float x, float y, float z) const
    {
        Map const* m = const_cast<MapMgr*>(this)->CreateBaseMap(mapid);
        return m->GetZoneId(phaseMask, x, y, z);
    }
    [[nodiscard]] uint32 GetZoneId(uint32 phaseMask, uint32 mapid, Position const& pos) const { return GetZoneId(phaseMask, mapid, pos.GetPositionX(), pos.GetPositionY(), pos.GetPositionZ()); }
    [[nodiscard]] uint32 GetZoneId(uint32 phaseMask, WorldLocation const& loc) const { return GetZoneId(phaseMask, loc.GetMapId(), loc); }

    void GetZoneAndAreaId(uint32 phaseMask, uint32& zoneid, uint32& areaid, uint32 mapid, float x, float y, float z)
    {
        Map const* m = const_cast<MapMgr*>(this)->CreateBaseMap(mapid);
        m->GetZoneAndAreaId(phaseMask, zoneid, areaid, x, y, z);
    }

    // Starts the map update threads and decides the threads of each continent created so far (CreateBaseMap decides
    // the ones created after it). World thread, once the world has loaded spawns, spells and SmartAI rows.
    void Initialize(void);
    void Update(uint32);

    void SetMapUpdateInterval(uint32 t)
    {
        if (t < MIN_MAP_UPDATE_DELAY)
            t = MIN_MAP_UPDATE_DELAY;

        i_timer[3].SetInterval(t);
        i_timer[3].Reset();
    }

    //void LoadGrid(int mapid, int instId, float x, float y, WorldObject const* obj, bool no_unload = false);
    void UnloadAll();

    static bool ExistMapAndVMap(uint32 mapid, float x, float y);
    static bool IsValidMAP(uint32 mapid, bool startUp);

    static bool IsValidMapCoord(uint32 mapid, Position const& pos)
    {
        return IsValidMapCoord(mapid, pos.GetPositionX(), pos.GetPositionY(), pos.GetPositionZ(), pos.GetOrientation());
    }

    static bool IsValidMapCoord(uint32 mapid, float x, float y)
    {
        return IsValidMAP(mapid, false) && Acore::IsValidMapCoord(x, y);
    }

    static bool IsValidMapCoord(uint32 mapid, float x, float y, float z)
    {
        return IsValidMAP(mapid, false) && Acore::IsValidMapCoord(x, y, z);
    }

    static bool IsValidMapCoord(uint32 mapid, float x, float y, float z, float o)
    {
        return IsValidMAP(mapid, false) && Acore::IsValidMapCoord(x, y, z, o);
    }

    static bool IsValidMapCoord(WorldLocation const& loc)
    {
        return IsValidMapCoord(loc.GetMapId(), loc.GetPositionX(), loc.GetPositionY(), loc.GetPositionZ(), loc.GetOrientation());
    }

    // modulos a radian orientation to the range of 0..2PI
    static float NormalizeOrientation(float o)
    {
        // fmod only supports positive numbers. Thus we have
        // to emulate negative numbers
        if (o < 0)
        {
            float mod = o * -1;
            mod = std::fmod(mod, 2.0f * static_cast<float>(M_PI));
            mod = -mod + 2.0f * static_cast<float>(M_PI);
            return mod;
        }
        return std::fmod(o, 2.0f * static_cast<float>(M_PI));
    }

    /**
    * @name GetInstanceIDs
    * @return vector of instance IDs
    */
    std::vector<bool> GetInstanceIDs()
    {
        return _instanceIds;
    }

    void DoDelayedMovesAndRemoves();

    Map::EnterState PlayerCannotEnter(uint32 mapid, Player* player, bool loginCheck = false);
    void InitializeVisibilityDistanceInfo();

    /* statistics */
    void GetNumInstances(uint32& dungeons, uint32& battlegrounds, uint32& arenas);
    void GetNumPlayersInInstances(uint32& dungeons, uint32& battlegrounds, uint32& arenas, uint32& spectators);

    // Instance ID management
    void InitInstanceIds();
    void RegisterInstanceId(uint32 instanceId);
    uint32 GenerateInstanceId();

    MapUpdater* GetMapUpdater() { return &m_updater; }

    // Runs fn on the world thread after every map has finished this tick's update, before the maps free their
    // removed objects. A call from the world thread while no map update runs (between ticks, or before the first)
    // or from tick-end work itself runs fn at once. Every other call queues it: from a map, LFG or update worker
    // during a tick, and from any other thread (network, CLI, SOAP) at any time, so fn always runs on the world
    // thread. fn must capture values and GUIDs, never object pointers.
    void AtTickEnd(std::function<void()> fn);

    // Whether the calling thread is the world thread (the one that runs Update)
    [[nodiscard]] bool IsWorldThread() const;
    // Whether the calling thread is the world thread while no map update runs: where AtTickEnd runs fn at once
    [[nodiscard]] bool IsWorldThreadBetweenMapUpdates() const;

    // Queues the far teleport a player recorded (Player::HasPendingMapExit) for the world thread, which carries it
    // out at the end of the tick after the tick-end queue and before the maps free their removed objects; any thread
    void QueueMapExit(ObjectGuid playerGuid);

    // Queues objects for the world drain (Acore::MapThreading::DeferDelete), which Update frees on the world thread at
    // the end of the tick, after the maps' remove lists; any thread
    void RetireToWorldDrain(Acore::MapThreading::RetiredObject const& retired);
    void RetireToWorldDrain(Acore::MapThreading::RetireList& retired);
    // map's retire list went from empty to not empty: the world drain takes it at the end of the tick (any thread;
    // the map holds its retire lock)
    void NoteRetiringMap(Map* map);
    // map is being destroyed: its retire list is released by its destructor instead
    void ForgetRetiringMap(Map* map);

    // Frees every map's retire list, then the world drain, on the calling thread. For shutdown, where no map update
    // runs any more: after KickAll and after UnloadAll.
    void DrainDeferredFrees();

    // The map-threading rules broken since startup, one "<rule> <site>: count" line each, busiest first
    // (Acore::MapThreading::DescribeViolationTotals); any thread, changes nothing
    [[nodiscard]] std::vector<std::string> DescribeThreadingViolations() const;

    // Why a continent runs on the threads it does
    enum class ThreadsPerMapReason : uint8
    {
        Granted,                // colour passes on MapUpdate.ThreadsPerMap threads
        Emulated,               // colour passes emulated on one thread (MapUpdate.ThreadsPerMap.Emulate)
        NotListed,              // one thread: not listed in MapUpdate.ThreadsPerMap.Maps
        FarWriteReach,          // one thread: a config value or data row changes objects beyond a grid task's area
        UncertifiedScripts      // one thread: scripts enable colour-pass hooks without a certified allowlist entry
    };

    // How a continent updates, decided once when it is created while colour passes are configured
    struct ThreadsPerMapStatus
    {
        uint32 mapId = 0;
        std::string mapName;
        uint32 configuredThreads = 1;       // MapUpdate.ThreadsPerMap
        uint32 effectiveThreads = 1;
        ThreadsPerMapReason reason = ThreadsPerMapReason::Granted;
        std::vector<std::string> culprits;  // the first ten: config keys, data rows or script names
        std::size_t culpritCount = 0;       // all of them
    };

    // One "Map <id> (<name>): configured=N effective=N reason=<reason>" line per continent created so far, by map
    // id, each followed by up to culpritsShown culprits; any thread, changes nothing
    [[nodiscard]] std::vector<std::string> DescribeThreadsPerMap(std::size_t culpritsShown) const;
    // Logs one line per continent created so far, after the world is initialised; MapUpdate.ThreadsPerMap > 1 only
    void LogThreadsPerMapSummary() const;
    // Logs an ERROR when data the continents' startup check read (the table named by what) is reloaded while a
    // continent runs colour passes, since that check is not repeated; nothing while none does (startup, one thread)
    void WarnThreadedDataReload(std::string_view what) const;

    // Logs the grid tasks still running on each continent. For the freeze detector, from its own thread while the
    // world thread is stuck: takes no lock, reads only atomics of maps that live for the whole run.
    void LogRunningGridTasks() const;

    // Test seams. SetWorldThreadForTest makes the calling thread the world thread. SetMapsUpdatingForTest(true)
    // marks a tick as running, so AtTickEnd queues and DeferDelete defers; false ends it the way Update does: drains
    // the tick-end queue, carries out the pending map exits and runs the world drain on the calling thread, then
    // clears the mark.
    void SetWorldThreadForTest();
    void SetMapsUpdatingForTest(bool updating);

    template<typename Worker>
    void DoForAllMaps(Worker&& worker);

    template<typename Worker>
    void DoForAllMapsWithMapId(uint32 mapId, Worker&& worker);

private:
    typedef std::unordered_map<uint32, Map*> MapMapType;
    typedef std::vector<bool> InstanceIds;

    MapMgr();
    ~MapMgr();

    MapMgr(MapMgr const&);
    MapMgr& operator=(MapMgr const&);

    std::mutex Lock;
    MapMapType i_maps;
    IntervalTimer i_timer[4]; // continents, bgs/arenas, instances, total from the beginning
    uint8 mapUpdateStep;

    InstanceIds _instanceIds;
    uint32 _nextInstanceId;
    MapUpdater m_updater;

    void RunTickEndWork();
    // Carries out the far teleports queued by QueueMapExit, on the world thread while no map update runs
    void RunPendingMapExits();
    // Unlinks the world drain's objects, ends the maps' removed-this-tick indexes, then frees the objects
    void RunWorldDrain();

    // Thread that runs Update: recorded by Initialize, which runs on it, and checked again by every Update
    std::atomic<std::thread::id> _worldThreadId;
    // Set from before the LFG update is scheduled until the tick-end queue has drained; written by the world
    // thread only
    std::atomic<bool> _mapsUpdating;
    std::mutex _tickEndLock;
    // mt-check: allow MT010 every access holds _tickEndLock
    std::vector<std::function<void()>> _tickEndWork;
    // Set while RunTickEndWork runs its closures; read and written by the world thread only
    bool _runningTickEndWork = false;
    std::mutex _mapExitLock;
    // mt-check: allow MT010 every access holds _mapExitLock
    std::vector<ObjectGuid> _pendingMapExits;

    // Set once a continent updates in colour passes. From then on Update holds a running map update for the whole
    // tick (Acore::MapThreading::BeginMapUpdate), so DeferDelete defers; until then every free stays inline.
    std::atomic<bool> _colourPassMaps;
    bool _testMapUpdate;                        // SetMapsUpdatingForTest holds a running map update
    std::mutex _worldDrainLock;
    Acore::MapThreading::RetireList _worldDrain;       // guarded by _worldDrainLock
    // mt-check: allow MT010 every access holds _worldDrainLock; see NoteRetiringMap
    std::vector<Map*> _retiringMaps;

    // Decides how a new continent updates and records it; under Lock
    void DecideThreadsPerMap(Map* map, MapEntry const* entry);
    // Records how a continent updates; under Lock from CreateBaseMap, on whichever thread creates the map
    void RecordThreadsPerMap(ThreadsPerMapStatus status);
    // Set by Initialize, under Lock. A continent created before it (a startup lookup, such as a guild member's zone)
    // stays on one thread until Initialize decides it, since the data its check reads may not be loaded yet.
    bool _threadsPerMapDecidable = false;
    // Logs one ERROR line per continent that code or data left on one thread although MapUpdate.ThreadsPerMap > 1;
    // world thread
    void LogThreadsPerMapFallbacks() const;

    mutable std::mutex _threadsPerMapLock;
    // mt-check: allow MT010 every access holds _threadsPerMapLock
    std::map<uint32, ThreadsPerMapStatus> _threadsPerMap;
    // Set once code or data leaves a continent on one thread (IsThreadsPerMapFallback); arms the periodic warning
    std::atomic<bool> _threadsPerMapFallback;
    IntervalTimer _threadsPerMapWarnTimer;      // world thread only
};

template<typename Worker>
void MapMgr::DoForAllMaps(Worker&& worker)
{
    std::lock_guard<std::mutex> guard(Lock);

    for (auto& mapPair : i_maps)
    {
        Map* map = mapPair.second;
        if (MapInstanced* mapInstanced = map->ToMapInstanced())
        {
            MapInstanced::InstancedMaps& instances = mapInstanced->GetInstancedMaps();
            for (auto& instancePair : instances)
                worker(instancePair.second);
        }
        else
            worker(map);
    }
}

template<typename Worker>
inline void MapMgr::DoForAllMapsWithMapId(uint32 mapId, Worker&& worker)
{
    std::lock_guard<std::mutex> guard(Lock);

    auto itr = i_maps.find(mapId);
    if (itr != i_maps.end())
    {
        Map* map = itr->second;
        if (MapInstanced* mapInstanced = map->ToMapInstanced())
        {
            MapInstanced::InstancedMaps& instances = mapInstanced->GetInstancedMaps();
            for (auto& p : instances)
                worker(p.second);
        }
        else
            worker(map);
    }
}

#define sMapMgr MapMgr::instance()

#endif
