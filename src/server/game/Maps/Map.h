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

#ifndef ACORE_MAP_H
#define ACORE_MAP_H

#include "Cell.h"
#include "DBCStructure.h"
#include "DataMap.h"
#include "Define.h"
#include "DynamicTree.h"
#include "EventProcessor.h"
#include "GameObjectModel.h"
#include "GridDefines.h"
#include "GridRefMgr.h"
#include "Timer.h"
#include "MapCollisionData.h"
#include "MapGridManager.h"
#include "MapRefMgr.h"
#include "ObjectDefines.h"
#include "ObjectGuid.h"
#include "PathGenerator.h"
#include "Position.h"
#include "ProtectionTags.h"
#include "SharedDefines.h"
#include "SpawnData.h"
#include "Timer.h"
#include "GridTerrainData.h"
#include "MapThreading.h"
#include "MapThreadingPass.h"
#include "SpinLock.h"
#include <array>
#include <atomic>
#include <bitset>
#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <set>
#include <shared_mutex>
#include <source_location>
#include <unordered_map>
#include <vector>

class Unit;
class Creature;
class Corpse;
class GameObject;
class DynamicObject;
class MapWorkerPool;
class WorldPacket;
class InstanceScript;
class Group;
class InstanceSave;
class Object;
class Weather;
class WorldObject;
class TempSummon;
class Player;
class CreatureGroup;
struct ScriptInfo;
struct ScriptAction;
struct Position;
class Battleground;
class MapInstanced;
class InstanceMap;
class BattlegroundMap;
class Transport;
class StaticTransport;
class MotionTransport;
class PathGenerator;
class WorldSession;
class SpawnedPoolData;
class Vehicle;

enum WeatherState : uint32;

namespace VMAP
{
    enum class ModelIgnoreFlags : uint32;
}

namespace Acore
{
    struct ObjectUpdater;
    struct LargeObjectUpdater;
}

struct ScriptAction
{
    ObjectGuid sourceGUID;
    ObjectGuid targetGUID;
    ObjectGuid ownerGUID;                                   // owner of source if source is item
    ScriptInfo const* script;                               // pointer to static script data
};

#define DEFAULT_HEIGHT_SEARCH     50.0f                     // default search distance to find height at nearby locations
#define MIN_UNLOAD_DELAY      1                             // immediate unload
#define UPDATABLE_OBJECT_LIST_RECHECK_TIMER 30 * IN_MILLISECONDS // Time to recheck update object list

struct PositionFullTerrainStatus
{
    PositionFullTerrainStatus()  = default;
    uint32 areaId{0};
    float floorZ{INVALID_HEIGHT};
    bool outdoors{false};
    LiquidData liquidInfo;
};

enum LineOfSightChecks
{
    LINEOFSIGHT_CHECK_VMAP          = 0x1, // check static floor layout data
    LINEOFSIGHT_CHECK_GOBJECT_WMO   = 0x2, // check dynamic game object data (wmo models)
    LINEOFSIGHT_CHECK_GOBJECT_M2    = 0x4, // check dynamic game object data (m2 models)

    LINEOFSIGHT_CHECK_GOBJECT_ALL   = LINEOFSIGHT_CHECK_GOBJECT_WMO | LINEOFSIGHT_CHECK_GOBJECT_M2,

    LINEOFSIGHT_ALL_CHECKS          = LINEOFSIGHT_CHECK_VMAP | LINEOFSIGHT_CHECK_GOBJECT_ALL
};

// GCC have alternative #pragma pack(N) syntax and old gcc version not support pack(push, N), also any gcc version not support it at some platform
#if defined(__GNUC__)
#pragma pack(1)
#else
#pragma pack(push, 1)
#endif

struct InstanceTemplate
{
    uint32 Parent;
    uint32 ScriptId;
    bool AllowMount;
};

enum LevelRequirementVsMode
{
    LEVELREQUIREMENT_HEROIC = 70
};

struct ZoneDynamicInfo
{
    ZoneDynamicInfo();

    uint32 MusicId;
    std::unique_ptr<Weather> DefaultWeather;
    WeatherState WeatherId;
    float WeatherGrade;
    uint32 OverrideLightId;
    uint32 LightFadeInTime;
};

#if defined(__GNUC__)
#pragma pack()
#else
#pragma pack(pop)
#endif

typedef std::map<uint32/*leaderDBGUID*/, CreatureGroup*>        CreatureGroupHolderType;
typedef std::unordered_map<uint32 /*zoneId*/, ZoneDynamicInfo> ZoneDynamicInfoMap;
typedef std::unordered_set<Transport*> TransportsContainer;
typedef std::unordered_set<WorldObject*> ZoneWideVisibleWorldObjectsSet;
typedef std::unordered_map<uint32 /*ZoneId*/, ZoneWideVisibleWorldObjectsSet> ZoneWideVisibleWorldObjectsMap;

enum EncounterCreditType : uint8
{
    ENCOUNTER_CREDIT_KILL_CREATURE  = 0,
    ENCOUNTER_CREDIT_CAST_SPELL     = 1,
};

class Map : public GridRefMgr<MapGridType>
{
    friend class MapReference;
    friend class GridObjectLoader;
public:
    Map(uint32 id, uint32 InstanceId, uint8 SpawnMode, Map* _parent = nullptr);
    ~Map() override;

    [[nodiscard]] MapEntry const* GetEntry() const { return i_mapEntry; }

    // currently unused for normal maps
    bool CanUnload(uint32 diff)
    {
        if (!m_unloadTimer || Events.HasEvents())
            return false;

        if (m_unloadTimer <= diff)
            return true;

        m_unloadTimer -= diff;
        return false;
    }

    virtual bool AddPlayerToMap(Player*);
    virtual void RemovePlayerFromMap(Player*, bool);
    virtual void AfterPlayerUnlinkFromMap();
    template<class T> bool AddToMap(T*, bool checkTransport = false);
    template<class T> void RemoveFromMap(T*, bool);

    void MarkNearbyCellsOf(WorldObject* obj);

    virtual void Update(const uint32, const uint32, bool thread = true);

    [[nodiscard]] float GetVisibilityRange() const { return m_VisibleDistance; }
    void SetVisibilityRange(float range) { m_VisibleDistance = range; }
    void OnCreateMap();
    //function for setting up visibility distance for maps on per-type/per-Id basis
    virtual void InitVisibilityDistance();

    void PlayerRelocation(Player*, float x, float y, float z, float o);
    void CreatureRelocation(Creature* creature, float x, float y, float z, float o);
    void GameObjectRelocation(GameObject* go, float x, float y, float z, float o);
    void DynamicObjectRelocation(DynamicObject* go, float x, float y, float z, float o);

    template<class T, class CONTAINER> void Visit(Cell const& cell, TypeContainerVisitor<T, CONTAINER>& visitor);

    bool IsGridLoaded(GridCoord const& gridCoord) const;
    bool IsGridLoaded(float x, float y) const
    {
        return IsGridLoaded(Acore::ComputeGridCoord(x, y));
    }
    bool IsGridCreated(GridCoord const& gridCoord) const;
    bool IsGridCreated(float x, float y) const
    {
        return IsGridCreated(Acore::ComputeGridCoord(x, y));
    }

    void LoadGrid(float x, float y);
    void LoadAllGrids();
    void LoadGridsInRange(Position const& center, float radius);
    bool UnloadGrid(MapGridType& grid);
    virtual void UnloadAll();

    std::shared_ptr<GridTerrainData> GetGridTerrainDataSharedPtr(GridCoord const& gridCoord);
    GridTerrainData* GetGridTerrainData(GridCoord const& gridCoord);
    GridTerrainData* GetGridTerrainData(float x, float y);

    [[nodiscard]] uint32 GetId() const { return i_mapEntry->MapID; }

    [[nodiscard]] Map const* GetParent() const { return m_parentMap; }

    // pussywizard:
    std::unordered_set<Unit*> i_objectsForDelayedVisibility;
    void HandleDelayedVisibility();
    void AddUnitToDelayedVisibility(Unit* unit);

    // Intra-map threading (MapUpdate.ThreadsPerMap > 1 on continents), see MapThreading.h
    [[nodiscard]] bool InColourPass() const { return _inColourPass.load(std::memory_order_relaxed); }
    // Runs fn(target) now when the current thread may write target, otherwise at the end of the running colour pass, or
    // at the end of the tick on the world thread for a target on another map (target resolved again by GUID, skipped if
    // gone or no longer in the world). fn is the one body for both cases and must capture values and GUIDs, never
    // object pointers; run now, it is a direct call. The EvenOutOfWorld forms run queued work also for a target that
    // has left the world (Acore::MapThreading::EvenOutOfWorldTag).
    template<class Fn>
    void RunOnOwner(WorldObject* target, Fn&& fn, std::source_location site = std::source_location::current())
    {
        RunOrQueueOnOwner<false>(site, target, std::forward<Fn>(fn));
    }
    template<class Fn>
    void RunOnOwner(WorldObject* target, Acore::MapThreading::EvenOutOfWorldTag, Fn&& fn,
        std::source_location site = std::source_location::current())
    {
        RunOrQueueOnOwner<false, true>(site, target, std::forward<Fn>(fn));
    }
    // RunOnOwner for fn(target, other), work on target that needs a second object. Run now, fn gets both as they are
    // (other may be nullptr). Queued, both are found again by GUID: fn is skipped when target has left the world,
    // and gets a null other when other has.
    template<class Fn>
    void RunOnOwner(WorldObject* target, WorldObject* other, Fn&& fn,
        std::source_location site = std::source_location::current())
    {
        RunOrQueueOnOwner<false>(site, target, std::forward<Fn>(fn), other);
    }
    // RunOnOwner on map, or fn now when there is no map (an object outside any map)
    template<class Fn>
    static void RunOnOwner(Map* map, WorldObject* target, Fn&& fn,
        std::source_location site = std::source_location::current())
    {
        RunOrQueueOnOwner<false>(map, site, target, std::forward<Fn>(fn));
    }
    template<class Fn>
    static void RunOnOwner(Map* map, WorldObject* target, Acore::MapThreading::EvenOutOfWorldTag, Fn&& fn,
        std::source_location site = std::source_location::current())
    {
        RunOrQueueOnOwner<false, true>(map, site, target, std::forward<Fn>(fn));
    }
    template<class Fn>
    static void RunOnOwner(Map* map, WorldObject* target, WorldObject* other, Fn&& fn,
        std::source_location site = std::source_location::current())
    {
        RunOrQueueOnOwner<false>(map, site, target, std::forward<Fn>(fn), other);
    }
    void RunOnOwner(ObjectGuid target, std::function<void(WorldObject*)> fn,
        std::source_location site = std::source_location::current());
    void RunOnOwner(ObjectGuid target, Acore::MapThreading::EvenOutOfWorldTag, std::function<void(WorldObject*)> fn,
        std::source_location site = std::source_location::current());
    // MapUpdate.ThreadsPerMap.Classifier: counts an interaction between actor and target (either may be nullptr) that
    // leaves this map's colour pass, with the reason it does. Call it where the interaction is queued; it does nothing
    // outside a pass or with the classifier off.
    void CountReplay(Acore::MapThreading::ReplaySite site, WorldObject const* actor, WorldObject const* target);
    // RunOnOwner that queues in a colour pass of this map even when the running task may change target: for an
    // interaction that must leave the pass (Acore::MapThreading::IsSerialInteraction). Run now outside a pass.
    template<class Fn>
    void RunOnOwnerAtPassEnd(WorldObject* target, Fn&& fn, std::source_location site = std::source_location::current())
    {
        RunOrQueueOnOwner<true>(site, target, std::forward<Fn>(fn));
    }
    template<class Fn>
    void RunOnOwnerAtPassEnd(WorldObject* target, Acore::MapThreading::EvenOutOfWorldTag, Fn&& fn,
        std::source_location site = std::source_location::current())
    {
        RunOrQueueOnOwner<true, true>(site, target, std::forward<Fn>(fn));
    }
    template<class Fn>
    void RunOnOwnerAtPassEnd(WorldObject* target, WorldObject* other, Fn&& fn,
        std::source_location site = std::source_location::current())
    {
        RunOrQueueOnOwner<true>(site, target, std::forward<Fn>(fn), other);
    }
    // RunOnOwnerAtPassEnd on map, or fn now when there is no map (an object outside any map)
    template<class Fn>
    static void RunOnOwnerAtPassEnd(Map* map, WorldObject* target, Fn&& fn,
        std::source_location site = std::source_location::current())
    {
        RunOrQueueOnOwner<true>(map, site, target, std::forward<Fn>(fn));
    }
    template<class Fn>
    static void RunOnOwnerAtPassEnd(Map* map, WorldObject* target, Acore::MapThreading::EvenOutOfWorldTag, Fn&& fn,
        std::source_location site = std::source_location::current())
    {
        RunOrQueueOnOwner<true, true>(map, site, target, std::forward<Fn>(fn));
    }
    template<class Fn>
    static void RunOnOwnerAtPassEnd(Map* map, WorldObject* target, WorldObject* other, Fn&& fn,
        std::source_location site = std::source_location::current())
    {
        RunOrQueueOnOwner<true>(map, site, target, std::forward<Fn>(fn), other);
    }
    // Runs fn at the end of the running colour pass when called from a grid task of this map, otherwise now. For
    // work that changes two objects with different owners as one operation.
    void AtPassEnd(std::function<void()> fn, std::source_location site = std::source_location::current());
#ifdef ACORE_MAP_THREAD_CHECKS
    // Logs a grid mirror (WorldObject::GetGridMirror) that differs from obj's current cell
    static void CheckGridMirror(WorldObject const* obj, uint16 grid);
#endif
    // Whether the grids update in four colour passes: several threads, or one thread emulating them
    [[nodiscard]] bool UpdatesInColourPasses() const { return _colourPasses; }
    // emulate runs the colour passes, their queues and every check on one thread (MapUpdate.ThreadsPerMap.Emulate)
    void SetThreadsPerMap(uint32 threads, bool emulate = false);
    // Tests only: runs body as the one grid task (gridX, gridY) of a colour pass of this map, then the pass end
    void RunGridTaskForTest(int32 gridX, int32 gridY, std::function<void()> const& body);
    // " worker N grid (x, y);" for each worker still inside a grid task, empty when none. Reads only atomics, so a
    // freeze report may call it from another thread while the map is stuck.
    [[nodiscard]] std::string DescribeRunningGridTasks() const;
    // Runs the colour passes on one thread from the next update on (MapUpdate.ThreadsPerMap.OnViolation = Degrade)
    void RequestDegrade() { _degradeRequested.store(true, std::memory_order_relaxed); }
    // Grid of obj as the ownership rule sees it: a player's from its position, others' from their current cell
    static bool GetObjectGridCoord(WorldObject const* obj, int32& gridX, int32& gridY);
    // Resolves a GUID on this map for a deferred op. Falls back to objects removed from the world during this
    // tick's colour passes, which stay findable until the end-of-tick world drain: those are out of world, check
    // IsInWorld() before any write that assumes world membership.
    WorldObject* FindObjectForDeferredOp(ObjectGuid guid);
    // Called by the RemoveFromWorld overrides next to the objects store removal; no-op outside a colour pass
    void NoteRemovedFromWorldDuringPass(WorldObject* obj);
    // Ends FindObjectForDeferredOp's view of the objects removed this tick. MapMgr::Update calls it in the world
    // drain, after every deferred body of the tick has run and before the drain frees anything.
    void ClearRemovedThisTick() { _removedThisTick.clear(); }
    // Queues an object on this map's retire list (Acore::MapThreading::DeferDelete); any thread
    void RetireObject(Acore::MapThreading::RetiredObject const& retired);
    // Moves the objects queued on this map's retire list to the end of into. MapMgr's world drain takes every map's
    // list at the end of the tick, when no map updates: an object's unlink may write units of other maps.
    void TakeRetiredObjects(Acore::MapThreading::RetireList& into);
    // Unlinks, then frees, the objects queued on this map's retire list, for a map no thread updates (unloading, or
    // shutdown). Returns whether there was anything to free.
    bool FreeRetiredObjects();
    // Drops unit from the delayed visibility set carried across ticks (MapUpdate.ThreadsPerMap > 1)
    void ForgetDelayedVisibility(Unit* unit);
    // Applies obj's lane change (WorldObject::SetLaneReasons) at the end of the running colour pass, in grid order
    // with the pass's other queued work; at once outside a pass
    void LatchLaneReasons(WorldObject* obj, uint8 mask, uint8 reasons);
    // After obj's own lane changed, outside a pass: when obj is now serial and its controller group root is not, the
    // root joins the serial lane at once (LANE_CONTROLLER_GROUP) instead of on the next full tick. Between full ticks
    // only players are placed, with the lanes the last full tick gave them, so a player whose pet turned serial (a
    // summon, a new AI) would otherwise keep running its code, which reaches the pet directly, in a colour pass.
    void FoldSerialControllerRoot(WorldObject* obj);

    // some calls like isInWater should not use vmaps due to processor power
    // can return INVALID_HEIGHT if under z+2 z coord not found height
    [[nodiscard]] float GetHeight(float x, float y, float z, bool checkVMap = true, float maxSearchDist = DEFAULT_HEIGHT_SEARCH) const;
    [[nodiscard]] float GetHeight(Position const& pos, bool checkVMap = true, float maxSearchDist = DEFAULT_HEIGHT_SEARCH) const { return GetHeight(pos.GetPositionX(), pos.GetPositionY(), pos.GetPositionZ(), checkVMap, maxSearchDist); }
    [[nodiscard]] float GetGridHeight(float x, float y) const;
    [[nodiscard]] float GetMinHeight(float x, float y) const;
    // How far GetTransportForPos searches for a transport around the position
    static constexpr float TRANSPORT_SEARCH_DISTANCE = 75.0f;
    Transport* GetTransportForPos(uint32 phase, float x, float y, float z, WorldObject* worldobject = nullptr);

    void GetFullTerrainStatusForPosition(uint32 phaseMask, float x, float y, float z, float collisionHeight, PositionFullTerrainStatus& data, Optional<uint8> reqLiquidType = {});
    LiquidData const GetLiquidData(uint32 phaseMask, float x, float y, float z, float collisionHeight, Optional<uint8> ReqLiquidType);

    // gameObjects false leaves out the game object models (ships, doors): the form a thread that does not update
    // this map may call, since this map's own thread changes that tree while it updates
    [[nodiscard]] bool GetAreaInfo(uint32 phaseMask, float x, float y, float z, uint32& mogpflags, int32& adtId,
        int32& rootId, int32& groupId, bool gameObjects = true) const;
    [[nodiscard]] uint32 GetAreaId(uint32 phaseMask, float x, float y, float z, bool gameObjects = true) const;
    [[nodiscard]] uint32 GetZoneId(uint32 phaseMask, float x, float y, float z) const;
    void GetZoneAndAreaId(uint32 phaseMask, uint32& zoneid, uint32& areaid, float x, float y, float z,
        bool gameObjects = true) const;

    [[nodiscard]] float GetWaterLevel(float x, float y) const;
    [[nodiscard]] bool IsInWater(uint32 phaseMask, float x, float y, float z, float collisionHeight) const;
    [[nodiscard]] bool IsUnderWater(uint32 phaseMask, float x, float y, float z, float collisionHeight) const;
    [[nodiscard]] bool HasEnoughWater(WorldObject const* searcher, float x, float y, float z) const;
    [[nodiscard]] bool HasEnoughWater(WorldObject const* searcher, LiquidData const& liquidData) const;

    void MoveAllCreaturesInMoveList();
    void MoveAllGameObjectsInMoveList();
    void MoveAllDynamicObjectsInMoveList();
    void RemoveAllObjectsInRemoveList();
    virtual void RemoveAllPlayers();

    [[nodiscard]] uint32 GetInstanceId() const { return i_InstanceId; }
    [[nodiscard]] uint8 GetSpawnMode() const { return (i_spawnMode); }

    enum EnterState
    {
        CAN_ENTER = 0,
        CANNOT_ENTER_ALREADY_IN_MAP = 1, // Player is already in the map
        CANNOT_ENTER_NO_ENTRY, // No map entry was found for the target map ID
        CANNOT_ENTER_UNINSTANCED_DUNGEON, // No instance template was found for dungeon map
        CANNOT_ENTER_DIFFICULTY_UNAVAILABLE, // Requested instance difficulty is not available for target map
        CANNOT_ENTER_NOT_IN_RAID, // Target instance is a raid instance and the player is not in a raid group
        CANNOT_ENTER_CORPSE_IN_DIFFERENT_INSTANCE, // Player is dead and their corpse is not in target instance
        CANNOT_ENTER_INSTANCE_BIND_MISMATCH, // Player's permanent instance save is not compatible with their group's current instance bind
        CANNOT_ENTER_TOO_MANY_INSTANCES, // Player has entered too many instances recently
        CANNOT_ENTER_MAX_PLAYERS, // Target map already has the maximum number of players allowed
        CANNOT_ENTER_ZONE_IN_COMBAT, // A boss encounter is currently in progress on the target map
        CANNOT_ENTER_UNSPECIFIED_REASON
    };

    virtual EnterState CannotEnter(Player* /*player*/, bool /*loginCheck = false*/) { return CAN_ENTER; }

    [[nodiscard]] char const* GetMapName() const;

    // have meaning only for instanced map (that have set real difficulty)
    [[nodiscard]] Difficulty GetDifficulty() const { return Difficulty(GetSpawnMode()); }
    [[nodiscard]] bool IsRegularDifficulty() const { return GetDifficulty() == REGULAR_DIFFICULTY; }
    [[nodiscard]] MapDifficulty const* GetMapDifficulty() const;

    [[nodiscard]] bool Instanceable() const { return i_mapEntry && i_mapEntry->Instanceable(); }
    [[nodiscard]] bool IsDungeon() const { return i_mapEntry && i_mapEntry->IsDungeon(); }
    [[nodiscard]] bool IsNonRaidDungeon() const { return i_mapEntry && i_mapEntry->IsNonRaidDungeon(); }
    [[nodiscard]] bool IsRaid() const { return i_mapEntry && i_mapEntry->IsRaid(); }
    [[nodiscard]] bool IsRaidOrHeroicDungeon() const { return IsRaid() || i_spawnMode > DUNGEON_DIFFICULTY_NORMAL; }
    [[nodiscard]] bool IsHeroic() const { return IsRaid() ? i_spawnMode >= RAID_DIFFICULTY_10MAN_HEROIC : i_spawnMode >= DUNGEON_DIFFICULTY_HEROIC; }
    [[nodiscard]] bool Is25ManRaid() const { return IsRaid() && i_spawnMode & RAID_DIFFICULTY_MASK_25MAN; }   // since 25man difficulties are 1 and 3, we can check them like that
    [[nodiscard]] bool IsBattleground() const { return i_mapEntry && i_mapEntry->IsBattleground(); }
    [[nodiscard]] bool IsBattleArena() const { return i_mapEntry && i_mapEntry->IsBattleArena(); }
    [[nodiscard]] bool IsBattlegroundOrArena() const { return i_mapEntry && i_mapEntry->IsBattlegroundOrArena(); }
    [[nodiscard]] bool IsWorldMap() const { return i_mapEntry && i_mapEntry->IsWorldMap(); }

    bool GetEntrancePos(int32& mapid, float& x, float& y)
    {
        if (!i_mapEntry)
            return false;
        return i_mapEntry->GetEntrancePos(mapid, x, y);
    }

    void AddObjectToRemoveList(WorldObject* obj);
    virtual void DelayedUpdate(const uint32 diff);

    void resetMarkedCells()
    {
        for (std::atomic<uint64>& word : _markedCells)
            word.store(0, std::memory_order_relaxed);
    }
    bool isCellMarked(uint32 pCellId)
    {
        return (_markedCells[pCellId >> 6].load(std::memory_order_relaxed) >> (pCellId & 63)) & 1;
    }
    void markCell(uint32 pCellId)
    {
        _markedCells[pCellId >> 6].fetch_or(uint64(1) << (pCellId & 63), std::memory_order_relaxed);
    }

    [[nodiscard]] bool HavePlayers() const { return !m_mapRefMgr.IsEmpty(); }
    // When aliveOnly is true, counts only players that are alive and not in Spirit of Redemption form.
    [[nodiscard]] uint32 GetPlayersCountExceptGMs(bool aliveOnly = false) const;

    void SendToPlayers(WorldPacket const* data) const;

    void StartPlayersRedirectKickTimer();
    void StopPlayersRedirectKickTimer();
    bool IsPlayerRedirectKickTimerActive() { return !_redirectKickTimer.Passed(); }

    typedef MapRefMgr PlayerList;
    [[nodiscard]] PlayerList const& GetPlayers() const { return m_mapRefMgr; }

    //per-map script storage
    void ScriptsStart(std::map<uint32, std::multimap<uint32, ScriptInfo> > const& scripts, uint32 id, Object* source, Object* target);
    void ScriptCommandStart(ScriptInfo const& script, uint32 delay, Object* source, Object* target);

    CreatureGroupHolderType CreatureGroupHolder;

    void UpdateIteratorBack(Player* player);

    // boardOn/boardSeat seat the summon before it enters the map, so its create block carries the seat.
    TempSummon* SummonCreature(uint32 entry, Position const& pos, SummonPropertiesEntry const* properties = nullptr, uint32 duration = 0, WorldObject* summoner = nullptr, uint32 spellId = 0, uint32 vehId = 0, bool visibleBySummonerOnly = false, Vehicle* boardOn = nullptr, int8 boardSeat = -1);
    GameObject* SummonGameObject(uint32 entry, float x, float y, float z, float ang, float rotation0, float rotation1, float rotation2, float rotation3, uint32 respawnTime, bool checkTransport = true);
    GameObject* SummonGameObject(uint32 entry, Position const& pos, float rotation0 = 0.0f, float rotation1 = 0.0f, float rotation2 = 0.0f, float rotation3 = 0.0f, uint32 respawnTime = 100, bool checkTransport = true);
    void SummonCreatureGroup(uint8 group, std::list<TempSummon*>* list = nullptr);
    void SummonGameObjectGroup(uint8 group, std::list<GameObject*>* list = nullptr);

    Corpse* GetCorpse(ObjectGuid const& guid);
    Creature* GetCreature(ObjectGuid const& guid);
    GameObject* GetGameObject(ObjectGuid const& guid);
    Transport* GetTransport(ObjectGuid const& guid);
    DynamicObject* GetDynamicObject(ObjectGuid const& guid);
    Pet* GetPet(ObjectGuid const& guid);

    MapStoredObjectTypesContainer& GetObjectsStore() { return _objectsStore; }
    // Guards for the objects store and the spawn id stores; they lock only while a colour pass runs.
    // Do not insert into or remove from the stores while holding the read guard on the same thread.
    [[nodiscard]] std::unique_lock<std::shared_mutex> LockObjectsStoreForWrite() const;
    [[nodiscard]] std::shared_lock<std::shared_mutex> LockObjectsStoreForRead() const;

    typedef std::unordered_multimap<ObjectGuid::LowType, Creature*> CreatureBySpawnIdContainer;
    CreatureBySpawnIdContainer& GetCreatureBySpawnIdStore() { return _creatureBySpawnIdStore; }

    typedef std::unordered_multimap<ObjectGuid::LowType, GameObject*> GameObjectBySpawnIdContainer;
    GameObjectBySpawnIdContainer& GetGameObjectBySpawnIdStore() { return _gameobjectBySpawnIdStore; }

    [[nodiscard]] std::unordered_set<Corpse*> const* GetCorpsesInGrid(uint32 gridId) const
    {
        std::lock_guard<std::mutex> guard(_corpseLock);
        auto itr = _corpsesByGrid.find(gridId);
        if (itr != _corpsesByGrid.end())
            return &itr->second;

        return nullptr;
    }

    [[nodiscard]] Corpse* GetCorpseByPlayer(ObjectGuid const& ownerGuid) const
    {
        std::lock_guard<std::mutex> guard(_corpseLock);
        auto itr = _corpsesByPlayer.find(ownerGuid);
        if (itr != _corpsesByPlayer.end())
            return itr->second;

        return nullptr;
    }

    SpawnedPoolData& GetPoolData() { return *_poolData; }
    [[nodiscard]] SpawnedPoolData const& GetPoolData() const { return *_poolData; }

    MapInstanced* ToMapInstanced() { if (Instanceable())  return reinterpret_cast<MapInstanced*>(this); else return nullptr;  }
    [[nodiscard]] MapInstanced const* ToMapInstanced() const { if (Instanceable())  return (MapInstanced const*)((MapInstanced*)this); else return nullptr;  }

    InstanceMap* ToInstanceMap() { if (IsDungeon())  return reinterpret_cast<InstanceMap*>(this); else return nullptr;  }
    [[nodiscard]] InstanceMap const* ToInstanceMap() const { if (IsDungeon())  return (InstanceMap const*)((InstanceMap*)this); else return nullptr;  }

    BattlegroundMap* ToBattlegroundMap() { if (IsBattlegroundOrArena()) return reinterpret_cast<BattlegroundMap*>(this); else return nullptr;  }
    [[nodiscard]] BattlegroundMap const* ToBattlegroundMap() const { if (IsBattlegroundOrArena()) return reinterpret_cast<BattlegroundMap const*>(this); return nullptr; }

    float GetWaterOrGroundLevel(uint32 phasemask, float x, float y, float z, float* ground = nullptr, bool swim = false, float collisionHeight = DEFAULT_COLLISION_HEIGHT) const;
    [[nodiscard]] float GetHeight(uint32 phasemask, float x, float y, float z, bool vmap = true, float maxSearchDist = DEFAULT_HEIGHT_SEARCH) const;
    [[nodiscard]] bool isInLineOfSight(float x1, float y1, float z1, float x2, float y2, float z2, uint32 phasemask, LineOfSightChecks checks, VMAP::ModelIgnoreFlags ignoreFlags) const;
    bool CanReachPositionAndGetValidCoords(WorldObject const* source, PathGenerator *path, float &destX, float &destY, float &destZ, bool failOnCollision = true, bool failOnSlopes = true) const;
    bool CanReachPositionAndGetValidCoords(WorldObject const* source, float &destX, float &destY, float &destZ, bool failOnCollision = true, bool failOnSlopes = true) const;
    bool CanReachPositionAndGetValidCoords(WorldObject const* source, float startX, float startY, float startZ, float &destX, float &destY, float &destZ, bool failOnCollision = true, bool failOnSlopes = true) const;
    bool CheckCollisionAndGetValidCoords(WorldObject const* source, float startX, float startY, float startZ, float &destX, float &destY, float &destZ, bool failOnCollision = true) const;
    void Balance() { _mapCollisionData.GetDynamicTree().balance(); }
    void RemoveGameObjectModel(GameObjectModel const& model) { _mapCollisionData.GetDynamicTree().remove(model); }
    void InsertGameObjectModel(GameObjectModel const& model) { _mapCollisionData.GetDynamicTree().insert(model); }
    [[nodiscard]] bool ContainsGameObjectModel(GameObjectModel const& model) const { return _mapCollisionData.GetDynamicTree().contains(model);}
    [[nodiscard]] DynamicMapTree const& GetDynamicMapTree() const { return _mapCollisionData.GetDynamicTree(); }
    [[nodiscard]] float GetGameObjectFloor(uint32 phasemask, float x, float y, float z, float maxSearchDist = DEFAULT_HEIGHT_SEARCH) const
    {
        return _mapCollisionData.GetDynamicTree().getHeight(x, y, z, maxSearchDist, phasemask);
    }
    /*
        RESPAWN TIMES
    */
    [[nodiscard]] time_t GetLinkedRespawnTime(ObjectGuid guid) const;
    [[nodiscard]] time_t GetCreatureRespawnTime(ObjectGuid::LowType dbGuid) const
    {
        std::lock_guard<std::mutex> guard(_respawnLock);
        std::unordered_map<ObjectGuid::LowType /*dbGUID*/, time_t>::const_iterator itr = _creatureRespawnTimes.find(dbGuid);
        if (itr != _creatureRespawnTimes.end())
            return itr->second;

        return time_t(0);
    }

    [[nodiscard]] time_t GetGORespawnTime(ObjectGuid::LowType dbGuid) const
    {
        std::lock_guard<std::mutex> guard(_respawnLock);
        std::unordered_map<ObjectGuid::LowType /*dbGUID*/, time_t>::const_iterator itr = _goRespawnTimes.find(dbGuid);
        if (itr != _goRespawnTimes.end())
            return itr->second;

        return time_t(0);
    }

    void SaveCreatureRespawnTime(ObjectGuid::LowType dbGuid, time_t& respawnTime);
    void RemoveCreatureRespawnTime(ObjectGuid::LowType dbGuid);
    // Queues the spawn for the next respawn pass and lets it through the DONE-boss hold, as force bypasses CanRespawn in compat mode
    void ForceCreatureRespawn(ObjectGuid::LowType dbGuid);
    void SaveGORespawnTime(ObjectGuid::LowType dbGuid, time_t& respawnTime);
    void RemoveGORespawnTime(ObjectGuid::LowType dbGuid);
    [[nodiscard]] std::unordered_map<ObjectGuid::LowType, time_t> const& GetCreatureRespawnTimes() const { return _creatureRespawnTimes; }
    [[nodiscard]] std::unordered_map<ObjectGuid::LowType, time_t> const& GetGORespawnTimes() const { return _goRespawnTimes; }
    void LoadRespawnTimes();
    void DeleteRespawnTimes();
    [[nodiscard]] time_t GetInstanceResetPeriod() const { return _instanceResetPeriod; }

    void UpdatePlayerZoneStats(uint32 oldZone, uint32 newZone);
    [[nodiscard]] uint32 ApplyDynamicModeRespawnScaling(WorldObject const* obj, uint32 respawnDelay) const;

    bool SpawnGroupSpawn(uint32 groupId, bool ignoreRespawn = false, bool force = false);
    bool SpawnGroupDespawn(uint32 groupId, bool deleteRespawnTimes = false);
    [[nodiscard]] bool IsSpawnGroupActive(uint32 groupId) const;
    void ProcessRespawns();
    void ProcessCreatureRespawn(ObjectGuid::LowType spawnId);
    void ProcessGameObjectRespawn(ObjectGuid::LowType spawnId);

    [[nodiscard]] time_t GetRespawnTime(SpawnObjectType type, ObjectGuid::LowType spawnId) const
    {
        switch (type)
        {
            case SPAWN_TYPE_CREATURE:
                return GetCreatureRespawnTime(spawnId);
            case SPAWN_TYPE_GAMEOBJECT:
                return GetGORespawnTime(spawnId);
            default:
                return time_t(0);
        }
    }
    void RemoveRespawnTime(SpawnObjectType type, ObjectGuid::LowType spawnId)
    {
        switch (type)
        {
            case SPAWN_TYPE_CREATURE:
                RemoveCreatureRespawnTime(spawnId);
                break;
            case SPAWN_TYPE_GAMEOBJECT:
                RemoveGORespawnTime(spawnId);
                break;
            default:
                break;
        }
    }

    EventProcessor Events;

    void ScheduleCreatureRespawn(ObjectGuid /*creatureGuid*/, Milliseconds /*respawnTimer*/, Position pos = Position());

    void LoadCorpseData();
    void DeleteCorpseData();
    void AddCorpse(Corpse* corpse);
    void RemoveCorpse(Corpse* corpse);
    Corpse* ConvertCorpseToBones(ObjectGuid const& ownerGuid, bool insignia = false);
    void RemoveOldCorpses();

    static void DeleteRespawnTimesInDB(uint16 mapId, uint32 instanceId);

    bool SendZoneMessage(uint32 zone, WorldPacket const* packet, WorldSession const* self = nullptr, TeamId teamId = TEAM_NEUTRAL) const;
    void SendZoneText(uint32 zoneId, char const* text, WorldSession const* self = nullptr, TeamId teamId = TEAM_NEUTRAL) const;

    void SendInitTransports(Player* player);
    void SendRemoveTransports(Player* player);
    void SendZoneDynamicInfo(uint32 zoneId, Player* player) const;
    void SendZoneWeather(uint32 zoneId, Player* player) const;
    void SendZoneWeather(ZoneDynamicInfo const& zoneDynamicInfo, Player* player) const;
    void SendInitSelf(Player* player);

    void UpdateWeather(uint32 const diff);
    void UpdateExpiredCorpses(uint32 const diff);

    void PlayDirectSoundToMap(uint32 soundId, uint32 zoneId = 0);
    void SetZoneMusic(uint32 zoneId, uint32 musicId);
    Weather* GetOrGenerateZoneDefaultWeather(uint32 zoneId);
    void SetZoneWeather(uint32 zoneId, WeatherState weatherId, float weatherGrade);
    void SetZoneOverrideLight(uint32 zoneId, uint32 lightId, Milliseconds fadeInTime);

    // Checks encounter state at kill/spellcast, originally in InstanceScript however not every map has instance script :(
    void UpdateEncounterState(EncounterCreditType type, uint32 creditEntry, Unit* source);
    void LogEncounterFinished(EncounterCreditType type, uint32 creditEntry);

    // Do whatever you want to all the players in map [including GameMasters], i.e.: param exec = [&](Player* p) { p->Whatever(); }
    void DoForAllPlayers(std::function<void(Player*)> exec);

    void EnsureGridCreated(GridCoord const& gridCoord);
    [[nodiscard]] bool AllTransportsEmpty() const; // pussywizard
    void AllTransportsRemovePassengers(); // pussywizard
    [[nodiscard]] TransportsContainer const& GetAllTransports() const { return _transports; }

    DataMap CustomData;

    template<HighGuid high>
    inline ObjectGuid::LowType GenerateLowGuid()
    {
        static_assert(ObjectGuidTraits<high>::MapSpecific, "Only map specific guid can be generated in Map context");
        return GetGuidSequenceGenerator<high>().Generate();
    }

    // Outside this map's colour passes the set is written directly, also by other maps' threads (a group or guild
    // member, an item owner on another map): _updateObjectsLock keeps the set itself intact, FinishPass and
    // SendObjectUpdates take it too
    void AddUpdateObject(Object* obj)
    {
        if (MapWorkerScratch* scratch = GetPassScratch())
            scratch->updateObjectLog.emplace_back(obj, true);
        else
        {
            std::lock_guard<Acore::SpinLock> guard(_updateObjectsLock);
            _updateObjects.insert(obj);
        }
    }

    void RemoveUpdateObject(Object* obj)
    {
        if (MapWorkerScratch* scratch = GetPassScratch())
            scratch->updateObjectLog.emplace_back(obj, false);
        else
        {
            std::lock_guard<Acore::SpinLock> guard(_updateObjectsLock);
            _updateObjects.erase(obj);
        }
    }

    size_t GetUpdatableObjectsCount() const { return _updatableObjectList.size(); }

    virtual std::string GetDebugInfo() const;

    uint32 GetCreatedGridsCount();
    uint32 GetLoadedGridsCount();
    uint32 GetCreatedCellsInGridCount(uint16 const x, uint16 const y);
    uint32 GetCreatedCellsInMapCount();

    void AddObjectToPendingUpdateList(WorldObject* obj);
    void RemoveObjectFromMapUpdateList(WorldObject* obj);

    typedef std::vector<WorldObject*> UpdatableObjectList;
    typedef std::unordered_set<WorldObject*> PendingAddUpdatableObjectList;

    void AddWorldObjectToFarVisibleMap(WorldObject* obj);
    void RemoveWorldObjectFromFarVisibleMap(WorldObject* obj);
    void AddWorldObjectToZoneWideVisibleMap(uint32 zoneId, WorldObject* obj);
    void RemoveWorldObjectFromZoneWideVisibleMap(uint32 zoneId, WorldObject* obj);
    ZoneWideVisibleWorldObjectsSet const* GetZoneWideVisibleWorldObjectsForZone(uint32 zoneId) const;
    // Copy taken under the zone-wide visibility lock; use this one from code that can run in a colour pass
    void GetZoneWideVisibleWorldObjectsForZone(uint32 zoneId, std::vector<WorldObject*>& objects) const;

    [[nodiscard]] uint32 GetPlayerCountInZone(uint32 zoneId) const
    {
        std::lock_guard<std::mutex> guard(_zonePlayerCountLock);
        if (auto const& it = _zonePlayerCountMap.find(zoneId); it != _zonePlayerCountMap.end())
            return it->second;

        return 0;
    };

    MapCollisionData& GetMapCollisionData() { return _mapCollisionData; }
    MapCollisionData const& GetMapCollisionData()  const { return _mapCollisionData; }

private:
    struct MapGridTask
    {
        uint16 x{0};
        uint16 y{0};
        uint32 weight{0};
        std::vector<Player*> players;
        std::vector<WorldObject*> objects;
        std::vector<Unit*> delayedVisibility;
    };

    struct MapThreadingStats
    {
        uint32 ticks{0};
        std::array<double, 4> passMs{};
        double serialMs{0.0};
        double heaviestTaskMs{0.0};
        uint32 heaviestTaskX{0};
        uint32 heaviestTaskY{0};
        uint32 heaviestTaskPlayers{0};
        uint32 heaviestTaskAlliance{0};
        uint64 deferredOps{0};
        uint64 gridLoadsDeferred{0};
        uint32 fullTicks{0};
        uint64 serialPlayers{0};                            // summed over the full ticks
        uint64 serialObjects{0};                            // summed over the full ticks
        double placementReadMs{0.0};                        // BuildGridTasks first sweep, summed over the full ticks
        double placementPlayersMs{0.0};                     // its parts, summed likewise: reading the players,
        double placementObjectsMs{0.0};                     // reading the updatable objects,
        double placementNotesMs{0.0};                       // and noting the serial groups
        double placementPlaceMs{0.0};                       // BuildGridTasks placement sweep, summed likewise
        std::unordered_map<char const*, uint64> queuedBySite;   // see MapWorkerScratch::queuedBySite
    };

    MapWorkerScratch* GetPassScratch()
    {
        if (!InColourPass())
            return nullptr;

        Acore::MapThreading::Context const& context = Acore::MapThreading::Current();
        return context.map == this ? &_scratch[context.workerIndex] : nullptr;
    }

    // The one body of RunOnOwner (atPassEnd false) and RunOnOwnerAtPassEnd (true): fn(target, other...) now outside
    // a colour pass of this map, and inside one when atPassEnd is false and the running task may change target;
    // otherwise queued. other is none or one WorldObject*. Queued work is skipped when target has left the world by
    // the time it runs, unless evenOutOfWorld (only without other).
    template<bool atPassEnd, bool evenOutOfWorld = false, class Fn, class... Other>
    void RunOrQueueOnOwner(std::source_location site, WorldObject* target, Fn&& fn, Other... other)
    {
        static_assert(!evenOutOfWorld || sizeof...(Other) == 0);
        if (!target)
            return;

        MapWorkerScratch* scratch = GetPassScratch();
        Acore::MapThreading::QueuedKind const kind = atPassEnd ? Acore::MapThreading::QueuedKind::InteractionOp
            : Acore::MapThreading::QueuedKind::OwnerOp;
        if (!scratch || (!atPassEnd && Acore::MapThreading::CanChange(target)))
            fn(target, other...);
        else if constexpr (sizeof...(Other) == 0)
            QueueOnOwner(*scratch, kind, site, target, std::forward<Fn>(fn), evenOutOfWorld);
        else
            QueueOnOwner(*scratch, kind, site, target, other..., std::forward<Fn>(fn));
    }
    // RunOrQueueOnOwner on map, or fn now when there is no map (an object outside any map)
    template<bool atPassEnd, bool evenOutOfWorld = false, class Fn, class... Other>
    static void RunOrQueueOnOwner(Map* map, std::source_location site, WorldObject* target, Fn&& fn, Other... other)
    {
        if (map)
            map->RunOrQueueOnOwner<atPassEnd, evenOutOfWorld>(site, target, std::forward<Fn>(fn), other...);
        else if (target)
            fn(target, other...);
    }

    // The queued half of RunOnOwner and RunOnOwnerAtPassEnd; kind is what the classifier counts it as, site the
    // caller the per-minute report counts it under
    void QueueOnOwner(MapWorkerScratch& scratch, Acore::MapThreading::QueuedKind kind, std::source_location site,
        WorldObject* target, std::function<void(WorldObject*)> fn, bool evenOutOfWorld);
    void QueueOnOwner(MapWorkerScratch& scratch, Acore::MapThreading::QueuedKind kind, std::source_location site,
        WorldObject* target, WorldObject const* other, std::function<void(WorldObject*, WorldObject*)> fn);
    // Counts one queued op (CountQueued on countedTarget, and under site) and adds fn for target to the worker's
    // deferred ops; the shared tail of QueueOnOwner, RunOnOwner by GUID and AtPassEnd
    void PushDeferred(MapWorkerScratch& scratch, Acore::MapThreading::QueuedKind kind, std::source_location site,
        WorldObject const* countedTarget, ObjectGuid target, std::function<void(WorldObject*)> fn,
        bool evenOutOfWorld = false);
    // The body of both RunOnOwner by GUID forms
    void RunOnOwnerByGuid(ObjectGuid target, std::function<void(WorldObject*)> fn, std::source_location site,
        bool evenOutOfWorld);
    // Counts obj's lane for the classifier, on a full tick
    void CountLane(WorldObject const* obj);
    // Counts one queued op for the classifier, when it is on; target may be nullptr
    void CountQueued(MapWorkerScratch& scratch, Acore::MapThreading::QueuedKind kind, WorldObject const* target) const;
    // The classifier's per-minute report, logged and cleared (MapUpdate.ThreadsPerMap.Classifier)
    void LogClassifierStats();

    void UpdateParallel(uint32 t_diff, uint32 s_diff);
    MapGridTask* GetOrCreateGridTask(int32 gridX, int32 gridY);
    // The grid task that runs obj's update this tick: its controller group root's (root: charmer, else owner, else
    // summoner, nullptr when obj is its own) when obj stands in that task's owned area, otherwise its own grid's;
    // nullptr without a valid grid
    MapGridTask* GetUpdateTask(WorldObject const* obj, Unit const* root);
    // What the first sweep of a full tick's BuildGridTasks read of one in-world player or updatable object. The
    // placement sweep after it works from this copy and touches the object again only to change its folded lanes or
    // to fold it into its root, so at 20,000 objects it does not take every object's cache misses a second time.
    // Nothing writes these fields between the two sweeps.
    struct GridPlacement
    {
        WorldObject* obj{nullptr};
        Unit const* root{nullptr};               // FindControllerRoot
        Unit const* formationLeader{nullptr};    // FindFormationLeader
        CreatureGroup const* formation{nullptr}; // the creature's formation, leader or member
        Unit const* vehicleRoot{nullptr};        // FindVehicleRoot
        int32 gridX{0};
        int32 gridY{0};
        uint8 laneReasons{0};
        bool hasGrid{false};                     // GetObjectGridCoord found gridX and gridY
        bool canFoldIntoRoot{false};             // root and CanFoldInto(obj, root): it can run with root's task
        bool formationRunsSerially{false};       // Acore::MapThreading::FormationRunsSerially for its leader
    };

    [[nodiscard]] static GridPlacement ReadGridPlacement(WorldObject* obj);
    // Notes the controller group, formation and vehicle of the placed object, a member with a serial lane of its own,
    // in _serialLaneGroups and _serialVehicles, from what the first sweep read
    void NoteSerialLaneGroups(GridPlacement const& placement);
    // ReadGridPlacement of every in-world object of sources into placements at its index (an empty placement for one
    // out of the world), on the map's workers when the list is long: the first sweep only reads. noted gets the
    // indices of the placements NotePlacement has work for, in index order.
    void ReadPlacements(std::vector<WorldObject*> const& sources, std::vector<GridPlacement>& placements,
        std::vector<uint32>& noted);
    // Whether NotePlacement changes anything for the placement: a serial lane of its own, a controller root, a
    // formation leader or a vehicle. Most objects have none of these.
    [[nodiscard]] static bool NeedsSerialNotes(GridPlacement const& placement);
    // The serial groups and vehicles one placement adds (NoteSerialLaneGroups, NoteSerialLaneLeaders, a formation
    // that runs serially)
    void NotePlacement(GridPlacement const& placement);
    // Adds a controller group root or formation to _serialLaneGroups and its bit to _serialGroupFilter
    void NoteSerialGroup(void const* group);
    // Whether group is in _serialLaneGroups; the filter answers most misses without hashing
    [[nodiscard]] bool IsSerialGroup(void const* group) const;
    // After the notes: makes a vehicle serial when the controller group of one of its units is, and the other way
    // round (_vehicleMembers)
    void LinkSerialVehicleGroups();
#ifdef ACORE_MAP_THREAD_CHECKS
    // Notes every placement again, as before NeedsSerialNotes, and logs a difference from the noted subset's result
    void CheckSerialNotes();
#endif
    // Notes the placed object's controller root, formation leader and vehicle when one of them, or any unit its vehicle
    // carries, has a serial lane of its own, as NoteSerialLaneGroups would for it: one out of every player's sight
    // drops off the update list, so the first sweep never reaches it, while a summon that runs with it stays on the
    // list. Also notes the root of a controlled unit too far to run with it: the root still reads and writes it.
    void NoteSerialLaneLeaders(GridPlacement const& placement);
    // Whether a unit player controls stands too far to run with player's task (on ticks that update only players)
    [[nodiscard]] bool HasFarControlledUnit(Player const* player) const;
    // The lane reasons the object takes from its groups this tick (Acore::MapThreading::LANE_FOLDED)
    [[nodiscard]] uint8 GetFoldedLaneReasons(GridPlacement const& placement) const;
    // Applies the placed object's folded lanes for this tick (fold: whether it can run with its root's task) and
    // returns the task it runs in, nullptr for the serial lane. As GetUpdateTask, from the placement.
    MapGridTask* PlaceObject(GridPlacement const& placement, Unit const* taskRoot);
    void BuildGridTasks(bool fullTick);
    // Updates the sessions of the players still on this map (map-filtered packets and query callbacks), and the
    // players too on a tick without t_diff, as Map::Update does
    void UpdatePlayerSessions(std::vector<Player*> const& players, uint32 t_diff, uint32 s_diff);
    // Updates the players still on this map; on a recheck tick also marks the cells around them and their viewpoints
    void UpdatePlayers(std::vector<Player*> const& players, uint32 s_diff, bool recheck);
    void RunGridTask(MapGridTask& task, uint32 workerIndex, uint32 t_diff, uint32 s_diff, bool recheck);
    // Merges the workers' scratch at the end of a pass; queued work in grid-index order, or with a non-zero
    // shuffleSeed (MapUpdate.ThreadsPerMap.ShuffleSeed) in a task order shuffled with it
    void FinishPass(uint32 shuffleSeed);
    void ForgetRemovedThisTick(WorldObject* obj);
    // Puts a parked object (Acore::MapThreading::ParkedAdds) in its grid and finishes its AddToMap, at the end of the
    // pass
    void AddParkedToGrid(WorldObject* obj, bool checkTransport);
    template<class T> void AddParkedObjectToGrid(T* obj, bool checkTransport);
    // Ends the parking of an object taken out of the map before the end of its pass; it never entered a grid
    void ForgetParkedAdd(WorldObject* obj);

    // Frees a corpse that RemoveCorpse took out of the map. During a colour pass the task of a neighbour grid can still
    // hold it in a visibility snapshot (VisibleNotifier::SendToSelf), and would read and unlink the freed corpse:
    // it is freed in FinishPass instead.
    void DeleteCorpse(Corpse* corpse);
    void LogThreadingStats();
    // The body of Update, which times it on world maps
    void RunUpdate(uint32 t_diff, uint32 s_diff);
    // Adds a finished pass's worker load to _passMetrics and clears each worker's pass time
    void RecordPassLoad(double passMs);
    // The per-minute report's figures from _passMetrics, logged and sent as metrics, then cleared
    void LogPassMetrics(Acore::MapThreading::ViolationCounts const& violations);

    template<class T> void InitializeObject(T* obj);
    // The part of AddToMap after the object entered its grid and the world
    template<class T> void FinishAddToMap(T* obj, bool checkTransport);
    void AddCreatureToMoveList(Creature* c);
    void RemoveCreatureFromMoveList(Creature* c);
    void AddGameObjectToMoveList(GameObject* go);
    void RemoveGameObjectFromMoveList(GameObject* go);
    void AddDynamicObjectToMoveList(DynamicObject* go);
    void RemoveDynamicObjectFromMoveList(DynamicObject* go);

    std::vector<Creature*> _creaturesToMove;
    std::vector<GameObject*> _gameObjectsToMove;
    std::vector<DynamicObject*> _dynamicObjectsToMove;

    bool EnsureGridLoaded(Cell const& cell);
    MapGridType* GetMapGrid(uint16 const x, uint16 const y);

    void ScriptsProcess();

    void SendObjectUpdates();

    void UpdatePlayersRedirectKickEvent(uint32 diff);

protected:
    // Type specific code for add/remove to/from grid
    template<class T>
    void AddToGrid(T* object, Cell const& cell);

    std::mutex Lock;

    MapGridManager _mapGridManager;
    MapEntry const* i_mapEntry;
    MapCollisionData _mapCollisionData;
    uint8 i_spawnMode;
    uint32 i_InstanceId;
    uint32 m_unloadTimer;
    float m_VisibleDistance;
    time_t _instanceResetPeriod; // pussywizard

    MapRefMgr m_mapRefMgr;
    MapRefMgr::iterator m_mapRefIter;

    TransportsContainer _transports;
    TransportsContainer::iterator _transportsUpdateIter;

private:
    Player* _GetScriptPlayerSourceOrTarget(Object* source, Object* target, ScriptInfo const* scriptInfo) const;
    Creature* _GetScriptCreatureSourceOrTarget(Object* source, Object* target, ScriptInfo const* scriptInfo, bool bReverse = false) const;
    Unit* _GetScriptUnit(Object* obj, bool isSource, ScriptInfo const* scriptInfo) const;
    Player* _GetScriptPlayer(Object* obj, bool isSource, ScriptInfo const* scriptInfo) const;
    Creature* _GetScriptCreature(Object* obj, bool isSource, ScriptInfo const* scriptInfo) const;
    WorldObject* _GetScriptWorldObject(Object* obj, bool isSource, ScriptInfo const* scriptInfo) const;
    void _ScriptProcessDoor(Object* source, Object* target, ScriptInfo const* scriptInfo) const;
    GameObject* _FindGameObject(WorldObject* pWorldObject, ObjectGuid::LowType guid) const;

    //used for fast base_map (e.g. MapInstanced class object) search for
    //InstanceMaps and BattlegroundMaps...
    Map* m_parentMap;

    static constexpr std::size_t MARKED_CELL_WORDS = (TOTAL_NUMBER_OF_CELLS_PER_MAP * TOTAL_NUMBER_OF_CELLS_PER_MAP + 63) / 64;
    std::array<std::atomic<uint64>, MARKED_CELL_WORDS> _markedCells;

    bool i_scriptLock;
    std::unordered_set<WorldObject*> i_objectsToRemove;

    typedef std::multimap<time_t, ScriptAction> ScriptScheduleMap;
    ScriptScheduleMap m_scriptSchedule;

    template<class T>
    void DeleteFromWorld(T*);

    void UpdateNonPlayerObjects(uint32 const diff);

    void _AddObjectToUpdateList(WorldObject* obj);
    void _RemoveObjectFromUpdateList(WorldObject* obj);

    std::unordered_map<ObjectGuid::LowType /*dbGUID*/, time_t> _creatureRespawnTimes;
    std::unordered_set<ObjectGuid::LowType> _forcedCreatureRespawns;
    std::unordered_map<ObjectGuid::LowType /*dbGUID*/, time_t> _goRespawnTimes;

    // Time-ordered index for ProcessRespawns() — avoids O(n) full scan.
    // Based on TrinityCore's priority queue approach (r00ty-tc, 59db2eee).
    struct RespawnEntry
    {
        time_t respawnTime;
        SpawnObjectType type;
        ObjectGuid::LowType spawnId;
        bool operator<(RespawnEntry const& other) const
        {
            if (respawnTime != other.respawnTime)
                return respawnTime < other.respawnTime;
            if (type != other.type)
                return type < other.type;
            return spawnId < other.spawnId;
        }
    };
    std::set<RespawnEntry> _respawnQueue;

    std::unique_ptr<SpawnedPoolData> _poolData;

    std::unordered_set<uint32> _toggledSpawnGroupIds;
    uint32 _respawnCheckTimer{0};

    std::unordered_map<uint32, uint32> _zonePlayerCountMap;

    ZoneDynamicInfoMap _zoneDynamicInfo;
    IntervalTimer _weatherUpdateTimer;
    uint32 _defaultLight;

    IntervalTimer _corpseUpdateTimer;

    template<HighGuid high>
    inline ObjectGuidGeneratorBase& GetGuidSequenceGenerator()
    {
        auto itr = _guidGenerators.find(high);
        if (itr == _guidGenerators.end())
            itr = _guidGenerators.insert(std::make_pair(high, std::unique_ptr<ObjectGuidGenerator<high>>(new ObjectGuidGenerator<high>()))).first;

        return *itr->second;
    }

    std::map<HighGuid, std::unique_ptr<ObjectGuidGeneratorBase>> _guidGenerators;
    MapStoredObjectTypesContainer _objectsStore;
    CreatureBySpawnIdContainer _creatureBySpawnIdStore;
    GameObjectBySpawnIdContainer _gameobjectBySpawnIdStore;
    std::unordered_map<uint32/*gridId*/, std::unordered_set<Corpse*>> _corpsesByGrid;
    std::unordered_map<ObjectGuid, Corpse*> _corpsesByPlayer;
    std::unordered_set<Corpse*> _corpseBones;

    std::unordered_set<Object*> _updateObjects;             // guarded by _updateObjectsLock outside colour passes
    mutable Acore::SpinLock _updateObjectsLock;

    UpdatableObjectList _updatableObjectList;
    PendingAddUpdatableObjectList _pendingAddUpdatableObjectList;
    IntervalTimer _updatableObjectListRecheckTimer;
    ZoneWideVisibleWorldObjectsMap _zoneWideVisibleWorldObjectsMap;

    TimeTrackerSmall _redirectKickTimer;
    TimeTrackerSmall _lastAnnounceRedirectKickTimer;

    uint32 _threadsPerMap{1};
    bool _colourPasses{false};
    std::atomic<bool> _degradeRequested{false};
    bool _degraded{false};                                  // read and written by the map's update thread only
    uint32 _shuffleSeed{0};                                 // MapUpdate.ThreadsPerMap.ShuffleSeed; 0 keeps the order
    uint32 _shuffledTicks{0};
    uint32 _updateTick{0};                                  // this update's Acore::MapThreading::NewUpdateTick
    // mt-check: allow MT010 read and written only by the map's update thread, in UpdateParallel and FinishPass
    std::vector<uint32> _mergeOrder;                       // FinishPass's worker order (queued work: grid order)
    std::atomic<bool> _inColourPass{false};
    std::unique_ptr<MapWorkerPool> _workerPool;
    std::vector<MapWorkerScratch> _scratch;
    // FinishPass's merged queued work; kept between passes so its capacity is reused
    // mt-check: allow MT010 read and written only by the map's update thread, in FinishPass
    std::vector<MapWorkerScratch::DeferredOp> _passDeferred;
    std::vector<MapGridTask> _gridTasks;
    uint32 _gridTaskCount{0};
    std::vector<int32> _gridTaskIndex;
    std::array<std::vector<uint32>, 4> _colourTasks;
    // Players whose session takes client packets, updated in the serial prologue
    // (Acore::MapThreading::LANE_REAL_PLAYER)
    // mt-check: allow MT010 read and written only by the map's update thread, in UpdateParallel
    std::vector<Player*> _prologuePlayers;
    std::vector<Player*> _serialPlayers;
    std::vector<WorldObject*> _serialUpdatables;
    std::vector<Unit*> _serialDelayedVisibility;
    // Controller group roots and formations with a serial-lane member, found by BuildGridTasks on full ticks
    // mt-check: allow MT010 read and written only by the map's update thread, in BuildGridTasks
    std::unordered_set<void const*> _serialLaneGroups;
    // Outermost vehicle bases with a serial-lane passenger or base, found with _serialLaneGroups
    // mt-check: allow MT010 read and written only by the map's update thread, in BuildGridTasks
    std::unordered_set<Unit const*> _serialVehicles;
    // The controller group of each noted vehicle unit and its outermost base (LinkSerialVehicleGroups)
    // mt-check: allow MT010 read and written only by the map's update thread, in BuildGridTasks
    std::vector<std::pair<void const*, Unit const*>> _vehicleMembers;
    // The first sweep's copies, in update order (GridPlacement)
    // mt-check: allow MT010 read and written only by the map's update thread, in BuildGridTasks
    std::vector<GridPlacement> _placedPlayers;
    // mt-check: allow MT010 read and written only by the map's update thread, in BuildGridTasks
    std::vector<GridPlacement> _placedObjects;
    // The in-world players the first sweep reads, and the indices of the placements it notes (ReadPlacements); the
    // workers fill one index list per chunk
    ACORE_SERIAL_ONLY std::vector<WorldObject*> _placementPlayers;
    ACORE_SERIAL_ONLY std::vector<uint32> _notedPlayers;
    ACORE_SERIAL_ONLY std::vector<uint32> _notedObjects;
    // mt-check: allow MT010 sized by the map's update thread; during the read each worker fills only its own chunk's
    std::vector<std::vector<uint32>> _placementChunkNotes;
    // A bit per hashed group pointer of _serialLaneGroups (IsSerialGroup)
    std::bitset<4096> _serialGroupFilter;
    std::vector<WorldObject*> _updatableRemovals;
    std::unordered_map<ObjectGuid, WorldObject*> _removedThisTick;   // see FindObjectForDeferredOp
    std::mutex _retiredLock;
    Acore::MapThreading::RetireList _retired;                      // guarded by _retiredLock; see FreeRetiredObjects
    MapThreadingStats _threadingStats;
    uint32 _threadingStatsTimer{0};
    // A world map's update time since its last per-minute report (Map::Update)
    struct UpdateTime
    {
        uint32 ticks{0};
        double totalMs{0.0};
        double longestMs{0.0};
        uint32 timer{0};
    };
    UpdateTime _updateTime;
    int8 _logUpdateTime{-1};                                       // whether to keep _updateTime; -1 until the first update
    Acore::MapThreading::PassMetrics _passMetrics;                 // read and written by the map's update thread only
    // MapUpdate.ThreadsPerMap.Classifier, read when the map starts updating in colour passes
    bool _classifier{false};
    Acore::MapThreading::ClassifierStats _classifierStats;         // read and written by the map's update thread only
    // Frees queued outside a grid task, which any thread may queue (RetireObject); guarded by _retiredLock
    std::array<uint64, std::size_t(Acore::MapThreading::RetiredKind::Max)> _retiredOutsideTasks{};

    mutable std::shared_mutex _objectsStoreLock;
    mutable std::mutex _corpseLock;
    mutable std::mutex _respawnLock;
    std::mutex _scriptScheduleLock;
    mutable std::mutex _zonePlayerCountLock;
    mutable std::recursive_mutex _zoneDynamicInfoLock;
    mutable std::shared_mutex _zoneWideVisibleLock;
    std::mutex _pendingUpdatableLock;
};

enum InstanceResetMethod
{
    INSTANCE_RESET_ALL,                 // reset all option under portrait, resets only normal 5-mans
    INSTANCE_RESET_CHANGE_DIFFICULTY,   // on changing difficulty
    INSTANCE_RESET_GLOBAL,              // global id reset
    INSTANCE_RESET_GROUP_JOIN,          // on joining group
    INSTANCE_RESET_GROUP_LEAVE          // on leaving group
};

class InstanceMap : public Map
{
public:
    InstanceMap(uint32 id, uint32 InstanceId, uint8 SpawnMode, Map* _parent);
    ~InstanceMap() override;
    bool AddPlayerToMap(Player*) override;
    void RemovePlayerFromMap(Player*, bool) override;
    void AfterPlayerUnlinkFromMap() override;
    void Update(const uint32, const uint32, bool thread = true) override;
    void CreateInstanceScript(bool load, std::string data, uint32 completedEncounterMask);
    bool Reset(uint8 method, GuidList* globalSkipList = nullptr);
    [[nodiscard]] uint32 GetScriptId() const { return i_script_id; }
    [[nodiscard]] std::string const& GetScriptName() const;
    [[nodiscard]] InstanceScript* GetInstanceScript() { return instance_data; }
    [[nodiscard]] InstanceScript const* GetInstanceScript() const { return instance_data; }
    void PermBindAllPlayers();
    void UnloadAll() override;
    EnterState CannotEnter(Player* player, bool loginCheck = false) override;
    void SendResetWarnings(uint32 timeLeft) const;

    [[nodiscard]] uint32 GetMaxPlayers() const;
    [[nodiscard]] uint32 GetMaxResetDelay() const;

    void InitVisibilityDistance() override;

    std::string GetDebugInfo() const override;

private:
    bool m_resetAfterUnload;
    bool m_unloadWhenEmpty;
    InstanceScript* instance_data;
    uint32 i_script_id;
};

class BattlegroundMap : public Map
{
public:
    BattlegroundMap(uint32 id, uint32 InstanceId, Map* _parent, uint8 spawnMode);
    ~BattlegroundMap() override;

    bool AddPlayerToMap(Player*) override;
    void RemovePlayerFromMap(Player*, bool) override;
    EnterState CannotEnter(Player* player, bool loginCheck = false) override;
    void SetUnload();
    //void UnloadAll(bool pForce);
    void RemoveAllPlayers() override;

    void InitVisibilityDistance() override;
    Battleground* GetBG() { return m_bg; }
    void SetBG(Battleground* bg) { m_bg = bg; }
private:
    Battleground* m_bg;
};

template<class T, class CONTAINER>
inline void Map::Visit(Cell const& cell, TypeContainerVisitor<T, CONTAINER>& visitor)
{
    uint32 const grid_x = cell.GridX();
    uint32 const grid_y = cell.GridY();

    // If grid is not loaded, nothing to visit.
    if (!IsGridLoaded(GridCoord(grid_x, grid_y)))
        return;

    GetMapGrid(grid_x, grid_y)->VisitCell(cell.CellX(), cell.CellY(), visitor);
}

#endif
