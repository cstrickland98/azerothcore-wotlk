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
#include "TestCreature.h"
#include "TestMap.h"
#include "WorldMock.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include <memory>
#include <string>
#include <string_view>
#include <vector>

using namespace testing;

namespace
{

// World coordinate of a point gridUnits into the map: grid g spans [g, g + 1) grid units, as in
// Acore::ComputeGridCoord
float WorldCoord(float gridUnits)
{
    return (float(CENTER_GRID_ID) - gridUnits) * SIZE_OF_GRIDS;
}

uint8 ColourOf(int32 gridX, int32 gridY)
{
    return uint8((gridX & 1) | ((gridY & 1) << 1));
}

constexpr int32 TASK_X = 32;
constexpr int32 TASK_Y = 32;
constexpr int32 FAR_X = 36;     // four grids from the task along x, same row
constexpr char const* SITE = "ViolationModeTest";

// What MT_ASSERT_WRITABLE does; the macro compiles to nothing unless ACORE_MAP_THREAD_CHECKS is defined
void CheckWrite(WorldObject const* obj, char const* site)
{
    if (MapThreading::InParallelPhase() && !MapThreading::IsWritable(obj))
        MapThreading::ReportViolation(site, obj);
}

class ViolationModeTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        _previousWorld = std::move(sWorld);
        _worldMock = new NiceMock<WorldMock>();

        ON_CALL(*_worldMock, getIntConfig(_)).WillByDefault(Return(0));
        ON_CALL(*_worldMock, getFloatConfig(_)).WillByDefault(Return(1.0f));
        ON_CALL(*_worldMock, getBoolConfig(_)).WillByDefault(Return(false));
        ON_CALL(*_worldMock, getStringConfig(_)).WillByDefault(Return(std::string_view()));
        static std::string emptyString;
        ON_CALL(*_worldMock, GetDataPath()).WillByDefault(ReturnRef(emptyString));

        sWorld.reset(_worldMock);

        TestMap::EnsureDBC();
        _map = new TestMap();

        // Grid FAR_X along x, centred in row TASK_Y
        _farCreature = new TestCreature();
        _farCreature->SetupForCombatTest(_map, 1, 50001);
        _farCreature->Relocate(WorldCoord(FAR_X + 0.5f), WorldCoord(TASK_Y + 0.5f), 0.0f);

        // Centre of the task's own grid
        _ownedCreature = new TestCreature();
        _ownedCreature->SetupForCombatTest(_map, 2, 50002);
        _ownedCreature->Relocate(WorldCoord(TASK_X + 0.5f), WorldCoord(TASK_Y + 0.5f), 0.0f);

        // Start from empty counts for this map, whatever ran before
        MapThreading::TakeViolationSummary(_map);
        MapThreading::SetViolationSink([this](MapThreading::ViolationInfo const& info) { _reports.push_back(info); });
    }

    void TearDown() override
    {
        MapThreading::SetViolationSink(MapThreading::ViolationSink());
        MapThreading::TakeViolationSummary(_map);
        delete _farCreature;
        delete _ownedCreature;
        delete _map;
        sWorld = std::move(_previousWorld);
    }

    void SetMode(std::string_view mode)
    {
        ON_CALL(*_worldMock, getStringConfig(CONFIG_MAP_THREADS_PER_MAP_ON_VIOLATION)).WillByDefault(Return(mode));
    }

    std::unique_ptr<IWorld> _previousWorld;
    NiceMock<WorldMock>* _worldMock = nullptr;
    TestMap* _map = nullptr;
    TestCreature* _farCreature = nullptr;
    TestCreature* _ownedCreature = nullptr;
    std::vector<MapThreading::ViolationInfo> _reports;
};

// cppcheck-suppress syntaxError
TEST_F(ViolationModeTest, FarWrite_ReachesSinkWithRuleAndGrids)
{
    {
        MapThreading::ScopedColourPass pass(_map, ColourOf(TASK_X, TASK_Y), TASK_X, TASK_Y);
        CheckWrite(_farCreature, SITE);
    }

    ASSERT_EQ(_reports.size(), 1u);
    MapThreading::ViolationInfo const& info = _reports.front();
    EXPECT_STREQ(info.rule, MapThreading::RULE_WRITE_NOT_OWNED);
    EXPECT_STREQ(info.rule, "MT-R01");
    EXPECT_STREQ(info.site, SITE);
    EXPECT_EQ(info.mapId, _map->GetId());
    EXPECT_EQ(info.taskGridX, TASK_X);
    EXPECT_EQ(info.taskGridY, TASK_Y);
    EXPECT_EQ(info.objectGridX, FAR_X);
    EXPECT_EQ(info.objectGridY, TASK_Y);
    // From the task grid's far edge (TASK_X + 1) to the creature at FAR_X + 0.5
    EXPECT_NEAR(info.distance, (FAR_X + 0.5f - (TASK_X + 1)) * SIZE_OF_GRIDS, 1.0f);
    EXPECT_EQ(info.mode, MapThreading::ViolationMode::Report);
}

TEST_F(ViolationModeTest, NoColourPass_NothingReported)
{
    ASSERT_FALSE(MapThreading::InParallelPhase());
    CheckWrite(_farCreature, SITE);

    EXPECT_TRUE(_reports.empty());
}

TEST_F(ViolationModeTest, OwnedWrite_NothingReported)
{
    MapThreading::ScopedColourPass pass(_map, ColourOf(TASK_X, TASK_Y), TASK_X, TASK_Y);
    CheckWrite(_ownedCreature, SITE);

    EXPECT_TRUE(_reports.empty());
}

// With a sink set, Stop hands the hit to the sink instead of stopping the server
TEST_F(ViolationModeTest, StopMode_GoesToSinkInsteadOfAborting)
{
    SetMode("Stop");

    {
        MapThreading::ScopedColourPass pass(_map, ColourOf(TASK_X, TASK_Y), TASK_X, TASK_Y);
        CheckWrite(_farCreature, SITE);
    }

    ASSERT_EQ(_reports.size(), 1u);
    EXPECT_EQ(_reports.front().mode, MapThreading::ViolationMode::Stop);
}

TEST_F(ViolationModeTest, DegradeMode_GoesToSinkWithMode)
{
    SetMode("Degrade");

    {
        MapThreading::ScopedColourPass pass(_map, ColourOf(TASK_X, TASK_Y), TASK_X, TASK_Y);
        CheckWrite(_farCreature, SITE);
    }

    ASSERT_EQ(_reports.size(), 1u);
    EXPECT_EQ(_reports.front().mode, MapThreading::ViolationMode::Degrade);
}

// Hits handed to the sink still count for the periodic summary
TEST_F(ViolationModeTest, SinkHits_CountForSummary)
{
    {
        MapThreading::ScopedColourPass pass(_map, ColourOf(TASK_X, TASK_Y), TASK_X, TASK_Y);
        CheckWrite(_farCreature, SITE);
        CheckWrite(_farCreature, SITE);
    }

    EXPECT_EQ(_reports.size(), 2u);
    EXPECT_THAT(MapThreading::TakeViolationSummary(_map), HasSubstr("MT-R01 ViolationModeTest=2"));
    EXPECT_EQ(MapThreading::TakeViolationSummary(_map), "none");
}

// An empty sink restores normal handling (Report mode logs), so nothing more reaches the old sink
TEST_F(ViolationModeTest, EmptySink_RestoresNormalHandling)
{
    MapThreading::SetViolationSink(MapThreading::ViolationSink());

    {
        MapThreading::ScopedColourPass pass(_map, ColourOf(TASK_X, TASK_Y), TASK_X, TASK_Y);
        CheckWrite(_farCreature, SITE);
    }

    EXPECT_TRUE(_reports.empty());
    EXPECT_THAT(MapThreading::TakeViolationSummary(_map), HasSubstr("MT-R01 ViolationModeTest=1"));
}

} // namespace
