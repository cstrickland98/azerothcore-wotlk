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

#ifndef ACORE_MAP_THREADING_ALLOWLIST_H
#define ACORE_MAP_THREADING_ALLOWLIST_H

#include "Define.h"
#include "SmartScriptMgr.h"
#include <cstddef>

// Code certified to run inside a colour pass of a map updated by several threads (see MapThreading.h).
// A SmartAI creature whose rows all use certified action, event and target types can run in a colour pass; any
// other row keeps it serial. A missing entry only costs speed, never correctness.
namespace MapThreading
{
    // How far a certified type reaches from the script's owner (the creature or gameobject running the script)
    enum class AllowScope : uint8
    {
        Self,           // changes and reads only the owner, plus published fields of objects it already holds
        OwnedArea,      // also reads objects within the owner's visibility or a row's search radius, which the
                        // startup reach check keeps inside the running task's owned area
        AnyDistance,    // also reaches objects anywhere on the map; every change to one runs on the grid task
                        // that owns it (Map::RunOnOwner), and it is read only through GUID lookups and
                        // published fields
        World           // reaches state outside the map: global managers, other maps, game events, world states,
                        // zone or instance data. Never certified.
    };

    // One table entry. Entries that are listed but not certified record why, so a refusal is not lost.
    struct AllowEntry
    {
        uint32 value;               // the enum value (SMART_ACTION_*, SMART_EVENT_* or SMART_TARGET_*)
        AllowScope scope;
        char const* reason;         // one line: what the type changes and reads, or why it is refused
        char const* evidence;       // a unit test ("Suite.Name"), "review:<reason>" or "stress:<commit>:<summary>"
        char const* certifiedAt;    // short commit hash it was certified at, or UNCERTIFIED
    };

    constexpr char const* UNCERTIFIED = "uncertified";

    // O(1) lookups by enum value; nullptr when the value has no entry (including values outside the enum)
    AllowEntry const* FindSmartAction(SMART_ACTION action);
    AllowEntry const* FindSmartEvent(SMART_EVENT event);
    AllowEntry const* FindSmartTarget(SMARTAI_TARGETS target);

    // Whether the type may run inside a colour pass: listed, certified at a commit, and not World scope
    bool IsSmartActionCertified(SMART_ACTION action);
    bool IsSmartEventCertified(SMART_EVENT event);
    bool IsSmartTargetCertified(SMARTAI_TARGETS target);

    // The whole tables, in listing order, for startup reports and merge checks
    struct AllowTable
    {
        AllowEntry const* entries;
        std::size_t count;
    };

    AllowTable GetSmartActionTable();
    AllowTable GetSmartEventTable();
    AllowTable GetSmartTargetTable();
}

#endif // ACORE_MAP_THREADING_ALLOWLIST_H
