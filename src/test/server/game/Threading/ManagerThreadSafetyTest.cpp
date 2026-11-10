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

#include "GroupMgr.h"
#include "WorldSessionMgr.h"
#include "gtest/gtest.h"
#include <set>
#include <thread>
#include <vector>

namespace
{

constexpr std::size_t THREAD_COUNT = 8;
constexpr std::size_t CALLS_PER_THREAD = 2000;

// Map threads create groups at once (battleground raids, invites accepted by bots): every id is handed out once
// cppcheck-suppress syntaxError
TEST(ManagerThreadSafetyTest, GenerateGroupId_UniqueAcrossThreads)
{
    std::vector<std::vector<ObjectGuid::LowType>> idsPerThread(THREAD_COUNT);
    std::vector<std::thread> threads;
    for (std::size_t t = 0; t < THREAD_COUNT; ++t)
    {
        threads.emplace_back([&ids = idsPerThread[t]]()
        {
            ids.reserve(CALLS_PER_THREAD);
            for (std::size_t i = 0; i < CALLS_PER_THREAD; ++i)
                ids.push_back(sGroupMgr->GenerateGroupId());
        });
    }

    for (std::thread& thread : threads)
        thread.join();

    std::set<ObjectGuid::LowType> unique;
    for (auto const& ids : idsPerThread)
        unique.insert(ids.begin(), ids.end());

    EXPECT_EQ(unique.size(), THREAD_COUNT * CALLS_PER_THREAD);
}

// Players are created and freed on map threads: the count returns to where it was and the maximum saw every player
TEST(ManagerThreadSafetyTest, PlayerCount_ExactAcrossThreads)
{
    uint32 const before = sWorldSessionMgr->GetPlayerCount();

    std::vector<std::thread> threads;
    for (std::size_t t = 0; t < THREAD_COUNT; ++t)
    {
        threads.emplace_back([]()
        {
            for (std::size_t i = 0; i < CALLS_PER_THREAD; ++i)
                sWorldSessionMgr->IncreasePlayerCount();
        });
    }

    for (std::thread& thread : threads)
        thread.join();

    uint32 const peak = before + uint32(THREAD_COUNT * CALLS_PER_THREAD);
    EXPECT_EQ(sWorldSessionMgr->GetPlayerCount(), peak);
    EXPECT_GE(sWorldSessionMgr->GetMaxPlayerCount(), peak);

    threads.clear();
    for (std::size_t t = 0; t < THREAD_COUNT; ++t)
    {
        threads.emplace_back([]()
        {
            for (std::size_t i = 0; i < CALLS_PER_THREAD; ++i)
                sWorldSessionMgr->DecreasePlayerCount();
        });
    }

    for (std::thread& thread : threads)
        thread.join();

    EXPECT_EQ(sWorldSessionMgr->GetPlayerCount(), before);
    EXPECT_GE(sWorldSessionMgr->GetMaxPlayerCount(), peak);
}

} // namespace
