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
#include "Log.h"
#include "Map.h"
#include "Object.h"
#include "StringFormat.h"
#include <algorithm>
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
    std::unordered_map<std::string, ViolationSite> ViolationSites;

    thread_local MapThreading::Context CurrentContext;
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

    // Position in grid units, laid out as Acore::ComputeGridCoord: grid g spans [g, g + 1)
    float const gridUnitsX = float(CENTER_GRID_ID) - x / SIZE_OF_GRIDS;
    float const gridUnitsY = float(CENTER_GRID_ID) - y / SIZE_OF_GRIDS;

    // Distance to the task grid's bounding box, in grid units
    float const dx = std::max({ float(context.gridX) - gridUnitsX, 0.0f, gridUnitsX - float(context.gridX + 1) });
    float const dy = std::max({ float(context.gridY) - gridUnitsY, 0.0f, gridUnitsY - float(context.gridY + 1) });

    // Strictly under half a grid: two tasks of one colour are a full grid apart, their halves never meet
    return dx * dx + dy * dy < 0.25f;
}

void MapThreading::ReportViolation(char const* site, WorldObject const* obj)
{
    Context const& context = CurrentContext;
    uint32 const mapId = context.map ? context.map->GetId() : 0;

    int32 gridX = -1;
    int32 gridY = -1;
    if (obj)
        Map::GetObjectGridCoord(obj, gridX, gridY);

    bool log = false;
    {
        std::lock_guard<std::mutex> guard(ViolationLock);
        ViolationSite& entry = ViolationSites[site ? site : "?"];
        ++entry.sinceLastSummary[mapId];
        if (entry.logged < VIOLATIONS_LOGGED_PER_SITE)
        {
            ++entry.logged;
            log = true;
        }
    }

    if (log)
        LOG_WARN("maps.threading", "Ownership violation at {}: object {} in grid [{},{}] written from the task of "
            "grid [{},{}] on map {}; stack{}", site ? site : "?", obj ? obj->GetGUID().ToString() : "<null>", gridX,
            gridY, context.gridX, context.gridY, mapId, CaptureStackOffsets());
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
