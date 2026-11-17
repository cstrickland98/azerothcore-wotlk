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

#include "MapMgr.h"
#include "MapThreading.h"
#include "TestCreature.h"
#include "TestMap.h"
#include "WorldMock.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include <memory>
#include <string>
#include <type_traits>
#include <vector>

using namespace testing;

namespace
{

// What the test objects saw. They hold it by shared_ptr, so it outlives an object a failed test leaves queued.
struct FreeRecord
{
    std::vector<std::string> events;           // "unlink <id>" and "free <id>", in the order they ran
    bool freedInFreeStep = false;               // Acore::MapThreading::InDrainFreeStep() inside the last destructor
};

// A test-only type: its destructor records that it ran
class Tracked
{
public:
    Tracked(std::shared_ptr<FreeRecord> record, int id) : _record(std::move(record)), _id(id) { }
    virtual ~Tracked()
    {
        _record->events.push_back("free " + std::to_string(_id));
        _record->freedInFreeStep = Acore::MapThreading::InDrainFreeStep();
    }

    Tracked(Tracked const&) = delete;
    Tracked& operator=(Tracked const&) = delete;

protected:
    std::shared_ptr<FreeRecord> _record;
    int _id;
};

// A type with an unlink step, which DeferDelete runs before the destructor
class TrackedWithUnlink : public Tracked
{
public:
    using Tracked::Tracked;

    void Unlink() { _record->events.push_back("unlink " + std::to_string(_id)); }
};

// A type the world drain frees, like Player or Group
class CrossMapTracked : public Tracked
{
public:
    using Tracked::Tracked;
};

// A creature whose destructor records that it ran: a WorldObject, so DeferDelete finds its map
class TrackedCreature : public TestCreature
{
public:
    explicit TrackedCreature(std::shared_ptr<FreeRecord> record) : _record(std::move(record)) { }
    ~TrackedCreature() override { _record->events.emplace_back("free creature"); }

private:
    std::shared_ptr<FreeRecord> _record;
};

} // namespace

namespace Acore::MapThreading
{
    template<>
    struct RetiresToWorldDrain<CrossMapTracked> : std::true_type { };
}

namespace
{

// Colour pass of a grid, as Map::BuildGridTasks assigns them
uint8 ColourOf(int32 gridX, int32 gridY)
{
    return Acore::MapThreading::GridColourIndex(gridX, gridY);
}

constexpr int32 TASK_X = 33;
constexpr int32 TASK_Y = 30;

// The test thread plays the world thread. SetMapsUpdatingForTest(true) marks a map update as running, the way
// MapMgr::Update does while a continent updates in colour passes; SetMapsUpdatingForTest(false) ends the tick and runs
// the world drain, which also takes every map's retire list.
class DeferDeleteTest : public ::testing::Test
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

        sMapMgr->SetWorldThreadForTest();

        TestMap::EnsureDBC();
        _map = new TestMap();
        _record = std::make_shared<FreeRecord>();
    }

    void TearDown() override
    {
        // Ends any tick a failed test left open and frees what it queued
        sMapMgr->SetMapsUpdatingForTest(false);
        delete _map;
        sWorld = std::move(_previousWorld);
    }

    std::unique_ptr<IWorld> _previousWorld;
    NiceMock<WorldMock>* _worldMock = nullptr;
    TestMap* _map = nullptr;
    std::shared_ptr<FreeRecord> _record;
};

// cppcheck-suppress syntaxError
TEST_F(DeferDeleteTest, NoMapUpdateRunning_FreesInline)
{
    ASSERT_FALSE(Acore::MapThreading::IsMapUpdateRunning());

    Acore::MapThreading::DeferDelete(new Tracked(_record, 1));

    EXPECT_EQ(_record->events, (std::vector<std::string>{ "free 1" }));
    EXPECT_FALSE(_record->freedInFreeStep);
}

TEST_F(DeferDeleteTest, NoMapUpdateRunning_UnlinksThenFreesInline)
{
    Acore::MapThreading::DeferDelete(new TrackedWithUnlink(_record, 1));

    EXPECT_EQ(_record->events, (std::vector<std::string>{ "unlink 1", "free 1" }));
}

TEST_F(DeferDeleteTest, Null_DoesNothing)
{
    Tracked* const nothing = nullptr;
    Acore::MapThreading::DeferDelete(nothing);

    sMapMgr->SetMapsUpdatingForTest(true);
    Acore::MapThreading::DeferDelete(nothing);
    sMapMgr->SetMapsUpdatingForTest(false);

    EXPECT_TRUE(_record->events.empty());
}

TEST_F(DeferDeleteTest, TestTickMarksMapUpdateRunning)
{
    sMapMgr->SetMapsUpdatingForTest(true);
    EXPECT_TRUE(Acore::MapThreading::IsMapUpdateRunning());

    sMapMgr->SetMapsUpdatingForTest(false);
    EXPECT_FALSE(Acore::MapThreading::IsMapUpdateRunning());
}

// In a grid task the object goes to the task's map, whose list the world drain frees at the end of the tick, when no
// map updates: never at the start of the map's next update, while other maps may already run
TEST_F(DeferDeleteTest, ColourPass_QueuedOnTaskMap_FreedAtTickEnd)
{
    sMapMgr->SetMapsUpdatingForTest(true);
    {
        Acore::MapThreading::ScopedColourPass pass(_map, ColourOf(TASK_X, TASK_Y), TASK_X, TASK_Y);
        Acore::MapThreading::DeferDelete(new Tracked(_record, 1));
    }

    EXPECT_TRUE(_record->events.empty());

    sMapMgr->SetMapsUpdatingForTest(false);
    EXPECT_EQ(_record->events, (std::vector<std::string>{ "free 1" }));
    EXPECT_TRUE(_record->freedInFreeStep);
}

// A cross-map type goes to the world drain even from a grid task
TEST_F(DeferDeleteTest, ColourPass_CrossMapType_FreedByWorldDrain)
{
    sMapMgr->SetMapsUpdatingForTest(true);
    {
        Acore::MapThreading::ScopedColourPass pass(_map, ColourOf(TASK_X, TASK_Y), TASK_X, TASK_Y);
        Acore::MapThreading::DeferDelete(new CrossMapTracked(_record, 1));
    }

    _map->FreeRetiredObjects();
    EXPECT_TRUE(_record->events.empty());

    sMapMgr->SetMapsUpdatingForTest(false);
    EXPECT_EQ(_record->events, (std::vector<std::string>{ "free 1" }));
    EXPECT_TRUE(_record->freedInFreeStep);
}

// Outside a grid task an object without a map goes to the world drain
TEST_F(DeferDeleteTest, OutsideTask_NoMap_FreedByWorldDrain)
{
    sMapMgr->SetMapsUpdatingForTest(true);
    Acore::MapThreading::DeferDelete(new Tracked(_record, 1));
    EXPECT_TRUE(_record->events.empty());

    sMapMgr->SetMapsUpdatingForTest(false);
    EXPECT_EQ(_record->events, (std::vector<std::string>{ "free 1" }));
}

// Outside a grid task the object goes to the map passed in, freed at the end of the tick
TEST_F(DeferDeleteTest, OutsideTask_GivenMap_FreedAtTickEnd)
{
    sMapMgr->SetMapsUpdatingForTest(true);
    Acore::MapThreading::DeferDelete(new Tracked(_record, 1), _map);
    EXPECT_TRUE(_record->events.empty());

    sMapMgr->SetMapsUpdatingForTest(false);
    EXPECT_EQ(_record->events, (std::vector<std::string>{ "free 1" }));
}

// Outside a grid task a WorldObject goes to the map it is on, freed at the end of the tick
TEST_F(DeferDeleteTest, OutsideTask_WorldObject_FreedAtTickEnd)
{
    TrackedCreature* creature = new TrackedCreature(_record);
    creature->SetupForCombatTest(_map, 1, 50001);

    sMapMgr->SetMapsUpdatingForTest(true);
    Acore::MapThreading::DeferDelete(creature);
    EXPECT_TRUE(_record->events.empty());

    sMapMgr->SetMapsUpdatingForTest(false);
    EXPECT_EQ(_record->events, (std::vector<std::string>{ "free creature" }));
}

// Every queued object is unlinked before any is freed, each step in queue order
TEST_F(DeferDeleteTest, Drain_UnlinksAllBeforeFreeingAny)
{
    sMapMgr->SetMapsUpdatingForTest(true);
    Acore::MapThreading::DeferDelete(new TrackedWithUnlink(_record, 1));
    Acore::MapThreading::DeferDelete(new Tracked(_record, 2));
    Acore::MapThreading::DeferDelete(new TrackedWithUnlink(_record, 3));
    sMapMgr->SetMapsUpdatingForTest(false);

    EXPECT_EQ(_record->events, (std::vector<std::string>{ "unlink 1", "unlink 3", "free 1", "free 2", "free 3" }));
}

// DeferDelete asserts while InDrainFreeStep() is true: set around the destructors only, cleared afterwards
TEST_F(DeferDeleteTest, FreeStepGuard_SetOnlyWhileDestructorsRun)
{
    EXPECT_FALSE(Acore::MapThreading::InDrainFreeStep());

    sMapMgr->SetMapsUpdatingForTest(true);
    Acore::MapThreading::DeferDelete(new Tracked(_record, 1));
    EXPECT_FALSE(Acore::MapThreading::InDrainFreeStep());
    sMapMgr->SetMapsUpdatingForTest(false);

    EXPECT_TRUE(_record->freedInFreeStep);
    EXPECT_FALSE(Acore::MapThreading::InDrainFreeStep());

    // An inline free is not a drain's free step
    Acore::MapThreading::DeferDelete(new Tracked(_record, 2));
    EXPECT_FALSE(_record->freedInFreeStep);
}

// A map destroyed during a tick hands its queued objects to the world drain
TEST_F(DeferDeleteTest, MapDestroyedDuringTick_QueuedObjectsMoveToWorldDrain)
{
    TestMap* instance = new TestMap();

    sMapMgr->SetMapsUpdatingForTest(true);
    {
        Acore::MapThreading::ScopedColourPass pass(instance, ColourOf(TASK_X, TASK_Y), TASK_X, TASK_Y);
        Acore::MapThreading::DeferDelete(new Tracked(_record, 1));
    }

    delete instance;
    EXPECT_TRUE(_record->events.empty());

    sMapMgr->SetMapsUpdatingForTest(false);
    EXPECT_EQ(_record->events, (std::vector<std::string>{ "free 1" }));
}

// Several maps' lists are freed by one drain: every object of every map is unlinked before any is freed
TEST_F(DeferDeleteTest, TickEnd_DrainsEveryMapTogether)
{
    TestMap* instance = new TestMap();

    sMapMgr->SetMapsUpdatingForTest(true);
    Acore::MapThreading::DeferDelete(new TrackedWithUnlink(_record, 1), _map);
    Acore::MapThreading::DeferDelete(new TrackedWithUnlink(_record, 2), instance);
    sMapMgr->SetMapsUpdatingForTest(false);
    EXPECT_EQ(_record->events, (std::vector<std::string>{ "unlink 1", "unlink 2", "free 1", "free 2" }));

    // Its list was taken: destroying the map later frees nothing more
    delete instance;
    EXPECT_EQ(_record->events.size(), 4u);
}

// A map that unloads with objects queued frees them itself (Map::UnloadAll) and is no longer drained
TEST_F(DeferDeleteTest, MapFreedItsListBeforeTickEnd_NotDrainedAgain)
{
    TestMap* instance = new TestMap();

    sMapMgr->SetMapsUpdatingForTest(true);
    Acore::MapThreading::DeferDelete(new Tracked(_record, 1), instance);
    instance->FreeRetiredObjects();
    EXPECT_EQ(_record->events, (std::vector<std::string>{ "free 1" }));

    delete instance;
    sMapMgr->SetMapsUpdatingForTest(false);
    EXPECT_EQ(_record->events.size(), 1u);
}

} // namespace

// The end of a tick is one world drain: a TickBound pointer captured before it is used before it
TEST_F(DeferDeleteTest, TickEnd_CountsOneWorldDrain)
{
    uint32 const before = Acore::MapThreading::GetWorldDrainCount();
    sMapMgr->SetMapsUpdatingForTest(true);
    int value = 7;
    Acore::MapThreading::TickBound<int> const bound(&value);
    EXPECT_EQ(bound.Get(), &value);
    EXPECT_EQ(Acore::MapThreading::GetWorldDrainCount(), before);

    sMapMgr->SetMapsUpdatingForTest(false);
    EXPECT_EQ(Acore::MapThreading::GetWorldDrainCount(), before + 1);
}
