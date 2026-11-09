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

#include "MapThreadingAllowlist.h"
#include <array>
#include <string_view>

namespace
{
    using MapThreading::AllowEntry;
    using MapThreading::AllowScope;

    // SmartAI action types, in order of continent spawns that use them (world DB: 83,524 SmartAI spawns on maps 0, 1,
    // 530 and 571). Rows marked with a commit were read in SmartScript::ProcessAction at that commit. Changes to
    // another object go through RunOnTarget (SmartScript.cpp), which runs them on the target's grid task.
    constexpr AllowEntry SmartActionEntries[] =
    {
        { SMART_ACTION_CAST, AllowScope::Self,
            "the owner casts; the spell defers its hits on far targets; reads target auras for AURA_NOT_PRESENT",
            "review:caster is me, ProcessAction changes only me and its AI", "c6200399c" },
        { SMART_ACTION_TALK, AllowScope::AnyDistance,
            "the talker (owner or target creature) talks on its task; wide texts read player lists and queue packets",
            "review:talker->AI()->Talk runs through RunOnTarget", "c6200399c" },
        { SMART_ACTION_FLEE_FOR_ASSIST, AllowScope::Self,
            "the owner flees; reads creatures within the flee-assistance radius",
            "review:Creature::DoFleeToGetAssistance changes only me", "c6200399c" },
        { SMART_ACTION_FORCE_DESPAWN, AllowScope::AnyDistance,
            "despawns or removes each target creature or gameobject on its task",
            "review:per-target despawn runs through RunOnTarget", "c6200399c" },
        { SMART_ACTION_CALL_TIMED_ACTIONLIST, AllowScope::AnyDistance,
            "starts a timed action list on each target's script, on the target's task",
            "review:SetScript9 on the target runs through RunOnTarget", "c6200399c" },
        { SMART_ACTION_INVOKER_CAST, AllowScope::AnyDistance,
            "the invoker casts on its task; reads target auras for AURA_NOT_PRESENT",
            "review:invoker interrupt and cast run through RunOnTarget", "c6200399c" },
        { SMART_ACTION_CALL_KILLEDMONSTER, AllowScope::AnyDistance,
            "credits the player on its task; group members are credited on theirs",
            "review:RunOnPlayer, Player::RewardPlayerAndGroupAtEvent uses RunOnOwner per member", "c6200399c" },
        { SMART_ACTION_SET_EVENT_PHASE, AllowScope::Self,
            "changes the script's own event phase",
            "review:SetPhase changes only this script", "c6200399c" },
        { SMART_ACTION_ALLOW_COMBAT_MOVEMENT, AllowScope::Self,
            "changes the owner's combat movement and chase",
            "review:SmartAI::SetCombatMovement changes only me", "c6200399c" },
        { SMART_ACTION_PLAY_EMOTE, AllowScope::AnyDistance,
            "each target broadcasts the emote on its task",
            "review:HandleEmoteCommand runs through RunOnTarget", "c6200399c" },
        { SMART_ACTION_INC_EVENT_PHASE, AllowScope::Self,
            "changes the script's own event phase",
            "review:IncPhase and DecPhase change only this script", "c6200399c" },
        { SMART_ACTION_SET_DATA, AllowScope::AnyDistance,
            "raises DATA_SET on each target's AI, on the target's task",
            "review:SetData runs through RunOnTarget, the sender is looked up again by GUID", "c6200399c" },
        { SMART_ACTION_REMOVEAURASFROMSPELL, AllowScope::AnyDistance,
            "removes auras or charges from each target on its task",
            "review:aura removal runs through RunOnTarget", "c6200399c" },
        { SMART_ACTION_ATTACK_START, AllowScope::Self,
            "the owner attacks; Unit::Attack refuses a victim outside the owned area and the AI retries",
            "review:AttackStart changes me, combat links use RunOnOwner", "c6200399c" },
        { SMART_ACTION_CALL_RANDOM_TIMED_ACTIONLIST, AllowScope::AnyDistance,
            "starts a random timed action list on each target's script, on the target's task",
            "review:SetScript9 on the target runs through RunOnTarget", "c6200399c" },
        { SMART_ACTION_SET_FACTION, AllowScope::AnyDistance,
            "sets the faction of each target creature on its task",
            "review:SetFaction runs through RunOnTarget", "c6200399c" },
        { SMART_ACTION_CLOSE_GOSSIP, AllowScope::AnyDistance,
            "closes the gossip window of each target player on its task",
            "review:SendCloseGossip runs through RunOnTarget", "c6200399c" },
        { SMART_ACTION_AUTO_ATTACK, AllowScope::Self,
            "changes the owner's auto attack",
            "review:SmartAI::SetAutoAttack changes only me", "c6200399c" },
        { SMART_ACTION_RANDOM_EMOTE, AllowScope::AnyDistance,
            "each target broadcasts a random emote on its task",
            "review:HandleEmoteCommand runs through RunOnTarget, the emote is picked first", "c6200399c" },
        { SMART_ACTION_SET_SHEATH, AllowScope::Self,
            "changes the owner's sheath state",
            "review:SetSheath on me", "c6200399c" },
        { SMART_ACTION_SET_ORIENTATION, AllowScope::Self,
            "turns the owner; reads the target's position",
            "review:SetFacingTo and SetOrientation on me", "c6200399c" },
        { SMART_ACTION_UPDATE_TEMPLATE, AllowScope::AnyDistance,
            "changes the entry of each target creature on its task",
            "review:Creature::UpdateEntry runs through RunOnTarget", "c6200399c" },
        { SMART_ACTION_SET_REACT_STATE, AllowScope::AnyDistance,
            "sets the react state of each target creature on its task",
            "review:SetReactState runs through RunOnTarget", "c6200399c" },
        { SMART_ACTION_CALL_RANDOM_RANGE_TIMED_ACTIONLIST, AllowScope::AnyDistance,
            "starts a timed action list from a range on each target's script, on the target's task",
            "review:SetScript9 on the target runs through RunOnTarget", "c6200399c" },
        { SMART_ACTION_SUMMON_CREATURE, AllowScope::AnyDistance,
            "refused: spawns at a target's position, which can be outside the owned area, before parked adds exist",
            "review:Map::AddToMap inserts into the target position's grid at once", MapThreading::UNCERTIFIED },
        { SMART_ACTION_SET_UNIT_FLAG, AllowScope::AnyDistance,
            "sets unit flags on each target on its task",
            "review:SetFlag runs through RunOnTarget", "c6200399c" },
        { SMART_ACTION_ADD_AURA, AllowScope::AnyDistance,
            "each target adds the aura to itself on its task",
            "review:AddAura runs through RunOnTarget", "c6200399c" },
        { SMART_ACTION_STORE_TARGET_LIST, AllowScope::Self,
            "stores the targets' GUIDs in the script's own list",
            "review:StoreTargetList changes only this script", "c6200399c" },
        { SMART_ACTION_REMOVE_UNIT_FLAG, AllowScope::AnyDistance,
            "removes unit flags from each target on its task",
            "review:RemoveFlag runs through RunOnTarget", "c6200399c" },
        { SMART_ACTION_REMOVE_UNIT_FIELD_BYTES_1, AllowScope::AnyDistance,
            "clears UNIT_FIELD_BYTES_1 bits on each target on its task",
            "review:RemoveByteFlag runs through RunOnTarget", "c6200399c" },
        { SMART_ACTION_CROSS_CAST, AllowScope::AnyDistance,
            "each caster casts on its task; reads target auras for AURA_NOT_PRESENT",
            "review:caster interrupt and cast run through RunOnTarget per caster and target", "c6200399c" },
        { SMART_ACTION_SET_UNIT_FIELD_BYTES_1, AllowScope::AnyDistance,
            "sets UNIT_FIELD_BYTES_1 bits on each target on its task",
            "review:SetByteFlag runs through RunOnTarget", "c6200399c" },
        { SMART_ACTION_DIE, AllowScope::Self,
            "kills the owner, now or from the owner's own event queue",
            "review:KillSelf on me", "c6200399c" },
        { SMART_ACTION_MOVE_TO_POS, AllowScope::Self,
            "moves the owner; reads the target's position",
            "review:MotionMaster of me only", "c6200399c" },
        { SMART_ACTION_RANDOM_MOVE, AllowScope::AnyDistance,
            "starts random movement on each target creature on its task, else on the owner",
            "review:MoveRandom and MoveIdle on targets run through RunOnTarget", "c6200399c" },
        { SMART_ACTION_ESCORT_START, AllowScope::AnyDistance,
            "refused: SmartAI::EndPath later credits or fails the escorting players and their group directly",
            "review:SmartAI::EndPath writes players without RunOnOwner", MapThreading::UNCERTIFIED },
        { SMART_ACTION_DO_ACTION, AllowScope::AnyDistance,
            "raises ACTION_DONE on each target's AI on its task; the instance branch only acts on instance maps",
            "review:DoAction runs through RunOnTarget; colour passes run only on continents", "c6200399c" },
        { SMART_ACTION_SET_RUN, AllowScope::AnyDistance,
            "sets walk or run on each target creature on its task",
            "review:SetWalk runs through RunOnTarget", "c6200399c" },
        { SMART_ACTION_SET_VISIBILITY, AllowScope::AnyDistance,
            "shows or hides each target on its task",
            "review:SetVisible runs through RunOnTarget", "c6200399c" },
        { SMART_ACTION_SEND_TARGET_TO_TARGET, AllowScope::AnyDistance,
            "copies a stored target list into each target's script on its task, as GUIDs when deferred",
            "review:StoreTargetList on the target runs on its task", "c6200399c" },

        // Never certified: they change state outside the map
        { SMART_ACTION_SET_INST_DATA, AllowScope::World,
            "changes instance data",
            "review:InstanceScript::SetData and SetBossState", MapThreading::UNCERTIFIED },
        { SMART_ACTION_SET_INST_DATA64, AllowScope::World,
            "changes instance data",
            "review:InstanceScript::SetGuidData", MapThreading::UNCERTIFIED },
        { SMART_ACTION_TELEPORT, AllowScope::World,
            "teleports players, possibly to another map",
            "review:Player::TeleportTo", MapThreading::UNCERTIFIED },
        { SMART_ACTION_GAME_EVENT_STOP, AllowScope::World,
            "stops a game event",
            "review:GameEventMgr::StopEvent", MapThreading::UNCERTIFIED },
        { SMART_ACTION_GAME_EVENT_START, AllowScope::World,
            "starts a game event",
            "review:GameEventMgr::StartEvent", MapThreading::UNCERTIFIED },
        { SMART_ACTION_ZONE_UNDER_ATTACK, AllowScope::World,
            "messages every player of a team, on any map",
            "review:Creature::SendZoneUnderAttackMessage", MapThreading::UNCERTIFIED },
        { SMART_ACTION_WORLD_SCRIPT, AllowScope::World,
            "raises a world state event",
            "review:WorldState::HandleExternalEvent", MapThreading::UNCERTIFIED },
    };

    // SmartAI event types used by rows of the certified actions on the continents. An event is raised on the owner
    // (by its own update, or by the core where the owner may be changed), so its scope is what it reads.
    constexpr AllowEntry SmartEventEntries[] =
    {
        { SMART_EVENT_UPDATE_IC, AllowScope::Self, "owner timer in combat", "review:ProcessEvent", "c6200399c" },
        { SMART_EVENT_UPDATE_OOC, AllowScope::Self, "owner timer out of combat", "review:ProcessEvent", "c6200399c" },
        { SMART_EVENT_HEALTH_PCT, AllowScope::Self, "reads the owner's health", "review:ProcessEvent", "c6200399c" },
        { SMART_EVENT_MANA_PCT, AllowScope::Self, "reads the owner's mana", "review:ProcessEvent", "c6200399c" },
        { SMART_EVENT_AGGRO, AllowScope::Self, "raised when the owner enters combat", "review:ProcessEvent",
            "c6200399c" },
        { SMART_EVENT_KILL, AllowScope::Self, "raised on the owner when it kills; reads the victim's entry",
            "review:ProcessEvent", "c6200399c" },
        { SMART_EVENT_DEATH, AllowScope::Self, "raised when the owner dies", "review:ProcessEvent", "c6200399c" },
        { SMART_EVENT_EVADE, AllowScope::Self, "raised when the owner evades", "review:ProcessEvent", "c6200399c" },
        { SMART_EVENT_SPELLHIT, AllowScope::Self, "raised when a spell hits the owner; reads the spell info",
            "review:ProcessEvent", "c6200399c" },
        { SMART_EVENT_RANGE, AllowScope::OwnedArea, "reads the distance to the owner's victim",
            "review:ProcessEvent; a victim is within the owner's visibility (CanCreatureAttack)", "c6200399c" },
        { SMART_EVENT_OOC_LOS, AllowScope::OwnedArea, "reads a unit the owner's visibility update reports",
            "review:ProcessEvent", "c6200399c" },
        { SMART_EVENT_RESPAWN, AllowScope::Self, "raised when the owner respawns; reads its map and zone",
            "review:ProcessEvent", "c6200399c" },
        { SMART_EVENT_TARGET_HEALTH_PCT, AllowScope::OwnedArea, "reads the victim's health",
            "review:ProcessEvent; a victim is within the owner's visibility (CanCreatureAttack)", "c6200399c" },
        { SMART_EVENT_VICTIM_CASTING, AllowScope::OwnedArea, "reads the victim's current spell",
            "review:ProcessEvent; a victim is within the owner's visibility (CanCreatureAttack)", "c6200399c" },
        { SMART_EVENT_FRIENDLY_HEALTH, AllowScope::OwnedArea, "searches friendly units within the row's radius",
            "review:DoSelectLowestHpFriendly", "c6200399c" },
        { SMART_EVENT_FRIENDLY_IS_CC, AllowScope::OwnedArea, "searches friendly creatures within the row's radius",
            "review:DoFindFriendlyCC", "c6200399c" },
        { SMART_EVENT_FRIENDLY_MISSING_BUFF, AllowScope::OwnedArea,
            "searches friendly creatures within the row's radius and reads their auras",
            "review:DoFindFriendlyMissingBuff", "c6200399c" },
        { SMART_EVENT_SUMMONED_UNIT, AllowScope::Self, "raised on the owner when it summons; reads the summon's entry",
            "review:ProcessEvent", "c6200399c" },
        { SMART_EVENT_ACCEPTED_QUEST, AllowScope::Self, "raised on the owner by a quest accept",
            "review:ProcessEvent", "c6200399c" },
        { SMART_EVENT_REWARD_QUEST, AllowScope::Self, "raised on the owner by a quest reward",
            "review:ProcessEvent", "c6200399c" },
        { SMART_EVENT_REACHED_HOME, AllowScope::Self, "raised when the owner reaches home", "review:ProcessEvent",
            "c6200399c" },
        { SMART_EVENT_RECEIVE_EMOTE, AllowScope::Self, "raised on the owner by a player's emote",
            "review:ProcessEvent", "c6200399c" },
        { SMART_EVENT_HAS_AURA, AllowScope::Self, "reads the owner's auras", "review:ProcessEvent", "c6200399c" },
        { SMART_EVENT_TARGET_BUFFED, AllowScope::OwnedArea, "reads the victim's auras",
            "review:ProcessEvent; a victim is within the owner's visibility (CanCreatureAttack)", "c6200399c" },
        { SMART_EVENT_RESET, AllowScope::Self, "raised when the owner resets", "review:ProcessEvent", "c6200399c" },
        { SMART_EVENT_IC_LOS, AllowScope::OwnedArea, "reads a unit the owner's visibility update reports",
            "review:ProcessEvent", "c6200399c" },
        { SMART_EVENT_PASSENGER_BOARDED, AllowScope::Self, "raised when a passenger boards the owner",
            "review:ProcessEvent", "c6200399c" },
        { SMART_EVENT_PASSENGER_REMOVED, AllowScope::Self, "raised when a passenger leaves the owner",
            "review:ProcessEvent", "c6200399c" },
        { SMART_EVENT_CHARMED, AllowScope::Self, "raised when the owner is charmed or released",
            "review:ProcessEvent", "c6200399c" },
        { SMART_EVENT_SPELLHIT_TARGET, AllowScope::Self, "raised on the owner when its spell hits; reads spell info",
            "review:ProcessEvent", "c6200399c" },
        { SMART_EVENT_DAMAGED, AllowScope::Self, "reads the damage taken and the owner's health",
            "review:ProcessEvent", "c6200399c" },
        { SMART_EVENT_MOVEMENTINFORM, AllowScope::Self, "raised by the owner's movement", "review:ProcessEvent",
            "c6200399c" },
        { SMART_EVENT_AI_INIT, AllowScope::Self, "raised when the owner's AI starts", "review:ProcessEvent",
            "c6200399c" },
        { SMART_EVENT_DATA_SET, AllowScope::Self, "raised on the owner by SetData, which runs on the owner's task",
            "review:ProcessEvent", "c6200399c" },
        { SMART_EVENT_ESCORT_REACHED, AllowScope::Self, "raised by the owner's escort path", "review:ProcessEvent",
            "c6200399c" },
        { SMART_EVENT_TEXT_OVER, AllowScope::Self, "raised by the script's own text timer", "review:ProcessEvent",
            "c6200399c" },
        { SMART_EVENT_RECEIVE_HEAL, AllowScope::Self, "reads the heal the owner received", "review:ProcessEvent",
            "c6200399c" },
        { SMART_EVENT_JUST_SUMMONED, AllowScope::Self, "raised when the owner is summoned", "review:ProcessEvent",
            "c6200399c" },
        { SMART_EVENT_ESCORT_PAUSED, AllowScope::Self, "raised by the owner's escort path", "review:ProcessEvent",
            "c6200399c" },
        { SMART_EVENT_ESCORT_RESUMED, AllowScope::Self, "raised by the owner's escort path", "review:ProcessEvent",
            "c6200399c" },
        { SMART_EVENT_ESCORT_ENDED, AllowScope::Self, "raised by the owner's escort path", "review:ProcessEvent",
            "c6200399c" },
        { SMART_EVENT_TIMED_EVENT_TRIGGERED, AllowScope::Self, "raised by the script's own timed event",
            "review:ProcessEvent", "c6200399c" },
        { SMART_EVENT_UPDATE, AllowScope::Self, "owner timer", "review:ProcessEvent", "c6200399c" },
        { SMART_EVENT_LINK, AllowScope::Self, "runs the linked row's action", "review:ProcessEvent", "c6200399c" },
        { SMART_EVENT_GOSSIP_SELECT, AllowScope::Self, "raised on the owner by a player's gossip choice",
            "review:ProcessEvent", "c6200399c" },
        { SMART_EVENT_JUST_CREATED, AllowScope::Self, "raised when the owner is created", "review:ProcessEvent",
            "c6200399c" },
        { SMART_EVENT_GOSSIP_HELLO, AllowScope::Self, "raised on the owner by a player's gossip hello",
            "review:ProcessEvent", "c6200399c" },
        { SMART_EVENT_EVENT_PHASE_CHANGE, AllowScope::Self, "raised by the script's own phase change",
            "review:ProcessEvent", "c6200399c" },
        { SMART_EVENT_IS_BEHIND_TARGET, AllowScope::OwnedArea, "reads the victim's position and facing",
            "review:ProcessEvent; a victim is within the owner's visibility (CanCreatureAttack)", "c6200399c" },
        { SMART_EVENT_ACTION_DONE, AllowScope::Self, "raised on the owner by DoAction, which runs on the owner's task",
            "review:ProcessEvent", "c6200399c" },
        { SMART_EVENT_ON_SPELLCLICK, AllowScope::Self, "raised on the owner by a spell click", "review:ProcessEvent",
            "c6200399c" },
        { SMART_EVENT_FRIENDLY_HEALTH_PCT, AllowScope::OwnedArea,
            "searches friendly units within the row's radius or target type and reads their health",
            "review:ProcessEvent", "c6200399c" },
        { SMART_EVENT_DISTANCE_CREATURE, AllowScope::OwnedArea,
            "finds a creature by spawn id or within the row's distance and reads its position",
            "review:ProcessEvent; spawn id lookup holds the map's object store lock", "c6200399c" },
        { SMART_EVENT_COUNTER_SET, AllowScope::Self, "raised by the script's own counter", "review:ProcessEvent",
            "c6200399c" },
        { SMART_EVENT_SUMMONED_UNIT_DIES, AllowScope::Self, "raised on the owner when its summon dies",
            "review:ProcessEvent", "c6200399c" },
        { SMART_EVENT_NEAR_PLAYERS, AllowScope::OwnedArea, "counts players within the row's radius",
            "review:ProcessEvent", "c6200399c" },
        { SMART_EVENT_NEAR_UNIT, AllowScope::OwnedArea, "counts creatures or gameobjects within the row's range",
            "review:ProcessEvent", "c6200399c" },
        { SMART_EVENT_AREA_CASTING, AllowScope::OwnedArea, "reads the current spells of players on the threat list",
            "review:ProcessEvent; threat list units are within the owner's visibility (CanCreatureAttack)",
            "c6200399c" },
        { SMART_EVENT_AREA_RANGE, AllowScope::OwnedArea, "reads the distance to units on the threat list",
            "review:ProcessEvent; threat list units are within the owner's visibility (CanCreatureAttack)",
            "c6200399c" },
        { SMART_EVENT_WAYPOINT_REACHED, AllowScope::Self, "raised by the owner's waypoint movement",
            "review:ProcessEvent", "c6200399c" },
        { SMART_EVENT_WAYPOINT_ENDED, AllowScope::Self, "raised by the owner's waypoint movement",
            "review:ProcessEvent", "c6200399c" },
        { SMART_EVENT_IS_IN_MELEE_RANGE, AllowScope::OwnedArea, "reads the distance to the owner's victim",
            "review:ProcessEvent; a victim is within the owner's visibility (CanCreatureAttack)", "c6200399c" },

        // Never certified: raised by the game event manager, outside the map
        { SMART_EVENT_GAME_EVENT_START, AllowScope::World, "raised by a game event start",
            "review:GameEventMgr", MapThreading::UNCERTIFIED },
        { SMART_EVENT_GAME_EVENT_END, AllowScope::World, "raised by a game event end",
            "review:GameEventMgr", MapThreading::UNCERTIFIED },
    };

    // SmartAI target types used by rows of the certified actions on the continents. The scope is where the targets
    // can be; actions route their changes to targets through RunOnTarget whatever the target type.
    constexpr AllowEntry SmartTargetEntries[] =
    {
        { SMART_TARGET_NONE, AllowScope::Self, "no target", "review:GetTargets", "c6200399c" },
        { SMART_TARGET_SELF, AllowScope::Self, "the owner", "review:GetTargets", "c6200399c" },
        { SMART_TARGET_VICTIM, AllowScope::OwnedArea, "the owner's victim",
            "review:GetTargets; a victim is within the owner's visibility (CanCreatureAttack)", "c6200399c" },
        { SMART_TARGET_HOSTILE_SECOND_AGGRO, AllowScope::OwnedArea,
            "a threat list unit; an aura filter reads candidates' auras",
            "review:GetTargets; threat list units are within the owner's visibility (CanCreatureAttack)",
            "c6200399c" },
        { SMART_TARGET_HOSTILE_LAST_AGGRO, AllowScope::OwnedArea,
            "a threat list unit; an aura filter reads candidates' auras",
            "review:GetTargets; threat list units are within the owner's visibility (CanCreatureAttack)",
            "c6200399c" },
        { SMART_TARGET_HOSTILE_RANDOM, AllowScope::OwnedArea,
            "a threat list unit; an aura filter reads candidates' auras",
            "review:GetTargets; threat list units are within the owner's visibility (CanCreatureAttack)",
            "c6200399c" },
        { SMART_TARGET_HOSTILE_RANDOM_NOT_TOP, AllowScope::OwnedArea,
            "a threat list unit; an aura filter reads candidates' auras",
            "review:GetTargets; threat list units are within the owner's visibility (CanCreatureAttack)",
            "c6200399c" },
        { SMART_TARGET_ACTION_INVOKER, AllowScope::AnyDistance, "the invoker, looked up by GUID",
            "review:GetTargets", "c6200399c" },
        { SMART_TARGET_POSITION, AllowScope::Self, "a position from the row, no object", "review:GetTargets",
            "c6200399c" },
        { SMART_TARGET_CREATURE_RANGE, AllowScope::OwnedArea, "creatures within the row's distance",
            "review:GetWorldObjectsInDist", "c6200399c" },
        { SMART_TARGET_CREATURE_GUID, AllowScope::AnyDistance, "a creature by spawn id",
            "review:FindCreatureNear holds the map's object store lock", "c6200399c" },
        { SMART_TARGET_CREATURE_DISTANCE, AllowScope::OwnedArea, "creatures within the row's distance",
            "review:GetWorldObjectsInDist", "c6200399c" },
        { SMART_TARGET_STORED, AllowScope::AnyDistance, "objects stored earlier, looked up again by GUID",
            "review:ObjectGuidVector::GetObjectVector", "c6200399c" },
        { SMART_TARGET_GAMEOBJECT_RANGE, AllowScope::OwnedArea, "gameobjects within the row's distance",
            "review:GetWorldObjectsInDist", "c6200399c" },
        { SMART_TARGET_GAMEOBJECT_GUID, AllowScope::AnyDistance, "a gameobject by spawn id",
            "review:FindGameObjectNear holds the map's object store lock", "c6200399c" },
        { SMART_TARGET_GAMEOBJECT_DISTANCE, AllowScope::OwnedArea, "gameobjects within the row's distance",
            "review:GetWorldObjectsInDist", "c6200399c" },
        { SMART_TARGET_PLAYER_RANGE, AllowScope::OwnedArea, "players within the row's distance",
            "review:GetWorldObjectsInDist", "c6200399c" },
        { SMART_TARGET_PLAYER_DISTANCE, AllowScope::OwnedArea, "players within the row's distance",
            "review:GetWorldObjectsInDist", "c6200399c" },
        { SMART_TARGET_CLOSEST_CREATURE, AllowScope::OwnedArea, "the closest creature within the row's distance",
            "review:GetClosestCreatureWithEntry", "c6200399c" },
        { SMART_TARGET_CLOSEST_GAMEOBJECT, AllowScope::OwnedArea, "the closest gameobject within the row's distance",
            "review:GetClosestGameObjectWithEntry", "c6200399c" },
        { SMART_TARGET_CLOSEST_PLAYER, AllowScope::OwnedArea, "the closest player within the row's distance",
            "review:SelectNearestPlayer", "c6200399c" },
        { SMART_TARGET_OWNER_OR_SUMMONER, AllowScope::AnyDistance,
            "the owner's owner or summoner, looked up by GUID; reads its owner GUID field",
            "review:GetTargets", "c6200399c" },
        { SMART_TARGET_THREAT_LIST, AllowScope::OwnedArea, "the owner's threat list",
            "review:GetTargets; threat list units are within the owner's visibility (CanCreatureAttack)",
            "c6200399c" },
        { SMART_TARGET_CLOSEST_ENEMY, AllowScope::OwnedArea, "the closest enemy within the row's distance",
            "review:SelectNearestTarget", "c6200399c" },
        { SMART_TARGET_CLOSEST_FRIENDLY, AllowScope::OwnedArea, "the closest friendly unit within the row's distance",
            "review:DoFindClosestFriendlyInRange", "c6200399c" },
        { SMART_TARGET_VEHICLE_PASSENGER, AllowScope::OwnedArea, "a passenger of the owner, at the owner's position",
            "review:GetTargets reads the owner's own vehicle kit", "c6200399c" },
        { SMART_TARGET_PLAYER_WITH_AURA, AllowScope::OwnedArea,
            "players within the row's distance; reads their auras", "review:GetWorldObjectsInDist", "c6200399c" },
        { SMART_TARGET_RANDOM_POINT, AllowScope::Self, "a random position, no object", "review:GetTargets",
            "c6200399c" },
        { SMART_TARGET_SUMMONED_CREATURES, AllowScope::AnyDistance, "the owner's summons, looked up by GUID",
            "review:GetTargets", "c6200399c" },

        // Refused
        { SMART_TARGET_INVOKER_PARTY, AllowScope::AnyDistance,
            "refused: walks the invoker's group without the group lock and looks up members' pets",
            "review:GetTargets iterates Group members unlocked", MapThreading::UNCERTIFIED },
        { SMART_TARGET_ACTION_INVOKER_VEHICLE, AllowScope::AnyDistance,
            "refused: reads the vehicle kit of an invoker that can be outside the owned area",
            "review:GetTargets reads GetVehicle() of the invoker", MapThreading::UNCERTIFIED },
        { SMART_TARGET_INSTANCE_STORAGE, AllowScope::World, "instance data", "review:InstanceScript::GetCreature",
            MapThreading::UNCERTIFIED },
    };

    constexpr uint8 NOT_LISTED = 0xFF;

    constexpr bool IsCertifiedEntry(AllowEntry const& entry)
    {
        return entry.scope != AllowScope::World && std::string_view(entry.certifiedAt) != MapThreading::UNCERTIFIED;
    }

    // "Suite.Name", "review:<reason>" or "stress:<commit>:<summary>", each part non-empty
    constexpr bool IsValidEvidence(std::string_view evidence)
    {
        if (evidence.starts_with("review:"))
            return evidence.size() > 7;

        if (evidence.starts_with("stress:"))
        {
            std::string_view const rest = evidence.substr(7);
            std::size_t const colon = rest.find(':');
            return colon != 0 && colon != std::string_view::npos && colon + 1 < rest.size();
        }

        std::size_t const dot = evidence.find('.');
        return evidence.find(':') == std::string_view::npos && dot != 0 && dot != std::string_view::npos &&
            dot + 1 < evidence.size();
    }

    // Every value inside the enum and listed once, every text present, World never certified
    template <std::size_t Count>
    constexpr bool IsValidTable(AllowEntry const (&entries)[Count], uint32 end)
    {
        for (std::size_t i = 0; i < Count; ++i)
        {
            AllowEntry const& entry = entries[i];
            if (entry.value >= end)
                return false;

            if (!entry.reason || !*entry.reason || !entry.evidence || !IsValidEvidence(entry.evidence) ||
                !entry.certifiedAt || !*entry.certifiedAt)
                return false;

            for (std::size_t j = 0; j < i; ++j)
                if (entries[j].value == entry.value)
                    return false;
        }

        return true;
    }

    // Position of each enum value in its table, NOT_LISTED when absent; built at compile time
    template <std::size_t Size, std::size_t Count>
    constexpr std::array<uint8, Size> BuildIndex(AllowEntry const (&entries)[Count])
    {
        static_assert(Count < NOT_LISTED, "allowlist table too long for a uint8 index");

        std::array<uint8, Size> index{};
        for (uint8& slot : index)
            slot = NOT_LISTED;

        for (std::size_t i = 0; i < Count; ++i)
            index[entries[i].value] = static_cast<uint8>(i);

        return index;
    }

    template <std::size_t Size, std::size_t Count>
    constexpr std::array<bool, Size> BuildCertified(AllowEntry const (&entries)[Count])
    {
        std::array<bool, Size> certified{};
        for (std::size_t i = 0; i < Count; ++i)
            certified[entries[i].value] = IsCertifiedEntry(entries[i]);

        return certified;
    }

    static_assert(IsValidTable(SmartActionEntries, SMART_ACTION_AC_END),
        "SmartAI action allowlist: a value outside SMART_ACTION, a duplicate, or a missing reason/evidence/commit");
    static_assert(IsValidTable(SmartEventEntries, SMART_EVENT_AC_END),
        "SmartAI event allowlist: a value outside SMART_EVENT, a duplicate, or a missing reason/evidence/commit");
    static_assert(IsValidTable(SmartTargetEntries, SMART_TARGET_AC_END),
        "SmartAI target allowlist: a value outside SMARTAI_TARGETS, a duplicate, or a missing reason/evidence/commit");

    // The lookup arrays span each whole enum, up to its end marker
    constexpr std::array<uint8, SMART_ACTION_AC_END> SmartActionIndex =
        BuildIndex<SMART_ACTION_AC_END>(SmartActionEntries);
    constexpr std::array<uint8, SMART_EVENT_AC_END> SmartEventIndex =
        BuildIndex<SMART_EVENT_AC_END>(SmartEventEntries);
    constexpr std::array<uint8, SMART_TARGET_AC_END> SmartTargetIndex =
        BuildIndex<SMART_TARGET_AC_END>(SmartTargetEntries);

    constexpr std::array<bool, SMART_ACTION_AC_END> SmartActionCertified =
        BuildCertified<SMART_ACTION_AC_END>(SmartActionEntries);
    constexpr std::array<bool, SMART_EVENT_AC_END> SmartEventCertified =
        BuildCertified<SMART_EVENT_AC_END>(SmartEventEntries);
    constexpr std::array<bool, SMART_TARGET_AC_END> SmartTargetCertified =
        BuildCertified<SMART_TARGET_AC_END>(SmartTargetEntries);

    static_assert(SmartActionIndex.size() == SMART_ACTION_AC_END && SmartEventIndex.size() == SMART_EVENT_AC_END &&
        SmartTargetIndex.size() == SMART_TARGET_AC_END, "lookup arrays must cover each enum up to its end marker");

    // Spot checks that the index points back at the right rows
    static_assert(SmartActionCertified[SMART_ACTION_CAST] && !SmartActionCertified[SMART_ACTION_SUMMON_CREATURE] &&
        !SmartActionCertified[SMART_ACTION_NONE], "SmartAI action allowlist index is wrong");
    static_assert(SmartEventCertified[SMART_EVENT_UPDATE_IC] && !SmartEventCertified[SMART_EVENT_GAME_EVENT_START],
        "SmartAI event allowlist index is wrong");
    static_assert(SmartTargetCertified[SMART_TARGET_SELF] && !SmartTargetCertified[SMART_TARGET_INVOKER_PARTY],
        "SmartAI target allowlist index is wrong");

    template <std::size_t Size, std::size_t Count>
    AllowEntry const* Find(AllowEntry const (&entries)[Count], std::array<uint8, Size> const& index, uint32 value)
    {
        if (value >= Size || index[value] == NOT_LISTED)
            return nullptr;

        return &entries[index[value]];
    }

    template <std::size_t Size>
    bool IsCertified(std::array<bool, Size> const& certified, uint32 value)
    {
        return value < Size && certified[value];
    }
}

MapThreading::AllowEntry const* MapThreading::FindSmartAction(SMART_ACTION action)
{
    return Find(SmartActionEntries, SmartActionIndex, static_cast<uint32>(action));
}

MapThreading::AllowEntry const* MapThreading::FindSmartEvent(SMART_EVENT event)
{
    return Find(SmartEventEntries, SmartEventIndex, static_cast<uint32>(event));
}

MapThreading::AllowEntry const* MapThreading::FindSmartTarget(SMARTAI_TARGETS target)
{
    return Find(SmartTargetEntries, SmartTargetIndex, static_cast<uint32>(target));
}

bool MapThreading::IsSmartActionCertified(SMART_ACTION action)
{
    return IsCertified(SmartActionCertified, static_cast<uint32>(action));
}

bool MapThreading::IsSmartEventCertified(SMART_EVENT event)
{
    return IsCertified(SmartEventCertified, static_cast<uint32>(event));
}

bool MapThreading::IsSmartTargetCertified(SMARTAI_TARGETS target)
{
    return IsCertified(SmartTargetCertified, static_cast<uint32>(target));
}

MapThreading::AllowTable MapThreading::GetSmartActionTable()
{
    return { SmartActionEntries, std::size(SmartActionEntries) };
}

MapThreading::AllowTable MapThreading::GetSmartEventTable()
{
    return { SmartEventEntries, std::size(SmartEventEntries) };
}

MapThreading::AllowTable MapThreading::GetSmartTargetTable()
{
    return { SmartTargetEntries, std::size(SmartTargetEntries) };
}
