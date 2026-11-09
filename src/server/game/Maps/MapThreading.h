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
#include <functional>
#include <string>

class Map;
class WorldObject;

// Thread ownership for maps updated by several threads (MapUpdate.ThreadsPerMap > 1).
// A continent tick runs four parallel phases; in each, every task owns one grid of one
// colour and may write objects in that grid and its eight neighbours (always a different
// colour, hence idle). See modules/mod-playerbots/.agents/plans/bot-perf/bot-perf.INTRAMAP.DESIGN.md
namespace MapThreading
{
    struct Context
    {
        Map* map = nullptr;         // map whose parallel phase this thread is running; nullptr outside a phase
        uint32 workerIndex = 0;     // slot into the map's per-worker scratch; 0 is the map's own update thread
        int32 gridX = -1;           // grid of the task being run; -1 outside a task
        int32 gridY = -1;
    };

    // What a broken threading rule does (MapUpdate.ThreadsPerMap.OnViolation)
    enum class ViolationMode : uint8
    {
        Report,     // logs the first hits of each rule and site with a stack, counts the rest
        Degrade,    // logs at ERROR and runs the map with one thread from its next update
        Stop        // stops the server through ABORT, so the crash handler writes a stack and a dump
    };

    // Rule IDs, named in every message so a hit can be looked up in doc/MapThreading.md
    constexpr char const* RULE_WRITE_NOT_OWNED = "MT-R01";   // a task changed an object it does not own

    // One broken rule, as ReportViolation logs it or hands it to the sink
    struct ViolationInfo
    {
        char const* rule = nullptr;             // RULE_* id
        char const* site = nullptr;             // function that broke the rule, as given to ReportViolation
        uint32 mapId = 0;                       // 0 also outside a parallel phase
        int32 taskGridX = -1;                   // grid of the running task; -1 outside a task
        int32 taskGridY = -1;
        int32 objectGridX = -1;                 // grid of the object (Map::GetObjectGridCoord); -1 when unknown
        int32 objectGridY = -1;
        float distance = 0.0f;                  // yards from the edge of the task's grid to the object
        ViolationMode mode = ViolationMode::Report;     // MapUpdate.ThreadsPerMap.OnViolation when it was reported
    };

    using ViolationSink = std::function<void(ViolationInfo const&)>;

    Context& Current();             // thread_local
    bool InParallelPhase();         // Current().map != nullptr
    bool IsWritable(WorldObject const* obj);
    // Whether the running task owns the position: inside its grid, or within half a grid of it. True outside a phase.
    bool IsPositionWritable(float x, float y);
    // Handles a broken rule as MapUpdate.ThreadsPerMap.OnViolation says; site is the function that broke it
    void ReportViolation(char const* site, WorldObject const* obj);
    std::string TakeViolationSummary(Map const* map);                 // "site=count, ..." for this map since the last call, busiest first

    // Test seam: while a sink is set, ReportViolation counts each hit for the summary and hands it to the sink
    // instead of logging, degrading the map or stopping the server, whatever the mode. An empty function restores
    // normal handling. The sink runs on the reporting thread; set it while no map runs colour passes.
    void SetViolationSink(ViolationSink sink);

    // Test seam: makes the current thread look like the grid task of (gridX, gridY) in a colour pass of map, for the
    // checks above, and restores the previous context when it goes out of scope. It sets the thread's context only:
    // map->IsParallelPhase() stays false, so Map::CanWriteNow, RunOnOwner and DeferToPhaseEnd behave as outside a
    // phase. colour must be the grid's own, (gridX & 1) | ((gridY & 1) << 1); it is asserted, not stored.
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
}

#ifdef ACORE_MAP_THREAD_CHECKS
#define MT_ASSERT_WRITABLE(obj) \
    do { if (MapThreading::InParallelPhase() && !MapThreading::IsWritable(obj)) MapThreading::ReportViolation(__FUNCTION__, obj); } while (0)
#else
#define MT_ASSERT_WRITABLE(obj) ((void)0)
#endif

#endif // ACORE_MAP_THREADING_H
