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

#ifndef ACORE_SPINLOCK_H
#define ACORE_SPINLOCK_H

#include "Define.h"
#include <atomic>
#include <thread>

#if defined(_M_X64) || defined(_M_IX86) || defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
#define ACORE_SPINLOCK_PAUSE() _mm_pause()
#else
#define ACORE_SPINLOCK_PAUSE() std::this_thread::yield()
#endif

namespace Acore
{
    // Small lock (four bytes) for very short critical sections on objects that exist in large numbers, where a
    // std::mutex would be too heavy. Satisfies Lockable (std::lock_guard etc.). Not recursive.
    //
    // Three states: free, locked, and locked with waiters. An uncontended lock is one compare-exchange and an
    // uncontended unlock one exchange. A contended locker spins briefly, then marks the lock contended and sleeps
    // in std::atomic::wait (a futex on Linux, WaitOnAddress on Windows); unlock wakes one sleeper only when the
    // state says one may be waiting, so a holder that is descheduled no longer burns the other cores.
    class SpinLock
    {
    public:
        SpinLock() = default;
        SpinLock(SpinLock const&) = delete;
        SpinLock& operator=(SpinLock const&) = delete;

        void lock() noexcept
        {
            uint32 expected = FREE;
            if (_state.compare_exchange_strong(expected, LOCKED, std::memory_order_acquire, std::memory_order_relaxed))
                return;

            LockContended();
        }

        bool try_lock() noexcept
        {
            uint32 expected = FREE;
            return _state.load(std::memory_order_relaxed) == FREE &&
                _state.compare_exchange_strong(expected, LOCKED, std::memory_order_acquire, std::memory_order_relaxed);
        }

        void unlock() noexcept
        {
            if (_state.exchange(FREE, std::memory_order_release) == CONTENDED)
                _state.notify_one();
        }

    private:
        static constexpr uint32 FREE = 0;
        static constexpr uint32 LOCKED = 1;
        static constexpr uint32 CONTENDED = 2;  // locked, and a thread may be sleeping on it

        // Pause rounds before sleeping: a few microseconds, longer than the sections this lock guards
        static constexpr uint32 SPIN_ROUNDS = 128;

        void LockContended() noexcept
        {
            for (uint32 round = 0; round < SPIN_ROUNDS; ++round)
            {
                ACORE_SPINLOCK_PAUSE();
                uint32 state = _state.load(std::memory_order_relaxed);
                if (state == FREE)
                {
                    if (_state.compare_exchange_weak(state, LOCKED, std::memory_order_acquire,
                        std::memory_order_relaxed))
                        return;
                }
                else if (state == CONTENDED)
                    break;  // others already sleep on it: queue behind them instead of racing them
            }

            // Taking the lock through this exchange leaves it marked contended even when nobody else waits;
            // that costs at most one needless wake-up at unlock, while the plain locked state could lose one.
            while (_state.exchange(CONTENDED, std::memory_order_acquire) != FREE)
                _state.wait(CONTENDED, std::memory_order_relaxed);
        }

        std::atomic<uint32> _state{ FREE };
    };
}

#endif
