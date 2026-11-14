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
#include <string_view>

class Creature;
class GameObject;
struct CreatureTemplate;

// Code certified to run inside a colour pass of a map updated by several threads (see MapThreading.h).
// A SmartAI creature whose rows all use certified action, event and target types can run in a colour pass; any
// other row keeps it serial. A missing entry only costs speed, never correctness.
// Script hooks: each hook of the script types below says whether it can fire inside a colour pass, and scripts that
// enable such a hook are listed by name with the same reason and evidence fields.
namespace Acore::MapThreading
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

    // Script types whose hooks can fire inside a map update. The other script types are not classified: their hooks
    // fire on the world thread (world, database, game event, guild, auction, arena team, ticket, command, account),
    // only on instance maps (battleground, arena), or from code that already leaves the colour pass (battlefield and
    // outdoor PvP zone hooks), or the type is attached by name to one object and handled by its lane.
    enum class ScriptHookKind : uint8
    {
        AllCreature,        // AllCreatureHook
        AllSpell,           // AllSpellHook
        AllMap,             // AllMapHook
        AllItem,            // AllItemScript has no hook enum, see ALL_SCRIPT_HOOKS
        Player,             // PlayerHook
        Server,             // ServerHook
        Group,              // GroupHook
        Misc,               // MiscHook
        Global,             // GlobalHook
        Session,            // SessionHook
        Unit,               // UnitHook
        WorldObject,        // WorldObjectHook
        Formula,            // FormulaHook
        Pet,                // PetHook
        MovementHandler,    // MovementHook
        Loot,               // LootHook
        Achievement,        // AchievementHook
        Mail,               // MailHook
        AllGameObject,      // AllGameObjectScript has no hook enum, see ALL_SCRIPT_HOOKS
        DynamicObject,      // DynamicObjectScript has no hook enum, see ALL_SCRIPT_HOOKS
        Max
    };

    // AllItemScript, AllGameObjectScript and DynamicObjectScript have no hook enum and every script of those types
    // gets every hook, so their tables have this one entry
    constexpr uint16 ALL_SCRIPT_HOOKS = 0;
    constexpr uint16 ALL_ITEM_SCRIPT_HOOKS = ALL_SCRIPT_HOOKS;

    // Where a hook can fire
    enum class HookPass : uint8
    {
        ColourPass,     // inside a colour pass: a script that enables it needs a certified script entry below
        Serial,         // inside a map update, but only in its serial part, or only on maps without colour passes
        WorldThread     // only outside map updates: startup, the world thread's session update, the character
                        // screen, network threads, the LFG queue update
    };

    // One hook of a script type; each table lists every hook of its enum, in enum order
    struct HookEntry
    {
        uint16 hook;                // the enum value (ALLCREATUREHOOK_*, PLAYERHOOK_*, SERVERHOOK_*, ...)
        char const* name;           // the enumerator's name, for reports
        HookPass pass;
        char const* reason;         // one line: where the hook fires
        char const* evidence;       // a unit test ("Suite.Name"), "review:<reason>" or "stress:<commit>:<summary>"
        char const* classifiedAt;   // short commit hash whose callers the classification was read at
    };

    struct HookTable
    {
        HookEntry const* entries;
        std::size_t count;
    };

    // The table of a kind, indexed by hook value; empty for ScriptHookKind::Max
    HookTable GetHookTable(ScriptHookKind kind);

    // nullptr for a value outside the kind's enum
    HookEntry const* FindHook(ScriptHookKind kind, uint16 hook);

    // Whether the hook can fire inside a colour pass; a value without an entry counts as yes
    bool CanFireInColourPass(ScriptHookKind kind, uint16 hook);

    // "AllCreatureScript", "AllSpellScript", "ServerScript", ...
    char const* GetScriptHookKindName(ScriptHookKind kind);

    // A script entry with this hook covers every hook the script enables
    constexpr uint16 ANY_HOOK = 0xFFFF;

    // A script certified to run a hook inside a colour pass, found by its ScriptObject name. Names are checked at
    // startup; a name that matches no loaded script is logged as an error.
    struct ScriptAllowEntry
    {
        char const* scriptName;     // ScriptObject::GetName()
        ScriptHookKind kind;
        uint16 hook;                // a hook value of the kind's enum, or ANY_HOOK
        AllowScope scope;           // how far the script's hook code reaches from the object it is called for
        char const* reason;         // one line: what the hook code changes and reads, or why it is refused
        char const* evidence;       // a unit test ("Suite.Name"), "review:<reason>" or "stress:<commit>:<summary>"
        char const* certifiedAt;    // short commit hash it was certified at, or UNCERTIFIED
    };

    struct ScriptAllowTable
    {
        ScriptAllowEntry const* entries;
        std::size_t count;
    };

    // The core's script entries; a module adds its own with ScriptMgr::AddMapThreadingScriptAllowTable
    ScriptAllowTable GetScriptAllowTable();

    // Certified at a commit and not World scope
    bool IsScriptEntryCertified(ScriptAllowEntry const& entry);

    // Scripts attached by name to one creature, gameobject or aura
    enum class NamedScriptKind : uint8
    {
        Creature,       // the creature's ScriptName: its CreatureScript, AI included
        GameObject,     // the gameobject's ScriptName: its GameObjectScript, AI included
        Aura            // an AuraScript with hooks that run while its aura interacts (proc, absorb, amount, periodic)
    };

    struct NamedScriptAllowEntry
    {
        char const* scriptName;     // ScriptName in the database, or the spell script's registered name
        NamedScriptKind kind;
        AllowScope scope;           // how far the script's code reaches from the object or aura owner it runs for
        char const* reason;         // one line: what the script changes and reads, or why it is refused
        char const* evidence;       // a unit test ("Suite.Name"), "review:<reason>" or "stress:<commit>:<summary>"
        char const* certifiedAt;    // short commit hash it was certified at, or UNCERTIFIED
    };

    // Whether the script is listed for its kind, certified at a commit and not World scope
    bool IsNamedScriptCertified(NamedScriptKind kind, std::string_view scriptName);

    // Whether every row may run inside a colour pass: its event, action and target types are certified, its event and
    // targets (a cross cast's casters too) search no farther than a grid task owns, it casts no spell that searches
    // farther than that, and so are the rows of the timed action lists it starts,
    // followed two lists deep (a deeper list counts as not certified). A row that summons a creature, itself or with a
    // spell it casts, also needs that creature's AI to be certified (IsSummonedCreatureCertified).
    bool AreSmartRowsCertified(SmartAIEventList const& rows);

    // Whether a creature summoned inside a colour pass may run its AI there: its InitializeAI runs in the pass before
    // its own lane applies. True for a certified script or none, template spells that stay inside the owned area and
    // summon only certified AIs, and certified SmartAI rows (followed as deep as timed action lists).
    bool IsSummonedCreatureCertified(CreatureTemplate const& creatureTemplate);

    // The lane reasons a creature's or gameobject's scripts give it (LANE_SCRIPTED, LANE_SMART_ROWS), worked out once
    // its AI is set up. A creature template spell that searches farther than a grid task owns, or summons an AI that is
    // not certified, counts as LANE_SCRIPTED. scriptedAI: the AI came from a script (ScriptName, an AllCreatureScript or
    // AllGameObjectScript, or the caller of AIM_Initialize), not from the core's generic AI factories.
    uint8 GetScriptLaneReasons(Creature* creature, bool scriptedAI);
    uint8 GetScriptLaneReasons(GameObject* go, bool scriptedAI);

    // Whether casting the spell may search for targets farther than a grid task owns, in the spell or in a spell it
    // triggers (two deep)
    bool SpellSearchesBeyondOwnedArea(uint32 spellId);
}

#endif // ACORE_MAP_THREADING_ALLOWLIST_H
