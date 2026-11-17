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

#include "MapThreading.h"
#include "Define.h"
#include "Errors.h"
#include "EventProcessor.h"
#include "GitRevision.h"
#include "Log.h"
#include "Map.h"
#include "MapMgr.h"
#include "Metric.h"
#include "Object.h"
#include "StringFormat.h"
#include "Unit.h"
#include "World.h"
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <functional>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#if AC_PLATFORM == AC_PLATFORM_WINDOWS
// Declared here instead of including windows.h into the game library
extern "C" __declspec(dllimport) unsigned short __stdcall RtlCaptureStackBackTrace(unsigned long framesToSkip,
    unsigned long framesToCapture, void** backTrace, unsigned long* backTraceHash);
extern "C" char __ImageBase;
#elif defined(ACORE_MAP_THREAD_CHECKS) && defined(__linux__) && __has_include(<execinfo.h>)
// Stack capture for violation lines on Linux, in builds with the extra map-threading diagnostics only
#define ACORE_MAP_THREADING_ELF_STACKS
#include <cstdint>
#include <execinfo.h>
#include <link.h>
#endif

namespace
{
    constexpr uint32 VIOLATIONS_LOGGED_PER_SITE = 20;
    // Past the first VIOLATIONS_LOGGED_PER_SITE lines, a hit from a caller stack not logged yet is logged once, so one
    // run names every caller of a shared accessor (Creature::AI, Cell::Visit)
    constexpr std::size_t VIOLATION_CALLERS_LOGGED_PER_SITE = 100;

    struct ViolationSite
    {
        uint64 logged = 0;
        bool serialLogged = false;      // a serial-step cross-map change at this site was logged (logged once)
        std::unordered_set<uint32> loggedCallers;   // CallerSignature of each logged line
        std::unordered_map<uint32 /*mapId*/, uint64> sinceLastSummary;
        uint64 total = 0;               // every hit since startup, all maps
    };

    // Return addresses of the calling stack as offsets into the worldserver image, symbolized offline: on Windows
    // relative to the image base of worldserver.exe (resolved against its PDB), on Linux the link-time address in the
    // worldserver ELF file (resolved with addr2line against the same binary). A frame outside the image prints " ?".
    // Empty where stack capture is not implemented.
#if AC_PLATFORM == AC_PLATFORM_WINDOWS
    std::string CaptureStackOffsets()
    {
        std::string out;
        void* frames[32];
        unsigned short const count = RtlCaptureStackBackTrace(2, 32, frames, nullptr);
        uintptr_t const base = reinterpret_cast<uintptr_t>(&__ImageBase);
        for (unsigned short i = 0; i < count; ++i)
        {
            uintptr_t const address = reinterpret_cast<uintptr_t>(frames[i]);
            out += address >= base ? Acore::StringFormat(" +{:x}", address - base) : std::string(" ?");
        }
        return out;
    }

    // A hash of the frames from the checking function up, telling apart the callers of one checked accessor. 0 where
    // stack capture is not implemented.
    uint32 CallerSignature()
    {
        void* frames[6];
        unsigned long hash = 0;
        RtlCaptureStackBackTrace(2, 6, frames, &hash);
        return uint32(hash);
    }
#elif defined(ACORE_MAP_THREADING_ELF_STACKS)
    // The executable's load bias and the address range its loadable segments occupy. Return address minus bias is
    // the address in the ELF file (the same value for a PIE and a fixed-address executable).
    struct ExecutableImage
    {
        uintptr_t bias = 0;
        uintptr_t begin = UINTPTR_MAX;
        uintptr_t end = 0;
    };

    ExecutableImage const& GetExecutableImage()
    {
        static ExecutableImage const image = []
        {
            ExecutableImage result;
            // The first object dl_iterate_phdr lists is the executable itself
            dl_iterate_phdr([](dl_phdr_info* info, std::size_t /*size*/, void* data) -> int
            {
                ExecutableImage& found = *static_cast<ExecutableImage*>(data);
                found.bias = info->dlpi_addr;
                for (ElfW(Half) i = 0; i < info->dlpi_phnum; ++i)
                {
                    ElfW(Phdr) const& segment = info->dlpi_phdr[i];
                    if (segment.p_type != PT_LOAD)
                        continue;

                    uintptr_t const start = info->dlpi_addr + segment.p_vaddr;
                    found.begin = std::min(found.begin, start);
                    found.end = std::max(found.end, uintptr_t(start + segment.p_memsz));
                }
                return 1;
            }, &result);
            return result;
        }();
        return image;
    }

    bool IsInExecutable(void* frame)
    {
        ExecutableImage const& image = GetExecutableImage();
        uintptr_t const address = reinterpret_cast<uintptr_t>(frame);
        return address >= image.begin && address < image.end;
    }

    // The index of the frame of the checking function: past the frames a sanitizer's backtrace interceptor adds
    // (outside the executable), then past the capturing function and ReportViolation, as on Windows
    int FirstCallerFrame(void* const* frames, int count)
    {
        int first = 0;
        while (first < count && !IsInExecutable(frames[first]))
            ++first;

        return first + 2;
    }

    // noinline: FirstCallerFrame counts on this function having a frame of its own
    __attribute__((noinline)) std::string CaptureStackOffsets()
    {
        void* frames[40];
        int const count = backtrace(frames, 40);
        int const first = FirstCallerFrame(frames, count);
        std::string out;
        for (int i = first; i < count && i < first + 32; ++i)
        {
            out += IsInExecutable(frames[i]) ?
                Acore::StringFormat(" +{:x}", reinterpret_cast<uintptr_t>(frames[i]) - GetExecutableImage().bias) :
                std::string(" ?");
        }
        return out;
    }

    __attribute__((noinline)) uint32 CallerSignature()
    {
        void* frames[12];
        int const count = backtrace(frames, 12);
        int const first = FirstCallerFrame(frames, count);
        uint64 hash = 14695981039346656037ULL;    // FNV-1a over the return addresses
        for (int i = first; i < count && i < first + 6; ++i)
        {
            hash ^= uint64(reinterpret_cast<uintptr_t>(frames[i]));
            hash *= 1099511628211ULL;
        }
        uint32 const folded = uint32(hash ^ (hash >> 32));
        return folded ? folded : 1;
    }
#else
    std::string CaptureStackOffsets()
    {
        return {};
    }

    uint32 CallerSignature()
    {
        return 0;
    }
#endif

    std::mutex ViolationLock;
    // mt-check: allow MT020 every access holds ViolationLock
    std::unordered_map<std::string, ViolationSite> ViolationSites;   // keyed by "<rule> <site>"

    // The (rule, site) string addresses a report was made with, mapped to their ViolationSites entry, so a repeated
    // hit does not format and hash the key again. Several addresses can share one entry (one literal in several
    // translation units). Entries are never erased, so the pointers stay valid.
    struct SiteKeyHash
    {
        std::size_t operator()(std::pair<char const*, char const*> const& key) const
        {
            return std::hash<char const*>()(key.first) ^ (std::hash<char const*>()(key.second) << 1);
        }
    };
    // mt-check: allow MT020 every access holds ViolationLock
    std::unordered_map<std::pair<char const*, char const*>, ViolationSite*, SiteKeyHash> ViolationSitesByAddress;

    // The counters of rule at site; ViolationLock must be held
    ViolationSite& FindViolationSite(char const* rule, char const* site)
    {
        ViolationSite*& entry = ViolationSitesByAddress[{ rule, site }];
        if (!entry)
            entry = &ViolationSites[Acore::StringFormat("{} {}", rule, site)];

        return *entry;
    }
    // mt-check: allow MT020 every access holds ViolationLock
    Acore::MapThreading::ViolationSink CurrentViolationSink;               // empty outside tests

    thread_local Acore::MapThreading::Context CurrentContext;

    std::atomic<uint32> MapUpdatesRunning{0};       // see Acore::MapThreading::IsMapUpdateRunning
    thread_local bool InFreeStep = false;           // see Acore::MapThreading::InDrainFreeStep
    std::atomic<uint32> WorldDrains{0};             // see Acore::MapThreading::GetWorldDrainCount
    std::atomic<uint16> LastTaskToken{0};           // see Acore::MapThreading::NewTaskToken
    std::atomic<uint32> LastUpdateTick{0};          // see Acore::MapThreading::NewUpdateTick
    thread_local bool PairLockedWrite = false;      // see Acore::MapThreading::ScopedPairLockedWrite
    thread_local uint32 SearchSpellId = 0;          // see Acore::MapThreading::ScopedSearchSpell

    // RULE_EVENT_NOT_OWNED, run by EventProcessor::AddEvent on a world object's processor once the checks are armed.
    // Outside a colour pass every thread that may reach the object may add to its events.
    void CheckAddEvent(void const* owner)
    {
        if (!CurrentContext.map)
            return;

        WorldObject const* const obj = static_cast<WorldObject const*>(owner);
        if (!Acore::MapThreading::IsWritable(obj))
            Acore::MapThreading::ReportViolation(Acore::MapThreading::RULE_EVENT_NOT_OWNED, "EventProcessor::AddEvent",
                obj, "added an event to");
    }

    // Whether obj is on a map, and not on map: objects of another map are changed through MapMgr::AtTickEnd
    bool IsOnOtherMap(WorldObject const* obj, Map const* map)
    {
        if (!obj || !map)
            return false;

        Map const* const objectMap = obj->FindMap();
        return objectMap && objectMap != map;
    }

    Acore::MapThreading::ViolationMode GetViolationMode()
    {
        std::string_view const mode = sWorld->getStringConfig(CONFIG_MAP_THREADS_PER_MAP_ON_VIOLATION);
        if (mode == "Stop")
            return Acore::MapThreading::ViolationMode::Stop;

        if (mode == "Degrade")
            return Acore::MapThreading::ViolationMode::Degrade;

        return Acore::MapThreading::ViolationMode::Report;
    }

    // Squared distance from grid (gridX, gridY) to the position, in grid units; grid g spans [g, g + 1) the way
    // Acore::ComputeGridCoord lays them out
    float SquaredGridUnitsFromGrid(int32 gridX, int32 gridY, float x, float y)
    {
        float const gridUnitsX = float(CENTER_GRID_ID) - x / SIZE_OF_GRIDS;
        float const gridUnitsY = float(CENTER_GRID_ID) - y / SIZE_OF_GRIDS;

        float const dx = std::max({ float(gridX) - gridUnitsX, 0.0f, gridUnitsX - float(gridX + 1) });
        float const dy = std::max({ float(gridY) - gridUnitsY, 0.0f, gridUnitsY - float(gridY + 1) });
        return dx * dx + dy * dy;
    }

    float SquaredGridUnitsFromTaskGrid(Acore::MapThreading::Context const& context, float x, float y)
    {
        return SquaredGridUnitsFromGrid(context.gridX, context.gridY, x, y);
    }

    // The object's grid and distance are left unset for an object on another map, where they mean nothing
    Acore::MapThreading::ViolationInfo MakeViolationInfo(Acore::MapThreading::Context const& context, char const* rule,
        char const* site, uint32 mapId, Acore::MapThreading::ViolationMode mode, WorldObject const* obj, bool otherMap)
    {
        Acore::MapThreading::ViolationInfo info;
        info.rule = rule;
        info.site = site;
        info.mapId = mapId;
        info.taskGridX = context.gridX;
        info.taskGridY = context.gridY;
        info.mode = mode;
        if (obj && !otherMap)
        {
            Map::GetObjectGridCoord(obj, info.objectGridX, info.objectGridY);
            info.distance = std::sqrt(SquaredGridUnitsFromTaskGrid(context, obj->GetPublishedPositionX(),
                obj->GetPublishedPositionY())) * SIZE_OF_GRIDS;
        }

        return info;
    }

    // Where a message sends the reader: the rule's section of the doc, whose anchor is the lowercase ID
    // (MT-R01 -> doc/MapThreading.md#mt-r01)
    std::string DocLink(char const* rule)
    {
        std::string link = "doc/MapThreading.md";
        if (!rule || !*rule)
            return link;

        link += '#';
        for (char const* c = rule; *c; ++c)
            link += char(std::tolower(static_cast<unsigned char>(*c)));

        return link;
    }

    // Colour pass of a grid, A to D, as Map::BuildGridTasks assigns them
    char ColourOf(int32 gridX, int32 gridY)
    {
        if (gridX < 0 || gridY < 0)
            return '?';

        return char('A' + Acore::MapThreading::GridColourIndex(gridX, gridY));
    }
}

Acore::MapThreading::Context& Acore::MapThreading::Current()
{
    return CurrentContext;
}

bool Acore::MapThreading::InColourPassTask()
{
    return CurrentContext.map != nullptr;
}

std::atomic<bool> Acore::MapThreading::ChecksArmed{false};

void Acore::MapThreading::ArmChecks()
{
    if (ChecksArmed.load(std::memory_order_relaxed))
        return;

    // Relaxed: the map that arms them hands its grid tasks to the workers after this, which orders it for them, and
    // a thread of another map checks only while it runs a colour pass of its own, which armed them first
    EventProcessor::SetAddEventCheck(&CheckAddEvent);
    ChecksArmed.store(true, std::memory_order_relaxed);
}

void Acore::MapThreading::CheckAIAccess(WorldObject const* obj, char const* site)
{
    if (!CanChange(obj))
        ReportViolation(RULE_AI_NOT_OWNED, site, obj, "took the AI of");
}

void Acore::MapThreading::CheckAllPlayers(char const* site)
{
    if (CurrentContext.map)
        ReportViolation(RULE_ALL_PLAYERS, site, nullptr, "walked every player of the map");
}

bool Acore::MapThreading::IsSearchInOwnedArea(Map const& map, float x, float y, float radius)
{
    Context const& context = CurrentContext;
    if (!context.map)
        return true;

    // The owned area is convex, so the box is inside it when its four corners are
    float const reach = std::max(radius, 0.0f);
    return &map == context.map && IsPositionWritable(x - reach, y - reach) && IsPositionWritable(x + reach, y - reach)
        && IsPositionWritable(x - reach, y + reach) && IsPositionWritable(x + reach, y + reach);
}

float Acore::MapThreading::CapSearchRadius(Map const& map, float x, float y, float radius)
{
    if (!InCheckedPass() || IsSearchInOwnedArea(map, x, y, radius))
        return radius;

    // A centre that left the task's grid this update (a player that moved or teleported) has less room. A box corner
    // lies at most radius * sqrt(2) beyond the centre, so the box stays in the owned area while its half-width is
    // under (half a grid - the centre's distance from the grid) / sqrt(2); WidestSearchInOwnedArea keeps that margin.
    Context const& context = CurrentContext;
    float outside = 0.0f;
    if (&map == context.map)
        outside = std::sqrt(SquaredGridUnitsFromTaskGrid(context, x, y)) * SIZE_OF_GRIDS;

    float const room = std::max(0.0f, 1.0f - outside / (SIZE_OF_GRIDS / 2.0f));
    return std::min(radius, WidestSearchInOwnedArea() * room);
}

float Acore::MapThreading::WidestSearchInOwnedArea()
{
    // The owned area is rounded at the corners: from anywhere in the task's grid, a box stays in it while its
    // corners are under half a grid away, so its half-width is under half a grid divided by sqrt(2)
    return SIZE_OF_GRIDS / 2.0f * 0.7f;
}

void Acore::MapThreading::CheckSearchBox(Map const& map, float x, float y, float radius)
{
    Context const& context = CurrentContext;
    if (!context.map || IsSearchInOwnedArea(map, x, y, radius))
        return;

    float const reach = std::max(radius, 0.0f);
    std::string what = &map == context.map
        ? Acore::StringFormat("searched cells around ({:.1f}, {:.1f}) within {:.1f} yd, beyond the task's owned area "
            "(grid [{},{}] and {:.1f} yd around it)", x, y, reach, context.gridX, context.gridY, SIZE_OF_GRIDS / 2.0f)
        : Acore::StringFormat("searched cells of map {} instance {}, which updates on its own thread", map.GetId(),
            map.GetInstanceId());
    if (SearchSpellId)
        what += Acore::StringFormat(", for spell {}", SearchSpellId);
    if (&map == context.map)
        what += Acore::StringFormat(", centre {:.1f} yd outside the task's grid",
            std::sqrt(SquaredGridUnitsFromTaskGrid(context, x, y)) * SIZE_OF_GRIDS);
    if (WorldObject const* updating = context.updating)
        what += Acore::StringFormat(", in the update of {} (lanes 0x{:02X}, {:.1f} yd outside the task's grid)",
            updating->GetGUID().ToString(), updating->GetLaneReasons(),
            std::sqrt(SquaredGridUnitsFromTaskGrid(context, updating->GetPublishedPositionX(),
                updating->GetPublishedPositionY())) * SIZE_OF_GRIDS);

    ReportViolation(RULE_SEARCH_REACH, "Cell::Visit", nullptr, what);
}

Acore::MapThreading::ScopedSearchSpell::ScopedSearchSpell(uint32 spellId) : _previous(SearchSpellId)
{
    SearchSpellId = spellId;
}

Acore::MapThreading::ScopedSearchSpell::~ScopedSearchSpell()
{
    SearchSpellId = _previous;
}

bool Acore::MapThreading::IsWritable(WorldObject const* obj)
{
    Context const& context = CurrentContext;
    if (!context.map || !obj)
        return true;

    // Both containers of a visibility link are locked: no other thread can reach what this write changes
    if (PairLockedWrite)
        return true;

    // Another map updates on its own thread, maybe at this moment. An object with no map yet is being created: the
    // rule for objects outside the world below decides
    if (IsOnOtherMap(obj, context.map))
        return false;

    // In the world but in no grid until the end of the pass: only the task that parked it can reach it
    if (uint16 const parkedBy = obj->GetParkedByTask())
        return parkedBy == context.task;

    // An object outside the world (being created, or already removed this tick) has no position that says which task
    // owns it: it belongs to the task that created it or took it out of the world, and to no other. AddToWorld clears
    // the owner, and a task token is never 0, so an object that left the world in a serial step belongs to no task.
    if (!obj->GetPublishedInWorld())
        return context.task && obj->GetOutOfWorldOwnerTask() == context.task;

    return IsInOwnedArea(obj, context.gridX, context.gridY);
}

bool Acore::MapThreading::CanReadContainers(WorldObject const* obj)
{
    Context const& context = CurrentContext;
    if (!context.map || !obj)
        return true;

    if (IsWritable(obj))
        return true;

    // Not changeable by this task, yet frozen for the pass when it stands in the owned area: no other task owns that
    // area, and whatever this task may not change there is changed only outside the colour passes
    if (IsOnOtherMap(obj, context.map) || obj->GetParkedByTask() || !obj->GetPublishedInWorld())
        return false;

    return IsInOwnedArea(obj, context.gridX, context.gridY);
}

bool Acore::MapThreading::CanChangeInColourPass(WorldObject const* obj)
{
    if (!CurrentContext.map || !obj)
        return true;

    if (!IsWritable(obj))
        return false;

    // The lane is written only between passes, so reading it for an object this task may write is race free
    return !obj->IsSerialLane() || !obj->GetPublishedInWorld() || obj->GetParkedByTask();
}

bool Acore::MapThreading::IsSerialInteraction(WorldObject const* a, WorldObject const* b)
{
    if (!CurrentContext.map)
        return false;

    // The counters change only with their unit's owned auras, so a task reads them for units it may change
    for (WorldObject const* obj : { a, b })
        if (Unit const* unit = obj ? obj->ToUnit() : nullptr; unit && unit->HasSerialInteractionAuras())
            return true;

    return false;
}

bool Acore::MapThreading::ColourPassesConfigured()
{
    return sWorld->getIntConfig(CONFIG_MAP_THREADS_PER_MAP) > 1
        || sWorld->getBoolConfig(CONFIG_MAP_THREADS_PER_MAP_EMULATE);
}

bool Acore::MapThreading::IsPositionWritable(float x, float y)
{
    Context const& context = CurrentContext;
    if (!context.map || context.gridX < 0 || context.gridY < 0)
        return true;

    // Strictly under half a grid: two tasks of one colour are a full grid apart, their halves never meet
    return SquaredGridUnitsFromTaskGrid(context, x, y) < 0.25f;
}

bool Acore::MapThreading::IsInOwnedArea(WorldObject const* obj, int32 gridX, int32 gridY, float searchReach)
{
    int32 objectGridX = 0;
    int32 objectGridY = 0;
    // No grid of its own (a position off the map): no task owns it, so the change is left to a serial step
    if (!Map::GetObjectGridCoord(obj, objectGridX, objectGridY))
        return false;

    if (objectGridX == gridX && objectGridY == gridY)
        return true;

    if (std::abs(objectGridX - gridX) > 1 || std::abs(objectGridY - gridY) > 1)
        return false;

    // A neighbour grid can touch two tasks of one colour: each owns the half facing it, strictly under half a grid.
    // The owned area is rounded at the corners, so a search box's corner reaches searchReach * sqrt(2) further.
    float const limit = std::max(0.5f - searchReach * 1.4143f / SIZE_OF_GRIDS, 0.0f);
    return SquaredGridUnitsFromGrid(gridX, gridY, obj->GetPublishedPositionX(), obj->GetPublishedPositionY())
        < limit * limit;
}

uint32 Acore::MapThreading::NewUpdateTick()
{
    // Relaxed: the number only has to differ from every other update's, which fetch_add alone ensures
    uint32 tick = 0;
    while (!tick)
        tick = LastUpdateTick.fetch_add(1, std::memory_order_relaxed) + 1;

    return tick;
}

Acore::MapThreading::TaskUpdate Acore::MapThreading::ClaimUpdate(WorldObject* obj, uint32 tick)
{
    if (obj->GetLastUpdateTick() == tick)
        return TaskUpdate::Skip;

    if (!CanChange(obj))
        return TaskUpdate::Epilogue;

    // One the task may change but that stands outside its grid, too close to or past the edge of its owned area for
    // its own update's searches (a controlled unit far from the root whose task it runs with, an object that moved
    // out this tick): the epilogue updates it, with nothing else running
    if (Context const& context = CurrentContext; context.map
        && !IsInOwnedArea(obj, context.gridX, context.gridY, FOLDED_UNIT_SEARCH_REACH))
        return TaskUpdate::Epilogue;

    obj->SetLastUpdateTick(tick);
    return TaskUpdate::Run;
}

void Acore::MapThreading::ReportViolation(char const* site, WorldObject const* obj)
{
    ReportViolation(IsOnOtherMap(obj, CurrentContext.map) ? RULE_CROSS_MAP_WRITE : RULE_WRITE_NOT_OWNED, site, obj,
        "changed");
}

void Acore::MapThreading::ReportViolation(char const* rule, char const* site, WorldObject const* obj,
    std::string_view what)
{
    Context const& context = CurrentContext;
    uint32 const mapId = context.map ? context.map->GetId() : 0;
    ViolationMode const mode = GetViolationMode();
    bool const otherMap = IsOnOtherMap(obj, context.map);

    if (!site)
        site = "?";

    uint32 const caller = CallerSignature();
    ViolationSink sink;
    bool log = mode == ViolationMode::Stop;
    {
        std::lock_guard<std::mutex> guard(ViolationLock);
        ViolationSite& entry = FindViolationSite(rule, site);
        ++entry.sinceLastSummary[mapId];
        ++entry.total;
        if (CurrentViolationSink)
            sink = CurrentViolationSink;
        else if (entry.logged < VIOLATIONS_LOGGED_PER_SITE)
        {
            ++entry.logged;
            entry.loggedCallers.insert(caller);
            log = true;
        }
        else if (caller && entry.loggedCallers.size() < VIOLATION_CALLERS_LOGGED_PER_SITE)
            log = entry.loggedCallers.insert(caller).second || log;
    }

    if (!sink)
    {
        // A map in Degrade mode drops to one thread whether or not this hit is logged
        if (mode == ViolationMode::Degrade && context.map)
            context.map->RequestDegrade();

        if (!log)
            return;
    }

    ViolationInfo const info = MakeViolationInfo(context, rule, site, mapId, mode, obj, otherMap);
    if (sink)
    {
        sink(info);
        return;
    }

    // What the site did, and to which object: one of another map, or one in a grid some distance from the task's
    std::string done;
    if (!obj)
        done = std::string(what);
    else if (otherMap)
        done = Acore::StringFormat("{} '{}' ({}) on map {} instance {}, which updates on its own thread", what,
            obj->GetName(), obj->GetGUID().ToString(), obj->FindMap()->GetId(), obj->FindMap()->GetInstanceId());
    else
        done = Acore::StringFormat("{} '{}' ({}) in grid [{},{}]{}{}, {:.1f} yd from the task's grid (reach {:.1f} yd)",
            what, obj->GetName(), obj->GetGUID().ToString(), info.objectGridX, info.objectGridY,
            !obj->IsInWorld() ? " (not in the world, owned by another task)" : "",
            obj->IsSerialLane() ? " (serial lane)" : "", info.distance, SIZE_OF_GRIDS / 2.0f);

    std::string const message = Acore::StringFormat("{}: map {}, colour pass {}, grid task [{},{}], rev {}: {} "
        "{}.\n"
        "  This is a missing map-threading rule (a fork feature), not a script bug. See {}.\n"
        "  To keep the server up: MapUpdate.ThreadsPerMap.OnViolation = Degrade, or MapUpdate.ThreadsPerMap = 1.",
        info.rule, info.mapId, ColourOf(info.taskGridX, info.taskGridY), info.taskGridX, info.taskGridY,
        GitRevision::GetHash(), info.site, done, DocLink(info.rule));

    switch (info.mode)
    {
        case ViolationMode::Stop:
            ABORT("{}\n  Writer stack follows.", message);
            break;
        case ViolationMode::Degrade:
            LOG_ERROR("maps.threading", "{}\n  Map {} runs on one thread from its next update. Stack{}", message,
                info.mapId, CaptureStackOffsets());
            break;
        default:
            LOG_WARN("maps.threading", "{}\n  Stack{}", message, CaptureStackOffsets());
            break;
    }
}

uint16 Acore::MapThreading::NewTaskToken()
{
    // Relaxed: the token only has to differ from the other running tasks' tokens, which fetch_add alone ensures
    uint16 token = 0;
    while (!token)
        token = uint16(LastTaskToken.fetch_add(1, std::memory_order_relaxed) + 1);

    return token;
}

bool Acore::MapThreading::IsCrossMapWrite(WorldObject const* obj)
{
    return !PairLockedWrite && IsOnOtherMap(obj, CurrentContext.updatingMap);
}

bool Acore::MapThreading::ScopedPairLockedWrite::Enter()
{
    bool const previous = PairLockedWrite;
    PairLockedWrite = true;
    return previous;
}

void Acore::MapThreading::ScopedPairLockedWrite::Leave(bool previous)
{
    PairLockedWrite = previous;
}

bool Acore::MapThreading::InPairLockedWrite()
{
    return PairLockedWrite;
}

void Acore::MapThreading::ReportSerialCrossMapWrite(char const* site, WorldObject const* obj)
{
    Context const& context = CurrentContext;
    uint32 const mapId = context.updatingMap ? context.updatingMap->GetId() : 0;
    char const* const rule = RULE_CROSS_MAP_WRITE;

    if (!site)
        site = "?";

    ViolationSink sink;
    bool log = false;
    {
        std::lock_guard<std::mutex> guard(ViolationLock);
        ViolationSite& entry = FindViolationSite(rule, site);
        ++entry.sinceLastSummary[mapId];
        ++entry.total;
        if (CurrentViolationSink)
            sink = CurrentViolationSink;
        else if (!entry.serialLogged)
        {
            entry.serialLogged = true;
            log = true;
        }
    }

    if (sink)
    {
        sink(MakeViolationInfo(context, rule, site, mapId, ViolationMode::Report, obj, true));
        return;
    }

    Map const* const objectMap = obj ? obj->FindMap() : nullptr;
    if (!log || !objectMap)
        return;

    LOG_WARN("maps.threading", "{}: map {} serial step, rev {}: {} changed '{}' ({}) on map {} instance {}. The "
        "change was made; this site is logged once.\n  Change another map's objects through MapMgr::AtTickEnd. See "
        "{}.\n  Stack{}", rule, mapId, GitRevision::GetHash(), site, obj->GetName(), obj->GetGUID().ToString(),
        objectMap->GetId(), objectMap->GetInstanceId(), DocLink(rule), CaptureStackOffsets());
}

std::vector<std::string> Acore::MapThreading::DescribeViolationTotals()
{
    std::vector<std::pair<std::string, uint64>> sites;
    {
        std::lock_guard<std::mutex> guard(ViolationLock);
        for (auto const& [site, entry] : ViolationSites)
            if (entry.total)
                sites.emplace_back(site, entry.total);
    }

    std::sort(sites.begin(), sites.end(), [](auto const& a, auto const& b) { return a.second > b.second; });

    std::vector<std::string> lines;
    lines.reserve(sites.size());
    for (auto const& [site, total] : sites)
        lines.push_back(Acore::StringFormat("{}: {}", site, total));

    return lines;
}

void Acore::MapThreading::SetViolationSink(ViolationSink sink)
{
    std::lock_guard<std::mutex> guard(ViolationLock);
    CurrentViolationSink = std::move(sink);
}

Acore::MapThreading::ScopedMapUpdate::ScopedMapUpdate(Map* map) : _previous(CurrentContext.updatingMap)
{
    CurrentContext.updatingMap = map;
}

Acore::MapThreading::ScopedMapUpdate::~ScopedMapUpdate()
{
    CurrentContext.updatingMap = _previous;
}

Acore::MapThreading::ScopedColourPass::ScopedColourPass(Map* map, [[maybe_unused]] uint8 colour, int32 gridX,
    int32 gridY)
    : _previous(CurrentContext)
{
    ASSERT(map);
    ASSERT(gridX >= 0 && gridX < MAX_NUMBER_OF_GRIDS && gridY >= 0 && gridY < MAX_NUMBER_OF_GRIDS);
    ASSERT(colour == GridColourIndex(gridX, gridY), "a grid task runs in its own grid's colour pass");

    ArmChecks();
    Context& context = CurrentContext;
    context.map = map;
    context.workerIndex = 0;
    context.gridX = gridX;
    context.gridY = gridY;
    context.task = NewTaskToken();
}

Acore::MapThreading::ScopedColourPass::~ScopedColourPass()
{
    CurrentContext = _previous;
}

namespace
{
    using SiteCounts = std::vector<std::pair<std::string, uint64>>;

    // The violation counts of map since the last take, by site and busiest first; resets them
    SiteCounts TakeSiteCounts(Map const* map)
    {
        uint32 const mapId = map ? map->GetId() : 0;
        SiteCounts sites;

        {
            std::lock_guard<std::mutex> guard(ViolationLock);
            for (auto& [site, entry] : ViolationSites)
            {
                auto itr = entry.sinceLastSummary.find(mapId);
                if (itr == entry.sinceLastSummary.end() || !itr->second)
                    continue;

                sites.emplace_back(site, itr->second);
                itr->second = 0;
            }
        }

        std::sort(sites.begin(), sites.end(), [](auto const& a, auto const& b) { return a.second > b.second; });
        return sites;
    }

    // "site=count, ..." in the order of sites, "none" when there are none
    std::string FormatSiteCounts(SiteCounts const& sites)
    {
        if (sites.empty())
            return "none";

        std::string summary;
        for (auto const& [site, count] : sites)
        {
            if (!summary.empty())
                summary += ", ";

            summary += site + "=" + std::to_string(count);
        }

        return summary;
    }
}

std::string Acore::MapThreading::TakeViolationSummary(Map const* map)
{
    return FormatSiteCounts(TakeSiteCounts(map));
}

void Acore::MapThreading::ParkedAdds::Park(WorldObject* obj, bool checkTransport)
{
    ASSERT(CurrentContext.task, "only a grid task of a colour pass parks an add");
    obj->SetParkedByTask(CurrentContext.task);
    _entries.push_back({ obj, checkTransport });
}

bool Acore::MapThreading::ParkedAdds::Forget(WorldObject* obj)
{
    auto itr = std::find_if(_entries.begin(), _entries.end(),
        [obj](Entry const& entry) { return entry.object == obj; });
    if (itr == _entries.end())
        return false;

    _entries.erase(itr);
    obj->SetParkedByTask(0);
    return true;
}

void Acore::MapThreading::ParkedAdds::Append(ParkedAdds const& other, std::size_t begin, std::size_t end)
{
    _entries.insert(_entries.end(), other._entries.begin() + std::ptrdiff_t(begin),
        other._entries.begin() + std::ptrdiff_t(end));
}

void Acore::MapThreading::ParkedAdds::Drain(std::function<void(WorldObject* obj, bool checkTransport)> const& add)
{
    // Taken out first, so the list is empty while the adds run
    std::vector<Entry> entries;
    entries.swap(_entries);

    for (Entry const& entry : entries)
    {
        entry.object->SetParkedByTask(0);
        add(entry.object, entry.checkTransport);
    }
}

void Acore::MapThreading::RetireList::Append(RetireList& other)
{
    if (_objects.empty())
    {
        _objects.swap(other._objects);
        return;
    }

    _objects.insert(_objects.end(), other._objects.begin(), other._objects.end());
    other._objects.clear();
}

void Acore::MapThreading::RetireList::UnlinkAll()
{
    // By index: the entries are copied out, so the list itself is never read across an Unlink() call
    for (std::size_t i = 0; i < _objects.size(); ++i)
    {
        RetiredObject const retired = _objects[i];
        if (retired.unlinkObject)
            retired.unlinkObject(retired.object);
    }
}

void Acore::MapThreading::RetireList::FreeAll()
{
    bool const wasInFreeStep = InFreeStep;
    InFreeStep = true;

    for (std::size_t i = 0; i < _objects.size(); ++i)
    {
        RetiredObject const retired = _objects[i];
        retired.freeObject(retired.object);
    }

    _objects.clear();
    InFreeStep = wasInFreeStep;
}

void Acore::MapThreading::BeginMapUpdate()
{
    MapUpdatesRunning.fetch_add(1, std::memory_order_acq_rel);
}

void Acore::MapThreading::EndMapUpdate()
{
    [[maybe_unused]] uint32 const previous = MapUpdatesRunning.fetch_sub(1, std::memory_order_acq_rel);
    ASSERT(previous > 0, "EndMapUpdate without a matching BeginMapUpdate");
}

bool Acore::MapThreading::IsMapUpdateRunning()
{
    return MapUpdatesRunning.load(std::memory_order_acquire) != 0;
}

bool Acore::MapThreading::InDrainFreeStep()
{
    return InFreeStep;
}

uint32 Acore::MapThreading::GetWorldDrainCount()
{
    return WorldDrains.load(std::memory_order_relaxed);
}

void Acore::MapThreading::CountWorldDrain()
{
    WorldDrains.fetch_add(1, std::memory_order_relaxed);
}

void Acore::MapThreading::CheckSameTick(uint32 drainCount)
{
    ASSERT(drainCount == GetWorldDrainCount(), "A TickBound pointer was used after the tick that captured it ended "
        "(%u world drain(s) later)", GetWorldDrainCount() - drainCount);
}

void Acore::MapThreading::ReleaseRetired(RetireList& list)
{
    if (list.IsEmpty())
        return;

    if (!IsMapUpdateRunning() || InFreeStep)
    {
        list.Drain();
        return;
    }

    sMapMgr->RetireToWorldDrain(list);
}

void Acore::MapThreading::Detail::Retire(RetiredObject const& retired, Map* ownMap, bool toWorldDrain)
{
    ASSERT(!InFreeStep, "DeferDelete called by a destructor that a drain's free step runs. A destructor frees only "
        "its own memory and private sub-objects; free other objects in the type's Unlink(), which runs first. "
        "See doc/MapThreading.md.");

    if (!IsMapUpdateRunning())
    {
        if (retired.unlinkObject)
            retired.unlinkObject(retired.object);

        retired.freeObject(retired.object);
        return;
    }

    if (!toWorldDrain)
    {
        // Inside a grid task the task's map frees it: no other task of the pass reaches the task's objects
        Map* const map = CurrentContext.map ? CurrentContext.map : ownMap;
        if (map)
        {
            map->RetireObject(retired);
            return;
        }
    }

    sMapMgr->RetireToWorldDrain(retired);
}

char const* Acore::MapThreading::GetRetiredKindName(RetiredKind kind)
{
    switch (kind)
    {
        case RetiredKind::Player:
            return "player";
        case RetiredKind::Creature:
            return "creature";
        case RetiredKind::GameObject:
            return "gameobject";
        case RetiredKind::DynamicObject:
            return "dynamicobject";
        case RetiredKind::Corpse:
            return "corpse";
        case RetiredKind::OtherWorldObject:
            return "other world object";
        default:
            return "other";
    }
}

std::string_view Acore::MapThreading::ShortFunctionName(char const* functionName)
{
    std::string_view name(functionName);
    // A lambda is named after the function around it: GCC writes "Scope::Function()::<lambda(...)>", MSVC writes
    // "void __cdecl Scope::Function::<lambda_1>::operator ()(...) const"
    if (std::size_t const lambda = name.find("::<lambda"); lambda != std::string_view::npos)
        name = name.substr(0, lambda);

    if (std::size_t const params = name.find('('); params != std::string_view::npos)
        name = name.substr(0, params);

    if (std::size_t const space = name.rfind(' '); space != std::string_view::npos)
        name.remove_prefix(space + 1);

    return name;
}

char const* Acore::MapThreading::GetReplaySiteName(ReplaySite site)
{
    switch (site)
    {
        case ReplaySite::Melee:
            return "melee";
        case ReplaySite::Proc:
            return "proc";
        case ReplaySite::PeriodicTick:
            return "periodic tick";
        case ReplaySite::SpellHit:
            return "spell hit";
        default:
            return "?";
    }
}

char const* Acore::MapThreading::GetReplayCauseName(ReplayCause cause)
{
    switch (cause)
    {
        case ReplayCause::ActorSerialLane:
            return "actor serial lane";
        case ReplayCause::ActorNotOwned:
            return "actor not owned";
        case ReplayCause::TargetSerialLane:
            return "target serial lane";
        case ReplayCause::TargetNotOwned:
            return "target not owned";
        case ReplayCause::SerialAura:
            return "serial aura";
        default:
            return "?";
    }
}

char const* Acore::MapThreading::GetQueuedKindName(QueuedKind kind)
{
    switch (kind)
    {
        case QueuedKind::OwnerOp:
            return "owner ops";
        case QueuedKind::InteractionOp:
            return "interaction replays";
        case QueuedKind::PassEnd:
            return "pass-end ops";
        case QueuedKind::OtherMap:
            return "other-map ops";
        default:
            return "?";
    }
}

void Acore::MapThreading::ClassifierCounts::Add(ClassifierCounts const& other)
{
    for (std::size_t i = 0; i < queued.size(); ++i)
        queued[i] += other.queued[i];

    ownerOpsBeforeOwnerRan += other.ownerOpsBeforeOwnerRan;
    for (std::size_t i = 0; i < freed.size(); ++i)
        freed[i] += other.freed[i];

    for (std::size_t site = 0; site < replays.size(); ++site)
        for (std::size_t cause = 0; cause < replays[site].size(); ++cause)
            replays[site][cause] += other.replays[site][cause];

    for (auto const& [spellId, count] : other.serialAuraSpells)
        serialAuraSpells[spellId] += count;
}

Acore::MapThreading::ViolationCounts Acore::MapThreading::TakeViolationCounts(Map const* map)
{
    SiteCounts const sites = TakeSiteCounts(map);
    ViolationCounts counts;
    counts.summary = FormatSiteCounts(sites);
    if (sites.empty())
        return counts;

    // Sites are keyed "<rule> <site>"
    std::unordered_map<std::string, uint64> byRule;
    for (auto const& [site, count] : sites)
        byRule[site.substr(0, site.find(' '))] += count;

    counts.byRule.assign(byRule.begin(), byRule.end());
    std::sort(counts.byRule.begin(), counts.byRule.end(),
        [](auto const& a, auto const& b) { return a.second > b.second; });
    return counts;
}

namespace
{
    constexpr uint32 TICK_END_REPORT_INTERVAL_MS = 60 * IN_MILLISECONDS;

    struct QueueDepthProvider
    {
        std::string name;
        std::function<std::size_t()> depth;
    };

    std::mutex QueueDepthProvidersLock;
    // mt-check: allow MT020 every access holds QueueDepthProvidersLock
    std::vector<QueueDepthProvider> QueueDepthProviders;

    // What RecordTickEnd adds up between two reports
    struct TickEndTotals
    {
        uint32 ticks = 0;
        uint64 ops = 0;
        std::size_t mostOps = 0;
        double tickEndMs = 0.0;
        double drainMs = 0.0;
        uint32 elapsedMs = 0;
    };

    // mt-check: allow MT020 read and written only by RecordTickEnd, which MapMgr::Update calls on the world thread
    TickEndTotals TickEndStats;
}

void Acore::MapThreading::RegisterQueueDepthProvider(std::string name, std::function<std::size_t()> depth)
{
    if (!depth)
        return;

    std::lock_guard<std::mutex> guard(QueueDepthProvidersLock);
    QueueDepthProviders.push_back({ std::move(name), std::move(depth) });
}

void Acore::MapThreading::RecordTickEnd(std::size_t tickEndOps, double tickEndMs, double drainMs, uint32 diff)
{
    TickEndTotals& totals = TickEndStats;
    ++totals.ticks;
    totals.ops += tickEndOps;
    totals.mostOps = std::max(totals.mostOps, tickEndOps);
    totals.tickEndMs += tickEndMs;
    totals.drainMs += drainMs;
    totals.elapsedMs += diff;
    if (totals.elapsedMs < TICK_END_REPORT_INTERVAL_MS)
        return;

    double const ticks = double(totals.ticks);
    std::string queues;
    {
        std::lock_guard<std::mutex> guard(QueueDepthProvidersLock);
        for (QueueDepthProvider const& provider : QueueDepthProviders)
        {
            uint64 const depth = provider.depth();
            queues += Acore::StringFormat("{}{}={}", queues.empty() ? "" : ", ", provider.name, depth);
            METRIC_VALUE("map_threading_queue_depth", depth, METRIC_TAG("queue", provider.name));
        }
    }

    LOG_INFO("maps.threading", "Tick end ({} ticks): tick-end queue {} ops ({:.1f}/tick, most {}), {:.2f} ms/tick; "
        "world drain {:.2f} ms/tick; queue depths: {}", totals.ticks, totals.ops, double(totals.ops) / ticks,
        totals.mostOps, totals.tickEndMs / ticks, totals.drainMs / ticks, queues.empty() ? "none registered" : queues);

    METRIC_VALUE("map_threading_tick_end_ops", totals.ops);
    METRIC_VALUE("map_threading_tick_end_ms", totals.tickEndMs / ticks);
    METRIC_VALUE("map_threading_world_drain_ms", totals.drainMs / ticks);

    totals = TickEndTotals();
}
