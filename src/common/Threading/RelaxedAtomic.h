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

#if defined(_MSC_VER) && !defined(__clang__) && (defined(_M_X64) || defined(_M_ARM64))
#include <intrin.h>
#define ACORE_RELAXED_ATOMIC_MSVC_INTRINSICS
#endif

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
//
// MSVC on x86-64 and ARM64 uses its volatile load and store intrinsics directly, as its std::atomic_ref does. Its
// atomic_ref goes through a helper function that is not declared inline, so with /Ob1 (the RelWithDebInfo default)
// every read and write became a call. The intrinsics ignore /volatile:ms, so they add no ordering either.
namespace Acore
{
#ifdef ACORE_RELAXED_ATOMIC_MSVC_INTRINSICS
    namespace RelaxedAtomicDetail
    {
        template<typename T>
        inline constexpr bool Supported = sizeof(T) == 1 || sizeof(T) == 2 || sizeof(T) == 4 || sizeof(T) == 8;

        template<typename T>
        __forceinline void Store(T& field, T value)
        {
            if constexpr (sizeof(T) == 1)
                __iso_volatile_store8(reinterpret_cast<volatile __int8*>(&field), __builtin_bit_cast(__int8, value));
            else if constexpr (sizeof(T) == 2)
                __iso_volatile_store16(reinterpret_cast<volatile __int16*>(&field), __builtin_bit_cast(__int16, value));
            else if constexpr (sizeof(T) == 4)
                __iso_volatile_store32(reinterpret_cast<volatile __int32*>(&field), __builtin_bit_cast(__int32, value));
            else
                __iso_volatile_store64(reinterpret_cast<volatile __int64*>(&field), __builtin_bit_cast(__int64, value));
        }

        template<typename T>
        __forceinline T Load(T const& field)
        {
            if constexpr (sizeof(T) == 1)
                return __builtin_bit_cast(T, __iso_volatile_load8(reinterpret_cast<volatile __int8 const*>(&field)));
            else if constexpr (sizeof(T) == 2)
                return __builtin_bit_cast(T, __iso_volatile_load16(reinterpret_cast<volatile __int16 const*>(&field)));
            else if constexpr (sizeof(T) == 4)
                return __builtin_bit_cast(T, __iso_volatile_load32(reinterpret_cast<volatile __int32 const*>(&field)));
            else
                return __builtin_bit_cast(T, __iso_volatile_load64(reinterpret_cast<volatile __int64 const*>(&field)));
        }
    }
#endif

    template<typename T>
    inline void RelaxedStore(T& field, std::type_identity_t<T> value)
    {
        static_assert(std::is_trivially_copyable_v<T>, "a relaxed atomic field must be trivially copyable");
#if defined(ACORE_RELAXED_ATOMIC_MSVC_INTRINSICS)
        static_assert(alignof(T) == sizeof(T) && RelaxedAtomicDetail::Supported<T>,
            "a relaxed atomic field must be a naturally aligned scalar of 1, 2, 4 or 8 bytes");
        RelaxedAtomicDetail::Store(field, value);
#elif defined(__cpp_lib_atomic_ref)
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
#if defined(ACORE_RELAXED_ATOMIC_MSVC_INTRINSICS)
        static_assert(alignof(T) == sizeof(T) && RelaxedAtomicDetail::Supported<T>,
            "a relaxed atomic field must be a naturally aligned scalar of 1, 2, 4 or 8 bytes");
        return RelaxedAtomicDetail::Load(field);
#elif defined(__cpp_lib_atomic_ref)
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
