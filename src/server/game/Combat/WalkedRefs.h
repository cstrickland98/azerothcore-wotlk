/*
 * This file is part of the AzerothCore Project. See AUTHORS file for Copyright information
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License as published by the
 * Free Software Foundation; either version 2 of the License, or (at your
 * option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License for
 * more details.
 *
 * You should have received a copy of the GNU General Public License along
 * with this program. If not, see <http://www.gnu.org/licenses/>.
 */

#ifndef ACORE_WALKED_REFS_H
#define ACORE_WALKED_REFS_H

#include "Define.h"
#include <atomic>

namespace Acore
{
    // Checks builds hand out a manager's reference map through this view. It counts the walks running over the map;
    // the manager asserts when a reference is added or removed while one runs. A hook called from a walk's body
    // (AI, scripts, combat start or end) can change the walked map and free the entry being read: collect the
    // guids first and look each one up again instead.
    template<class Refs>
    class WalkedRefs
    {
    public:
        WalkedRefs(Refs const& refs, std::atomic<uint32>& walks) : _refs(refs), _walks(walks)
        {
            _walks.fetch_add(1, std::memory_order_relaxed);
        }
        ~WalkedRefs() { _walks.fetch_sub(1, std::memory_order_relaxed); }

        WalkedRefs(WalkedRefs const&) = delete;
        WalkedRefs& operator=(WalkedRefs const&) = delete;

        auto begin() const { return _refs.begin(); }
        auto end() const { return _refs.end(); }
        auto find(typename Refs::key_type const& key) const { return _refs.find(key); }
        bool empty() const { return _refs.empty(); }
        std::size_t size() const { return _refs.size(); }

    private:
        Refs const& _refs;
        std::atomic<uint32>& _walks;
    };
}

#endif
