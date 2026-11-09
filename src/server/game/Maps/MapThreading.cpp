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
#include "Object.h"
#include "StringFormat.h"
#include "World.h"
#include <algorithm>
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
    std::unordered_map<std::string, ViolationSite> ViolationSites;   // keyed by "<rule> <site>"

    thread_local MapThreading::Context CurrentContext;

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

    bool log = mode == ViolationMode::Stop;
    {
        std::lock_guard<std::mutex> guard(ViolationLock);
        ViolationSite& entry = ViolationSites[Acore::StringFormat("{} {}", rule, site)];
        ++entry.sinceLastSummary[mapId];
        if (entry.logged < VIOLATIONS_LOGGED_PER_SITE)
        {
            ++entry.logged;
            log = true;
        }
    }

    // A map in Degrade mode drops to one thread whether or not this hit is logged
    if (mode == ViolationMode::Degrade && context.map)
        context.map->RequestDegrade();

    if (!log)
        return;

    int32 gridX = -1;
    int32 gridY = -1;
    float distance = 0.0f;
    std::string object = "<null>";
    if (obj)
    {
        Map::GetObjectGridCoord(obj, gridX, gridY);
        distance = std::sqrt(SquaredGridUnitsFromTaskGrid(context, obj->GetPositionX(), obj->GetPositionY()))
            * SIZE_OF_GRIDS;
        object = Acore::StringFormat("'{}' ({})", obj->GetName(), obj->GetGUID().ToString());
    }

    std::string const message = Acore::StringFormat("{}: map {}, colour pass {}, grid task [{},{}], rev {}: {} "
        "changed {} in grid [{},{}], {:.1f} yd from the task's grid (reach {:.1f} yd).\n"
        "  This is a missing map-threading rule (a fork feature), not a script bug. See doc/MapThreading.md.\n"
        "  To keep the server up: MapUpdate.ThreadsPerMap.OnViolation = Degrade, or MapUpdate.ThreadsPerMap = 1.",
        rule, mapId, ColourOf(context.gridX, context.gridY), context.gridX, context.gridY, GitRevision::GetHash(),
        site, object, gridX, gridY, distance, SIZE_OF_GRIDS / 2.0f);

    switch (mode)
    {
        case ViolationMode::Stop:
            ABORT("{}\n  Writer stack follows.", message);
            break;
        case ViolationMode::Degrade:
            LOG_ERROR("maps.threading", "{}\n  Map {} runs on one thread from its next update. Stack{}", message,
                mapId, CaptureStackOffsets());
            break;
        default:
            LOG_WARN("maps.threading", "{}\n  Stack{}", message, CaptureStackOffsets());
            break;
    }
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
