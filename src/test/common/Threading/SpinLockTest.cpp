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

#include "SpinLock.h"
#include "gtest/gtest.h"
#include <atomic>
#include <chrono>
#include <mutex>
#include <thread>
#include <vector>

TEST(SpinLockTest, TryLockFailsWhileHeld)
{
    Acore::SpinLock lock;
    lock.lock();
    EXPECT_FALSE(lock.try_lock());
    lock.unlock();

    EXPECT_TRUE(lock.try_lock());
    EXPECT_FALSE(lock.try_lock());
    lock.unlock();
}

TEST(SpinLockTest, WorksWithLockGuard)
{
    Acore::SpinLock lock;
    {
        std::lock_guard<Acore::SpinLock> guard(lock);
        EXPECT_FALSE(lock.try_lock());
    }

    EXPECT_TRUE(lock.try_lock());
    lock.unlock();
}

TEST(SpinLockTest, TryLockFromAnotherThread)
{
    Acore::SpinLock lock;
    lock.lock();

    bool acquired = true;
    std::thread([&lock, &acquired] { acquired = lock.try_lock(); }).join();
    EXPECT_FALSE(acquired);

    lock.unlock();
    std::thread([&lock, &acquired]
    {
        acquired = lock.try_lock();
        if (acquired)
            lock.unlock();
    }).join();
    EXPECT_TRUE(acquired);
}

// Waiters that outlast the spin go to sleep; every one of them must be woken by the unlocks that follow
TEST(SpinLockTest, SleepingWaitersAreWoken)
{
    constexpr int WAITERS = 4;

    Acore::SpinLock lock;
    int entered = 0;

    lock.lock();
    std::vector<std::thread> threads;
    for (int i = 0; i < WAITERS; ++i)
        threads.emplace_back([&lock, &entered]
        {
            std::lock_guard<Acore::SpinLock> guard(lock);
            ++entered;
        });

    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    EXPECT_EQ(entered, 0);
    lock.unlock();

    for (std::thread& thread : threads)
        thread.join();

    EXPECT_EQ(entered, WAITERS);
    EXPECT_TRUE(lock.try_lock());
    lock.unlock();
}

// Several threads increment a plain counter under the lock, mixing lock() and try_lock(): no increment may be lost
// and no two threads may be inside the section at once
TEST(SpinLockTest, HammerKeepsEveryIncrement)
{
    constexpr int THREADS = 8;
    constexpr int INCREMENTS = 20000;

    Acore::SpinLock lock;
    uint64 counter = 0;
    std::atomic<int> inside{ 0 };
    std::atomic<int> overlaps{ 0 };
    std::atomic<bool> start{ false };

    auto section = [&]
    {
        if (inside.fetch_add(1, std::memory_order_relaxed) != 0)
            overlaps.fetch_add(1, std::memory_order_relaxed);
        ++counter;
        inside.fetch_sub(1, std::memory_order_relaxed);
    };

    std::vector<std::thread> threads;
    for (int t = 0; t < THREADS; ++t)
        threads.emplace_back([&]
        {
            while (!start.load(std::memory_order_acquire))
                std::this_thread::yield();

            for (int i = 0; i < INCREMENTS; ++i)
            {
                if (i % 4 == 0)
                {
                    while (!lock.try_lock())
                        std::this_thread::yield();
                    section();
                    lock.unlock();
                }
                else
                {
                    std::lock_guard<Acore::SpinLock> guard(lock);
                    section();
                }
            }
        });

    start.store(true, std::memory_order_release);
    for (std::thread& thread : threads)
        thread.join();

    EXPECT_EQ(counter, uint64(THREADS) * INCREMENTS);
    EXPECT_EQ(overlaps.load(), 0);
}
