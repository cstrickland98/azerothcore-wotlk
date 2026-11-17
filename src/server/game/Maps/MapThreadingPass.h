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

#ifndef ACORE_MAP_THREADING_PASS_H
#define ACORE_MAP_THREADING_PASS_H

#include "Define.h"
#include "GridDefines.h"
#include "MapThreading.h"
#include "ObjectGuid.h"
#include <atomic>
#include <cstddef>
#include <functional>
#include <unordered_map>
#include <utility>
#include <vector>

class Corpse;
class Creature;
class DynamicObject;
class GameObject;
class Object;
class Player;
class Unit;
class WorldObject;

// Per-worker containers of a map updated by several threads (MapUpdate.ThreadsPerMap > 1), filled while a
// colour pass runs and merged into the map's own containers at the pass boundary
struct MapWorkerScratch
{
    struct DeferredOp
    {
        ObjectGuid target;                                  // empty: run with nullptr
        std::function<void(WorldObject*)> fn;
        char const* site;                                   // function that queued it, named if it throws
        bool evenOutOfWorld = false;                        // run for a target no longer in the world
    };

    // AddUpdateObject (true) / RemoveUpdateObject (false) in call order; the pointers are keys only, a removed
    // object can be freed before the pass ends (Item::SetState(ITEM_REMOVED))
    std::vector<std::pair<Object*, bool>> updateObjectLog;
    std::vector<WorldObject*> removeList;                   // AddObjectToRemoveList
    std::vector<std::pair<ObjectGuid, WorldObject*>> removedThisTick;   // NoteRemovedFromWorldDuringPass
    std::vector<Unit*> delayedVisibility;                   // registered this tick, carried to the next one
    std::vector<Unit*> delayedVisibilitySerial;             // bucketed units that left their task's grid
    std::vector<Creature*> creaturesToMove;
    std::vector<GameObject*> goToMove;
    std::vector<DynamicObject*> dynToMove;
    std::vector<WorldObject*> updatableRemove;
    std::vector<GridCoord> gridLoads;
    std::vector<DeferredOp> deferred;
    std::vector<Corpse*> corpsesToDelete;                   // DeleteCorpse during the pass
    std::vector<Player*> epiloguePlayers;                   // left their task's owned area before it ran
    std::vector<WorldObject*> epilogueObjects;              // see Acore::MapThreading::ClaimUpdate
    Acore::MapThreading::RetireList retired;                       // DeferDelete in this worker's grid tasks
    Acore::MapThreading::ParkedAdds parkedAdds;                    // AddToMap outside the task's owned area

    // Where each grid task this worker ran in the pass starts in deferred and parkedAdds: FinishPass merges them
    // task by task in grid-index order, whichever worker ran which task
    struct TaskMark
    {
        uint32 gridIndex{0};                                // y * MAX_NUMBER_OF_GRIDS + x
        std::size_t deferredBegin{0};
        std::size_t parkedAddsBegin{0};
    };
    std::vector<TaskMark> taskMarks;

    double heaviestTaskMs{0.0};
    uint32 heaviestTaskX{0};
    uint32 heaviestTaskY{0};
    uint32 heaviestTaskPlayers{0};
    uint32 heaviestTaskAlliance{0}; // Alliance players among heaviestTaskPlayers
    double passBusyMs{0.0};         // time this worker spent in grid tasks during the current pass
    // Ops queued in this pass by the function that queued them (std::source_location::function_name)
    std::unordered_map<char const*, uint32> queuedBySite;
    // MapUpdate.ThreadsPerMap.Classifier: what this worker's grid tasks handed on, added up by the per-minute report
    Acore::MapThreading::ClassifierCounts classifier;

    // Grid of the task this worker is running (y * MAX_NUMBER_OF_GRIDS + x), -1 when idle. Read by the stall
    // report from another thread; makes the struct immovable, so the scratch vector is built at its final size.
    std::atomic<int32> currentTask{-1};
};

#endif
