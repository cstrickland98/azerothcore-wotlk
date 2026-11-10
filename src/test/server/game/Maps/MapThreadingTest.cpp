/*
 * This file is part of the AzerothCore Project. See AUTHORS file for Copyright information
 *
 * This program is free software; you can redistribute it and/or modify it under
 * the terms of the GNU General Public License as published by the Free Software
 * Foundation; either version 2 of the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
 * FOR A PARTICULAR PURPOSE. See the GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License along with
 * this program. If not, see <http://www.gnu.org/licenses/>.
 */

#include "GridDefines.h"
#include "MapThreading.h"
#include "Random.h"
#include "TestCreature.h"
#include "TestMap.h"
#include "WorldMock.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include <array>
#include <cstdlib>
#include <memory>
#include <string>
#include <vector>

using namespace testing;

namespace
{

// World coordinate of a point gridUnits into the map, in the layout Acore::ComputeGridCoord uses: grid g spans
// [g, g + 1) grid units, so g + 0.5 is its centre. Grid units grow as the world coordinate shrinks.
float WorldCoord(float gridUnits)
{
    return (float(CENTER_GRID_ID) - gridUnits) * SIZE_OF_GRIDS;
}

// Colour pass of a grid, as Map::BuildGridTasks assigns them
uint8 ColourOf(int32 gridX, int32 gridY)
{
    return uint8((gridX & 1) | ((gridY & 1) << 1));
}

constexpr float HALF_GRID_YARDS = SIZE_OF_GRIDS / 2.0f;

// Grid units of a distance in yards
float Yards(float yards)
{
    return yards / SIZE_OF_GRIDS;
}

// The grid task every single-task test runs as
constexpr int32 TASK_X = 33;
constexpr int32 TASK_Y = 30;

class MapThreadingTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        _previousWorld = std::move(sWorld);
        _worldMock = new NiceMock<WorldMock>();

        ON_CALL(*_worldMock, getIntConfig(_)).WillByDefault(Return(0));
        ON_CALL(*_worldMock, getFloatConfig(_)).WillByDefault(Return(1.0f));
        ON_CALL(*_worldMock, getBoolConfig(_)).WillByDefault(Return(false));
        static std::string emptyString;
        ON_CALL(*_worldMock, GetDataPath()).WillByDefault(ReturnRef(emptyString));

        sWorld.reset(_worldMock);

        TestMap::EnsureDBC();
        _map = new TestMap();
        _otherMap = new TestMap();
    }

    void TearDown() override
    {
        for (TestCreature* creature : _creatures)
            delete creature;

        _creatures.clear();
        delete _map;
        delete _otherMap;
        sWorld = std::move(_previousWorld);
    }

    // A creature in the world on map at the given grid units; its grid comes from its position (it is in no grid)
    TestCreature* MakeCreature(Map* map, float gridUnitsX, float gridUnitsY)
    {
        TestCreature* creature = new TestCreature();
        creature->SetupForCombatTest(map, ObjectGuid::LowType(_creatures.size() + 1), 50001);
        creature->Relocate(WorldCoord(gridUnitsX), WorldCoord(gridUnitsY), 0.0f);
        _creatures.push_back(creature);
        return creature;
    }

    // Whether the running task may write a point at the given grid units
    static bool PositionWritable(float gridUnitsX, float gridUnitsY)
    {
        return MapThreading::IsPositionWritable(WorldCoord(gridUnitsX), WorldCoord(gridUnitsY));
    }

    std::unique_ptr<IWorld> _previousWorld;
    NiceMock<WorldMock>* _worldMock = nullptr;
    TestMap* _map = nullptr;
    TestMap* _otherMap = nullptr;
    std::vector<TestCreature*> _creatures;
};

// The helpers place points in the grid Acore::ComputeGridCoord says
// cppcheck-suppress syntaxError
TEST_F(MapThreadingTest, WorldCoord_MatchesComputeGridCoord)
{
    GridCoord const grid = Acore::ComputeGridCoord(WorldCoord(TASK_X + 0.5f), WorldCoord(TASK_Y + 0.5f));
    EXPECT_EQ(grid.x_coord, uint32(TASK_X));
    EXPECT_EQ(grid.y_coord, uint32(TASK_Y));
}

TEST_F(MapThreadingTest, OutsideColourPass_EverythingWritable)
{
    ASSERT_FALSE(MapThreading::InParallelPhase());

    EXPECT_TRUE(PositionWritable(TASK_X + 0.5f, TASK_Y + 0.5f));
    EXPECT_TRUE(PositionWritable(TASK_X + 10.5f, TASK_Y - 10.5f));
    EXPECT_TRUE(MapThreading::IsPositionWritable(0.0f, 0.0f));

    TestCreature* farCreature = MakeCreature(_map, TASK_X + 5.5f, TASK_Y + 0.5f);
    EXPECT_TRUE(MapThreading::IsWritable(farCreature));
}

TEST_F(MapThreadingTest, ScopedColourPass_SetsAndRestoresContext)
{
    {
        MapThreading::ScopedColourPass outer(_map, ColourOf(TASK_X, TASK_Y), TASK_X, TASK_Y);
        EXPECT_TRUE(MapThreading::InParallelPhase());
        EXPECT_EQ(MapThreading::Current().map, _map);
        EXPECT_EQ(MapThreading::Current().gridX, TASK_X);
        EXPECT_EQ(MapThreading::Current().gridY, TASK_Y);

        {
            MapThreading::ScopedColourPass inner(_otherMap, ColourOf(10, 11), 10, 11);
            EXPECT_EQ(MapThreading::Current().map, _otherMap);
            EXPECT_EQ(MapThreading::Current().gridX, 10);
            EXPECT_EQ(MapThreading::Current().gridY, 11);
        }

        EXPECT_EQ(MapThreading::Current().map, _map);
        EXPECT_EQ(MapThreading::Current().gridX, TASK_X);
        EXPECT_EQ(MapThreading::Current().gridY, TASK_Y);
    }

    EXPECT_FALSE(MapThreading::InParallelPhase());
    EXPECT_EQ(MapThreading::Current().gridX, -1);
    EXPECT_EQ(MapThreading::Current().gridY, -1);
}

// The seam sets the thread's context only: the map itself is not in a parallel phase, so its own checks pass
TEST_F(MapThreadingTest, ScopedColourPass_LeavesMapPhaseUnset)
{
    TestCreature* farCreature = MakeCreature(_map, TASK_X + 5.5f, TASK_Y + 0.5f);

    MapThreading::ScopedColourPass pass(_map, ColourOf(TASK_X, TASK_Y), TASK_X, TASK_Y);
    EXPECT_FALSE(_map->IsParallelPhase());
    EXPECT_TRUE(_map->CanWriteNow(farCreature));
    EXPECT_FALSE(MapThreading::IsWritable(farCreature));
}

TEST_F(MapThreadingTest, IsPositionWritable_InsideTaskGrid)
{
    MapThreading::ScopedColourPass pass(_map, ColourOf(TASK_X, TASK_Y), TASK_X, TASK_Y);

    EXPECT_TRUE(PositionWritable(TASK_X + 0.5f, TASK_Y + 0.5f));
    EXPECT_TRUE(PositionWritable(TASK_X + 0.01f, TASK_Y + 0.01f));
    EXPECT_TRUE(PositionWritable(TASK_X + 0.99f, TASK_Y + 0.01f));
    EXPECT_TRUE(PositionWritable(TASK_X + 0.01f, TASK_Y + 0.99f));
    EXPECT_TRUE(PositionWritable(TASK_X + 0.99f, TASK_Y + 0.99f));
}

// The owned area reaches strictly under half a grid past each side of the task's grid
TEST_F(MapThreadingTest, IsPositionWritable_HalfGridReachOnEachSide)
{
    MapThreading::ScopedColourPass pass(_map, ColourOf(TASK_X, TASK_Y), TASK_X, TASK_Y);

    float const under = Yards(HALF_GRID_YARDS - 0.5f);
    float const over = Yards(HALF_GRID_YARDS + 0.5f);
    float const midX = TASK_X + 0.5f;
    float const midY = TASK_Y + 0.5f;

    // Low and high side along x
    EXPECT_TRUE(PositionWritable(TASK_X - under, midY));
    EXPECT_FALSE(PositionWritable(TASK_X - over, midY));
    EXPECT_TRUE(PositionWritable(TASK_X + 1 + under, midY));
    EXPECT_FALSE(PositionWritable(TASK_X + 1 + over, midY));

    // Low and high side along y
    EXPECT_TRUE(PositionWritable(midX, TASK_Y - under));
    EXPECT_FALSE(PositionWritable(midX, TASK_Y - over));
    EXPECT_TRUE(PositionWritable(midX, TASK_Y + 1 + under));
    EXPECT_FALSE(PositionWritable(midX, TASK_Y + 1 + over));

    // Far away
    EXPECT_FALSE(PositionWritable(TASK_X + 3.5f, midY));
    EXPECT_FALSE(PositionWritable(midX, TASK_Y - 3.5f));
}

// Past a corner the reach is a distance, not a square: 0.4 grid out on both axes is 0.57 grid away
TEST_F(MapThreadingTest, IsPositionWritable_CornerReachIsRound)
{
    MapThreading::ScopedColourPass pass(_map, ColourOf(TASK_X, TASK_Y), TASK_X, TASK_Y);

    EXPECT_TRUE(PositionWritable(TASK_X - 0.3f, TASK_Y - 0.3f));
    EXPECT_FALSE(PositionWritable(TASK_X - 0.4f, TASK_Y - 0.4f));
    EXPECT_TRUE(PositionWritable(TASK_X + 1.3f, TASK_Y + 1.3f));
    EXPECT_FALSE(PositionWritable(TASK_X + 1.4f, TASK_Y + 1.4f));
}

// For every colour, no point on the map is writable by two tasks of that colour; the task of the grid a point is in
// owns it; and no task further than one grid away does
TEST_F(MapThreadingTest, Property_AtMostOneTaskOfAColourOwnsAPosition)
{
    constexpr uint32 SAMPLES = 20000;

    for (uint32 i = 0; i < SAMPLES; ++i)
    {
        // Two grids of margin from the map edge, so every task grid examined below is a valid grid
        float const x = WorldCoord(frand(2.5f, 61.5f));
        float const y = WorldCoord(frand(2.5f, 61.5f));
        GridCoord const grid = Acore::ComputeGridCoord(x, y);
        int32 const gridX = int32(grid.x_coord);
        int32 const gridY = int32(grid.y_coord);

        std::array<uint32, 4> owners{};
        for (int32 taskX = gridX - 2; taskX <= gridX + 2; ++taskX)
        {
            for (int32 taskY = gridY - 2; taskY <= gridY + 2; ++taskY)
            {
                uint8 const colour = ColourOf(taskX, taskY);
                MapThreading::ScopedColourPass pass(_map, colour, taskX, taskY);
                if (!MapThreading::IsPositionWritable(x, y))
                    continue;

                ++owners[colour];
                ASSERT_TRUE(std::abs(taskX - gridX) <= 1 && std::abs(taskY - gridY) <= 1)
                    << "point (" << x << ", " << y << ") in grid [" << gridX << "," << gridY
                    << "] is owned by the task of grid [" << taskX << "," << taskY << "]";
            }
        }

        for (uint8 colour = 0; colour < 4; ++colour)
        {
            ASSERT_LE(owners[colour], 1u) << "point (" << x << ", " << y << ") in grid [" << gridX << "," << gridY
                << "] is owned by " << owners[colour] << " tasks of colour " << uint32(colour);
        }

        ASSERT_EQ(owners[ColourOf(gridX, gridY)], 1u) << "point (" << x << ", " << y << ") is not owned by the "
            "task of its own grid [" << gridX << "," << gridY << "]";
    }
}

TEST_F(MapThreadingTest, IsWritable_ObjectInTaskGrid)
{
    TestCreature* creature = MakeCreature(_map, TASK_X + 0.5f, TASK_Y + 0.5f);

    MapThreading::ScopedColourPass pass(_map, ColourOf(TASK_X, TASK_Y), TASK_X, TASK_Y);
    EXPECT_TRUE(MapThreading::IsWritable(creature));
}

TEST_F(MapThreadingTest, IsWritable_ObjectInFarGrid)
{
    TestCreature* creature = MakeCreature(_map, TASK_X + 4.5f, TASK_Y + 0.5f);

    MapThreading::ScopedColourPass pass(_map, ColourOf(TASK_X, TASK_Y), TASK_X, TASK_Y);
    EXPECT_FALSE(MapThreading::IsWritable(creature));
}

// A neighbour grid is shared with the next task of the running colour: each owns the half facing it
TEST_F(MapThreadingTest, IsWritable_NeighbourGridHalfOwned)
{
    TestCreature* inside = MakeCreature(_map, TASK_X + 1 + Yards(HALF_GRID_YARDS - 0.5f), TASK_Y + 0.5f);
    TestCreature* beyond = MakeCreature(_map, TASK_X + 1 + Yards(HALF_GRID_YARDS + 0.5f), TASK_Y + 0.5f);

    MapThreading::ScopedColourPass pass(_map, ColourOf(TASK_X, TASK_Y), TASK_X, TASK_Y);
    EXPECT_TRUE(MapThreading::IsWritable(inside));
    EXPECT_FALSE(MapThreading::IsWritable(beyond));
}

// Another map updates on its own thread: none of its objects is writable from this map's colour pass, wherever
// they stand
TEST_F(MapThreadingTest, IsWritable_ObjectOnAnotherMap)
{
    TestCreature* far = MakeCreature(_otherMap, TASK_X + 4.5f, TASK_Y + 0.5f);
    TestCreature* sameGrid = MakeCreature(_otherMap, TASK_X + 0.5f, TASK_Y + 0.5f);

    MapThreading::ScopedColourPass pass(_map, ColourOf(TASK_X, TASK_Y), TASK_X, TASK_Y);
    EXPECT_FALSE(MapThreading::IsWritable(far));
    EXPECT_FALSE(MapThreading::IsWritable(sameGrid));
}

// The other map's own task may write them as usual
TEST_F(MapThreadingTest, IsWritable_ObjectOnAnotherMap_WritableByThatMapsTask)
{
    TestCreature* creature = MakeCreature(_otherMap, TASK_X + 0.5f, TASK_Y + 0.5f);

    MapThreading::ScopedColourPass pass(_otherMap, ColourOf(TASK_X, TASK_Y), TASK_X, TASK_Y);
    EXPECT_TRUE(MapThreading::IsWritable(creature));
}

// Each task gets its own token, never 0, also a later task of the same grid
TEST_F(MapThreadingTest, ScopedColourPass_GivesEachTaskItsOwnToken)
{
    EXPECT_EQ(MapThreading::Current().task, 0);

    uint16 first = 0;
    {
        MapThreading::ScopedColourPass pass(_map, ColourOf(TASK_X, TASK_Y), TASK_X, TASK_Y);
        first = MapThreading::Current().task;
        EXPECT_NE(first, 0);
    }

    EXPECT_EQ(MapThreading::Current().task, 0);

    MapThreading::ScopedColourPass again(_map, ColourOf(TASK_X, TASK_Y), TASK_X, TASK_Y);
    EXPECT_NE(MapThreading::Current().task, 0);
    EXPECT_NE(MapThreading::Current().task, first);
}

// A grid whose task owns the world origin, where a new creature stands until it is moved: such a task may make
// the setup writes of MakeCreature
constexpr int32 ORIGIN_X = 32;
constexpr int32 ORIGIN_Y = 32;

// An object created outside a colour pass and out of the world belongs to no task
TEST_F(MapThreadingTest, IsWritable_ObjectNotInWorld_CreatedOutsidePass)
{
    TestCreature* creature = MakeCreature(_map, TASK_X + 0.5f, TASK_Y + 0.5f);
    creature->SetInWorld(false);
    EXPECT_EQ(creature->GetOutOfWorldOwnerTask(), 0);

    MapThreading::ScopedColourPass pass(_map, ColourOf(TASK_X, TASK_Y), TASK_X, TASK_Y);
    EXPECT_FALSE(MapThreading::IsWritable(creature));
}

// The creating task owns an object out of the world wherever it stands: its position says nothing yet
TEST_F(MapThreadingTest, IsWritable_ObjectNotInWorld_OwnedByCreatingTask)
{
    MapThreading::ScopedColourPass pass(_map, ColourOf(ORIGIN_X, ORIGIN_Y), ORIGIN_X, ORIGIN_Y);
    TestCreature* creature = MakeCreature(_map, ORIGIN_X + 4.5f, ORIGIN_Y + 0.5f);
    creature->SetInWorld(false);

    EXPECT_EQ(creature->GetOutOfWorldOwnerTask(), MapThreading::Current().task);
    EXPECT_TRUE(MapThreading::IsWritable(creature));

    // Back in the world, the position decides again
    creature->SetInWorld(true);
    EXPECT_FALSE(MapThreading::IsWritable(creature));
    creature->SetInWorld(false);
}

// No other task owns it, also not a later task of the same grid
TEST_F(MapThreadingTest, IsWritable_ObjectNotInWorld_NotOwnedByOtherTask)
{
    TestCreature* creature = nullptr;
    {
        MapThreading::ScopedColourPass creator(_map, ColourOf(ORIGIN_X, ORIGIN_Y), ORIGIN_X, ORIGIN_Y);
        creature = MakeCreature(_map, ORIGIN_X + 0.5f, ORIGIN_Y + 0.5f);
        creature->SetInWorld(false);
    }

    {
        MapThreading::ScopedColourPass neighbour(_map, ColourOf(ORIGIN_X + 1, ORIGIN_Y), ORIGIN_X + 1, ORIGIN_Y);
        EXPECT_FALSE(MapThreading::IsWritable(creature));
    }

    MapThreading::ScopedColourPass sameGrid(_map, ColourOf(ORIGIN_X, ORIGIN_Y), ORIGIN_X, ORIGIN_Y);
    EXPECT_FALSE(MapThreading::IsWritable(creature));
}

// The task that takes an object out of the world owns it from then on
TEST_F(MapThreadingTest, IsWritable_ObjectRemovedFromWorld_OwnedByRemovingTask)
{
    TestCreature* creature = MakeCreature(_map, TASK_X + 0.5f, TASK_Y + 0.5f);

    MapThreading::ScopedColourPass pass(_map, ColourOf(TASK_X, TASK_Y), TASK_X, TASK_Y);
    // TestCreature skips the world bookkeeping; the base class records the owner
    creature->WorldObject::RemoveFromWorld();

    ASSERT_FALSE(creature->IsInWorld());
    EXPECT_EQ(creature->GetOutOfWorldOwnerTask(), MapThreading::Current().task);
    EXPECT_TRUE(MapThreading::IsWritable(creature));
}

// Taken out of the world in a serial step, it belongs to no task of the next pass
TEST_F(MapThreadingTest, IsWritable_ObjectRemovedInSerialStep_NoTaskOwnsIt)
{
    TestCreature* creature = MakeCreature(_map, TASK_X + 0.5f, TASK_Y + 0.5f);
    creature->WorldObject::RemoveFromWorld();

    ASSERT_FALSE(creature->IsInWorld());
    EXPECT_EQ(creature->GetOutOfWorldOwnerTask(), 0);

    MapThreading::ScopedColourPass pass(_map, ColourOf(TASK_X, TASK_Y), TASK_X, TASK_Y);
    EXPECT_FALSE(MapThreading::IsWritable(creature));
}

// A write made under both locks of a visibility link passes the check, wherever the object is; with the locks
// skipped it is checked as usual, and the flag ends with its scope
TEST_F(MapThreadingTest, ScopedPairLockedWrite_HeldLocksPassTheCheck)
{
    TestCreature* far = MakeCreature(_map, TASK_X + 4.5f, TASK_Y + 0.5f);
    TestCreature* otherMap = MakeCreature(_otherMap, TASK_X + 0.5f, TASK_Y + 0.5f);

    {
        MapThreading::ScopedColourPass pass(_map, ColourOf(TASK_X, TASK_Y), TASK_X, TASK_Y);
        {
            MapThreading::ScopedPairLockedWrite skipped(false);
            EXPECT_FALSE(MapThreading::InPairLockedWrite());
            EXPECT_FALSE(MapThreading::IsWritable(far));
        }

        {
            MapThreading::ScopedPairLockedWrite held(true);
            EXPECT_TRUE(MapThreading::InPairLockedWrite());
            EXPECT_TRUE(MapThreading::IsWritable(far));
            EXPECT_TRUE(MapThreading::IsWritable(otherMap));

            // A nested section whose locks were skipped keeps the outer one's answer
            MapThreading::ScopedPairLockedWrite nested(false);
            EXPECT_TRUE(MapThreading::IsWritable(far));
        }

        EXPECT_FALSE(MapThreading::InPairLockedWrite());
        EXPECT_FALSE(MapThreading::IsWritable(far));
    }

    MapThreading::ScopedMapUpdate updating(_map);
    {
        MapThreading::ScopedPairLockedWrite held(true);
        EXPECT_FALSE(MapThreading::IsCrossMapWrite(otherMap));
    }

    EXPECT_TRUE(MapThreading::IsCrossMapWrite(otherMap));
}

// Serial steps: a change to another map's object is flagged for the once-per-site log, one on the updating map is not
TEST_F(MapThreadingTest, IsCrossMapWrite_OnlyInsideAMapUpdate)
{
    TestCreature* own = MakeCreature(_map, TASK_X + 0.5f, TASK_Y + 0.5f);
    TestCreature* other = MakeCreature(_otherMap, TASK_X + 0.5f, TASK_Y + 0.5f);

    EXPECT_FALSE(MapThreading::IsCrossMapWrite(other));
    EXPECT_FALSE(MapThreading::IsCrossMapWrite(nullptr));

    {
        MapThreading::ScopedMapUpdate updating(_map);
        EXPECT_EQ(MapThreading::Current().updatingMap, _map);
        EXPECT_TRUE(MapThreading::IsCrossMapWrite(other));
        EXPECT_FALSE(MapThreading::IsCrossMapWrite(own));
        EXPECT_FALSE(MapThreading::IsCrossMapWrite(nullptr));
    }

    EXPECT_EQ(MapThreading::Current().updatingMap, nullptr);
    EXPECT_FALSE(MapThreading::IsCrossMapWrite(other));
}

TEST_F(MapThreadingTest, IsWritable_NullObject)
{
    MapThreading::ScopedColourPass pass(_map, ColourOf(TASK_X, TASK_Y), TASK_X, TASK_Y);
    EXPECT_TRUE(MapThreading::IsWritable(nullptr));
}

} // namespace
