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
#include "GitRevision.h"
#include "Log.h"
#include "Map.h"
#include "MapMgr.h"
#include "Object.h"
#include "StringFormat.h"
#include "World.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#if AC_PLATFORM == AC_PLATFORM_WINDOWS
// Declared here instead of including windows.h into the game library
extern "C" __declspec(dllimport) unsigned short __stdcall RtlCaptureStackBackTrace(unsigned long framesToSkip,
    unsigned long framesToCapture, void** backTrace, unsigned long* backTraceHash);
extern "C" char __ImageBase;
#endif

namespace
{
    constexpr uint32 VIOLATIONS_LOGGED_PER_SITE = 20;

    struct ViolationSite
    {
        uint64 logged = 0;
        std::unordered_map<uint32 /*mapId*/, uint64> sinceLastSummary;
    };

    // Return addresses of the calling stack as offsets into worldserver.exe, symbolized offline against the PDB
    // (bot-perf.symbolize_offsets.py). Empty where stack capture is not implemented.
    std::string CaptureStackOffsets()
    {
        std::string out;
#if AC_PLATFORM == AC_PLATFORM_WINDOWS
        void* frames[32];
        unsigned short const count = RtlCaptureStackBackTrace(2, 32, frames, nullptr);
        uintptr_t const base = reinterpret_cast<uintptr_t>(&__ImageBase);
        for (unsigned short i = 0; i < count; ++i)
        {
            uintptr_t const address = reinterpret_cast<uintptr_t>(frames[i]);
            out += address >= base ? Acore::StringFormat(" +{:x}", address - base) : std::string(" ?");
        }
#endif
        return out;
    }

    std::mutex ViolationLock;
    // mt-check: allow MT020 every access holds ViolationLock
    std::unordered_map<std::string, ViolationSite> ViolationSites;   // keyed by "<rule> <site>"
    // mt-check: allow MT020 every access holds ViolationLock
    MapThreading::ViolationSink CurrentViolationSink;               // empty outside tests

    thread_local MapThreading::Context CurrentContext;

    std::atomic<uint32> MapUpdatesRunning{0};       // see MapThreading::IsMapUpdateRunning
    thread_local bool InFreeStep = false;           // see MapThreading::InDrainFreeStep

    MapThreading::ViolationMode GetViolationMode()
    {
        std::string_view const mode = sWorld->getStringConfig(CONFIG_MAP_THREADS_PER_MAP_ON_VIOLATION);
        if (mode == "Stop")
            return MapThreading::ViolationMode::Stop;

        if (mode == "Degrade")
            return MapThreading::ViolationMode::Degrade;

        return MapThreading::ViolationMode::Report;
    }

    // Squared distance from the running task's grid to the position, in grid units; grid g spans [g, g + 1) the
    // way Acore::ComputeGridCoord lays them out
    float SquaredGridUnitsFromTaskGrid(MapThreading::Context const& context, float x, float y)
    {
        float const gridUnitsX = float(CENTER_GRID_ID) - x / SIZE_OF_GRIDS;
        float const gridUnitsY = float(CENTER_GRID_ID) - y / SIZE_OF_GRIDS;

        float const dx = std::max({ float(context.gridX) - gridUnitsX, 0.0f, gridUnitsX - float(context.gridX + 1) });
        float const dy = std::max({ float(context.gridY) - gridUnitsY, 0.0f, gridUnitsY - float(context.gridY + 1) });
        return dx * dx + dy * dy;
    }

    MapThreading::ViolationInfo MakeViolationInfo(MapThreading::Context const& context, char const* rule,
        char const* site, uint32 mapId, MapThreading::ViolationMode mode, WorldObject const* obj)
    {
        MapThreading::ViolationInfo info;
        info.rule = rule;
        info.site = site;
        info.mapId = mapId;
        info.taskGridX = context.gridX;
        info.taskGridY = context.gridY;
        info.mode = mode;
        if (obj)
        {
            Map::GetObjectGridCoord(obj, info.objectGridX, info.objectGridY);
            info.distance = std::sqrt(SquaredGridUnitsFromTaskGrid(context, obj->GetPositionX(),
                obj->GetPositionY())) * SIZE_OF_GRIDS;
        }

        return info;
    }

    // Colour pass of a grid, A to D, as Map::BuildGridTasks assigns them
    char ColourOf(int32 gridX, int32 gridY)
    {
        if (gridX < 0 || gridY < 0)
            return '?';

        return char('A' + ((gridX & 1) | ((gridY & 1) << 1)));
    }
}

MapThreading::Context& MapThreading::Current()
{
    return CurrentContext;
}

bool MapThreading::InParallelPhase()
{
    return CurrentContext.map != nullptr;
}

bool MapThreading::IsWritable(WorldObject const* obj)
{
    Context const& context = CurrentContext;
    if (!context.map || !obj)
        return true;

    if (obj->FindMap() != context.map)
        return true;

    // An object outside the world (being created, or already removed this tick) is reachable only through whoever
    // holds its pointer; its position says nothing about which task may write it
    if (!obj->IsInWorld())
        return true;

    int32 gridX = 0;
    int32 gridY = 0;
    if (!Map::GetObjectGridCoord(obj, gridX, gridY))
        return true;

    if (gridX == context.gridX && gridY == context.gridY)
        return true;

    if (std::abs(gridX - context.gridX) > 1 || std::abs(gridY - context.gridY) > 1)
        return false;

    // A neighbour grid can touch two tasks of the running colour: each owns the half facing it
    return IsPositionWritable(obj->GetPositionX(), obj->GetPositionY());
}

bool MapThreading::IsPositionWritable(float x, float y)
{
    Context const& context = CurrentContext;
    if (!context.map || context.gridX < 0 || context.gridY < 0)
        return true;

    // Strictly under half a grid: two tasks of one colour are a full grid apart, their halves never meet
    return SquaredGridUnitsFromTaskGrid(context, x, y) < 0.25f;
}

void MapThreading::ReportViolation(char const* site, WorldObject const* obj)
{
    Context const& context = CurrentContext;
    uint32 const mapId = context.map ? context.map->GetId() : 0;
    ViolationMode const mode = GetViolationMode();
    char const* const rule = RULE_WRITE_NOT_OWNED;

    if (!site)
        site = "?";

    ViolationSink sink;
    bool log = mode == ViolationMode::Stop;
    {
        std::lock_guard<std::mutex> guard(ViolationLock);
        ViolationSite& entry = ViolationSites[Acore::StringFormat("{} {}", rule, site)];
        ++entry.sinceLastSummary[mapId];
        if (CurrentViolationSink)
            sink = CurrentViolationSink;
        else if (entry.logged < VIOLATIONS_LOGGED_PER_SITE)
        {
            ++entry.logged;
            log = true;
        }
    }

    if (!sink)
    {
        // A map in Degrade mode drops to one thread whether or not this hit is logged
        if (mode == ViolationMode::Degrade && context.map)
            context.map->RequestDegrade();

        if (!log)
            return;
    }

    ViolationInfo const info = MakeViolationInfo(context, rule, site, mapId, mode, obj);
    if (sink)
    {
        sink(info);
        return;
    }

    std::string const object = obj ? Acore::StringFormat("'{}' ({})", obj->GetName(), obj->GetGUID().ToString())
        : std::string("<null>");

    std::string const message = Acore::StringFormat("{}: map {}, colour pass {}, grid task [{},{}], rev {}: {} "
        "changed {} in grid [{},{}], {:.1f} yd from the task's grid (reach {:.1f} yd).\n"
        "  This is a missing map-threading rule (a fork feature), not a script bug. See doc/MapThreading.md.\n"
        "  To keep the server up: MapUpdate.ThreadsPerMap.OnViolation = Degrade, or MapUpdate.ThreadsPerMap = 1.",
        info.rule, info.mapId, ColourOf(info.taskGridX, info.taskGridY), info.taskGridX, info.taskGridY,
        GitRevision::GetHash(), info.site, object, info.objectGridX, info.objectGridY, info.distance,
        SIZE_OF_GRIDS / 2.0f);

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

void MapThreading::SetViolationSink(ViolationSink sink)
{
    std::lock_guard<std::mutex> guard(ViolationLock);
    CurrentViolationSink = std::move(sink);
}

MapThreading::ScopedColourPass::ScopedColourPass(Map* map, [[maybe_unused]] uint8 colour, int32 gridX, int32 gridY)
    : _previous(CurrentContext)
{
    ASSERT(map);
    ASSERT(gridX >= 0 && gridX < MAX_NUMBER_OF_GRIDS && gridY >= 0 && gridY < MAX_NUMBER_OF_GRIDS);
    ASSERT(colour == ((gridX & 1) | ((gridY & 1) << 1)), "a grid task runs in its own grid's colour pass");

    Context& context = CurrentContext;
    context.map = map;
    context.workerIndex = 0;
    context.gridX = gridX;
    context.gridY = gridY;
}

MapThreading::ScopedColourPass::~ScopedColourPass()
{
    CurrentContext = _previous;
}

std::string MapThreading::TakeViolationSummary(Map const* map)
{
    uint32 const mapId = map ? map->GetId() : 0;
    std::vector<std::pair<std::string, uint64>> counts;

    {
        std::lock_guard<std::mutex> guard(ViolationLock);
        for (auto& [site, entry] : ViolationSites)
        {
            auto itr = entry.sinceLastSummary.find(mapId);
            if (itr == entry.sinceLastSummary.end() || !itr->second)
                continue;

            counts.emplace_back(site, itr->second);
            itr->second = 0;
        }
    }

    if (counts.empty())
        return "none";

    std::sort(counts.begin(), counts.end(), [](auto const& a, auto const& b) { return a.second > b.second; });

    std::string summary;
    for (auto const& [site, count] : counts)
    {
        if (!summary.empty())
            summary += ", ";

        summary += site + "=" + std::to_string(count);
    }

    return summary;
}

void MapThreading::RetireList::Append(RetireList& other)
{
    if (_objects.empty())
    {
        _objects.swap(other._objects);
        return;
    }

    _objects.insert(_objects.end(), other._objects.begin(), other._objects.end());
    other._objects.clear();
}

void MapThreading::RetireList::UnlinkAll()
{
    // By index: the entries are copied out, so the list itself is never read across an Unlink() call
    for (std::size_t i = 0; i < _objects.size(); ++i)
    {
        RetiredObject const retired = _objects[i];
        if (retired.unlinkObject)
            retired.unlinkObject(retired.object);
    }
}

void MapThreading::RetireList::FreeAll()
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

void MapThreading::BeginMapUpdate()
{
    MapUpdatesRunning.fetch_add(1, std::memory_order_acq_rel);
}

void MapThreading::EndMapUpdate()
{
    [[maybe_unused]] uint32 const previous = MapUpdatesRunning.fetch_sub(1, std::memory_order_acq_rel);
    ASSERT(previous > 0, "EndMapUpdate without a matching BeginMapUpdate");
}

bool MapThreading::IsMapUpdateRunning()
{
    return MapUpdatesRunning.load(std::memory_order_acquire) != 0;
}

bool MapThreading::InDrainFreeStep()
{
    return InFreeStep;
}

void MapThreading::ReleaseRetired(RetireList& list)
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

void MapThreading::Detail::Retire(RetiredObject const& retired, Map* ownMap, bool toWorldDrain)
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
