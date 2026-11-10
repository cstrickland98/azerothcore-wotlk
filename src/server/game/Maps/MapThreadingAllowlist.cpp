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
#include "AllCreatureScript.h"
#include "AllMapScript.h"
#include "AllSpellScript.h"
#include "Creature.h"
#include "GameObject.h"
#include "MapThreading.h"
#include "ObjectMgr.h"
#include "PlayerScript.h"
#include "SmartAI.h"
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

namespace
{
    using MapThreading::HookEntry;
    using MapThreading::HookPass;
    using MapThreading::ScriptAllowEntry;
    using MapThreading::ScriptHookKind;

    // Where a group of hooks fires, shared by the table rows below
    struct HookWhy
    {
        HookPass pass;
        char const* reason;
        char const* evidence;
        char const* classifiedAt;
    };

    // One row per enumerator: the value, its name for reports, and where it fires
#define HOOK(value, why) { value, #value, why.pass, why.reason, why.evidence, why.classifiedAt }

    constexpr HookWhy CreatureUpdate { HookPass::ColourPass,
        "fires at the end of each creature's update, in the grid task that owns it",
        "review:Creature::Update calls ScriptMgr::OnCreatureUpdate", "86149f855" };
    constexpr HookWhy CreatureSpawn { HookPass::ColourPass,
        "fires when a creature spawns, respawns, is summoned or changes entry, from grid loads and grid tasks",
        "review:Creature::SelectLevel from Create, Respawn and UpdateEntry", "86149f855" };
    constexpr HookWhy CreatureWorld { HookPass::ColourPass,
        "fires when a creature enters or leaves the world: grid loads, summons and despawns in grid tasks",
        "review:Creature::AddToWorld and Creature::RemoveFromWorld", "86149f855" };
    constexpr HookWhy CreatureSave { HookPass::WorldThread,
        "fires when a creature spawn is saved, which only GM commands do, on the world thread",
        "review:Creature::SaveToDB is called from cs_npc only; CMSG_MESSAGECHAT is PROCESS_THREADUNSAFE", "86149f855" };
    constexpr HookWhy CreatureInteract { HookPass::ColourPass,
        "fires when a player talks to a creature or takes a quest from it; bot AI does this in its own update",
        "review:PlayerQuest::AddQuestAndCheckCompletion and the gossip handlers, which bot AI calls", "86149f855" };
    constexpr HookWhy CreatureMakeAI { HookPass::ColourPass,
        "fires when a creature's AI is made: spawns, summons, charm and possess changes in grid tasks",
        "review:CreatureAISelector calls ScriptMgr::GetCreatureAI", "86149f855" };
    constexpr HookWhy CreatureNoCoreCaller { HookPass::ColourPass,
        "no core code raises it; a module may raise it from a creature's update",
        "review:ScriptMgr::OnFfaPvpStateUpdate(Creature*) has no caller in core", "86149f855" };

    constexpr HookEntry AllCreatureHookEntries[] =
    {
        HOOK(ALLCREATUREHOOK_ON_ALL_CREATURE_UPDATE, CreatureUpdate),
        HOOK(ALLCREATUREHOOK_ON_BEFORE_CREATURE_SELECT_LEVEL, CreatureSpawn),
        HOOK(ALLCREATUREHOOK_ON_CREATURE_SELECT_LEVEL, CreatureSpawn),
        HOOK(ALLCREATUREHOOK_ON_CREATURE_ADD_WORLD, CreatureWorld),
        HOOK(ALLCREATUREHOOK_ON_CREATURE_REMOVE_WORLD, CreatureWorld),
        HOOK(ALLCREATUREHOOK_ON_CREATURE_SAVE_TO_DB, CreatureSave),
        HOOK(ALLCREATUREHOOK_CAN_CREATURE_GOSSIP_HELLO, CreatureInteract),
        HOOK(ALLCREATUREHOOK_CAN_CREATURE_GOSSIP_SELECT, CreatureInteract),
        HOOK(ALLCREATUREHOOK_CAN_CREATURE_GOSSIP_SELECT_CODE, CreatureInteract),
        HOOK(ALLCREATUREHOOK_CAN_CREATURE_QUEST_ACCEPT, CreatureInteract),
        HOOK(ALLCREATUREHOOK_CAN_CREATURE_QUEST_REWARD, CreatureInteract),
        HOOK(ALLCREATUREHOOK_GET_CREATURE_AI, CreatureMakeAI),
        HOOK(ALLCREATUREHOOK_ON_FFA_PVP_STATE_UPDATE, CreatureNoCoreCaller),
    };

    constexpr HookWhy SpellCode { HookPass::ColourPass,
        "fires from spell casting, spell effects or aura application, which run in grid tasks",
        "review:Spell and Aura code run in the grid task of their caster or target", "86149f855" };

    constexpr HookEntry AllSpellHookEntries[] =
    {
        HOOK(ALLSPELLHOOK_ON_CALC_MAX_DURATION, SpellCode),
        HOOK(ALLSPELLHOOK_ON_SPELL_CHECK_CAST, SpellCode),
        HOOK(ALLSPELLHOOK_CAN_PREPARE, SpellCode),
        HOOK(ALLSPELLHOOK_CAN_SCALING_EVERYTHING, SpellCode),
        HOOK(ALLSPELLHOOK_CAN_SELECT_SPEC_TALENT, SpellCode),
        HOOK(ALLSPELLHOOK_ON_SCALE_AURA_UNIT_ADD, SpellCode),
        HOOK(ALLSPELLHOOK_ON_REMOVE_AURA_SCALE_TARGETS, SpellCode),
        HOOK(ALLSPELLHOOK_ON_BEFORE_AURA_RANK_FOR_LEVEL, SpellCode),
        HOOK(ALLSPELLHOOK_ON_DUMMY_EFFECT_GAMEOBJECT, SpellCode),
        HOOK(ALLSPELLHOOK_ON_DUMMY_EFFECT_CREATURE, SpellCode),
        HOOK(ALLSPELLHOOK_ON_DUMMY_EFFECT_ITEM, SpellCode),
        HOOK(ALLSPELLHOOK_ON_CAST_CANCEL, SpellCode),
        HOOK(ALLSPELLHOOK_ON_CAST, SpellCode),
        HOOK(ALLSPELLHOOK_ON_PREPARE, SpellCode),
        HOOK(ALLSPELLHOOK_ON_IS_AURA_EXCLUSIVE_BY_SPECIFIC_WITH, SpellCode),
    };

    constexpr HookWhy MapEnter { HookPass::ColourPass,
        "fires when a player is added to a map, at login or far-teleport arrival; bot AI acknowledges its own far "
            "teleports, not shown to stay outside colour passes",
        "review:Map::AddPlayerToMap from HandleMoveWorldportAck, which PlayerbotAI::HandleTeleportAck calls",
        "86149f855" };
    constexpr HookWhy MapLeave { HookPass::Serial,
        "fires when a player leaves a map; far teleports and logouts asked for in a colour pass are carried out on "
            "the world thread",
        "review:Map::RemovePlayerFromMap; MapMgr carries out recorded exits after the tick-end work", "86149f855" };
    constexpr HookWhy MapInstanceCreate { HookPass::Serial,
        "fires when an instance map makes its instance script; instance maps never run colour passes",
        "review:InstanceMap::CreateInstanceData", "86149f855" };
    constexpr HookWhy MapInstanceDestroy { HookPass::Serial,
        "fires when an instance is unloaded, on the world thread at the end of the tick",
        "review:MapInstanced::DestroyInstance runs from the world thread's tick-end work", "86149f855" };
    constexpr HookWhy MapCreate { HookPass::ColourPass,
        "fires when a map is made; code in grid tasks can make a base map on demand (transports, spawn data)",
        "review:MapMgr::CreateBaseMap callers in Transport.cpp and ObjectMgr.cpp", "86149f855" };
    constexpr HookWhy MapDestroy { HookPass::Serial,
        "fires when a map is destroyed: at shutdown, or for an instance on the world thread at the end of the tick",
        "review:Map::~Map from MapMgr::UnloadAll and MapInstanced::DestroyInstance", "86149f855" };
    constexpr HookWhy MapUpdate { HookPass::Serial,
        "fires once per map update, after the colour passes",
        "review:Map::UpdateParallel calls ScriptMgr::OnMapUpdate in its serial end", "86149f855" };
    constexpr HookWhy MapObjectUpdates { HookPass::Serial,
        "fires while the map sends object updates, after the colour passes",
        "review:Map::SendObjectUpdates runs in Map::UpdateParallel's serial end", "86149f855" };

    constexpr HookEntry AllMapHookEntries[] =
    {
        HOOK(ALLMAPHOOK_ON_PLAYER_ENTER_ALL, MapEnter),
        HOOK(ALLMAPHOOK_ON_PLAYER_LEAVE_ALL, MapLeave),
        HOOK(ALLMAPHOOK_ON_BEFORE_CREATE_INSTANCE_SCRIPT, MapInstanceCreate),
        HOOK(ALLMAPHOOK_ON_DESTROY_INSTANCE, MapInstanceDestroy),
        HOOK(ALLMAPHOOK_ON_CREATE_MAP, MapCreate),
        HOOK(ALLMAPHOOK_ON_DESTROY_MAP, MapDestroy),
        HOOK(ALLMAPHOOK_ON_MAP_UPDATE, MapUpdate),
        HOOK(ALLMAPHOOK_CAN_SEND_OBJECT_UPDATES_TO_PLAYER, MapObjectUpdates),
    };

    constexpr HookWhy ItemCode { HookPass::ColourPass,
        "fires from item use, item quests, item gossip and item expiry; expiry runs in the player's update",
        "review:Player::UpdateItemDuration from Player::Update; item use from the spell code", "86149f855" };

    constexpr char const* AllItemHooksName = "every AllItemScript hook";

    constexpr HookEntry AllItemHookEntries[] =
    {
        { MapThreading::ALL_ITEM_SCRIPT_HOOKS, AllItemHooksName, ItemCode.pass, ItemCode.reason, ItemCode.evidence,
            ItemCode.classifiedAt },
    };

    constexpr HookWhy PlayerCombat { HookPass::ColourPass,
        "fires from combat, kills, kill rewards, spells, auras or stats, which run in grid tasks",
        "review:Unit, Spell, Aura and KillRewarder code run in grid tasks", "86149f855" };
    constexpr HookWhy PlayerUpdate { HookPass::ColourPass,
        "fires from the player's own update or its visibility update, in the grid task that owns it",
        "review:Player::Update and its timers run in the player's grid task", "86149f855" };
    constexpr HookWhy PlayerState { HookPass::ColourPass,
        "fires from player changes (items, quests, talents, skills, money, reputation) that combat or bot AI make",
        "review:bot AI changes its player from OnPlayerAfterUpdate, in the player's grid task", "86149f855" };
    constexpr HookWhy PlayerOpcode { HookPass::ColourPass,
        "fires from an opcode handler; bot AI calls or queues handlers from its own update",
        "review:bot AI runs session handlers in its grid task; not shown to stay outside colour passes", "86149f855" };
    constexpr HookWhy PlayerEnterMap { HookPass::ColourPass,
        "fires when a player is added to a map, at login or far-teleport arrival; bot AI acknowledges its own far "
            "teleports, not shown to stay outside colour passes",
        "review:Player::SendInitialPacketsBeforeAddToMap and ScriptMgr::OnPlayerEnterMap from HandleMoveWorldportAck",
        "86149f855" };
    constexpr HookWhy PlayerLogin { HookPass::WorldThread,
        "fires while a player logs in, before it is on a map: the world's session update or a bot holder",
        "review:HandlePlayerLogin runs from CMSG_PLAYER_LOGIN, PROCESS_THREADUNSAFE, or a bot login callback",
        "86149f855" };
    constexpr HookWhy PlayerLogout { HookPass::WorldThread,
        "fires while a player logs out, which runs on the world thread",
        "review:WorldSession::LogoutPlayer runs in the world's session update; checked builds assert it", "86149f855" };
    constexpr HookWhy PlayerCharacter { HookPass::WorldThread,
        "fires on character creation or deletion, from the character screen on the world thread",
        "review:CharacterHandler create and delete handlers are PROCESS_THREADUNSAFE", "86149f855" };
    constexpr HookWhy NoCoreCaller { HookPass::ColourPass,
        "no core code raises it; a module may raise it from a map update",
        "review:its ScriptMgr function has no caller in core", "86149f855" };
    constexpr HookWhy NoDispatch { HookPass::WorldThread,
        "nothing raises it: no ScriptMgr function dispatches this hook",
        "review:no CALL_ENABLED_HOOKS for it in PlayerScript.cpp", "86149f855" };

    constexpr HookEntry PlayerHookEntries[] =
    {
        HOOK(PLAYERHOOK_ON_PLAYER_JUST_DIED, PlayerCombat),
        HOOK(PLAYERHOOK_ON_CALCULATE_TALENTS_POINTS, PlayerState),
        HOOK(PLAYERHOOK_ON_PLAYER_RELEASED_GHOST, PlayerOpcode),
        HOOK(PLAYERHOOK_ON_SEND_INITIAL_PACKETS_BEFORE_ADD_TO_MAP, PlayerEnterMap),
        HOOK(PLAYERHOOK_ON_BATTLEGROUND_DESERTION, PlayerOpcode),
        HOOK(PLAYERHOOK_ON_PLAYER_COMPLETE_QUEST, PlayerState),
        HOOK(PLAYERHOOK_ON_PVP_KILL, PlayerCombat),
        HOOK(PLAYERHOOK_ON_PLAYER_PVP_FLAG_CHANGE, PlayerUpdate),
        HOOK(PLAYERHOOK_ON_CREATURE_KILL, PlayerCombat),
        HOOK(PLAYERHOOK_ON_CREATURE_KILLED_BY_PET, PlayerCombat),
        HOOK(PLAYERHOOK_ON_PLAYER_KILLED_BY_CREATURE, PlayerCombat),
        HOOK(PLAYERHOOK_ON_CREATURE_KILL_CREDIT, PlayerCombat),
        HOOK(PLAYERHOOK_ON_LEVEL_CHANGED, PlayerState),
        HOOK(PLAYERHOOK_ON_FREE_TALENT_POINTS_CHANGED, PlayerState),
        HOOK(PLAYERHOOK_ON_TALENTS_RESET, PlayerState),
        HOOK(PLAYERHOOK_CAN_LEARN_TALENT, PlayerState),
        HOOK(PLAYERHOOK_ON_AFTER_SPEC_SLOT_CHANGED, PlayerState),
        HOOK(PLAYERHOOK_ON_BEFORE_UPDATE, PlayerUpdate),
        HOOK(PLAYERHOOK_ON_UPDATE, PlayerUpdate),
        HOOK(PLAYERHOOK_ON_AFTER_UPDATE, PlayerUpdate),
        HOOK(PLAYERHOOK_ON_MONEY_CHANGED, PlayerState),
        HOOK(PLAYERHOOK_ON_BEFORE_LOOT_MONEY, PlayerOpcode),
        HOOK(PLAYERHOOK_ON_BEFORE_SEND_LOOT, PlayerState),
        HOOK(PLAYERHOOK_ON_GIVE_EXP, PlayerCombat),
        HOOK(PLAYERHOOK_ON_REPUTATION_CHANGE, PlayerState),
        HOOK(PLAYERHOOK_ON_REPUTATION_RANK_CHANGE, PlayerState),
        HOOK(PLAYERHOOK_ON_LEARN_SPELL, PlayerState),
        HOOK(PLAYERHOOK_ON_FORGOT_SPELL, PlayerState),
        HOOK(PLAYERHOOK_ON_DUEL_REQUEST, PlayerCombat),
        HOOK(PLAYERHOOK_ON_DUEL_START, PlayerUpdate),
        HOOK(PLAYERHOOK_ON_DUEL_END, PlayerCombat),
        HOOK(PLAYERHOOK_ON_BEFORE_SEND_CHAT_MESSAGE, PlayerOpcode),
        HOOK(PLAYERHOOK_CAN_SPEAK_UNLEARNED_LANGUAGE, PlayerOpcode),
        HOOK(PLAYERHOOK_ON_EMOTE, PlayerOpcode),
        HOOK(PLAYERHOOK_ON_TEXT_EMOTE, PlayerOpcode),
        HOOK(PLAYERHOOK_ON_SPELL_CAST, PlayerCombat),
        HOOK(PLAYERHOOK_ON_LOAD_FROM_DB, PlayerLogin),
        HOOK(PLAYERHOOK_ON_LOGIN, PlayerLogin),
        HOOK(PLAYERHOOK_ON_BEFORE_LOGOUT, PlayerLogout),
        HOOK(PLAYERHOOK_ON_LOGOUT, PlayerLogout),
        HOOK(PLAYERHOOK_CAN_MARK_ACCOUNT_OFFLINE, PlayerLogout),
        HOOK(PLAYERHOOK_ON_CREATE, PlayerCharacter),
        HOOK(PLAYERHOOK_ON_DELETE, PlayerCharacter),
        HOOK(PLAYERHOOK_ON_FAILED_DELETE, PlayerCharacter),
        HOOK(PLAYERHOOK_ON_SAVE, PlayerUpdate),
        HOOK(PLAYERHOOK_ON_BIND_TO_INSTANCE, PlayerState),
        HOOK(PLAYERHOOK_ON_UPDATE_ZONE, PlayerUpdate),
        HOOK(PLAYERHOOK_ON_UPDATE_AREA, PlayerUpdate),
        HOOK(PLAYERHOOK_ON_MAP_CHANGED, PlayerEnterMap),
        HOOK(PLAYERHOOK_ON_BEFORE_TELEPORT, PlayerState),
        HOOK(PLAYERHOOK_ON_UPDATE_FACTION, PlayerState),
        HOOK(PLAYERHOOK_ON_ADD_TO_BATTLEGROUND, NoCoreCaller),
        HOOK(PLAYERHOOK_ON_QUEUE_RANDOM_DUNGEON, PlayerOpcode),
        HOOK(PLAYERHOOK_ON_REMOVE_FROM_BATTLEGROUND, NoCoreCaller),
        HOOK(PLAYERHOOK_ON_ACHI_COMPLETE, PlayerState),
        HOOK(PLAYERHOOK_ON_BEFORE_ACHI_COMPLETE, PlayerState),
        HOOK(PLAYERHOOK_ON_CRITERIA_PROGRESS, PlayerState),
        HOOK(PLAYERHOOK_ON_BEFORE_CRITERIA_PROGRESS, PlayerState),
        HOOK(PLAYERHOOK_ON_ACHI_SAVE, PlayerUpdate),
        HOOK(PLAYERHOOK_ON_CRITERIA_SAVE, PlayerUpdate),
        HOOK(PLAYERHOOK_ON_GOSSIP_SELECT, PlayerOpcode),
        HOOK(PLAYERHOOK_ON_GOSSIP_SELECT_CODE, PlayerOpcode),
        HOOK(PLAYERHOOK_ON_BEING_CHARMED, PlayerCombat),
        HOOK(PLAYERHOOK_ON_AFTER_SET_VISIBLE_ITEM_SLOT, PlayerState),
        HOOK(PLAYERHOOK_ON_AFTER_MOVE_ITEM_FROM_INVENTORY, PlayerState),
        HOOK(PLAYERHOOK_ON_AFTER_MOVE_ITEM_TO_INVENTORY, PlayerState),
        HOOK(PLAYERHOOK_ON_EQUIP, PlayerState),
        HOOK(PLAYERHOOK_ON_UNEQUIP_ITEM, PlayerState),
        HOOK(PLAYERHOOK_ON_PLAYER_JOIN_BG, PlayerOpcode),
        HOOK(PLAYERHOOK_ON_PLAYER_JOIN_ARENA, PlayerOpcode),
        HOOK(PLAYERHOOK_GET_CUSTOM_GET_ARENA_TEAM_ID, NoDispatch),
        HOOK(PLAYERHOOK_GET_CUSTOM_ARENA_PERSONAL_RATING, NoDispatch),
        HOOK(PLAYERHOOK_ON_GET_MAX_PERSONAL_ARENA_RATING_REQUIREMENT, PlayerState),
        HOOK(PLAYERHOOK_ON_LOOT_ITEM, PlayerState),
        HOOK(PLAYERHOOK_ON_BEFORE_FILL_QUEST_LOOT_ITEM, PlayerCombat),
        HOOK(PLAYERHOOK_ON_STORE_NEW_ITEM, PlayerState),
        HOOK(PLAYERHOOK_ON_CREATE_ITEM, PlayerCombat),
        HOOK(PLAYERHOOK_ON_QUEST_REWARD_ITEM, PlayerState),
        HOOK(PLAYERHOOK_CAN_PLACE_AUCTION_BID, PlayerOpcode),
        HOOK(PLAYERHOOK_ON_GROUP_ROLL_REWARD_ITEM, PlayerState),
        HOOK(PLAYERHOOK_ON_BEFORE_OPEN_ITEM, PlayerOpcode),
        HOOK(PLAYERHOOK_ON_BEFORE_QUEST_COMPLETE, PlayerState),
        HOOK(PLAYERHOOK_ON_QUEST_COMPUTE_EXP, PlayerState),
        HOOK(PLAYERHOOK_ON_BEFORE_DURABILITY_REPAIR, PlayerOpcode),
        HOOK(PLAYERHOOK_ON_BEFORE_BUY_ITEM_FROM_VENDOR, PlayerState),
        HOOK(PLAYERHOOK_ON_BEFORE_STORE_OR_EQUIP_NEW_ITEM, PlayerState),
        HOOK(PLAYERHOOK_ON_AFTER_STORE_OR_EQUIP_NEW_ITEM, PlayerState),
        HOOK(PLAYERHOOK_ON_AFTER_UPDATE_MAX_POWER, PlayerCombat),
        HOOK(PLAYERHOOK_ON_AFTER_UPDATE_MAX_HEALTH, PlayerCombat),
        HOOK(PLAYERHOOK_ON_BEFORE_UPDATE_ATTACK_POWER_AND_DAMAGE, PlayerCombat),
        HOOK(PLAYERHOOK_ON_AFTER_UPDATE_ATTACK_POWER_AND_DAMAGE, PlayerCombat),
        HOOK(PLAYERHOOK_ON_BEFORE_INIT_TALENT_FOR_LEVEL, NoCoreCaller),
        HOOK(PLAYERHOOK_ON_FIRST_LOGIN, PlayerLogin),
        HOOK(PLAYERHOOK_ON_SET_MAX_LEVEL, PlayerState),
        HOOK(PLAYERHOOK_CAN_JOIN_IN_BATTLEGROUND_QUEUE, PlayerOpcode),
        HOOK(PLAYERHOOK_SHOULD_BE_REWARDED_WITH_MONEY_INSTEAD_OF_EXP, PlayerState),
        HOOK(PLAYERHOOK_ON_BEFORE_TEMP_SUMMON_INIT_STATS, PlayerCombat),
        HOOK(PLAYERHOOK_ON_BEFORE_GUARDIAN_INIT_STATS_FOR_LEVEL, PlayerCombat),
        HOOK(PLAYERHOOK_ON_AFTER_GUARDIAN_INIT_STATS_FOR_LEVEL, PlayerCombat),
        HOOK(PLAYERHOOK_ON_BEFORE_LOAD_PET_FROM_DB, PlayerCombat),
        HOOK(PLAYERHOOK_CAN_JOIN_IN_ARENA_QUEUE, PlayerOpcode),
        HOOK(PLAYERHOOK_CAN_BATTLEFIELD_PORT, PlayerOpcode),
        HOOK(PLAYERHOOK_CAN_GROUP_INVITE, PlayerOpcode),
        HOOK(PLAYERHOOK_CAN_GROUP_ACCEPT, PlayerOpcode),
        HOOK(PLAYERHOOK_CAN_SELL_ITEM, PlayerOpcode),
        HOOK(PLAYERHOOK_CAN_SEND_MAIL, PlayerOpcode),
        HOOK(PLAYERHOOK_PETITION_BUY, PlayerOpcode),
        HOOK(PLAYERHOOK_PETITION_SHOW_LIST, PlayerOpcode),
        HOOK(PLAYERHOOK_ON_BEFORE_PETITION_SIGN, PlayerOpcode),
        HOOK(PLAYERHOOK_ON_REWARD_KILL_REWARDER, PlayerCombat),
        HOOK(PLAYERHOOK_CAN_GIVE_MAIL_REWARD_AT_GIVE_LEVEL, PlayerState),
        HOOK(PLAYERHOOK_ON_DELETE_FROM_DB, PlayerCharacter),
        HOOK(PLAYERHOOK_CAN_REPOP_AT_GRAVEYARD, PlayerState),
        HOOK(PLAYERHOOK_ON_PLAYER_IS_CLASS, PlayerState),
        HOOK(PLAYERHOOK_ON_GET_MAX_SKILL_VALUE, PlayerState),
        HOOK(PLAYERHOOK_ON_PLAYER_HAS_ACTIVE_POWER_TYPE, PlayerCombat),
        HOOK(PLAYERHOOK_ON_UPDATE_GATHERING_SKILL, PlayerCombat),
        HOOK(PLAYERHOOK_ON_UPDATE_CRAFTING_SKILL, PlayerCombat),
        HOOK(PLAYERHOOK_ON_UPDATE_FISHING_SKILL, PlayerCombat),
        HOOK(PLAYERHOOK_CAN_AREA_EXPLORE_AND_OUTDOOR, PlayerUpdate),
        HOOK(PLAYERHOOK_ON_VICTIM_REWARD_BEFORE, PlayerCombat),
        HOOK(PLAYERHOOK_ON_VICTIM_REWARD_AFTER, PlayerCombat),
        HOOK(PLAYERHOOK_ON_CUSTOM_SCALING_STAT_VALUE_BEFORE, PlayerState),
        HOOK(PLAYERHOOK_ON_CUSTOM_SCALING_STAT_VALUE, PlayerState),
        HOOK(PLAYERHOOK_ON_APPLY_ITEM_MODS_BEFORE, PlayerState),
        HOOK(PLAYERHOOK_ON_APPLY_ENCHANTMENT_ITEM_MODS_BEFORE, PlayerState),
        HOOK(PLAYERHOOK_ON_APPLY_WEAPON_DAMAGE, PlayerState),
        HOOK(PLAYERHOOK_CAN_ARMOR_DAMAGE_MODIFIER, PlayerState),
        HOOK(PLAYERHOOK_ON_GET_FERAL_AP_BONUS, PlayerState),
        HOOK(PLAYERHOOK_CAN_APPLY_WEAPON_DEPENDENT_AURA_DAMAGE_MOD, NoCoreCaller),
        HOOK(PLAYERHOOK_CAN_APPLY_EQUIP_SPELL, PlayerState),
        HOOK(PLAYERHOOK_CAN_APPLY_EQUIP_SPELLS_ITEM_SET, PlayerState),
        HOOK(PLAYERHOOK_CAN_CAST_ITEM_COMBAT_SPELL, PlayerCombat),
        HOOK(PLAYERHOOK_CAN_CAST_ITEM_USE_SPELL, PlayerCombat),
        HOOK(PLAYERHOOK_ON_APPLY_AMMO_BONUSES, PlayerState),
        HOOK(PLAYERHOOK_CAN_EQUIP_ITEM, PlayerState),
        HOOK(PLAYERHOOK_CAN_UNEQUIP_ITEM, PlayerState),
        HOOK(PLAYERHOOK_CAN_USE_ITEM, PlayerState),
        HOOK(PLAYERHOOK_CAN_SAVE_EQUIP_NEW_ITEM, PlayerState),
        HOOK(PLAYERHOOK_CAN_APPLY_ENCHANTMENT, PlayerState),
        HOOK(PLAYERHOOK_PASSED_QUEST_KILLED_MONSTER_CREDIT, PlayerCombat),
        HOOK(PLAYERHOOK_CHECK_ITEM_IN_SLOT_AT_LOAD_INVENTORY, PlayerLogin),
        HOOK(PLAYERHOOK_NOT_AVOID_SATISFY, PlayerState),
        HOOK(PLAYERHOOK_NOT_VISIBLE_GLOBALLY_FOR, PlayerState),
        HOOK(PLAYERHOOK_ON_GET_ARENA_PERSONAL_RATING, PlayerState),
        HOOK(PLAYERHOOK_ON_GET_ARENA_TEAM_ID, PlayerState),
        HOOK(PLAYERHOOK_ON_IS_FFA_PVP, PlayerCombat),
        HOOK(PLAYERHOOK_ON_FFA_PVP_STATE_UPDATE, PlayerUpdate),
        HOOK(PLAYERHOOK_ON_IS_PVP, PlayerCombat),
        HOOK(PLAYERHOOK_ON_GET_MAX_SKILL_VALUE_FOR_LEVEL, PlayerState),
        HOOK(PLAYERHOOK_NOT_SET_ARENA_TEAM_INFO_FIELD, PlayerState),
        HOOK(PLAYERHOOK_CAN_JOIN_LFG, PlayerOpcode),
        HOOK(PLAYERHOOK_CAN_ENTER_MAP, PlayerState),
        HOOK(PLAYERHOOK_CAN_INIT_TRADE, PlayerOpcode),
        HOOK(PLAYERHOOK_CAN_SET_TRADE_ITEM, PlayerOpcode),
        HOOK(PLAYERHOOK_ON_SET_SERVER_SIDE_VISIBILITY, PlayerState),
        HOOK(PLAYERHOOK_ON_SET_SERVER_SIDE_VISIBILITY_DETECT, PlayerState),
        HOOK(PLAYERHOOK_ON_PLAYER_RESURRECT, PlayerCombat),
        HOOK(PLAYERHOOK_ON_BEFORE_CHOOSE_GRAVEYARD, PlayerState),
        HOOK(PLAYERHOOK_CAN_PLAYER_USE_CHAT, PlayerOpcode),
        HOOK(PLAYERHOOK_CAN_PLAYER_USE_PRIVATE_CHAT, PlayerOpcode),
        HOOK(PLAYERHOOK_CAN_PLAYER_USE_GROUP_CHAT, PlayerOpcode),
        HOOK(PLAYERHOOK_CAN_PLAYER_USE_GUILD_CHAT, PlayerOpcode),
        HOOK(PLAYERHOOK_CAN_PLAYER_USE_CHANNEL_CHAT, PlayerOpcode),
        HOOK(PLAYERHOOK_ON_PLAYER_LEARN_TALENTS, PlayerState),
        HOOK(PLAYERHOOK_ON_PLAYER_ENTER_COMBAT, PlayerCombat),
        HOOK(PLAYERHOOK_ON_PLAYER_LEAVE_COMBAT, PlayerCombat),
        HOOK(PLAYERHOOK_ON_QUEST_ABANDON, PlayerOpcode),
        HOOK(PLAYERHOOK_ON_PLAYER_QUEST_ACCEPT, PlayerState),
        HOOK(PLAYERHOOK_ON_GET_QUEST_RATE, PlayerState),
        HOOK(PLAYERHOOK_ON_CAN_PLAYER_FLY_IN_ZONE, PlayerUpdate),
        HOOK(PLAYERHOOK_ANTICHEAT_SET_CAN_FLY_BY_SERVER, PlayerOpcode),
        HOOK(PLAYERHOOK_ANTICHEAT_SET_UNDER_ACK_MOUNT, PlayerCombat),
        HOOK(PLAYERHOOK_ANTICHEAT_SET_ROOT_ACK_UPD, PlayerCombat),
        HOOK(PLAYERHOOK_ANTICHEAT_SET_JUMPING_BY_OPCODE, PlayerOpcode),
        HOOK(PLAYERHOOK_ANTICHEAT_UPDATE_MOVEMENT_INFO, PlayerOpcode),
        HOOK(PLAYERHOOK_ANTICHEAT_HANDLE_DOUBLE_JUMP, PlayerOpcode),
        HOOK(PLAYERHOOK_ANTICHEAT_CHECK_MOVEMENT_INFO, PlayerOpcode),
        HOOK(PLAYERHOOK_CAN_SEND_ERROR_ALREADY_LOOTED, PlayerState),
        HOOK(PLAYERHOOK_ON_AFTER_CREATURE_LOOT, PlayerOpcode),
        HOOK(PLAYERHOOK_ON_AFTER_CREATURE_LOOT_MONEY, PlayerOpcode),
        HOOK(PLAYERHOOK_ON_CAN_UPDATE_SKILL, PlayerState),
        HOOK(PLAYERHOOK_ON_BEFORE_UPDATE_SKILL, PlayerState),
        HOOK(PLAYERHOOK_ON_UPDATE_SKILL, PlayerState),
        HOOK(PLAYERHOOK_ON_SET_SKILL, PlayerState),
        HOOK(PLAYERHOOK_CAN_RESURRECT, PlayerCombat),
        HOOK(PLAYERHOOK_ON_CAN_GIVE_LEVEL, PlayerState),
        HOOK(PLAYERHOOK_ON_SEND_LIST_INVENTORY, PlayerOpcode),
        HOOK(PLAYERHOOK_ON_GIVE_REPUTATION, PlayerState),
        HOOK(PLAYERHOOK_ON_GET_REPUTATION_PRICE_DISCOUNT, PlayerState),
        HOOK(PLAYERHOOK_ON_LEARN_TAXI_NODE, PlayerOpcode),
        HOOK(PLAYERHOOK_ON_BEFORE_GET_LEVEL_FOR_XP_GAIN, PlayerCombat),
        HOOK(PLAYERHOOK_ON_AFTER_TAKE_ITEM_FROM_MAIL, PlayerOpcode),
        HOOK(PLAYERHOOK_CAN_LEARN_SPELL, PlayerState),
        HOOK(PLAYERHOOK_ON_BEFORE_RECEIVE_SPELL_LIST_FROM_TRAINER, PlayerOpcode),
        HOOK(PLAYERHOOK_ON_GET_TRAINER_SPELL_STATE, PlayerOpcode),
        HOOK(PLAYERHOOK_ON_AFTER_TRAIN_SPELL, PlayerOpcode),
        HOOK(PLAYERHOOK_CAN_UPDATE_OWN_VISIBILITY_ON_RELOCATION, PlayerUpdate),
    };

#undef HOOK

    // Each table lists its whole enum in enum order, so a table's index is the hook value
    template <std::size_t Count>
    constexpr bool IsValidHookTable(HookEntry const (&entries)[Count])
    {
        for (std::size_t i = 0; i < Count; ++i)
        {
            HookEntry const& entry = entries[i];
            if (entry.hook != i || !entry.name || !*entry.name || !entry.reason || !*entry.reason || !entry.evidence ||
                !IsValidEvidence(entry.evidence) || !entry.classifiedAt || !*entry.classifiedAt)
                return false;
        }

        return true;
    }

    static_assert(std::size(AllCreatureHookEntries) == ALLCREATUREHOOK_END,
        "AllCreatureHook table: add a row for each new hook");
    static_assert(std::size(AllSpellHookEntries) == ALLSPELLHOOK_END,
        "AllSpellHook table: add a row for each new hook");
    static_assert(std::size(AllMapHookEntries) == ALLMAPHOOK_END, "AllMapHook table: add a row for each new hook");
    static_assert(std::size(PlayerHookEntries) == PLAYERHOOK_END, "PlayerHook table: add a row for each new hook");
    static_assert(std::size(AllItemHookEntries) == MapThreading::ALL_ITEM_SCRIPT_HOOKS + 1,
        "AllItemScript table: one row for every hook");

    static_assert(IsValidHookTable(AllCreatureHookEntries) && IsValidHookTable(AllSpellHookEntries) &&
        IsValidHookTable(AllMapHookEntries) && IsValidHookTable(AllItemHookEntries) &&
        IsValidHookTable(PlayerHookEntries),
        "hook tables: a row out of enum order, or a missing name, reason, evidence or commit");

    constexpr MapThreading::HookTable HookTables[] =
    {
        { AllCreatureHookEntries, std::size(AllCreatureHookEntries) },
        { AllSpellHookEntries, std::size(AllSpellHookEntries) },
        { AllMapHookEntries, std::size(AllMapHookEntries) },
        { AllItemHookEntries, std::size(AllItemHookEntries) },
        { PlayerHookEntries, std::size(PlayerHookEntries) },
    };

    static_assert(std::size(HookTables) == static_cast<std::size_t>(ScriptHookKind::Max),
        "one hook table per ScriptHookKind, in enum order");

    // Scripts in this repository whose hooks can fire inside a colour pass. Uncertified rows record why, so the
    // startup report can say it; a script without a certified row for a colour-pass hook it enables is reported.
    constexpr ScriptAllowEntry ScriptEntries[] =
    {
        { "LFGPlayerScript", ScriptHookKind::Player, MapThreading::ANY_HOOK, MapThreading::AllowScope::World,
            "refused: changes the LFG manager's queues and player states, shared by every map",
            "review:LFGPlayerScript hooks call sLFGMgr setters", MapThreading::UNCERTIFIED },
        { "MidsummerPlayerScript", ScriptHookKind::Player, PLAYERHOOK_ON_UPDATE_ZONE, MapThreading::AllowScope::World,
            "refused: reads the holiday state and the bonfire table, which game events and bonfire AI change",
            "review:OnPlayerUpdateZone reads BonfireStateStore and IsHolidayActive", MapThreading::UNCERTIFIED },
        { "ChatLogScript", ScriptHookKind::Player, MapThreading::ANY_HOOK, MapThreading::AllowScope::AnyDistance,
            "not reviewed: logs the line; reads the receiver's name, the group leader's name and the guild name",
            "review:OnPlayerCanUseChat overloads read other objects' names", MapThreading::UNCERTIFIED },
        { "QuestApprenticeAnglerPlayerScript", ScriptHookKind::Player, PLAYERHOOK_ON_PLAYER_COMPLETE_QUEST,
            MapThreading::AllowScope::Self,
            "not reviewed: pays the player, updates its achievement criteria and saves it to the database",
            "review:OnPlayerCompleteQuest calls ModifyMoney and SaveToDB on the player", MapThreading::UNCERTIFIED },
    };

    constexpr bool IsValidScriptTable()
    {
        for (std::size_t i = 0; i < std::size(ScriptEntries); ++i)
        {
            ScriptAllowEntry const& entry = ScriptEntries[i];
            if (!entry.scriptName || !*entry.scriptName || entry.kind >= ScriptHookKind::Max)
                return false;

            if (entry.hook != MapThreading::ANY_HOOK && entry.hook >= HookTables[static_cast<uint8>(entry.kind)].count)
                return false;

            if (!entry.reason || !*entry.reason || !entry.evidence || !IsValidEvidence(entry.evidence) ||
                !entry.certifiedAt || !*entry.certifiedAt)
                return false;

            for (std::size_t j = 0; j < i; ++j)
                if (ScriptEntries[j].kind == entry.kind && ScriptEntries[j].hook == entry.hook &&
                    std::string_view(ScriptEntries[j].scriptName) == entry.scriptName)
                    return false;
        }

        return true;
    }

    static_assert(IsValidScriptTable(),
        "script allowlist: an unknown kind or hook, a duplicate, or a missing name/reason/evidence/commit");
}

MapThreading::HookTable MapThreading::GetHookTable(ScriptHookKind kind)
{
    if (kind >= ScriptHookKind::Max)
        return { nullptr, 0 };

    return HookTables[static_cast<uint8>(kind)];
}

MapThreading::HookEntry const* MapThreading::FindHook(ScriptHookKind kind, uint16 hook)
{
    HookTable const table = GetHookTable(kind);
    if (hook >= table.count)
        return nullptr;

    return &table.entries[hook];
}

bool MapThreading::CanFireInColourPass(ScriptHookKind kind, uint16 hook)
{
    HookEntry const* entry = FindHook(kind, hook);
    return !entry || entry->pass == HookPass::ColourPass;
}

char const* MapThreading::GetScriptHookKindName(ScriptHookKind kind)
{
    switch (kind)
    {
        case ScriptHookKind::AllCreature:
            return "AllCreatureScript";
        case ScriptHookKind::AllSpell:
            return "AllSpellScript";
        case ScriptHookKind::AllMap:
            return "AllMapScript";
        case ScriptHookKind::AllItem:
            return "AllItemScript";
        case ScriptHookKind::Player:
            return "PlayerScript";
        default:
            return "unknown script type";
    }
}

MapThreading::ScriptAllowTable MapThreading::GetScriptAllowTable()
{
    return { ScriptEntries, std::size(ScriptEntries) };
}

bool MapThreading::IsScriptEntryCertified(ScriptAllowEntry const& entry)
{
    return entry.scope != AllowScope::World && std::string_view(entry.certifiedAt) != UNCERTIFIED;
}

namespace
{
    using MapThreading::NamedScriptAllowEntry;

    // Scripts attached by name that are certified to run inside a colour pass. None is reviewed yet: a creature or
    // gameobject with a ScriptName runs in the serial lane, and an aura script with interaction hooks makes its owner's
    // hits and procs run outside the colour passes.
    constexpr std::array<NamedScriptAllowEntry, 0> NamedScriptEntries{};

    constexpr bool IsValidNamedScriptTable()
    {
        for (auto entry = NamedScriptEntries.begin(); entry != NamedScriptEntries.end(); ++entry)
        {
            if (!entry->scriptName || !*entry->scriptName || !entry->reason || !*entry->reason || !entry->evidence ||
                !IsValidEvidence(entry->evidence) || !entry->certifiedAt || !*entry->certifiedAt)
                return false;

            for (auto other = NamedScriptEntries.begin(); other != entry; ++other)
                if (other->kind == entry->kind && std::string_view(other->scriptName) == entry->scriptName)
                    return false;
        }

        return true;
    }

    static_assert(IsValidNamedScriptTable(),
        "named script allowlist: a duplicate, or a missing name/reason/evidence/commit");

    // Timed action lists started by certified rows are followed this deep
    constexpr uint32 TIMED_ACTION_LIST_DEPTH = 2;

    // A random-range timed action list call over more ids than this counts as not certified
    constexpr uint32 TIMED_ACTION_LIST_RANGE = 64;

    bool AreRowsCertified(SmartAIEventList const& rows, uint32 depth)
    {
        auto const isListCertified = [depth](uint32 id)
        {
            if (!id)
                return true;

            if (depth >= TIMED_ACTION_LIST_DEPTH)
                return false;

            return AreRowsCertified(sSmartScriptMgr->GetScript(int32(id), SMART_SCRIPT_TYPE_TIMED_ACTIONLIST),
                depth + 1);
        };

        for (SmartScriptHolder const& row : rows)
        {
            if (!MapThreading::IsSmartEventCertified(static_cast<SMART_EVENT>(row.GetEventType())) ||
                !MapThreading::IsSmartActionCertified(static_cast<SMART_ACTION>(row.GetActionType())) ||
                !MapThreading::IsSmartTargetCertified(static_cast<SMARTAI_TARGETS>(row.GetTargetType())))
                return false;

            switch (row.GetActionType())
            {
                case SMART_ACTION_CALL_TIMED_ACTIONLIST:
                    if (!isListCertified(row.action.timedActionList.id))
                        return false;
                    break;
                case SMART_ACTION_CALL_RANDOM_TIMED_ACTIONLIST:
                    for (uint32 const id : row.action.randTimedActionList.actionLists)
                        if (!isListCertified(id))
                            return false;
                    break;
                case SMART_ACTION_CALL_RANDOM_RANGE_TIMED_ACTIONLIST:
                {
                    uint32 const idMin = row.action.randRangeTimedActionList.idMin;
                    uint32 const idMax = row.action.randRangeTimedActionList.idMax;
                    if (idMax >= idMin && idMax - idMin >= TIMED_ACTION_LIST_RANGE)
                        return false;

                    for (uint32 id = idMin; id <= idMax; ++id)
                        if (!isListCertified(id))
                            return false;
                    break;
                }
                default:
                    break;
            }
        }

        return true;
    }
}

bool MapThreading::IsNamedScriptCertified(NamedScriptKind kind, std::string_view scriptName)
{
    if (scriptName.empty())
        return false;

    for (NamedScriptAllowEntry const& entry : NamedScriptEntries)
        if (entry.kind == kind && scriptName == entry.scriptName)
            return entry.scope != AllowScope::World && std::string_view(entry.certifiedAt) != UNCERTIFIED;

    return false;
}

bool MapThreading::AreSmartRowsCertified(SmartAIEventList const& rows)
{
    return AreRowsCertified(rows, 0);
}

uint8 MapThreading::GetScriptLaneReasons(Creature* creature, bool scriptedAI)
{
    uint8 reasons = 0;

    // A pet always gets PetAI; any other creature with a ScriptName runs its CreatureScript's hooks
    bool const scripted = scriptedAI || (!creature->IsPet() && creature->GetScriptId());
    if (scripted && !IsNamedScriptCertified(NamedScriptKind::Creature, creature->GetScriptName()))
        reasons |= LANE_SCRIPTED;

    // Every other AI is one of the core's generic classes (NullCreatureAI, AggressorAI, PetAI, TotemAI, CombatAI,
    // ...); SmartAI is generic only as far as its rows are
    if (SmartAI* smartAI = dynamic_cast<SmartAI*>(creature->AI()))
        if (!AreSmartRowsCertified(smartAI->GetScript()->GetEvents()))
            reasons |= LANE_SMART_ROWS;

    return reasons;
}

uint8 MapThreading::GetScriptLaneReasons(GameObject* go, bool scriptedAI)
{
    uint8 reasons = 0;

    uint32 const scriptId = go->GetScriptId();
    if ((scriptedAI || scriptId) &&
        !IsNamedScriptCertified(NamedScriptKind::GameObject, scriptId ? sObjectMgr->GetScriptName(scriptId) : ""))
        reasons |= LANE_SCRIPTED;

    if (SmartGameObjectAI* smartAI = dynamic_cast<SmartGameObjectAI*>(go->AI()))
        if (!AreSmartRowsCertified(smartAI->GetScript()->GetEvents()))
            reasons |= LANE_SMART_ROWS;

    return reasons;
}
