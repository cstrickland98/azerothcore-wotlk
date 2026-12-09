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

#ifndef ACORE_MAP_THREADING_H
#define ACORE_MAP_THREADING_H

#include "Define.h"
#include <array>
#include <atomic>
#include <cstddef>
#include <functional>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

class Corpse;
class Creature;
class DynamicObject;
class GameObject;
class Group;
class Guild;
class InstanceSave;
class Map;
class Player;
class WorldObject;
class WorldSession;

// The DrainReleased backstop (see ~WorldObject): compiled into debug and map-thread-check builds only
#if defined(ACORE_DEBUG) || defined(ACORE_MAP_THREAD_CHECKS)
#define ACORE_DRAIN_BACKSTOP
#endif

// Thread ownership for maps updated by several threads (MapUpdate.ThreadsPerMap > 1).
// A continent tick runs four colour passes; in each, every task owns one grid of one
// colour and may write objects in that grid and its eight neighbours (always a different
// colour, hence idle). See doc/MapThreading.md.
namespace Acore::MapThreading
{
    struct Context
    {
        Map* map = nullptr;         // map whose colour pass this thread is running; nullptr outside a colour pass
        uint32 workerIndex = 0;     // slot into the map's per-worker scratch; 0 is the map's own update thread
        int32 gridX = -1;           // grid of the task being run; -1 outside a task
        int32 gridY = -1;
        uint16 task = 0;            // token of the task being run (NewTaskToken); 0 outside a task
        Map* updatingMap = nullptr; // map whose Update this thread runs, serial steps included; nullptr outside one
        WorldObject const* updating = nullptr; // object whose own update the grid task runs, named by MT-R07 reports
    };

    // Colour pass (0 to 3) of a grid: neighbouring grids always get different colours. Coordinates are not negative.
    constexpr uint8 GridColourIndex(int32 gridX, int32 gridY)
    {
        return uint8((gridX & 1) | ((gridY & 1) << 1));
    }

    // What a broken threading rule does (MapUpdate.ThreadsPerMap.OnViolation)
    enum class ViolationMode : uint8
    {
        Report,     // logs the first hits of each rule and site with a stack, counts the rest
        Degrade,    // logs at ERROR and runs the map with one thread from its next update
        Stop        // stops the server through ABORT, so the crash handler writes a stack and a dump
    };

    // Rule IDs, named in every message so a hit can be looked up in doc/MapThreading.md
    constexpr char const* RULE_WRITE_NOT_OWNED = "MT-R01";   // a task changed an object it does not own
    constexpr char const* RULE_CROSS_MAP_WRITE = "MT-R03";   // a map update changed an object on another map
    constexpr char const* RULE_AI_NOT_OWNED = "MT-R04";      // a task took the AI of an object it may not run code of
    constexpr char const* RULE_EVENT_NOT_OWNED = "MT-R05";   // a task added an event to an object it does not own
    constexpr char const* RULE_ALL_PLAYERS = "MT-R06";       // a task walked every player of a map
    constexpr char const* RULE_SEARCH_REACH = "MT-R07";      // a task searched cells beyond its owned area
    constexpr char const* RULE_SCRIPT_HOOK = "MT-R08";       // a task ran a script hook not certified for colour passes
    constexpr char const* RULE_SCRIPT_NOT_OWNED = "MT-R09";  // a task ran a spell or aura script for an object it does not own

    // One broken rule, as ReportViolation logs it or hands it to the sink
    struct ViolationInfo
    {
        char const* rule = nullptr;             // RULE_* id
        char const* site = nullptr;             // function that broke the rule, as given to ReportViolation
        uint32 mapId = 0;                       // 0 also outside a colour pass
        int32 taskGridX = -1;                   // grid of the running task; -1 outside a task
        int32 taskGridY = -1;
        int32 objectGridX = -1;                 // grid of the object (Map::GetObjectGridCoord); -1 when unknown
        int32 objectGridY = -1;
        float distance = 0.0f;                  // yards from the edge of the task's grid to the object
        ViolationMode mode = ViolationMode::Report;     // MapUpdate.ThreadsPerMap.OnViolation when it was reported
    };

    using ViolationSink = std::function<void(ViolationInfo const&)>;

    // Why an object of a map updated in colour passes runs only in the serial steps. An object's lane is the mask of
    // its reasons (WorldObject::GetLaneReasons); without any it runs in the colour passes. Lanes restrict running code
    // and changes, never reads: a serial-lane object inside a task's owned area is frozen while the pass runs.
    enum LaneReason : uint8
    {
        // A C++ AI or ScriptName that is not on the allowlist, or a template spell that searches farther than a grid
        // task owns
        LANE_SCRIPTED           = 0x01,
        LANE_SMART_ROWS         = 0x02,     // SmartAI rows outside the allowlist, or casting such a spell
        // A player whose session takes client packets (WorldSession::TakesClientPackets): a client's, or a headless
        // one with no packet interest, which builds object updates as a client's does. Its session and update run
        // first, in the serial prologue, in the same order as with one thread: its packets reach every handler as
        // they always did.
        LANE_REAL_PLAYER        = 0x04,
        // An object an outdoor PvP or battlefield script stores or spawns: the script reads and changes it from its
        // own update and hooks, which run outside the colour passes
        LANE_ZONE_SCRIPT        = 0x08,
        // A transport: its update moves passengers that stand in several grids, and boarding changes its passenger set
        LANE_TRANSPORT          = 0x10,
        // Folded in when the grid tasks are built, because a member of the object's group is serial: the members
        // change each other directly, so the group runs in one lane, its most restrictive member's
        LANE_VEHICLE            = 0x20,     // vehicle: its base and every passenger, nested vehicles included
        LANE_CONTROLLER_GROUP   = 0x40,     // controller group: charmer or owner or summoner, and the units it controls
        LANE_FORMATION          = 0x80      // creature formation
    };

    // The reasons Map::BuildGridTasks folds in; every other reason is the object's own (WorldObject::SetLaneReasons)
    constexpr uint8 LANE_FOLDED = LANE_VEHICLE | LANE_CONTROLLER_GROUP | LANE_FORMATION;

    Context& Current();             // thread_local
    bool InColourPassTask();         // Current().map != nullptr

    // Names obj as the object whose own update the calling grid task runs, for the search-reach report (MT-R07)
    class ScopedUpdatingObject
    {
    public:
        explicit ScopedUpdatingObject(WorldObject const* obj) : _previous(Current().updating)
        {
            Current().updating = obj;
        }
        ~ScopedUpdatingObject() { Current().updating = _previous; }

        ScopedUpdatingObject(ScopedUpdatingObject const&) = delete;
        ScopedUpdatingObject& operator=(ScopedUpdatingObject const&) = delete;

    private:
        WorldObject const* _previous;
    };

    // Set when the first colour pass of any map starts (ArmChecks), never cleared. Read through InCheckedPass.
    extern std::atomic<bool> ChecksArmed;
    // Turns the colour-pass checks on for the rest of the run, before a map's first colour pass. Cheap once on.
    void ArmChecks();
    // Whether this thread runs a grid task of a colour pass, which the runtime checks below test first. Until a map has
    // run a colour pass (MapUpdate.ThreadsPerMap = 1), one relaxed load and nothing else.
    inline bool InCheckedPass()
    {
        return ChecksArmed.load(std::memory_order_relaxed) && InColourPassTask();
    }

    // Whether the running task may change obj. True outside a colour pass, and under a visibility pair lock
    // (ScopedPairLockedWrite). In a colour pass:
    // - an object on another map never is: that map updates on its own thread (change it through MapMgr::AtTickEnd);
    // - a parked object (ParkedAdds) is the parking task's only;
    // - an object not in the world is the task's only if the task created it or took it out of the world
    //   (WorldObject::GetOutOfWorldOwnerTask): whoever holds its pointer otherwise may be running at the same time;
    // - an object in the world is the task's when it is in the task's grid or the half of a neighbour grid facing it.
    bool IsWritable(WorldObject const* obj);
    // Whether the running task may read obj's containers, strings and sub-objects (current spell, motion master,
    // vehicle kit, charm info), not only its published fields (GetPublished*). True outside a colour pass, and in a
    // colour pass for an object the task may change (IsWritable) or an object of this map in the world, in no other
    // task's parking, standing in the task's owned area: whatever its lane, nothing changes such an object while the
    // pass runs. Any other object (another map, beyond the owned area, out of the world) may be changed by another
    // thread at this moment. A read test only: it never allows a change.
    bool CanReadContainers(WorldObject const* obj);
    // CanChange without its fast path: call CanChange
    bool CanChangeInColourPass(WorldObject const* obj);
    // Whether the running task may change obj and run its code: IsWritable, and obj is not in the serial lane
    // (WorldObject::IsSerialLane). A serial-lane object in the owned area is safe to write, but its scripts must not
    // run in a colour pass, so interactions with it are queued (RunOnOwner) for a serial step. Its creator still sets
    // it up directly while it is not in the world yet or parked by this task. True outside a colour pass, where it
    // costs one relaxed load until a map has run a colour pass (InCheckedPass).
    inline bool CanChange(WorldObject const* obj)
    {
        return !InCheckedPass() || CanChangeInColourPass(obj);
    }
    // Whether a hit, tick or proc between a and b must leave the colour pass: either side is a unit that carries an
    // aura whose scripts run code during interactions without an allowlist entry (Unit::HasSerialInteractionAuras).
    // The unit's own update stays in the colour pass. False outside a colour pass.
    bool IsSerialInteraction(WorldObject const* a, WorldObject const* b);
    // Whether MapUpdate.ThreadsPerMap or its emulation lets continents update in colour passes. Lane reasons are worked
    // out only then, so maps on one thread never pay for them.
    bool ColourPassesConfigured();
    // Whether the running task owns the position: inside its grid, or within half a grid of it. True outside a colour
    // pass.
    bool IsPositionWritable(float x, float y);
    // Whether a grid search of map around (x, y) within radius stays in the running task's owned area, as
    // CheckSearchBox requires. True outside a colour pass. A wider search is moved out of the pass (Map::RunOnOwner
    // and friends, or the serial step).
    bool IsSearchInOwnedArea(Map const& map, float x, float y, float radius);
    // radius, or about 187 yd when a search of radius around (x, y) would leave the running task's owned area: from
    // anywhere in the task's grid, the widest search that stays in it (less for a centre outside the task's grid,
    // down to 0 at the edge of the owned area). For the far-visible pass of a player in a colour pass, which is
    // headless with a packet interest (players with the real-player lane update in the serial prologue): it tracks
    // far-visible objects up to that distance instead of VISIBILITY_DISTANCE_GIGANTIC.
    float CapSearchRadius(Map const& map, float x, float y, float radius);
    // About 187 yd: the widest search that stays in the running task's owned area from anywhere in the task's grid
    float WidestSearchInOwnedArea();
    // Whether obj, in the world, stands in the owned area of the grid task of (gridX, gridY): in that grid, or in the
    // half of a neighbour grid facing it. The test IsWritable makes for an object in the world; false when obj has no
    // valid grid. With searchReach, obj must stand far enough inside that a search box of that half-width around it
    // stays in the owned area too (always true in the grid itself).
    bool IsInOwnedArea(WorldObject const* obj, int32 gridX, int32 gridY, float searchReach = 0.0f);
    // The search reach a controlled unit keeps when it runs with its controller root's grid task: spell area and
    // nearby searches, the transport check
    constexpr float FOLDED_UNIT_SEARCH_REACH = 100.0f;

    // Placement rules of Map::BuildGridTasks, kept free of the map so the unit tests can check them.
    // A controlled unit (pet, guardian, totem, summon, charmed creature or charmed player) too far to run with its
    // controller root's task still reads and writes the root, so it runs serially, and its group with it.
    constexpr uint8 ControlledUnitFoldedLane(bool hasControllerRoot, bool canFoldIntoRoot)
    {
        return hasControllerRoot && !canFoldIntoRoot ? LANE_CONTROLLER_GROUP : 0;
    }

    // A formation member runs with its leader's task. The whole formation runs serially when the member stands out of
    // the leader's reach, or when the leader or the member has a controller root: that one runs with its root's task,
    // while the other's task also reads and moves it.
    constexpr bool FormationRunsSerially(bool leaderHasControllerRoot, bool memberHasControllerRoot,
        bool memberCanFoldIntoLeader)
    {
        return leaderHasControllerRoot || memberHasControllerRoot || !memberCanFoldIntoLeader;
    }

    // A script handler that runs after an aura effect is applied or removed may act on the aura's caster. Inside a grid
    // task, when the caster is another unit that task may not change, the handler waits for the end of the pass
    // (Aura::CallScriptAfterEffectHandlers).
    constexpr bool AuraScriptWaitsForPassEnd(bool inGridTask, bool hasHandler, bool casterIsOtherUnit,
        bool canChangeCaster)
    {
        return inGridTask && hasHandler && casterIsOtherUnit && !canChangeCaster;
    }

    // A number for one update of a map that runs colour passes: never 0, and different for every update of every map,
    // so an object that changes maps cannot match its new map's number by chance (it wraps after 2^32 updates)
    uint32 NewUpdateTick();

    // What a grid task does with an object of its list, see ClaimUpdate
    enum class TaskUpdate : uint8
    {
        Run,        // update it now; the object is stamped with the tick
        Skip,       // it was already updated this tick
        Epilogue    // the running task may no longer change it (CanChange): it left the task's owned area before the
                    // task reached it, or it entered the serial lane at the end of an earlier pass; or it stands
                    // outside the task's grid beyond FOLDED_UNIT_SEARCH_REACH of the owned area's edge. The serial
                    // epilogue updates it.
    };

    // Claims obj's update in tick for the running task, so every object updates exactly once per tick, as with one
    // thread: a task skips an object already stamped with this tick, and hands one it may no longer change to the
    // serial epilogue. Outside a colour pass (the epilogue) every object not yet stamped runs.
    TaskUpdate ClaimUpdate(WorldObject* obj, uint32 tick);
    // Handles a broken rule as MapUpdate.ThreadsPerMap.OnViolation says; site is the function that broke it. The rule
    // is RULE_CROSS_MAP_WRITE when obj is on another map than the running task's, otherwise RULE_WRITE_NOT_OWNED.
    // rule and site must be static strings (literals, __FUNCTION__): their addresses key a cache of the hit counters.
    void ReportViolation(char const* site, WorldObject const* obj);
    // The same for any rule: what says what site did, to obj when there is one ("took the AI of" 'name' (guid) ...)
    void ReportViolation(char const* rule, char const* site, WorldObject const* obj, std::string_view what);

    // The central checks, called only under InCheckedPass. Each reports its rule when the running task breaks it.
    // RULE_AI_NOT_OWNED: obj's AI is taken (Unit::GetAI, Creature::AI, GameObject::AI, AIM_Initialize) by a task that
    // may not run obj's code (CanChange). An AI is a pointer to code, so nothing can be queued in its place.
    void CheckAIAccess(WorldObject const* obj, char const* site);
    // RULE_ALL_PLAYERS: Map::DoForAllPlayers reaches every player of the map, wherever it stands
    void CheckAllPlayers(char const* site);
    // RULE_SEARCH_REACH: a Cell::Visit of map whose box, (x, y) +- radius, is not wholly in the task's owned area
    void CheckSearchBox(Map const& map, float x, float y, float radius);
    // Names the spell whose target search runs on this thread while it lives, for RULE_SEARCH_REACH reports. Create it
    // only under InCheckedPass.
    class ScopedSearchSpell
    {
    public:
        explicit ScopedSearchSpell(uint32 spellId);
        ~ScopedSearchSpell();
        ScopedSearchSpell(ScopedSearchSpell const&) = delete;
        ScopedSearchSpell& operator=(ScopedSearchSpell const&) = delete;

    private:
        uint32 _previous;
    };

    // A token for a grid task about to run, never 0. Tokens wrap after 65535 tasks, so tasks running at the same time
    // (one pass of every map) never share one.
    uint16 NewTaskToken();

    // Whether obj is on another map than the one whose update this thread runs outside a colour pass (a serial step).
    // Such a change is performed as before, and logged once per site through ReportSerialCrossMapWrite. False under
    // a visibility pair lock (ScopedPairLockedWrite).
    bool IsCrossMapWrite(WorldObject const* obj);
    // Logs a serial-step change of an object on another map once per site (RULE_CROSS_MAP_WRITE) and counts it for
    // the summary. Never degrades or stops: the change is performed, as with MapUpdate.Threads > 1 upstream.
    void ReportSerialCrossMapWrite(char const* site, WorldObject const* obj);
    std::string TakeViolationSummary(Map const* map);                 // "site=count, ..." for this map since the last call, busiest first
    // Every rule and site reported since startup with its hits on all maps, one "<rule> <site>: count" line each,
    // busiest first. Reads the counters only; the stacks are in the log (maps.threading).
    std::vector<std::string> DescribeViolationTotals();

    // Test seam: while a sink is set, ReportViolation counts each hit for the summary and hands it to the sink
    // instead of logging, degrading the map or stopping the server, whatever the mode. An empty function restores
    // normal handling. The sink runs on the reporting thread; set it while no map runs colour passes.
    void SetViolationSink(ViolationSink sink);

    // Marks a write made while holding both locks of a visibility link or unlink (ObjectVisibilityContainer's pair
    // lock) for its scope: such a write is safe from any thread, so IsWritable lets it pass and IsCrossMapWrite does
    // not flag it. held is whether the locks were taken; when they were skipped (no map updating in colour passes is
    // involved) the checks run as usual.
    class ScopedPairLockedWrite
    {
    public:
        explicit ScopedPairLockedWrite(bool held) : _held(held)
        {
            if (_held)
                _previous = Enter();
        }

        ~ScopedPairLockedWrite()
        {
            if (_held)
                Leave(_previous);
        }

        ScopedPairLockedWrite(ScopedPairLockedWrite const&) = delete;
        ScopedPairLockedWrite& operator=(ScopedPairLockedWrite const&) = delete;

    private:
        static bool Enter();                // marks the thread, returns its previous mark
        static void Leave(bool previous);

        bool _held;
        bool _previous = false;
    };

    // Whether the current thread is inside a ScopedPairLockedWrite whose locks are held
    bool InPairLockedWrite();

    // Marks the current thread as running map's update (Context::updatingMap) for its scope, restoring the previous
    // value after. Map::Update holds one; tests use it as a seam for the serial-step checks.
    class ScopedMapUpdate
    {
    public:
        explicit ScopedMapUpdate(Map* map);
        ~ScopedMapUpdate();

        ScopedMapUpdate(ScopedMapUpdate const&) = delete;
        ScopedMapUpdate& operator=(ScopedMapUpdate const&) = delete;

    private:
        Map* _previous;
    };

    // Test seam: makes the current thread look like the grid task of (gridX, gridY) in a colour pass of map, for the
    // checks above, and restores the previous context when it goes out of scope. The task gets a new token, so an
    // object constructed in the scope belongs to it. It sets the thread's context only:
    // map->InColourPass() stays false, so RunOnOwner and AtPassEnd run their work at once, as outside a colour pass.
    // colour must be the grid's own, GridColourIndex(gridX, gridY); it is asserted, not stored.
    class ScopedColourPass
    {
    public:
        ScopedColourPass(Map* map, uint8 colour, int32 gridX, int32 gridY);
        ~ScopedColourPass();

        ScopedColourPass(ScopedColourPass const&) = delete;
        ScopedColourPass& operator=(ScopedColourPass const&) = delete;

    private:
        Context _previous;
    };

    // Creatures and gameobjects a grid task added to the map outside its owned area (Map::AddToMap). Such an object
    // enters the world at once, so the caller's setup runs as with one thread, but no grid yet: no other task can
    // reach it. The end of the pass puts it in its grid. Not thread-safe: each worker keeps its own.
    class ParkedAdds
    {
    public:
        // Parks obj for the running grid task, which owns it until Drain (WorldObject::GetParkedByTask)
        void Park(WorldObject* obj, bool checkTransport);
        // Drops obj, taken out of the map before the end of the pass, and ends its parking; false when it is not here
        bool Forget(WorldObject* obj);
        // Copies other's objects [begin, end) to the end of this list, still parked; other keeps them until Clear
        void Append(ParkedAdds const& other, std::size_t begin, std::size_t end);
        // Empties the list without ending the parking of its objects, once Append copied them elsewhere
        void Clear() { _entries.clear(); }
        [[nodiscard]] std::size_t Size() const { return _entries.size(); }
        // Ends the parking of every object, in parking order, and hands each to add, which puts it in its grid
        void Drain(std::function<void(WorldObject* obj, bool checkTransport)> const& add);
        [[nodiscard]] bool IsEmpty() const { return _entries.empty(); }

    private:
        struct Entry
        {
            WorldObject* object = nullptr;
            bool checkTransport = false;
        };

        std::vector<Entry> _entries;
    };

    // Freeing objects that another thread may still reach.
    //
    // While a map update runs, DeferDelete does not free at once: it queues the object and frees it after every
    // thread that could hold its pointer has moved on. Cross-map objects (RetiresToWorldDrain) go to the world drain,
    // which MapMgr::Update frees on the world thread at the end of the tick, after the maps' remove lists. Every other
    // object goes to a map's retire list: the map of the running grid task, or outside a task the object's own map.
    // An object with neither goes to the world drain. The world drain also takes every map's retire list, so all of
    // them are freed together at the end of the tick, when no map updates (an unlink may write units of any map).
    //
    // Both lists free in two steps: first every queued object's Unlink() (for types that have one) while all queued
    // memory is alive, then every destructor. A destructor runs in the second step and must not call DeferDelete.

    // What DeferDelete frees, for the classifier counters (ClassifierStats)
    enum class RetiredKind : uint8
    {
        Player,
        Creature,           // pets and vehicles included
        GameObject,         // transports included
        DynamicObject,
        Corpse,
        OtherWorldObject,
        Other,              // not a world object: a session, group, guild, map, ...
        Max
    };

    char const* GetRetiredKindName(RetiredKind kind);

    // One object queued by DeferDelete: its address, and how to unlink and free it as its real type
    struct RetiredObject
    {
        void* object = nullptr;
        void (*unlinkObject)(void*) = nullptr;   // nullptr when the type has no Unlink()
        void (*freeObject)(void*) = nullptr;
        RetiredKind kind = RetiredKind::Other;
    };

    // Objects queued by DeferDelete and freed together. Not thread-safe: whoever owns a list guards it.
    class RetireList
    {
    public:
        void Add(RetiredObject const& retired) { _objects.push_back(retired); }
        // Moves every object of other to the end of this list
        void Append(RetireList& other);
        void Swap(RetireList& other) { _objects.swap(other._objects); }
        [[nodiscard]] bool IsEmpty() const { return _objects.empty(); }
        [[nodiscard]] std::size_t Size() const { return _objects.size(); }

        // Step 1: runs every queued object's Unlink(), in queue order
        void UnlinkAll();
        // Step 2: runs every queued object's destructor, in queue order, and empties the list
        void FreeAll();
        // Both steps
        void Drain()
        {
            UnlinkAll();
            FreeAll();
        }

    private:
        std::vector<RetiredObject> _objects;
    };

    // Whether a map update is running on any thread. MapMgr::Update holds one for its whole tick, up to and including
    // the world drain, while any map updates in colour passes; with one thread per map it holds none and DeferDelete
    // frees inline. Readable from any thread.
    void BeginMapUpdate();
    void EndMapUpdate();
    bool IsMapUpdateRunning();

    // Whether the calling thread is running the free step of a retire list or of the world drain
    bool InDrainFreeStep();

    // The world drains so far (MapMgr::RunWorldDrain, the end of a tick): the point where the objects DeferDelete
    // queued during the tick are freed. CountWorldDrain is called by the drain only.
    uint32 GetWorldDrainCount();
    void CountWorldDrain();
    // Asserts that no world drain ran since drainCount was read; the check of TickBound
    void CheckSameTick(uint32 drainCount);

    // A pointer that queued work captures and uses later in the same tick (at the end of the pass or of the tick), to
    // an object freed only after the tick: through DeferDelete, or a player or session by the world drain. A plain
    // pointer in release builds; in checks builds every use asserts that the tick that captured it has not ended.
    // Captured as `[owner = Acore::MapThreading::TickBound(this)]`; mt-check (MT030) accepts it.
    template<class T>
    class TickBound
    {
    public:
        explicit TickBound(T* ptr) : _ptr(ptr)
#ifdef ACORE_MAP_THREAD_CHECKS
            , _drainCount(GetWorldDrainCount())
#endif
        {
        }

        [[nodiscard]] T* Get() const
        {
#ifdef ACORE_MAP_THREAD_CHECKS
            CheckSameTick(_drainCount);
#endif
            return _ptr;
        }
        T* operator->() const { return Get(); }
        operator T*() const { return Get(); }

    private:
        T* _ptr;
#ifdef ACORE_MAP_THREAD_CHECKS
        uint32 _drainCount;
#endif
    };

    // Frees list now when no map update runs (or when called from a free step), otherwise hands it to the world drain.
    // For a map destroyed with objects still on its retire list.
    void ReleaseRetired(RetireList& list);

    // Cross-map types: reachable from several maps, freed by the world drain. Specialize for a type that must be.
    template<class T>
    struct RetiresToWorldDrain : std::bool_constant<std::is_base_of_v<Player, T> || std::is_base_of_v<WorldSession, T>
        || std::is_base_of_v<Group, T> || std::is_base_of_v<Guild, T> || std::is_base_of_v<InstanceSave, T>
        || std::is_base_of_v<Map, T>> { };

    namespace Detail
    {
        template<class T>
        concept HasUnlink = requires(T& object) { object.Unlink(); };

        // A type whose OnDeferDelete() must run at the DeferDelete call itself, before the object is queued
        template<class T>
        concept HasDeferDeleteHook = requires(T& object) { object.OnDeferDelete(); };

        // The one place DeferDelete deletes an object. A type with a protected destructor names it as a friend, so
        // only DeferDelete (and the owners it befriends itself) can free it.
        struct Deleter
        {
            template<class T>
            static void Free(void* object)
            {
                T* const typed = static_cast<T*>(object);
                if constexpr (std::is_base_of_v<WorldObject, T>)
                    typed->MarkDrainReleased();

                delete typed;
            }
        };

        // DeferDelete's untyped part: frees inline or queues retired on the right list
        void Retire(RetiredObject const& retired, Map* ownMap, bool toWorldDrain);
    }

    // Replaces delete for objects another thread can reach. Frees inline when no map update is running, exactly where
    // delete ran. ownMap is the retire list to use outside a grid task; it defaults to the map a WorldObject is still
    // on, so pass it after Map::RemoveFromMap has reset the object's map. A type's OnDeferDelete(), when it has one,
    // runs here, before the object is queued.
    template<class T>
    void DeferDelete(T* obj, Map* ownMap = nullptr)
    {
        if (!obj)
            return;

        if constexpr (Detail::HasDeferDeleteHook<T>)
            obj->OnDeferDelete();

        RetiredObject retired;
        retired.object = obj;

        if constexpr (Detail::HasUnlink<T>)
            retired.unlinkObject = [](void* object) { static_cast<T*>(object)->Unlink(); };

        retired.freeObject = &Detail::Deleter::Free<T>;

        if constexpr (std::is_base_of_v<Player, T>)
            retired.kind = RetiredKind::Player;
        else if constexpr (std::is_base_of_v<Creature, T>)
            retired.kind = RetiredKind::Creature;
        else if constexpr (std::is_base_of_v<GameObject, T>)
            retired.kind = RetiredKind::GameObject;
        else if constexpr (std::is_base_of_v<DynamicObject, T>)
            retired.kind = RetiredKind::DynamicObject;
        else if constexpr (std::is_base_of_v<Corpse, T>)
            retired.kind = RetiredKind::Corpse;
        else if constexpr (std::is_base_of_v<WorldObject, T>)
            retired.kind = RetiredKind::OtherWorldObject;

        if constexpr (std::is_base_of_v<WorldObject, T>)
        {
            if (!ownMap)
                ownMap = obj->FindMap();
        }

        Detail::Retire(retired, ownMap, RetiresToWorldDrain<T>::value);
    }

    // Frees obj at once, from its owner's destructor only: an owner another thread can reach is freed through
    // DeferDelete after every such thread has moved on, so what it still holds (an aura's removed applications, a
    // unit's removed auras) is its private sub-object by then. Callable during a drain's free step, unlike
    // DeferDelete.
    template<class T>
    void FreeWithOwner(T* obj)
    {
        if (obj)
            Detail::Deleter::Free<T>(obj);
    }

    // How a grid task handed work to a later point instead of doing it now, for the classifier counters
    enum class QueuedKind : uint8
    {
        OwnerOp,            // RunOnOwner on an object the task may not change: runs at the end of the pass
        InteractionOp,      // RunOnOwnerAtPassEnd: an interaction that must leave the pass (serial interaction,
                            // melee and periodic replays, zone-script hooks)
        PassEnd,            // AtPassEnd: work on two objects with different owners
        OtherMap,           // RunOnOwner on an object of another map: runs on the world thread (MapMgr::AtTickEnd)
        Max
    };

    char const* GetQueuedKindName(QueuedKind kind);

    // Passed to Map::RunOnOwner / RunOnOwnerAtPassEnd for work that must run even when its target has left the world
    // by the time the queued work runs: unlinking, ending combat, removing auras, undoing state set earlier. Without
    // it, queued work for a target no longer in the world is skipped. Work run at once is never skipped.
    struct EvenOutOfWorldTag
    {
        explicit EvenOutOfWorldTag() = default;
    };
    inline constexpr EvenOutOfWorldTag EvenOutOfWorld{};

    // Interactions that leave a colour pass whole, by kind, for the classifier's replay counters (Map::CountReplay)
    enum class ReplaySite : uint8
    {
        Melee,              // Unit::AttackerStateUpdate
        Proc,               // Unit::ProcSkillsAndAuras, actor side
        PeriodicTick,       // AuraEffect::Update, a tick on a target
        SpellHit,           // Spell::DeferTargetToPassEnd
        Max
    };

    // Why it left the pass: the first side the task may not change, else an aura script without an allowlist entry
    enum class ReplayCause : uint8
    {
        ActorSerialLane,    // the actor is in the task's owned area, in the serial lane
        ActorNotOwned,      // the actor is outside the task's owned area (or parked by another task)
        TargetSerialLane,
        TargetNotOwned,
        SerialAura,         // both sides may be changed; one carries an aura with serial-interaction scripts
        Max
    };

    char const* GetReplaySiteName(ReplaySite site);
    char const* GetReplayCauseName(ReplayCause cause);
    // "Class::Function" from a std::source_location::function_name(), without return type, calling convention and
    // parameters; the whole name when it has no parameter list
    std::string_view ShortFunctionName(char const* functionName);

    // Counted by one grid task's worker (MapWorkerScratch) or by the map's own update thread, never both
    struct ClassifierCounts
    {
        std::array<uint64, std::size_t(QueuedKind::Max)> queued{};
        // OwnerOp whose target stands in a grid of a later colour pass this tick: its owner had not run yet, so the
        // op could have run inside the owner's task instead of at the end of the pass
        uint64 ownerOpsBeforeOwnerRan = 0;
        std::array<uint64, std::size_t(RetiredKind::Max)> freed{};
        // Interactions that left the pass, by site and cause (Map::CountReplay)
        std::array<std::array<uint64, std::size_t(ReplayCause::Max)>, std::size_t(ReplaySite::Max)> replays{};
        // For ReplayCause::SerialAura: the spell of the first such aura found on the actor, else the target
        std::unordered_map<uint32, uint64> serialAuraSpells;

        void Add(ClassifierCounts const& other);
    };

    // MapUpdate.ThreadsPerMap.Classifier: what a map updating in colour passes ran outside them, and why, between two
    // per-minute reports (Map::LogClassifierStats). Kept by the map's update thread; the workers' counts are added
    // when the report is written.
    struct ClassifierStats
    {
        uint64 fullTicks = 0;
        // Per full tick, objects (players included) placed in a grid task or in the serial lane, and the lane
        // reasons of the serial ones: a serial object counts once for each reason it has (LaneReason bits)
        uint64 parallelObjects = 0;
        uint64 serialObjects = 0;
        std::array<uint64, 8> laneReasons{};
        // Serial-lane creatures and gameobjects by (type id << 32 | entry), object updates summed over full ticks
        std::unordered_map<uint64, uint64> serialByEntry;
        uint64 prologuePlayers = 0;     // real players updated in the serial prologue, summed over ticks
        double prologueMs = 0.0;        // their session and player updates
        uint64 serialTaskObjects = 0;   // objects and players the serial epilogue updated, lanes and leavers alike
        double serialTaskMs = 0.0;
        ClassifierCounts counts;        // the map thread's own (frees outside a pass are counted under the retire
                                        // lock, see Map::RetireObject)
    };

    // What a map updating in colour passes adds up between two of its per-minute reports (Map::LogThreadingStats)
    struct PassMetrics
    {
        uint32 passes = 0;
        double busyMs = 0.0;            // grid task time, summed over the workers and the passes
        double capacityMs = 0.0;        // each pass's wall time times the threads that ran its tasks, summed
        double busiestWorkerMs = 0.0;   // each pass's busiest worker's task time, summed
        double meanWorkerMs = 0.0;      // each pass's task time per thread, summed
        double passEndMs = 0.0;         // merging and replaying at the end of each pass (Map::FinishPass)
        uint64 ownerOps = 0;            // changes queued for the owning grid task (Map::RunOnOwner)
        uint64 passEndOps = 0;          // work queued for the end of the pass (Map::AtPassEnd), which holds
                                        // the spell hits deferred on targets outside the casting task's area
        double heaviestTaskMs = 0.0;    // each pass's longest grid task, summed: the pass cannot be shorter
    };

    // Broken rules of one map since the last call, as TakeViolationSummary gives them and added up by rule ID. Resets
    // the same counts TakeViolationSummary does.
    struct ViolationCounts
    {
        std::string summary;                                    // "<rule> <site>=count, ...", busiest first; "none"
        std::vector<std::pair<std::string, uint64>> byRule;     // rule ID and hits, busiest first
    };

    ViolationCounts TakeViolationCounts(Map const* map);

    // A queue outside the core whose depth the per-minute tick-end report shows, such as a module's world-thread
    // processor. Register from the world thread. depth runs on the world thread once a minute, and only while some
    // map updates in colour passes; it must be cheap and safe to call there.
    void RegisterQueueDepthProvider(std::string name, std::function<std::size_t()> depth);

    // The world thread's work at the end of a tick (MapMgr::Update), recorded only while some map updates in colour
    // passes: the size of the tick-end queue (MapMgr::AtTickEnd) and the time it and the world drain took. Logs the
    // totals with each registered queue's depth, and sends them as metrics, once a minute. World thread only.
    void RecordTickEnd(std::size_t tickEndOps, double tickEndMs, double drainMs, uint32 diff);
}

// A serial-step change of an object on another map (RULE_CROSS_MAP_WRITE) is logged in builds with map-thread checks
// (CMake MAP_THREAD_CHECKS) only: it is not a colour-pass rule, and maps on one thread run serial steps too.
#ifdef ACORE_MAP_THREAD_CHECKS
#define ACORE_CHECK_SERIAL_CROSS_MAP_WRITE(obj) \
    do \
    { \
        if (Acore::MapThreading::IsCrossMapWrite(obj)) \
            Acore::MapThreading::ReportSerialCrossMapWrite(__FUNCTION__, obj); \
    } while (0)
#else
#define ACORE_CHECK_SERIAL_CROSS_MAP_WRITE(obj) ((void)0)
#endif

// In a colour pass: reports a change the running task may not make. Runs in every build; until a map has run a colour
// pass it costs one relaxed load (InCheckedPass). In a serial step, see ACORE_CHECK_SERIAL_CROSS_MAP_WRITE.
#define ACORE_ASSERT_OWNED(obj) \
    do \
    { \
        if (Acore::MapThreading::InCheckedPass()) \
        { \
            if (!Acore::MapThreading::IsWritable(obj)) \
                Acore::MapThreading::ReportViolation(__FUNCTION__, obj); \
        } \
        else \
            ACORE_CHECK_SERIAL_CROSS_MAP_WRITE(obj); \
    } while (0)

// In a colour pass: reports a read of a container or sub-object (current spell, motion master, vehicle kit, charm
// info) of an object another thread may be changing at this moment (Acore::MapThreading::CanReadContainers). Such a
// read goes through a published field instead (GetPublished*, GetCurrentSpellIdRelaxed, GetMovementTypeRelaxed). Runs
// in every build, as ACORE_ASSERT_OWNED.
#define ACORE_ASSERT_READABLE(obj) \
    do \
    { \
        if (Acore::MapThreading::InCheckedPass() && !Acore::MapThreading::CanReadContainers(obj)) \
            Acore::MapThreading::ReportViolation(__FUNCTION__, obj); \
    } while (0)

// Opens a Acore::MapThreading::ScopedPairLockedWrite for the rest of the enclosing scope. It does nothing when the
// locks were not taken, which is always the case on maps that update on one thread.
#define ACORE_PAIR_LOCKED_WRITE_SCOPE(held) Acore::MapThreading::ScopedPairLockedWrite const mtPairLockedWrite(held)

#endif // ACORE_MAP_THREADING_H
