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

#ifndef ACORE_RELAXED_ATOMIC_H
#define ACORE_RELAXED_ATOMIC_H

#include <atomic>
#include <type_traits>

// Relaxed atomic stores and loads on plain fields, for a value that one thread writes while other threads may read it
// at the same moment (a game object's published fields, see MapThreading.h). Every write that can overlap a read from
// another thread goes through RelaxedStore, and every such read through RelaxedLoad; the writing thread may keep
// reading its own field plainly. Values of different fields may come from different moments.
//
// On x86-64 and ARM64 both compile to a plain move of an aligned scalar: no lock, no fence. The checks below refuse a
// type for which that would not hold.
//
// std::atomic_ref where the standard library has it (MSVC 19.28, libstdc++ 10, libc++ 19 and later). Older libc++
// (the Apple toolchains) lacks it; there the GCC/Clang __atomic builtins, which std::atomic_ref is built on, do the
// same.
namespace Acore
{
    template<typename T>
    inline void RelaxedStore(T& field, std::type_identity_t<T> value)
    {
        static_assert(std::is_trivially_copyable_v<T>, "a relaxed atomic field must be trivially copyable");
#ifdef __cpp_lib_atomic_ref
        // Any T is placed at alignof(T), so every field of type T meets what atomic_ref requires
        static_assert(std::atomic_ref<T>::required_alignment <= alignof(T),
            "a field of this type may be misaligned for atomic_ref");
        static_assert(std::atomic_ref<T>::is_always_lock_free, "a relaxed atomic field must be lock-free");
        std::atomic_ref<T>(field).store(value, std::memory_order_relaxed);
#elif defined(__GNUC__) || defined(__clang__)
        static_assert(__atomic_always_lock_free(sizeof(T), 0), "a relaxed atomic field must be lock-free");
        __atomic_store(&field, &value, __ATOMIC_RELAXED);
#else
#error "Acore::RelaxedStore needs std::atomic_ref or the __atomic builtins"
#endif
    }

    template<typename T>
    [[nodiscard]] inline T RelaxedLoad(T const& field)
    {
        static_assert(std::is_trivially_copyable_v<T>, "a relaxed atomic field must be trivially copyable");
#ifdef __cpp_lib_atomic_ref
        static_assert(std::atomic_ref<T>::required_alignment <= alignof(T),
            "a field of this type may be misaligned for atomic_ref");
        static_assert(std::atomic_ref<T>::is_always_lock_free, "a relaxed atomic field must be lock-free");
        // atomic_ref<T const> only arrives in C++26. A lock-free load of these sizes is a plain load that never writes,
        // so it is also safe on a const object (a constant Position read by the distance helpers)
        return std::atomic_ref<T>(const_cast<T&>(field)).load(std::memory_order_relaxed);
#elif defined(__GNUC__) || defined(__clang__)
        static_assert(__atomic_always_lock_free(sizeof(T), 0), "a relaxed atomic field must be lock-free");
        T value;
        __atomic_load(&field, &value, __ATOMIC_RELAXED);
        return value;
#else
#error "Acore::RelaxedLoad needs std::atomic_ref or the __atomic builtins"
#endif
    }
}

#endif // ACORE_RELAXED_ATOMIC_H
