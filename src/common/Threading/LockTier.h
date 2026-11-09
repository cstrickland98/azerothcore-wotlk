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

#ifndef ACORE_LOCKTIER_H
#define ACORE_LOCKTIER_H

#include "Define.h"
#include <cstddef>

// Checked builds (debug, or map-thread checks) track the lock tiers each thread holds and abort on a lock taken
// out of order. Other builds compile every check below to nothing.
#if defined(ACORE_DEBUG) || defined(ACORE_MAP_THREAD_CHECKS)
#define ACORE_LOCK_TIER_CHECKS
#include "Errors.h"
#include <array>
#endif

namespace Acore
{
    // Lock tiers, in the order locks nest. A thread holding a lock may only take a lock of a later tier, so two
    // threads can never wait on each other across tiers. Within one tier only a reentrant tier nests.
    enum class LockTier : uint8
    {
        Group,  // Group::_lock: held only to copy member GUIDs. Raid group -> original group nests: reentrant
        Link,   // locks between two objects (visibility container pairs): a pair is taken as one unit, never nested
        Leaf,   // Acore::Synchronized containers and other short locks: no lock and no game code under them
        Count
    };

    constexpr bool IsReentrantLockTier(LockTier tier)
    {
        return tier == LockTier::Group;
    }

#ifdef ACORE_LOCK_TIER_CHECKS
    namespace LockTierDetail
    {
        constexpr std::size_t TIER_COUNT = static_cast<std::size_t>(LockTier::Count);

        // How many locks of each tier this thread holds (a reentrant tier can be held more than once)
        inline std::array<uint16, TIER_COUNT>& HeldTiers()
        {
            thread_local std::array<uint16, TIER_COUNT> held{};
            return held;
        }
    }
#endif

    // Records that this thread is about to take a lock of `tier`, after checking the order: aborts when a lock of a
    // later tier is held, or one of the same tier that does not nest. Call before blocking on the lock, so an order
    // that could deadlock is reported instead of hanging.
    inline void AcquireLockTier([[maybe_unused]] LockTier tier)
    {
#ifdef ACORE_LOCK_TIER_CHECKS
        std::array<uint16, LockTierDetail::TIER_COUNT>& held = LockTierDetail::HeldTiers();
        std::size_t const index = static_cast<std::size_t>(tier);
        for (std::size_t later = index + 1; later < LockTierDetail::TIER_COUNT; ++later)
            ASSERT(!held[later], "LockTier: a tier {} lock is taken while this thread holds a tier {} lock", index,
                later);
        ASSERT(!held[index] || IsReentrantLockTier(tier), "LockTier: a second tier {} lock is taken while this thread "
            "holds one, and the tier does not nest", index);
        ++held[index];
#endif
    }

    // Records that this thread released a lock of `tier`
    inline void ReleaseLockTier([[maybe_unused]] LockTier tier)
    {
#ifdef ACORE_LOCK_TIER_CHECKS
        std::array<uint16, LockTierDetail::TIER_COUNT>& held = LockTierDetail::HeldTiers();
        std::size_t const index = static_cast<std::size_t>(tier);
        ASSERT(held[index], "LockTier: a tier {} lock is released that this thread does not hold", index);
        --held[index];
#endif
    }

    // Bit (1 << tier) for each tier this thread holds a lock of; always 0 in unchecked builds. Lets code that must
    // run without locks (AI, hooks, packets) assert that none is held.
    inline uint32 HeldLockTierMask()
    {
        uint32 mask = 0;
#ifdef ACORE_LOCK_TIER_CHECKS
        std::array<uint16, LockTierDetail::TIER_COUNT> const& held = LockTierDetail::HeldTiers();
        for (std::size_t index = 0; index < LockTierDetail::TIER_COUNT; ++index)
            if (held[index])
                mask |= 1u << index;
#endif
        return mask;
    }

    // Holds the tier record of one lock section for its lifetime, for locks that are not a TieredLock (a pair of
    // locks taken together, or a lock taken only on some maps: the tier is recorded either way, so the order is
    // checked even where the lock itself is skipped).
    class LockTierGuard
    {
    public:
        explicit LockTierGuard(LockTier tier) : _tier(tier) { AcquireLockTier(_tier); }
        ~LockTierGuard() { ReleaseLockTier(_tier); }

        LockTierGuard(LockTierGuard const&) = delete;
        LockTierGuard& operator=(LockTierGuard const&) = delete;

    private:
        LockTier _tier;
    };

    // A Lockable mutex of a fixed tier: lock() checks and records the tier, unlock() releases it. Same size and,
    // in unchecked builds, same cost as the wrapped mutex.
    template<typename Mutex, LockTier Tier>
    class TieredLock
    {
    public:
        TieredLock() = default;
        TieredLock(TieredLock const&) = delete;
        TieredLock& operator=(TieredLock const&) = delete;

        void lock()
        {
            AcquireLockTier(Tier);
            _mutex.lock();
        }

        bool try_lock()
        {
            AcquireLockTier(Tier);
            if (_mutex.try_lock())
                return true;

            ReleaseLockTier(Tier);
            return false;
        }

        void unlock()
        {
            _mutex.unlock();
            ReleaseLockTier(Tier);
        }

    private:
        Mutex _mutex;
    };
}

#endif
