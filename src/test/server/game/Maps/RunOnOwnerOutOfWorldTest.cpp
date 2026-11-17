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

using namespace testing;

namespace
{

constexpr int32 TASK_X = 33;
constexpr int32 TASK_Y = 30;

// Work queued in a colour pass runs at the pass end. It is skipped when its target left the world in between, unless
// it was queued with Acore::MapThreading::EvenOutOfWorld.
class RunOnOwnerOutOfWorldTest : public ::testing::Test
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
        _creature = new TestCreature();
        _creature->SetupForCombatTest(_map, 1, 12345);
        _map->GetObjectsStore().Insert<Creature>(_creature->GetGUID(), _creature);
    }

    void TearDown() override
    {
        _map->GetObjectsStore().Remove<Creature>(_creature->GetGUID());
        _creature->SetInWorld(false);
        delete _creature;
        delete _map;
        sWorld = std::move(_previousWorld);
    }

    std::unique_ptr<IWorld> _previousWorld;
    NiceMock<WorldMock>* _worldMock = nullptr;
    TestMap* _map = nullptr;
    TestCreature* _creature = nullptr;
};

// cppcheck-suppress syntaxError
TEST_F(RunOnOwnerOutOfWorldTest, TargetStillInWorld_Runs)
{
    bool ran = false;
    _map->RunGridTaskForTest(TASK_X, TASK_Y, [&]()
    {
        _map->RunOnOwnerAtPassEnd(_creature, [&ran](WorldObject*) { ran = true; });
        EXPECT_FALSE(ran);
    });

    EXPECT_TRUE(ran);
}

TEST_F(RunOnOwnerOutOfWorldTest, TargetLeftTheWorld_Skipped)
{
    bool ran = false;
    _map->RunGridTaskForTest(TASK_X, TASK_Y, [&]()
    {
        _map->RunOnOwnerAtPassEnd(_creature, [&ran](WorldObject*) { ran = true; });
        _creature->SetInWorld(false);
    });

    EXPECT_FALSE(ran);
}

TEST_F(RunOnOwnerOutOfWorldTest, TargetLeftTheWorld_EvenOutOfWorld_Runs)
{
    WorldObject* ranOn = nullptr;
    _map->RunGridTaskForTest(TASK_X, TASK_Y, [&]()
    {
        _map->RunOnOwnerAtPassEnd(_creature, Acore::MapThreading::EvenOutOfWorld,
            [&ranOn](WorldObject* target) { ranOn = target; });
        _creature->SetInWorld(false);
    });

    EXPECT_EQ(ranOn, _creature);
}

// Outside a colour pass the tag changes nothing: the work runs at once, in or out of the world
TEST_F(RunOnOwnerOutOfWorldTest, OutsidePass_RunsNowEitherWay)
{
    _creature->SetInWorld(false);
    int calls = 0;
    // mt-check: allow MT030 runs now, outside a colour pass
    _map->RunOnOwner(_creature, [&calls](WorldObject*) { ++calls; });
    // mt-check: allow MT030 runs now, outside a colour pass
    _map->RunOnOwner(_creature, Acore::MapThreading::EvenOutOfWorld, [&calls](WorldObject*) { ++calls; });

    EXPECT_EQ(calls, 2);
}

} // namespace
