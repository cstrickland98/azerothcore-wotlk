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

#include "Synchronized.h"
#include "gtest/gtest.h"
#include <atomic>
#include <chrono>
#include <mutex>
#include <thread>
#include <vector>

namespace
{
    // Takes the lock from another thread and reports whether it got in within a short wait
    template<typename SyncType>
    bool LockedOutFromAnotherThread(SyncType& sync, std::atomic<bool>& entered, std::thread& thread)
    {
        thread = std::thread([&sync, &entered]
        {
            auto guard = sync.Lock();
            entered.store(true, std::memory_order_release);
        });

        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        return !entered.load(std::memory_order_acquire);
    }

    // Writers append to a list and add to a running sum in one section; readers walk the list through a const guard
    // and check it against the sum. A lost write or a reader that sees a half-done write breaks the totals.
    struct Totals
    {
        std::vector<uint32> values;
        uint64 sum = 0;
    };

    template<typename Mutex>
    void Hammer()
    {
        constexpr uint32 WRITERS = 6;
        constexpr uint32 READERS = 2;
        constexpr uint32 WRITES = 5000;
        constexpr uint32 READS = 200;

        Acore::Synchronized<Totals, Mutex> totals;
        std::atomic<uint32> torn{ 0 };
        std::atomic<bool> start{ false };

        std::vector<std::thread> threads;
        for (uint32 t = 0; t < WRITERS; ++t)
            threads.emplace_back([&, t]
            {
                while (!start.load(std::memory_order_acquire))
                    std::this_thread::yield();

                for (uint32 i = 0; i < WRITES; ++i)
                {
                    auto guard = totals.Lock();
                    guard->values.push_back(t * WRITES + i);
                    guard->sum += t * WRITES + i;
                }
            });

        for (uint32 r = 0; r < READERS; ++r)
            threads.emplace_back([&]
            {
                while (!start.load(std::memory_order_acquire))
                    std::this_thread::yield();

                Acore::Synchronized<Totals, Mutex> const& view = totals;
                for (uint32 i = 0; i < READS; ++i)
                {
                    auto guard = view.Lock();
                    uint64 sum = 0;
                    for (uint32 value : guard->values)
                        sum += value;

                    if (sum != guard->sum)
                        torn.fetch_add(1, std::memory_order_relaxed);
                }
            });

        start.store(true, std::memory_order_release);
        for (std::thread& thread : threads)
            thread.join();

        auto guard = totals.Lock();
        uint64 const count = uint64(WRITERS) * WRITES;
        EXPECT_EQ(guard->values.size(), count);
        EXPECT_EQ(guard->sum, count * (count - 1) / 2);
        EXPECT_EQ(torn.load(), 0u);
    }
}

TEST(SynchronizedTest, GuardGivesAccessToTheValue)
{
    Acore::Synchronized<std::vector<int>> sync(std::vector<int>{ 1, 2 });
    {
        auto guard = sync.Lock();
        guard->push_back(3);
        (*guard)[0] = 10;
    }

    Acore::Synchronized<std::vector<int>> const& view = sync;
    auto guard = view.Lock();
    int sum = 0;
    for (int value : *guard)
        sum += value;

    EXPECT_EQ(guard->size(), 3u);
    EXPECT_EQ(sum, 15);
}

// A live guard keeps other threads out; destroying it lets the waiting thread in
TEST(SynchronizedTest, GuardLocksAndUnlocks)
{
    Acore::Synchronized<int> sync;
    std::atomic<bool> entered{ false };
    std::thread thread;

    {
        auto guard = sync.Lock();
        EXPECT_TRUE(LockedOutFromAnotherThread(sync, entered, thread));
    }

    thread.join();
    EXPECT_TRUE(entered.load());
}

TEST(SynchronizedTest, ConstGuardLocksAndUnlocks)
{
    Acore::Synchronized<int> sync;
    Acore::Synchronized<int> const& view = sync;
    std::atomic<bool> entered{ false };
    std::thread thread;

    {
        auto guard = view.Lock();
        EXPECT_TRUE(LockedOutFromAnotherThread(sync, entered, thread));
    }

    thread.join();
    EXPECT_TRUE(entered.load());
}

// Unguarded reaches the same value without taking the lock: it works while this thread holds a guard
TEST(SynchronizedTest, UnguardedSkipsTheLock)
{
    Acore::Synchronized<std::vector<int>> sync(std::vector<int>{ 1 });
    sync.Unguarded().push_back(2);

    {
        auto guard = sync.Lock();
        EXPECT_EQ(&sync.Unguarded(), &*guard);

        Acore::Synchronized<std::vector<int>> const& view = sync;
        EXPECT_EQ(view.Unguarded().size(), 2u);
    }

    EXPECT_EQ(sync.Lock()->back(), 2);
}

TEST(SynchronizedTest, HammerWithSpinLock)
{
    Hammer<Acore::SpinLock>();
}

TEST(SynchronizedTest, HammerWithStdMutex)
{
    Hammer<std::mutex>();
}
