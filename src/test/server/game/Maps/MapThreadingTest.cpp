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

#include "CreatureData.h"
#include "GridDefines.h"
#include "MapThreading.h"
#include "MapThreadingAllowlist.h"
#include "ObjectMgr.h"
#include "Random.h"
#include "TestCreature.h"
#include "TestMap.h"
#include "WorldMock.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include <array>
#include <cmath>
#include <cstdlib>
#include <memory>
#include <random>
#include <string>
#include <unordered_map>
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
    return Acore::MapThreading::GridColourIndex(gridX, gridY);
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
        return Acore::MapThreading::IsPositionWritable(WorldCoord(gridUnitsX), WorldCoord(gridUnitsY));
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
    ASSERT_FALSE(Acore::MapThreading::InColourPassTask());

    EXPECT_TRUE(PositionWritable(TASK_X + 0.5f, TASK_Y + 0.5f));
    EXPECT_TRUE(PositionWritable(TASK_X + 10.5f, TASK_Y - 10.5f));
    EXPECT_TRUE(Acore::MapThreading::IsPositionWritable(0.0f, 0.0f));

    TestCreature* farCreature = MakeCreature(_map, TASK_X + 5.5f, TASK_Y + 0.5f);
    EXPECT_TRUE(Acore::MapThreading::IsWritable(farCreature));
}

TEST_F(MapThreadingTest, ScopedColourPass_SetsAndRestoresContext)
{
    {
        Acore::MapThreading::ScopedColourPass outer(_map, ColourOf(TASK_X, TASK_Y), TASK_X, TASK_Y);
        EXPECT_TRUE(Acore::MapThreading::InColourPassTask());
        EXPECT_EQ(Acore::MapThreading::Current().map, _map);
        EXPECT_EQ(Acore::MapThreading::Current().gridX, TASK_X);
        EXPECT_EQ(Acore::MapThreading::Current().gridY, TASK_Y);

        {
            Acore::MapThreading::ScopedColourPass inner(_otherMap, ColourOf(10, 11), 10, 11);
            EXPECT_EQ(Acore::MapThreading::Current().map, _otherMap);
            EXPECT_EQ(Acore::MapThreading::Current().gridX, 10);
            EXPECT_EQ(Acore::MapThreading::Current().gridY, 11);
        }

        EXPECT_EQ(Acore::MapThreading::Current().map, _map);
        EXPECT_EQ(Acore::MapThreading::Current().gridX, TASK_X);
        EXPECT_EQ(Acore::MapThreading::Current().gridY, TASK_Y);
    }

    EXPECT_FALSE(Acore::MapThreading::InColourPassTask());
    EXPECT_EQ(Acore::MapThreading::Current().gridX, -1);
    EXPECT_EQ(Acore::MapThreading::Current().gridY, -1);
}

// The seam sets the thread's context only: the map itself is not in a colour pass (its RunOnOwner and AtPassEnd
// run at once), while the thread-level checks refuse a far object as in a real pass
TEST_F(MapThreadingTest, ScopedColourPass_LeavesMapPassUnset)
{
    TestCreature* farCreature = MakeCreature(_map, TASK_X + 5.5f, TASK_Y + 0.5f);

    Acore::MapThreading::ScopedColourPass pass(_map, ColourOf(TASK_X, TASK_Y), TASK_X, TASK_Y);
    EXPECT_FALSE(_map->InColourPass());
    // The thread-level tests apply all the same
    EXPECT_FALSE(Acore::MapThreading::CanChange(farCreature));
    EXPECT_FALSE(Acore::MapThreading::IsWritable(farCreature));
}

// In a task, CanChange allows an object of the task's grid and refuses one of another map, wherever it stands
TEST_F(MapThreadingTest, CanChange_OwnedCreature_OtherMapCreature)
{
    TestCreature* owned = MakeCreature(_map, TASK_X + 0.5f, TASK_Y + 0.5f);
    TestCreature* onOtherMap = MakeCreature(_otherMap, TASK_X + 0.5f, TASK_Y + 0.5f);

    Acore::MapThreading::ScopedColourPass pass(_map, ColourOf(TASK_X, TASK_Y), TASK_X, TASK_Y);
    EXPECT_TRUE(Acore::MapThreading::CanChange(owned));
    EXPECT_FALSE(Acore::MapThreading::CanChange(onOtherMap));
}

TEST_F(MapThreadingTest, IsPositionWritable_InsideTaskGrid)
{
    Acore::MapThreading::ScopedColourPass pass(_map, ColourOf(TASK_X, TASK_Y), TASK_X, TASK_Y);

    EXPECT_TRUE(PositionWritable(TASK_X + 0.5f, TASK_Y + 0.5f));
    EXPECT_TRUE(PositionWritable(TASK_X + 0.01f, TASK_Y + 0.01f));
    EXPECT_TRUE(PositionWritable(TASK_X + 0.99f, TASK_Y + 0.01f));
    EXPECT_TRUE(PositionWritable(TASK_X + 0.01f, TASK_Y + 0.99f));
    EXPECT_TRUE(PositionWritable(TASK_X + 0.99f, TASK_Y + 0.99f));
}

// The owned area reaches strictly under half a grid past each side of the task's grid
TEST_F(MapThreadingTest, IsPositionWritable_HalfGridReachOnEachSide)
{
    Acore::MapThreading::ScopedColourPass pass(_map, ColourOf(TASK_X, TASK_Y), TASK_X, TASK_Y);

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
    Acore::MapThreading::ScopedColourPass pass(_map, ColourOf(TASK_X, TASK_Y), TASK_X, TASK_Y);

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
                Acore::MapThreading::ScopedColourPass pass(_map, colour, taskX, taskY);
                if (!Acore::MapThreading::IsPositionWritable(x, y))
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

    Acore::MapThreading::ScopedColourPass pass(_map, ColourOf(TASK_X, TASK_Y), TASK_X, TASK_Y);
    EXPECT_TRUE(Acore::MapThreading::IsWritable(creature));
}

TEST_F(MapThreadingTest, IsWritable_ObjectInFarGrid)
{
    TestCreature* creature = MakeCreature(_map, TASK_X + 4.5f, TASK_Y + 0.5f);

    Acore::MapThreading::ScopedColourPass pass(_map, ColourOf(TASK_X, TASK_Y), TASK_X, TASK_Y);
    EXPECT_FALSE(Acore::MapThreading::IsWritable(creature));
}

// A neighbour grid is shared with the next task of the running colour: each owns the half facing it
TEST_F(MapThreadingTest, IsWritable_NeighbourGridHalfOwned)
{
    TestCreature* inside = MakeCreature(_map, TASK_X + 1 + Yards(HALF_GRID_YARDS - 0.5f), TASK_Y + 0.5f);
    TestCreature* beyond = MakeCreature(_map, TASK_X + 1 + Yards(HALF_GRID_YARDS + 0.5f), TASK_Y + 0.5f);

    Acore::MapThreading::ScopedColourPass pass(_map, ColourOf(TASK_X, TASK_Y), TASK_X, TASK_Y);
    EXPECT_TRUE(Acore::MapThreading::IsWritable(inside));
    EXPECT_FALSE(Acore::MapThreading::IsWritable(beyond));
}

// Another map updates on its own thread: none of its objects is writable from this map's colour pass, wherever
// they stand
TEST_F(MapThreadingTest, IsWritable_ObjectOnAnotherMap)
{
    TestCreature* farCreature = MakeCreature(_otherMap, TASK_X + 4.5f, TASK_Y + 0.5f);
    TestCreature* sameGrid = MakeCreature(_otherMap, TASK_X + 0.5f, TASK_Y + 0.5f);

    Acore::MapThreading::ScopedColourPass pass(_map, ColourOf(TASK_X, TASK_Y), TASK_X, TASK_Y);
    EXPECT_FALSE(Acore::MapThreading::IsWritable(farCreature));
    EXPECT_FALSE(Acore::MapThreading::IsWritable(sameGrid));
}

// The other map's own task may write them as usual
TEST_F(MapThreadingTest, IsWritable_ObjectOnAnotherMap_WritableByThatMapsTask)
{
    TestCreature* creature = MakeCreature(_otherMap, TASK_X + 0.5f, TASK_Y + 0.5f);

    Acore::MapThreading::ScopedColourPass pass(_otherMap, ColourOf(TASK_X, TASK_Y), TASK_X, TASK_Y);
    EXPECT_TRUE(Acore::MapThreading::IsWritable(creature));
}

// Each task gets its own token, never 0, also a later task of the same grid
TEST_F(MapThreadingTest, ScopedColourPass_GivesEachTaskItsOwnToken)
{
    EXPECT_EQ(Acore::MapThreading::Current().task, 0);

    uint16 first = 0;
    {
        Acore::MapThreading::ScopedColourPass pass(_map, ColourOf(TASK_X, TASK_Y), TASK_X, TASK_Y);
        first = Acore::MapThreading::Current().task;
        EXPECT_NE(first, 0);
    }

    EXPECT_EQ(Acore::MapThreading::Current().task, 0);

    Acore::MapThreading::ScopedColourPass again(_map, ColourOf(TASK_X, TASK_Y), TASK_X, TASK_Y);
    EXPECT_NE(Acore::MapThreading::Current().task, 0);
    EXPECT_NE(Acore::MapThreading::Current().task, first);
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

    Acore::MapThreading::ScopedColourPass pass(_map, ColourOf(TASK_X, TASK_Y), TASK_X, TASK_Y);
    EXPECT_FALSE(Acore::MapThreading::IsWritable(creature));
}

// The creating task owns an object out of the world wherever it stands: its position says nothing yet
TEST_F(MapThreadingTest, IsWritable_ObjectNotInWorld_OwnedByCreatingTask)
{
    Acore::MapThreading::ScopedColourPass pass(_map, ColourOf(ORIGIN_X, ORIGIN_Y), ORIGIN_X, ORIGIN_Y);
    TestCreature* creature = MakeCreature(_map, ORIGIN_X + 4.5f, ORIGIN_Y + 0.5f);
    creature->SetInWorld(false);

    EXPECT_EQ(creature->GetOutOfWorldOwnerTask(), Acore::MapThreading::Current().task);
    EXPECT_TRUE(Acore::MapThreading::IsWritable(creature));

    // Back in the world, the position decides again
    creature->SetInWorld(true);
    EXPECT_FALSE(Acore::MapThreading::IsWritable(creature));
    creature->SetInWorld(false);
}

// No other task owns it, also not a later task of the same grid
TEST_F(MapThreadingTest, IsWritable_ObjectNotInWorld_NotOwnedByOtherTask)
{
    TestCreature* creature = nullptr;
    {
        Acore::MapThreading::ScopedColourPass creator(_map, ColourOf(ORIGIN_X, ORIGIN_Y), ORIGIN_X, ORIGIN_Y);
        creature = MakeCreature(_map, ORIGIN_X + 0.5f, ORIGIN_Y + 0.5f);
        creature->SetInWorld(false);
    }

    {
        Acore::MapThreading::ScopedColourPass neighbour(_map, ColourOf(ORIGIN_X + 1, ORIGIN_Y), ORIGIN_X + 1, ORIGIN_Y);
        EXPECT_FALSE(Acore::MapThreading::IsWritable(creature));
    }

    Acore::MapThreading::ScopedColourPass sameGrid(_map, ColourOf(ORIGIN_X, ORIGIN_Y), ORIGIN_X, ORIGIN_Y);
    EXPECT_FALSE(Acore::MapThreading::IsWritable(creature));
}

// The task that takes an object out of the world owns it from then on
TEST_F(MapThreadingTest, IsWritable_ObjectRemovedFromWorld_OwnedByRemovingTask)
{
    TestCreature* creature = MakeCreature(_map, TASK_X + 0.5f, TASK_Y + 0.5f);

    Acore::MapThreading::ScopedColourPass pass(_map, ColourOf(TASK_X, TASK_Y), TASK_X, TASK_Y);
    // TestCreature skips the world bookkeeping; the base class records the owner
    creature->WorldObject::RemoveFromWorld();

    ASSERT_FALSE(creature->IsInWorld());
    EXPECT_EQ(creature->GetOutOfWorldOwnerTask(), Acore::MapThreading::Current().task);
    EXPECT_TRUE(Acore::MapThreading::IsWritable(creature));
}

// Taken out of the world in a serial step, it belongs to no task of the next pass
TEST_F(MapThreadingTest, IsWritable_ObjectRemovedInSerialStep_NoTaskOwnsIt)
{
    TestCreature* creature = MakeCreature(_map, TASK_X + 0.5f, TASK_Y + 0.5f);
    creature->WorldObject::RemoveFromWorld();

    ASSERT_FALSE(creature->IsInWorld());
    EXPECT_EQ(creature->GetOutOfWorldOwnerTask(), 0);

    Acore::MapThreading::ScopedColourPass pass(_map, ColourOf(TASK_X, TASK_Y), TASK_X, TASK_Y);
    EXPECT_FALSE(Acore::MapThreading::IsWritable(creature));
}

// A write made under both locks of a visibility link passes the check, wherever the object is; with the locks
// skipped it is checked as usual, and the flag ends with its scope
TEST_F(MapThreadingTest, ScopedPairLockedWrite_HeldLocksPassTheCheck)
{
    TestCreature* farCreature = MakeCreature(_map, TASK_X + 4.5f, TASK_Y + 0.5f);
    TestCreature* otherMap = MakeCreature(_otherMap, TASK_X + 0.5f, TASK_Y + 0.5f);

    {
        Acore::MapThreading::ScopedColourPass pass(_map, ColourOf(TASK_X, TASK_Y), TASK_X, TASK_Y);
        {
            Acore::MapThreading::ScopedPairLockedWrite skipped(false);
            EXPECT_FALSE(Acore::MapThreading::InPairLockedWrite());
            EXPECT_FALSE(Acore::MapThreading::IsWritable(farCreature));
        }

        {
            Acore::MapThreading::ScopedPairLockedWrite held(true);
            EXPECT_TRUE(Acore::MapThreading::InPairLockedWrite());
            EXPECT_TRUE(Acore::MapThreading::IsWritable(farCreature));
            EXPECT_TRUE(Acore::MapThreading::IsWritable(otherMap));

            // A nested section whose locks were skipped keeps the outer one's answer
            Acore::MapThreading::ScopedPairLockedWrite nested(false);
            EXPECT_TRUE(Acore::MapThreading::IsWritable(farCreature));
        }

        EXPECT_FALSE(Acore::MapThreading::InPairLockedWrite());
        EXPECT_FALSE(Acore::MapThreading::IsWritable(farCreature));
    }

    Acore::MapThreading::ScopedMapUpdate updating(_map);
    {
        Acore::MapThreading::ScopedPairLockedWrite held(true);
        EXPECT_FALSE(Acore::MapThreading::IsCrossMapWrite(otherMap));
    }

    EXPECT_TRUE(Acore::MapThreading::IsCrossMapWrite(otherMap));
}

// Serial steps: a change to another map's object is flagged for the once-per-site log, one on the updating map is not
TEST_F(MapThreadingTest, IsCrossMapWrite_OnlyInsideAMapUpdate)
{
    TestCreature* own = MakeCreature(_map, TASK_X + 0.5f, TASK_Y + 0.5f);
    TestCreature* other = MakeCreature(_otherMap, TASK_X + 0.5f, TASK_Y + 0.5f);

    EXPECT_FALSE(Acore::MapThreading::IsCrossMapWrite(other));
    EXPECT_FALSE(Acore::MapThreading::IsCrossMapWrite(nullptr));

    {
        Acore::MapThreading::ScopedMapUpdate updating(_map);
        EXPECT_EQ(Acore::MapThreading::Current().updatingMap, _map);
        EXPECT_TRUE(Acore::MapThreading::IsCrossMapWrite(other));
        EXPECT_FALSE(Acore::MapThreading::IsCrossMapWrite(own));
        EXPECT_FALSE(Acore::MapThreading::IsCrossMapWrite(nullptr));
    }

    EXPECT_EQ(Acore::MapThreading::Current().updatingMap, nullptr);
    EXPECT_FALSE(Acore::MapThreading::IsCrossMapWrite(other));
}

TEST_F(MapThreadingTest, IsWritable_NullObject)
{
    Acore::MapThreading::ScopedColourPass pass(_map, ColourOf(TASK_X, TASK_Y), TASK_X, TASK_Y);
    EXPECT_TRUE(Acore::MapThreading::IsWritable(nullptr));
}

} // namespace

// The owned area of a grid task, asked for any grid, gives the answer IsWritable gives inside that grid's task
TEST_F(MapThreadingTest, IsInOwnedArea_MatchesIsWritableOfThatTask)
{
    std::vector<TestCreature*> creatures = {
        MakeCreature(_map, TASK_X + 0.5f, TASK_Y + 0.5f),
        MakeCreature(_map, TASK_X + 1 + Yards(HALF_GRID_YARDS - 0.5f), TASK_Y + 0.5f),
        MakeCreature(_map, TASK_X + 1 + Yards(HALF_GRID_YARDS + 0.5f), TASK_Y + 0.5f),
        MakeCreature(_map, TASK_X - Yards(HALF_GRID_YARDS - 0.5f), TASK_Y - Yards(HALF_GRID_YARDS - 0.5f)),
        MakeCreature(_map, TASK_X + 4.5f, TASK_Y + 0.5f)
    };

    for (int32 taskX = TASK_X - 1; taskX <= TASK_X + 1; ++taskX)
    {
        for (int32 taskY = TASK_Y - 1; taskY <= TASK_Y + 1; ++taskY)
        {
            Acore::MapThreading::ScopedColourPass pass(_map, ColourOf(taskX, taskY), taskX, taskY);
            for (TestCreature* creature : creatures)
            {
                EXPECT_EQ(Acore::MapThreading::IsInOwnedArea(creature, taskX, taskY),
                    Acore::MapThreading::IsWritable(creature))
                    << "task [" << taskX << "," << taskY << "] creature at (" << creature->GetPositionX() << ", "
                    << creature->GetPositionY() << ")";
            }
        }
    }
}

// With a search reach, a unit in a neighbour grid must stand far enough inside the owned area that the search box
// around it stays in it too; the owned area is round at the corners, so the margin is the reach times sqrt(2)
TEST_F(MapThreadingTest, IsInOwnedArea_SearchReachShrinksTheNeighbourHalf)
{
    float const reach = Acore::MapThreading::FOLDED_UNIT_SEARCH_REACH;
    float const margin = HALF_GRID_YARDS - reach * 1.4143f;   // about 125 yd into the neighbour grid

    TestCreature* inGrid = MakeCreature(_map, TASK_X + 0.99f, TASK_Y + 0.5f);
    TestCreature* nearEdge = MakeCreature(_map, TASK_X + 1 + Yards(margin - 5.0f), TASK_Y + 0.5f);
    TestCreature* pastMargin = MakeCreature(_map, TASK_X + 1 + Yards(margin + 5.0f), TASK_Y + 0.5f);
    TestCreature* halfGrid = MakeCreature(_map, TASK_X + 1 + Yards(HALF_GRID_YARDS - 5.0f), TASK_Y + 0.5f);
    TestCreature* twoGridsAway = MakeCreature(_map, TASK_X + 2.1f, TASK_Y + 0.5f);

    // The task's own grid is always in, whatever the reach
    EXPECT_TRUE(Acore::MapThreading::IsInOwnedArea(inGrid, TASK_X, TASK_Y, 1000.0f));

    EXPECT_TRUE(Acore::MapThreading::IsInOwnedArea(nearEdge, TASK_X, TASK_Y, reach));
    EXPECT_FALSE(Acore::MapThreading::IsInOwnedArea(pastMargin, TASK_X, TASK_Y, reach));

    // Without a reach the whole facing half is in
    EXPECT_TRUE(Acore::MapThreading::IsInOwnedArea(pastMargin, TASK_X, TASK_Y));
    EXPECT_TRUE(Acore::MapThreading::IsInOwnedArea(halfGrid, TASK_X, TASK_Y));
    EXPECT_FALSE(Acore::MapThreading::IsInOwnedArea(halfGrid, TASK_X, TASK_Y, reach));

    EXPECT_FALSE(Acore::MapThreading::IsInOwnedArea(twoGridsAway, TASK_X, TASK_Y));
}

// The placement rule that controlled units and formation members rely on (MapThreadingPass.cpp CanFoldInto): a unit
// the owned-area test accepts with a search reach can search that far in any direction without leaving the task's
// owned area
TEST_F(MapThreadingTest, Property_FoldedUnitSearchesStayInOwnedArea)
{
    float const reach = Acore::MapThreading::FOLDED_UNIT_SEARCH_REACH;
    std::mt19937 random(20261111);
    std::uniform_real_distribution<float> offset(-1.0f, 2.0f);   // the task grid and its eight neighbours

    Acore::MapThreading::ScopedColourPass pass(_map, ColourOf(TASK_X, TASK_Y), TASK_X, TASK_Y);
    uint32 accepted = 0;
    for (uint32 i = 0; i < 2000; ++i)
    {
        float const x = TASK_X + offset(random);
        float const y = TASK_Y + offset(random);
        TestCreature* creature = MakeCreature(_map, x, y);
        if (!Acore::MapThreading::IsInOwnedArea(creature, TASK_X, TASK_Y, reach))
            continue;

        ++accepted;
        for (float dx : { -reach, 0.0f, reach })
            for (float dy : { -reach, 0.0f, reach })
                EXPECT_TRUE(PositionWritable(x + Yards(dx), y + Yards(dy)))
                    << "unit at grid units (" << x << ", " << y << "), search offset (" << dx << ", " << dy << ")";
    }

    // The task's grid alone is a ninth of the sampled area
    EXPECT_GT(accepted, 2000u / 9);
}

// A controlled unit, charmed players included, runs serially only when it has a root it cannot run with
TEST_F(MapThreadingTest, ControlledUnitFoldedLane_SerialOnlyOutOfItsRootsReach)
{
    using Acore::MapThreading::ControlledUnitFoldedLane;
    EXPECT_EQ(ControlledUnitFoldedLane(false, false), 0);
    EXPECT_EQ(ControlledUnitFoldedLane(true, true), 0);
    EXPECT_EQ(ControlledUnitFoldedLane(true, false), Acore::MapThreading::LANE_CONTROLLER_GROUP);
}

// A formation runs in its leader's task only when no member is out of reach and neither the leader nor the member is
// controlled by another unit
TEST_F(MapThreadingTest, FormationRunsSerially_AnyControllerRootOrMemberOutOfReach)
{
    using Acore::MapThreading::FormationRunsSerially;
    for (bool leaderRoot : { false, true })
        for (bool memberRoot : { false, true })
            for (bool inReach : { false, true })
                EXPECT_EQ(FormationRunsSerially(leaderRoot, memberRoot, inReach), leaderRoot || memberRoot || !inReach)
                    << "leader root " << leaderRoot << ", member root " << memberRoot << ", in reach " << inReach;

    // The case the leader-only rule missed: a mind-controlled member next to its leader
    EXPECT_TRUE(FormationRunsSerially(false, true, true));
}

// An aura script's After apply / After remove handler waits for the end of the pass only inside a grid task, and only
// when it may act on another unit, its caster, that the task may not change
TEST_F(MapThreadingTest, AuraScriptWaitsForPassEnd_OnlyForAFarCasterInAGridTask)
{
    using Acore::MapThreading::AuraScriptWaitsForPassEnd;
    for (bool inTask : { false, true })
        for (bool hasHandler : { false, true })
            for (bool otherCaster : { false, true })
                for (bool canChange : { false, true })
                    EXPECT_EQ(AuraScriptWaitsForPassEnd(inTask, hasHandler, otherCaster, canChange),
                        inTask && hasHandler && otherCaster && !canChange)
                        << inTask << hasHandler << otherCaster << canChange;

    // spell_gen_steal_weapon: the After remove handler resets the display of a caster 6.4 km away
    EXPECT_TRUE(AuraScriptWaitsForPassEnd(true, true, true, false));
    // One thread per map: never
    EXPECT_FALSE(AuraScriptWaitsForPassEnd(false, true, true, false));
}

// Update numbers are never 0 (the stamp of an object never updated) and never repeat
TEST_F(MapThreadingTest, NewUpdateTick_NeverZeroNeverRepeated)
{
    uint32 const first = Acore::MapThreading::NewUpdateTick();
    uint32 const second = Acore::MapThreading::NewUpdateTick();
    EXPECT_NE(first, 0u);
    EXPECT_NE(second, 0u);
    EXPECT_NE(first, second);
}

// A task runs an object in its owned area once per tick, and runs it again in the next tick
TEST_F(MapThreadingTest, ClaimUpdate_RunsOncePerTick)
{
    TestCreature* creature = MakeCreature(_map, TASK_X + 0.5f, TASK_Y + 0.5f);
    uint32 const tick = Acore::MapThreading::NewUpdateTick();

    Acore::MapThreading::ScopedColourPass pass(_map, ColourOf(TASK_X, TASK_Y), TASK_X, TASK_Y);
    EXPECT_EQ(Acore::MapThreading::ClaimUpdate(creature, tick), Acore::MapThreading::TaskUpdate::Run);
    EXPECT_EQ(creature->GetLastUpdateTick(), tick);
    EXPECT_EQ(Acore::MapThreading::ClaimUpdate(creature, tick), Acore::MapThreading::TaskUpdate::Skip);

    EXPECT_EQ(Acore::MapThreading::ClaimUpdate(creature, Acore::MapThreading::NewUpdateTick()),
        Acore::MapThreading::TaskUpdate::Run);
}

// An object that left the task's owned area goes to the serial epilogue unstamped; the epilogue runs it
TEST_F(MapThreadingTest, ClaimUpdate_OutsideOwnedArea_GoesToEpilogue)
{
    TestCreature* creature = MakeCreature(_map, TASK_X + 2.5f, TASK_Y + 0.5f);
    uint32 const tick = Acore::MapThreading::NewUpdateTick();

    {
        Acore::MapThreading::ScopedColourPass pass(_map, ColourOf(TASK_X, TASK_Y), TASK_X, TASK_Y);
        EXPECT_EQ(Acore::MapThreading::ClaimUpdate(creature, tick), Acore::MapThreading::TaskUpdate::Epilogue);
        EXPECT_NE(creature->GetLastUpdateTick(), tick);
    }

    EXPECT_EQ(Acore::MapThreading::ClaimUpdate(creature, tick), Acore::MapThreading::TaskUpdate::Run);
    EXPECT_EQ(Acore::MapThreading::ClaimUpdate(creature, tick), Acore::MapThreading::TaskUpdate::Skip);
}

// A serial-lane object in the owned area may be written, but its code must not run in the pass: CanChange refuses
// it and its update goes to the serial epilogue unstamped
TEST_F(MapThreadingTest, SerialLane_OwnedCreature_WritableButNotChangeable)
{
    TestCreature* creature = MakeCreature(_map, TASK_X + 0.5f, TASK_Y + 0.5f);
    // Outside a colour pass the lane applies at once
    creature->SetLaneReasons(Acore::MapThreading::LANE_SCRIPTED, Acore::MapThreading::LANE_SCRIPTED);
    ASSERT_TRUE(creature->IsSerialLane());
    uint32 const tick = Acore::MapThreading::NewUpdateTick();

    Acore::MapThreading::ScopedColourPass pass(_map, ColourOf(TASK_X, TASK_Y), TASK_X, TASK_Y);
    EXPECT_TRUE(Acore::MapThreading::IsWritable(creature));
    EXPECT_FALSE(Acore::MapThreading::CanChange(creature));
    EXPECT_EQ(Acore::MapThreading::ClaimUpdate(creature, tick), Acore::MapThreading::TaskUpdate::Epilogue);
    EXPECT_NE(creature->GetLastUpdateTick(), tick);
}

// A lane change latched in a pass shows in GetLaneReasonsAtPassEnd at once and in GetLaneReasons only once its
// end-of-pass step applied it; that step forgets the latch
TEST_F(MapThreadingTest, LatchedLane_VisibleAtPassEndBeforeItApplies)
{
    TestCreature* creature = MakeCreature(_map, TASK_X + 0.5f, TASK_Y + 0.5f);
    uint8 const scripted = Acore::MapThreading::LANE_SCRIPTED;
    uint8 const smartRows = Acore::MapThreading::LANE_SMART_ROWS;

    creature->NoteLatchedLaneReasons(scripted | smartRows, scripted);
    EXPECT_EQ(creature->GetLaneReasons(), 0);
    EXPECT_EQ(creature->GetLaneReasonsAtPassEnd(), scripted);

    creature->ApplyLatchedLaneReasons(scripted | smartRows, scripted);
    EXPECT_EQ(creature->GetLaneReasons(), scripted);
    EXPECT_EQ(creature->GetLaneReasonsAtPassEnd(), scripted);

    // A latch that clears the lane: still serial now, parallel at the end of the pass
    creature->NoteLatchedLaneReasons(scripted, 0);
    EXPECT_TRUE(creature->IsSerialLane());
    EXPECT_EQ(creature->GetLaneReasonsAtPassEnd(), 0);

    // Two latches in one pass: the later one wins for the reasons it names
    creature->NoteLatchedLaneReasons(smartRows, smartRows);
    EXPECT_EQ(creature->GetLaneReasonsAtPassEnd(), smartRows);
}

// A summoned creature's AI runs its InitializeAI in the pass that summons it, so a summon row is certified only with
// a summoned AI that is: no script or a certified one, and SmartAI rows that are (none here)
TEST_F(MapThreadingTest, SummonedCreature_CertifiedOnlyWithACertifiedAI)
{
    ObjectMgr::ScriptNameContainer& scriptNames = sObjectMgr->GetScriptNames();
    std::size_t const namesBefore = scriptNames.size();
    // Script id 0 means no script, as in ObjectMgr, which keeps an empty name there
    if (scriptNames.empty())
        scriptNames.emplace_back("");
    uint32 const uncertifiedId = uint32(scriptNames.size());
    scriptNames.emplace_back("npc_not_on_the_allowlist");
    uint32 const certifiedId = uint32(scriptNames.size());
    scriptNames.emplace_back("npc_chicken_cluck");

    auto creatureTemplate = std::make_unique<CreatureTemplate>();
    creatureTemplate->Entry = 50002;
    EXPECT_TRUE(Acore::MapThreading::IsSummonedCreatureCertified(*creatureTemplate));

    creatureTemplate->AIName = "SmartAI";
    EXPECT_TRUE(Acore::MapThreading::IsSummonedCreatureCertified(*creatureTemplate));

    creatureTemplate->AIName.clear();
    creatureTemplate->ScriptID = uncertifiedId;
    EXPECT_FALSE(Acore::MapThreading::IsSummonedCreatureCertified(*creatureTemplate));

    creatureTemplate->ScriptID = certifiedId;
    EXPECT_TRUE(Acore::MapThreading::IsSummonedCreatureCertified(*creatureTemplate));

    scriptNames.resize(namesBefore);
}

// Without a task context (one thread per map, or a serial step) every object may be changed and runs, serial lane
// and other map included
TEST_F(MapThreadingTest, NoPassContext_CanChangeAndClaimUpdateRuns)
{
    TestCreature* creature = MakeCreature(_map, TASK_X + 0.5f, TASK_Y + 0.5f);
    TestCreature* onOtherMap = MakeCreature(_otherMap, TASK_X + 0.5f, TASK_Y + 0.5f);
    creature->SetLaneReasons(Acore::MapThreading::LANE_SCRIPTED, Acore::MapThreading::LANE_SCRIPTED);
    uint32 const tick = Acore::MapThreading::NewUpdateTick();

    ASSERT_FALSE(Acore::MapThreading::InColourPassTask());
    EXPECT_TRUE(Acore::MapThreading::CanChange(creature));
    EXPECT_TRUE(Acore::MapThreading::CanChange(onOtherMap));
    EXPECT_EQ(Acore::MapThreading::ClaimUpdate(creature, tick), Acore::MapThreading::TaskUpdate::Run);
    EXPECT_EQ(creature->GetLastUpdateTick(), tick);
}

// Every object updates exactly once per tick, as with one thread, however objects move between the passes: knocked
// out of their grid before their task ran, into an earlier or a later colour's grid, or listed by two tasks
TEST_F(MapThreadingTest, Property_EveryObjectUpdatesOnce)
{
    // A 4x4 block of grids, each grid task listing the creatures that stand in its grid when the tasks are built
    constexpr int32 FIRST_X = TASK_X - 1;
    constexpr int32 FIRST_Y = TASK_Y - 1;
    constexpr int32 BLOCK = 4;
    constexpr std::array<std::array<float, 2>, 4> OFFSETS = { { { 0.5f, 0.5f }, { 0.1f, 0.9f }, { 0.95f, 0.2f },
        { 0.6f, 0.02f } } };

    struct GridTask
    {
        int32 gridX = 0;
        int32 gridY = 0;
        std::vector<TestCreature*> objects;
    };

    std::vector<GridTask> tasks;
    std::vector<TestCreature*> creatures;
    for (int32 gridX = FIRST_X; gridX < FIRST_X + BLOCK; ++gridX)
    {
        for (int32 gridY = FIRST_Y; gridY < FIRST_Y + BLOCK; ++gridY)
        {
            GridTask& task = tasks.emplace_back();
            task.gridX = gridX;
            task.gridY = gridY;
            for (std::array<float, 2> const& offset : OFFSETS)
            {
                TestCreature* creature = MakeCreature(_map, gridX + offset[0], gridY + offset[1]);
                task.objects.push_back(creature);
                creatures.push_back(creature);
            }
        }
    }

    // Some creatures listed by a second task too, as if a controller group root's task had taken them
    for (std::size_t i = 0; i < tasks.size(); i += 3)
        tasks[(i + 1) % tasks.size()].objects.push_back(tasks[i].objects.front());

    std::unordered_map<WorldObject*, uint32> updates;
    std::vector<WorldObject*> epilogue;
    uint32 const tick = Acore::MapThreading::NewUpdateTick();

    for (uint8 colour = 0; colour < 4; ++colour)
    {
        for (GridTask& task : tasks)
        {
            if (ColourOf(task.gridX, task.gridY) != colour)
                continue;

            Acore::MapThreading::ScopedColourPass pass(_map, colour, task.gridX, task.gridY);
            for (TestCreature* creature : task.objects)
            {
                switch (Acore::MapThreading::ClaimUpdate(creature, tick))
                {
                    case Acore::MapThreading::TaskUpdate::Run:
                        ++updates[creature];
                        break;
                    case Acore::MapThreading::TaskUpdate::Epilogue:
                        epilogue.push_back(creature);
                        break;
                    default:
                        break;
                }
            }
        }

        // End of the pass: knock a few creatures two grids away, so they leave the owned area of the task that
        // lists them, whether it ran already or not
        for (std::size_t i = colour; i < creatures.size(); i += 5)
        {
            GridCoord const grid = Acore::ComputeGridCoord(creatures[i]->GetPositionX(),
                creatures[i]->GetPositionY());
            int32 const gridX = FIRST_X + (int32(grid.x_coord) - FIRST_X + 2) % BLOCK;
            int32 const gridY = FIRST_Y + (int32(grid.y_coord) - FIRST_Y + 1) % BLOCK;
            creatures[i]->Relocate(WorldCoord(gridX + 0.5f), WorldCoord(gridY + 0.5f), 0.0f);
        }
    }

    // The serial epilogue, outside every colour pass
    for (WorldObject* obj : epilogue)
        if (Acore::MapThreading::ClaimUpdate(obj, tick) == Acore::MapThreading::TaskUpdate::Run)
            ++updates[obj];

    for (TestCreature* creature : creatures)
        EXPECT_EQ(updates[creature], 1u) << "creature at (" << creature->GetPositionX() << ", "
            << creature->GetPositionY() << ")";
}

// A summon of several guardians around a caster at the edge of its task's owned area, as Spell::SummonGuardian places
// them (a ring of 5 yd): the ones outside the area are parked instead of being refused, so the caller gets every
// guardian and sets each one up, and the end of the pass adds every parked one exactly once.
TEST_F(MapThreadingTest, MultiGuardianSummon_ProducesEveryGuardian)
{
    constexpr uint32 GUARDIANS = 8;
    constexpr float RING_YARDS = 5.0f;
    constexpr float TWO_PI = 6.28318531f;
    float const casterX = ORIGIN_X + 1 + Yards(HALF_GRID_YARDS - RING_YARDS / 2.0f);
    float const casterY = ORIGIN_Y + 0.5f;

    Acore::MapThreading::ParkedAdds parked;
    std::vector<TestCreature*> guardians;
    std::vector<TestCreature*> parkedGuardians;
    uint16 task = 0;

    {
        Acore::MapThreading::ScopedColourPass pass(_map, ColourOf(ORIGIN_X, ORIGIN_Y), ORIGIN_X, ORIGIN_Y);
        task = Acore::MapThreading::Current().task;

        for (uint32 i = 0; i < GUARDIANS; ++i)
        {
            float const angle = float(i) * TWO_PI / float(GUARDIANS);
            TestCreature* guardian = MakeCreature(_map, casterX + Yards(RING_YARDS * std::cos(angle)),
                casterY + Yards(RING_YARDS * std::sin(angle)));
            guardian->SetInWorld(false);

            // Map::AddToMap: outside the owned area the guardian is parked, then enters the world either way
            if (!Acore::MapThreading::IsPositionWritable(guardian->GetPositionX(), guardian->GetPositionY()))
            {
                parked.Park(guardian, false);
                parkedGuardians.push_back(guardian);
            }

            guardian->SetInWorld(true);
            guardians.push_back(guardian);

            // The caller's setup: the parking task owns every guardian it produced
            EXPECT_TRUE(Acore::MapThreading::IsWritable(guardian));
        }
    }

    ASSERT_EQ(guardians.size(), GUARDIANS);
    ASSERT_FALSE(parkedGuardians.empty()) << "the ring must reach beyond the owned area";
    ASSERT_LT(parkedGuardians.size(), guardians.size()) << "the ring must also stay inside the owned area";

    for (TestCreature* guardian : parkedGuardians)
    {
        EXPECT_EQ(guardian->GetParkedByTask(), task);

        // No other task reaches a parked guardian, also not the one owning the grid it stands in
        Acore::MapThreading::ScopedColourPass other(_map, ColourOf(ORIGIN_X + 1, ORIGIN_Y), ORIGIN_X + 1, ORIGIN_Y);
        EXPECT_FALSE(Acore::MapThreading::IsWritable(guardian));
    }

    // End of the pass, outside every task: each parked guardian is added once
    std::unordered_map<WorldObject*, uint32> added;
    parked.Drain([&added](WorldObject* obj, bool /*checkTransport*/) { ++added[obj]; });

    EXPECT_TRUE(parked.IsEmpty());
    EXPECT_EQ(added.size(), parkedGuardians.size());
    for (TestCreature* guardian : parkedGuardians)
    {
        EXPECT_EQ(added[guardian], 1u);
        EXPECT_EQ(guardian->GetParkedByTask(), 0);

        // In the world, the position decides again: the task of the grid it stands in owns it
        GridCoord const grid = Acore::ComputeGridCoord(guardian->GetPositionX(), guardian->GetPositionY());
        Acore::MapThreading::ScopedColourPass own(_map, ColourOf(int32(grid.x_coord), int32(grid.y_coord)),
            int32(grid.x_coord), int32(grid.y_coord));
        EXPECT_TRUE(Acore::MapThreading::IsWritable(guardian));
    }
}

// A parked object taken out of the map before the end of the pass is not added, and its parking ends
TEST_F(MapThreadingTest, ParkedAdds_ForgottenObjectIsNotAdded)
{
    Acore::MapThreading::ParkedAdds parked;
    TestCreature* kept = nullptr;
    TestCreature* removed = nullptr;

    {
        Acore::MapThreading::ScopedColourPass pass(_map, ColourOf(ORIGIN_X, ORIGIN_Y), ORIGIN_X, ORIGIN_Y);
        kept = MakeCreature(_map, ORIGIN_X + 2.5f, ORIGIN_Y + 0.5f);
        removed = MakeCreature(_map, ORIGIN_X + 2.5f, ORIGIN_Y + 0.5f);
        parked.Park(kept, true);
        parked.Park(removed, false);

        EXPECT_TRUE(parked.Forget(removed));
        EXPECT_FALSE(parked.Forget(removed));
        EXPECT_EQ(removed->GetParkedByTask(), 0);
    }

    std::vector<std::pair<WorldObject*, bool>> added;
    parked.Drain([&added](WorldObject* obj, bool checkTransport) { added.emplace_back(obj, checkTransport); });

    ASSERT_EQ(added.size(), 1u);
    EXPECT_EQ(added.front().first, kept);
    EXPECT_TRUE(added.front().second);
}

// The end of the pass merges each task's parked adds in grid order: ranges of one worker's list are copied in the
// order asked for, still parked, and the worker's list is emptied without ending the parking
TEST_F(MapThreadingTest, ParkedAdds_AppendRanges_InMergeOrder)
{
    Acore::MapThreading::ParkedAdds worker;
    std::vector<TestCreature*> creatures;

    {
        Acore::MapThreading::ScopedColourPass pass(_map, ColourOf(ORIGIN_X, ORIGIN_Y), ORIGIN_X, ORIGIN_Y);
        for (uint32 i = 0; i < 4; ++i)
        {
            creatures.push_back(MakeCreature(_map, ORIGIN_X + 2.5f, ORIGIN_Y + 0.5f));
            worker.Park(creatures.back(), false);
        }
    }

    // Two tasks of this worker: [0, 2) and [2, 4), the second one first in grid order
    Acore::MapThreading::ParkedAdds merged;
    merged.Append(worker, 2, worker.Size());
    merged.Append(worker, 0, 2);
    worker.Clear();

    EXPECT_TRUE(worker.IsEmpty());
    for (TestCreature* creature : creatures)
        EXPECT_NE(creature->GetParkedByTask(), 0);

    std::vector<WorldObject*> added;
    merged.Drain([&added](WorldObject* obj, bool /*checkTransport*/) { added.push_back(obj); });

    std::vector<WorldObject*> const expected = { creatures[2], creatures[3], creatures[0], creatures[1] };
    EXPECT_EQ(added, expected);
    for (TestCreature* creature : creatures)
        EXPECT_EQ(creature->GetParkedByTask(), 0);
}

// Outside a colour pass, and without a map, RunOnOwner is a direct call with the objects it was given
TEST_F(MapThreadingTest, RunOnOwner_OutsidePass_RunsNowWithTheGivenObjects)
{
    TestCreature* target = MakeCreature(_map, ORIGIN_X + 0.5f, ORIGIN_Y + 0.5f);
    TestCreature* other = MakeCreature(_map, ORIGIN_X + 0.5f, ORIGIN_Y + 0.5f);

    uint32 calls = 0;
    // mt-check: allow MT030 runs now, outside a colour pass
    _map->RunOnOwner(target, [&calls, target](WorldObject* obj)
    {
        EXPECT_EQ(obj, target);
        ++calls;
    });
    // mt-check: allow MT030 runs now, outside a colour pass
    _map->RunOnOwner(target, other, [&calls, target, other](WorldObject* obj, WorldObject* second)
    {
        EXPECT_EQ(obj, target);
        EXPECT_EQ(second, other);
        ++calls;
    });
    // mt-check: allow MT030 runs now, without a map
    Map::RunOnOwner(nullptr, target, nullptr, [&calls, target](WorldObject* obj, WorldObject* second)
    {
        EXPECT_EQ(obj, target);
        EXPECT_EQ(second, nullptr);
        ++calls;
    });

    EXPECT_EQ(calls, 3u);
}

TEST(MapThreadingNamesTest, ShortFunctionNameKeepsClassAndFunction)
{
    using Acore::MapThreading::ShortFunctionName;

    // As MSVC and GCC write them
    EXPECT_EQ(ShortFunctionName("void __cdecl Unit::SetPhaseMask(uint32,bool)"), "Unit::SetPhaseMask");
    EXPECT_EQ(ShortFunctionName("void Unit::SetPhaseMask(uint32, bool)"), "Unit::SetPhaseMask");
    EXPECT_EQ(ShortFunctionName("Spell::HandleHit()::<lambda(WorldObject*)>"), "Spell::HandleHit");
    EXPECT_EQ(ShortFunctionName("void __cdecl Spell::HandleHit::<lambda_2>::operator ()(WorldObject *) const"),
        "Spell::HandleHit");
    EXPECT_EQ(ShortFunctionName("Map::Update"), "Map::Update");
    EXPECT_EQ(ShortFunctionName(""), "");
}
