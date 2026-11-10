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

#ifndef ACORE_SYNCHRONIZED_H
#define ACORE_SYNCHRONIZED_H

#include "LockTier.h"
#include "SpinLock.h"
#include <mutex>
#include <utility>

namespace Acore
{
    // A value that several threads read and write, together with the lock that guards it. The value is reached
    // through Lock(), or through Unguarded() where no other thread can reach it, so every access, iteration
    // included, shows at the call site whether it locks:
    //
    //     auto attackers = m_attackers.Lock();
    //     for (Unit* attacker : *attackers)
    //         ...
    //
    // The lock is a leaf: hold the guard only to read or change the value (or copy it out), never while calling AI,
    // hooks, packets or anything else that might take a lock. No pointer or iterator into the value may outlive the
    // guard. The default SpinLock suits the short sections this is meant for; Mutex can be any Lockable.
    template<typename T, typename Mutex = SpinLock>
    class Synchronized
    {
        using LockType = TieredLock<Mutex, LockTier::Leaf>;

    public:
        // Holds the lock for its lifetime and gives access to the value. Returned by Lock(); cannot be copied or
        // moved, so it cannot leave the scope that took it.
        template<typename Value>
        class Guard
        {
        public:
            Guard(Guard const&) = delete;
            Guard& operator=(Guard const&) = delete;

            Value* operator->() const { return _value; }
            Value& operator*() const { return *_value; }

        private:
            friend Synchronized;

            Guard(Value& value, LockType& lock) : _guard(lock), _value(&value) { }

            std::lock_guard<LockType> _guard;
            Value* _value;
        };

        Synchronized() = default;
        explicit Synchronized(T value) : _value(std::move(value)) { }

        Synchronized(Synchronized const&) = delete;
        Synchronized& operator=(Synchronized const&) = delete;

        [[nodiscard]] Guard<T> Lock() { return Guard<T>(_value, _lock); }
        [[nodiscard]] Guard<T const> Lock() const { return Guard<T const>(_value, _lock); }

        // The value without the lock, for a caller that knows no other thread can reach it now (its map runs no
        // parallel phase) and must iterate in place while the loop body changes the value through other calls.
        [[nodiscard]] T& Unguarded() { return _value; }
        [[nodiscard]] T const& Unguarded() const { return _value; }

    private:
        T _value{};
        mutable LockType _lock;
    };
}

#endif
