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
#include "WorldMock.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace testing;

namespace
{

// What the queued functions did. They hold it by shared_ptr, captured by value, as tick-end work must not capture
// references.
struct TickEndRecord
{
    bool ran = false;
    bool second = false;
    std::thread::id ranOn;
    std::vector<int> order;
};

// The test thread plays the world thread; SetMapsUpdatingForTest(true/false) brackets a tick the way
// MapMgr::Update does
class AtTickEndTest : public ::testing::Test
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

        // The MapMgr singleton reads the config when the first test builds it
        sWorld.reset(_worldMock);

        sMapMgr->SetWorldThreadForTest();
    }

    void TearDown() override
    {
        // Ends any tick a failed test left open and drains its queue
        sMapMgr->SetMapsUpdatingForTest(false);
        sWorld = std::move(_previousWorld);
    }

    std::unique_ptr<IWorld> _previousWorld;
    NiceMock<WorldMock>* _worldMock = nullptr;
};

// cppcheck-suppress syntaxError
TEST_F(AtTickEndTest, WorldThreadBetweenTicks_RunsInline)
{
    auto const record = std::make_shared<TickEndRecord>();
    sMapMgr->AtTickEnd([record]() { record->ran = true; });

    EXPECT_TRUE(record->ran);
}

TEST_F(AtTickEndTest, DuringTick_QueuedUntilTickEnd)
{
    auto const record = std::make_shared<TickEndRecord>();

    sMapMgr->SetMapsUpdatingForTest(true);
    sMapMgr->AtTickEnd([record]() { record->ran = true; });
    EXPECT_FALSE(record->ran);

    sMapMgr->SetMapsUpdatingForTest(false);
    EXPECT_TRUE(record->ran);
}

TEST_F(AtTickEndTest, QueuedWork_RunsInOrder)
{
    auto const record = std::make_shared<TickEndRecord>();

    sMapMgr->SetMapsUpdatingForTest(true);
    sMapMgr->AtTickEnd([record]() { record->order.push_back(1); });
    sMapMgr->AtTickEnd([record]() { record->order.push_back(2); });
    sMapMgr->AtTickEnd([record]() { record->order.push_back(3); });
    sMapMgr->SetMapsUpdatingForTest(false);

    EXPECT_EQ(record->order, (std::vector<int>{ 1, 2, 3 }));
}

// Work queued while the queue runs waits for the next tick instead of growing the running one
TEST_F(AtTickEndTest, QueuedWhileQueueRuns_WaitsForNextTick)
{
    auto const record = std::make_shared<TickEndRecord>();

    sMapMgr->SetMapsUpdatingForTest(true);
    sMapMgr->AtTickEnd([record]()
    {
        record->ran = true;
        sMapMgr->AtTickEnd([record]() { record->second = true; });
    });
    sMapMgr->SetMapsUpdatingForTest(false);

    EXPECT_TRUE(record->ran);
    EXPECT_FALSE(record->second);

    sMapMgr->SetMapsUpdatingForTest(true);
    sMapMgr->SetMapsUpdatingForTest(false);
    EXPECT_TRUE(record->second);
}

// A call from a thread other than the world thread is queued even between ticks, and runs on the world thread
TEST_F(AtTickEndTest, OtherThreadBetweenTicks_QueuedForWorldThread)
{
    auto const record = std::make_shared<TickEndRecord>();
    std::thread::id const worldThread = std::this_thread::get_id();

    std::thread caller([record]()
    {
        sMapMgr->AtTickEnd([record]()
        {
            record->ran = true;
            record->ranOn = std::this_thread::get_id();
        });
    });
    caller.join();

    EXPECT_FALSE(record->ran);

    sMapMgr->SetMapsUpdatingForTest(true);
    sMapMgr->SetMapsUpdatingForTest(false);
    EXPECT_TRUE(record->ran);
    EXPECT_EQ(record->ranOn, worldThread);
}

} // namespace
