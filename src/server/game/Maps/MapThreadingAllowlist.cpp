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
#include "AchievementScript.h"
#include "AllCreatureScript.h"
#include "AllMapScript.h"
#include "AllSpellScript.h"
#include "Creature.h"
#include "FormulaScript.h"
#include "GameObject.h"
#include "GlobalScript.h"
#include "GroupScript.h"
#include "LootScript.h"
#include "MailScript.h"
#include "MapThreading.h"
#include "MiscScript.h"
#include "MovementHandlerScript.h"
#include "ObjectMgr.h"
#include "PetScript.h"
#include "PlayerScript.h"
#include "ServerScript.h"
#include "SessionScript.h"
#include "SmartAI.h"
#include "SpellInfo.h"
#include "SpellMgr.h"
#include "UnitScript.h"
#include "WorldObjectScript.h"
#include <algorithm>
#include <array>
#include <string_view>

namespace
{
    using Acore::MapThreading::AllowEntry;
    using Acore::MapThreading::AllowScope;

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
        { SMART_ACTION_RANDOM_PHASE, AllowScope::Self,
            "sets the script's own event phase to one of the row's phases",
            "review:SetPhase changes only this script", "b61906b77" },
        { SMART_ACTION_RANDOM_PHASE_RANGE, AllowScope::Self,
            "sets the script's own event phase to one in the row's range",
            "review:SetPhase changes only this script", "b61906b77" },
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
            "the summoner spawns on its task; a spawn outside the owned area is parked until the end of the pass",
            "review:Map::AddToMap parks; the row is certified only with a certified summoned AI (IsSummonedEntryCertified), "
            "and Map::SummonCreature defers the hooks of a summon whose lane is serial at the end of the pass",
            "22fe390e9" },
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
            "the owner starts its escort path and stores the escorting players; the path's end credits or fails "
            "their quest, and their group's, on each player's task",
            "review:StartPath changes me; IsEscortInvokerInRange reads positions and a copy of the member list; "
            "EndPath ends each player's quest through RunOnOwner", "7faff1a1a" },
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
        { SMART_ACTION_SOUND, AllowScope::AnyDistance,
            "each target plays the sound on its task",
            "review:PlayDistanceSound and PlayDirectSound run through RunOnTarget", "912541dea" },
        { SMART_ACTION_RANDOM_SOUND, AllowScope::AnyDistance,
            "each target plays one of the row's sounds on its task",
            "review:PlayDirectSound runs through RunOnTarget, the sound is picked first", "5a63dc028" },
        { SMART_ACTION_RESET_GOBJECT, AllowScope::AnyDistance,
            "resets each target door or button on its task",
            "review:ResetDoorOrButton runs through RunOnTarget", "5a63dc028" },
        { SMART_ACTION_SET_GO_FLAG, AllowScope::AnyDistance,
            "sets the flags of each target gameobject on its task",
            "review:SetUInt32Value(GAMEOBJECT_FLAGS) runs through RunOnTarget", "5a63dc028" },
        { SMART_ACTION_ADD_GO_FLAG, AllowScope::AnyDistance,
            "adds flags to each target gameobject on its task",
            "review:SetFlag(GAMEOBJECT_FLAGS) runs through RunOnTarget", "5a63dc028" },
        { SMART_ACTION_REMOVE_GO_FLAG, AllowScope::AnyDistance,
            "removes flags from each target gameobject on its task",
            "review:RemoveFlag(GAMEOBJECT_FLAGS) runs through RunOnTarget", "5a63dc028" },
        { SMART_ACTION_CALL_FOR_HELP, AllowScope::AnyDistance,
            "each target calls for help on its task; a wide search or a far assistant waits for the end of the pass",
            "review:CallForHelp runs through RunOnTarget, Creature::CallForHelp and CallOfHelpCreatureInRangeDo defer",
            "912541dea" },
        { SMART_ACTION_SET_ROOT, AllowScope::AnyDistance,
            "roots or frees each target creature on its task",
            "review:SetControlled runs through RunOnTarget", "912541dea" },
        { SMART_ACTION_EVADE, AllowScope::AnyDistance,
            "each target creature evades on its task, as when it evades on its own",
            "review:EnterEvadeMode runs through RunOnTarget", "92cd69ff3" },
        { SMART_ACTION_ZONE_UNDER_ATTACK, AllowScope::AnyDistance,
            "the owner warns the other team of an attack; it reads each target's controlling player by GUID at any "
            "distance and changes nothing on the map; from a colour pass the message waits for the tick end",
            "review:Creature::SendZoneUnderAttackMessage uses MapMgr::AtTickEnd in a colour pass", "7cc282598" },
        { SMART_ACTION_MORPH_TO_ENTRY_OR_MODEL, AllowScope::AnyDistance,
            "changes or restores the model of each target creature on its task",
            "review:SetDisplayId and DeMorph run through RunOnTarget", "f432e5598" },
        { SMART_ACTION_SET_NPC_FLAG, AllowScope::AnyDistance,
            "replaces the npc flags of each target creature on its task",
            "review:ReplaceAllNpcFlags runs through RunOnTarget", "f432e5598" },
        { SMART_ACTION_ADD_NPC_FLAG, AllowScope::AnyDistance,
            "adds npc flags to each target creature on its task",
            "review:SetNpcFlag runs through RunOnTarget", "f432e5598" },
        { SMART_ACTION_REMOVE_NPC_FLAG, AllowScope::AnyDistance,
            "removes npc flags from each target creature on its task",
            "review:RemoveNpcFlag runs through RunOnTarget", "f432e5598" },
        { SMART_ACTION_ATTACK_STOP, AllowScope::AnyDistance,
            "each target stops attacking on its task; the victim's attacker set is locked",
            "review:AttackStop runs through RunOnTarget, Unit::m_attackers is Synchronized", "f432e5598" },
        { SMART_ACTION_SET_POWER, AllowScope::AnyDistance,
            "sets a power of each target on its task",
            "review:SetPower runs through RunOnTarget", "f432e5598" },
        { SMART_ACTION_EQUIP, AllowScope::AnyDistance,
            "changes the equipment of each target creature on its task",
            "review:SetCurrentEquipmentId and the item slots run through RunOnTarget", "f432e5598" },
        { SMART_ACTION_SET_EMOTE_STATE, AllowScope::AnyDistance,
            "sets the emote state of each target on its task",
            "review:UNIT_NPC_EMOTESTATE is written through RunOnTarget", "f432e5598" },
        { SMART_ACTION_CALL_SCRIPT_RESET, AllowScope::Self,
            "resets the script's own timers, phase and counters and raises its RESET rows",
            "review:SmartScript::OnReset changes only this script", "f432e5598" },
        { SMART_ACTION_SUMMON_GO, AllowScope::AnyDistance,
            "the owner summons on its task, a target summons on the target's task; a gameobject placed outside the "
            "owned area is parked until the end of the pass",
            "review:WorldObject::SummonGameObject writes only the summoner, RunOnTarget for targets, Map::AddToMap "
            "parks; the row is certified only with a certified gameobject AI (IsSummonedGameObjectCertified)",
            "aec5d4674" },
        { SMART_ACTION_MOVE_FORWARD, AllowScope::AnyDistance,
            "each target creature moves forward on its task",
            "review:GetClosePoint and MovePoint run through RunOnTarget", "3eeb5a058" },
        { SMART_ACTION_SET_RANGED_MOVEMENT, AllowScope::AnyDistance,
            "each target creature chases its victim at the new range on its task",
            "review:MoveChase runs through RunOnTarget; the chase link to the victim is locked (AbstractFollower)",
            "3eeb5a058" },
        { SMART_ACTION_JUMP_TO_POS, AllowScope::AnyDistance,
            "the owner jumps, reading a target's position, or each target creature jumps on its task",
            "review:MoveJump on me, or through RunOnTarget", "3eeb5a058" },
        { SMART_ACTION_STOP_MOTION, AllowScope::AnyDistance,
            "each target stops moving on its task",
            "review:StopMoving and MovementExpired run through RunOnTarget", "3eeb5a058" },
        { SMART_ACTION_SET_HOME_POS, AllowScope::AnyDistance,
            "sets the home position of each target creature on its task, or of the owner",
            "review:SetHomePosition runs through RunOnTarget, or on me", "3eeb5a058" },
        { SMART_ACTION_SET_ACTIVE, AllowScope::AnyDistance,
            "makes each target active or not on its task",
            "review:setActive runs through RunOnTarget; the pending update list is locked in a colour pass",
            "2b06be68a" },
        { SMART_ACTION_INTERRUPT_SPELL, AllowScope::AnyDistance,
            "interrupts the spells of each target on its task",
            "review:InterruptNonMeleeSpells runs through RunOnTarget", "2b06be68a" },
        { SMART_ACTION_SET_INVINCIBILITY_HP_LEVEL, AllowScope::AnyDistance,
            "sets the invincibility health of each target creature's SmartAI on its task",
            "review:SetInvincibilityHpLevel runs through RunOnTarget", "2b06be68a" },
        { SMART_ACTION_SET_HEALTH_PCT, AllowScope::AnyDistance,
            "sets the health of each target on its task",
            "review:SetHealth runs through RunOnTarget", "2b06be68a" },
        { SMART_ACTION_MOUNT_TO_ENTRY_OR_MODEL, AllowScope::AnyDistance,
            "mounts or dismounts each target on its task",
            "review:Mount and Dismount run through RunOnTarget, the display is picked first", "2b06be68a" },
        { SMART_ACTION_CREATE_TIMED_EVENT, AllowScope::Self,
            "adds a timed event to the script's own stored events",
            "review:mStoredEvents of this script only", "2b06be68a" },
        { SMART_ACTION_TRIGGER_TIMED_EVENT, AllowScope::Self,
            "raises the script's own TIMED_EVENT_TRIGGERED rows",
            "review:ProcessEventsFor on this script", "2b06be68a" },
        { SMART_ACTION_REMOVE_TIMED_EVENT, AllowScope::Self,
            "removes a timed event from the script's own stored events",
            "review:mRemIDs of this script only", "2b06be68a" },
        { SMART_ACTION_COMBAT_STOP, AllowScope::Self,
            "the owner leaves combat, as when it evades",
            "review:Unit::CombatStop on me; attackers and combat partners are changed on their owners "
            "(RemoveAllAttackers, CombatManager use RunOnOwner)", "2b06be68a" },
        { SMART_ACTION_SET_FLY, AllowScope::Self,
            "changes the owner's flying, gravity and run speed",
            "review:SetCanFly, SetSpeed and SetDisableGravity on me; a creature's SetSpeed changes no pet",
            "2b06be68a" },
        { SMART_ACTION_NONE, AllowScope::Self,
            "does nothing; ProcessAction logs the row as unhandled and runs its link",
            "review:ProcessAction default case", "2b06be68a" },
        { SMART_ACTION_FOLLOW, AllowScope::AnyDistance,
            "the owner follows a target, reading its position; on arrival the owner credits the followed player and "
            "its group on their tasks",
            "review:SetFollow and StopFollow change me; the follow link to the target is locked (AbstractFollower); "
            "StopFollow credits through RunOnOwner, RewardPlayerAndGroupAtEvent and GroupEventHappens per member",
            "326afe4c4" },
        { SMART_ACTION_ESCORT_PAUSE, AllowScope::Self,
            "pauses the owner's escort path",
            "review:SmartAI::PausePath changes me", "7faff1a1a" },
        { SMART_ACTION_ESCORT_STOP, AllowScope::Self,
            "stops the owner's escort path; its end credits or fails the escorting players' quest on their tasks",
            "review:SmartAI::StopPath changes me, EndPath ends each player's quest through RunOnOwner", "7faff1a1a" },
        { SMART_ACTION_ESCORT_RESUME, AllowScope::Self,
            "resumes the owner's escort path",
            "review:SmartAI::SetWPPauseTimer changes me", "7faff1a1a" },
        { SMART_ACTION_RESPAWN_TARGET, AllowScope::AnyDistance,
            "respawns each target creature or gameobject, or sets its respawn time, on its task",
            "review:Respawn and SetRespawnTime run through RunOnTarget, as in the target's own update; the map's "
            "respawn times are locked", "4614ad876" },
        { SMART_ACTION_CALL_AREAEXPLOREDOREVENTHAPPENS, AllowScope::AnyDistance,
            "credits each target player, and each player seated on a target vehicle, on the player's task",
            "review:RunOnPlayer; the seats are read through RunOnTarget", "4614ad876" },
        { SMART_ACTION_CALL_GROUPEVENTHAPPENS, AllowScope::AnyDistance,
            "credits the controlling player of each target, or each player seated on it, and the player's group "
            "members, each on its task",
            "review:the target is read through RunOnTarget, RunGroupEventHappens uses RunOnOwner, "
            "Player::GroupEventHappens uses RunOnOwner per member", "4614ad876" },
        { SMART_ACTION_FAIL_QUEST, AllowScope::AnyDistance,
            "fails the quest of each target player on its task",
            "review:FailQuest runs through RunOnPlayer", "4614ad876" },
        { SMART_ACTION_ADD_ITEM, AllowScope::AnyDistance,
            "adds items to each target player's inventory on its task",
            "review:Player::AddItem runs through RunOnPlayer; the item GUID generator is atomic", "4614ad876" },
        { SMART_ACTION_REMOVE_ITEM, AllowScope::AnyDistance,
            "destroys items in each target player's inventory on its task",
            "review:Player::DestroyItemCount runs through RunOnPlayer", "4614ad876" },
        { SMART_ACTION_EXIT_VEHICLE, AllowScope::AnyDistance,
            "each target unit leaves its vehicle, at once when the task may change both, else at the end of the pass",
            "review:ExitVehicleOf checks CanChange on the unit and its vehicle base, otherwise Map::AtPassEnd",
            "c29cb4454" },
        { SMART_ACTION_OFFER_QUEST, AllowScope::AnyDistance,
            "offers or adds a quest to each target player on its task",
            "review:CanTakeQuest, the quest details packet and AddQuestAndCheckCompletion run through RunOnPlayer",
            "35624eebd" },
        { SMART_ACTION_ACTIVATE_GOBJECT, AllowScope::AnyDistance,
            "activates each target gameobject on its task",
            "review:SetLootState and UseDoorOrButton run through RunOnTarget, the user is looked up again by GUID",
            "7855c315e" },
        { SMART_ACTION_GO_SET_LOOT_STATE, AllowScope::AnyDistance,
            "sets the loot state of each target gameobject on its task",
            "review:SetLootState runs through RunOnTarget", "84d3159d9" },
        { SMART_ACTION_WAYPOINT_START, AllowScope::AnyDistance,
            "each target creature starts a waypoint path on its task",
            "review:LoadPath and MoveWaypoint run through RunOnTarget; the path data is read only", "fbeb35552" },
        { SMART_ACTION_WAYPOINT_DATA_RANDOM, AllowScope::AnyDistance,
            "each target creature starts one of the row's waypoint paths, drawn when the row runs, on its task",
            "review:LoadPath and MoveWaypoint run through RunOnTarget; the path data is read only", "fbeb35552" },

        // Never certified: they change state outside the map
        { SMART_ACTION_SET_INST_DATA, AllowScope::World,
            "changes instance data",
            "review:InstanceScript::SetData and SetBossState", Acore::MapThreading::UNCERTIFIED },
        { SMART_ACTION_SET_INST_DATA64, AllowScope::World,
            "changes instance data",
            "review:InstanceScript::SetGuidData", Acore::MapThreading::UNCERTIFIED },
        { SMART_ACTION_TELEPORT, AllowScope::World,
            "teleports players, possibly to another map",
            "review:Player::TeleportTo", Acore::MapThreading::UNCERTIFIED },
        { SMART_ACTION_GAME_EVENT_STOP, AllowScope::World,
            "stops a game event",
            "review:GameEventMgr::StopEvent", Acore::MapThreading::UNCERTIFIED },
        { SMART_ACTION_GAME_EVENT_START, AllowScope::World,
            "starts a game event",
            "review:GameEventMgr::StartEvent", Acore::MapThreading::UNCERTIFIED },
        { SMART_ACTION_WORLD_SCRIPT, AllowScope::World,
            "raises a world state event",
            "review:WorldState::HandleExternalEvent", Acore::MapThreading::UNCERTIFIED },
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
        { SMART_EVENT_ESCORT_START, AllowScope::Self, "raised by the owner's escort path", "review:ProcessEvent",
            "7faff1a1a" },
        { SMART_EVENT_ESCORT_STOPPED, AllowScope::Self, "raised by the owner's escort path", "review:ProcessEvent",
            "7faff1a1a" },
        { SMART_EVENT_FOLLOW_COMPLETED, AllowScope::Self,
            "raised by the owner's follow when it reaches its end creature; the invoker is the followed player",
            "review:SmartAI::StopFollow", "326afe4c4" },
        { SMART_EVENT_GO_STATE_CHANGED, AllowScope::OwnedArea,
            "raised on the owner gameobject by its loot state change (use, loot, spell, its own update, a SmartAI row "
            "on the gameobject's task, the end of a group loot roll on the world thread outside map updates or in the "
            "serial step after a pass), made where the gameobject may be changed; the invoker is the unit that used, "
            "looted or cast on it",
            "review:SmartGameObjectAI::OnStateChanged from GameObject::SetLootState", "b61906b77" },

        // Never certified: raised by the game event manager, outside the map
        { SMART_EVENT_GAME_EVENT_START, AllowScope::World, "raised by a game event start",
            "review:GameEventMgr", Acore::MapThreading::UNCERTIFIED },
        { SMART_EVENT_GAME_EVENT_END, AllowScope::World, "raised by a game event end",
            "review:GameEventMgr", Acore::MapThreading::UNCERTIFIED },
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
        { SMART_TARGET_INVOKER_PARTY, AllowScope::AnyDistance,
            "the invoker's group members on this map and their pets, found by GUID from a copy of the member list",
            "review:GetTargets walks Group::LockedMembers; pets are looked up only for members on this map",
            "0ce9f21d4" },
        { SMART_TARGET_ACTION_INVOKER_VEHICLE, AllowScope::OwnedArea,
            "the base of the invoker's vehicle; an invoker beyond the owned area gives no target",
            "review:GetTargets reads GetVehicle() of the invoker only when CanReadContainers allows it",
            "c27894cf6" },

        // Refused
        { SMART_TARGET_INSTANCE_STORAGE, AllowScope::World, "instance data", "review:InstanceScript::GetCreature",
            Acore::MapThreading::UNCERTIFIED },
    };

    constexpr uint8 NOT_LISTED = 0xFF;

    constexpr bool IsCertifiedEntry(AllowEntry const& entry)
    {
        return entry.scope != AllowScope::World
            && std::string_view(entry.certifiedAt) != Acore::MapThreading::UNCERTIFIED;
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
    static_assert(SmartActionCertified[SMART_ACTION_CAST] && !SmartActionCertified[SMART_ACTION_SET_INST_DATA] &&
        !SmartActionCertified[SMART_ACTION_TELEPORT], "SmartAI action allowlist index is wrong");
    static_assert(SmartEventCertified[SMART_EVENT_UPDATE_IC] && !SmartEventCertified[SMART_EVENT_GAME_EVENT_START],
        "SmartAI event allowlist index is wrong");
    static_assert(SmartTargetCertified[SMART_TARGET_SELF] &&
        !SmartTargetCertified[SMART_TARGET_INSTANCE_STORAGE], "SmartAI target allowlist index is wrong");

    template <std::size_t Size, std::size_t Count>
    AllowEntry const* FindListed(AllowEntry const (&entries)[Count], std::array<uint8, Size> const& index, uint32 value)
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

Acore::MapThreading::AllowEntry const* Acore::MapThreading::FindSmartAction(SMART_ACTION action)
{
    return FindListed(SmartActionEntries, SmartActionIndex, static_cast<uint32>(action));
}

Acore::MapThreading::AllowEntry const* Acore::MapThreading::FindSmartEvent(SMART_EVENT event)
{
    return FindListed(SmartEventEntries, SmartEventIndex, static_cast<uint32>(event));
}

Acore::MapThreading::AllowEntry const* Acore::MapThreading::FindSmartTarget(SMARTAI_TARGETS target)
{
    return FindListed(SmartTargetEntries, SmartTargetIndex, static_cast<uint32>(target));
}

bool Acore::MapThreading::IsSmartActionCertified(SMART_ACTION action)
{
    return IsCertified(SmartActionCertified, static_cast<uint32>(action));
}

bool Acore::MapThreading::IsSmartEventCertified(SMART_EVENT event)
{
    return IsCertified(SmartEventCertified, static_cast<uint32>(event));
}

bool Acore::MapThreading::IsSmartTargetCertified(SMARTAI_TARGETS target)
{
    return IsCertified(SmartTargetCertified, static_cast<uint32>(target));
}

Acore::MapThreading::AllowTable Acore::MapThreading::GetSmartActionTable()
{
    return { SmartActionEntries, std::size(SmartActionEntries) };
}

Acore::MapThreading::AllowTable Acore::MapThreading::GetSmartEventTable()
{
    return { SmartEventEntries, std::size(SmartEventEntries) };
}

Acore::MapThreading::AllowTable Acore::MapThreading::GetSmartTargetTable()
{
    return { SmartTargetEntries, std::size(SmartTargetEntries) };
}

namespace
{
    using Acore::MapThreading::HookEntry;
    using Acore::MapThreading::HookPass;
    using Acore::MapThreading::ScriptAllowEntry;
    using Acore::MapThreading::ScriptHookKind;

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
        { Acore::MapThreading::ALL_ITEM_SCRIPT_HOOKS, AllItemHooksName, ItemCode.pass, ItemCode.reason,
            ItemCode.evidence, ItemCode.classifiedAt },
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
    constexpr HookWhy PlayerChatOpcode { HookPass::Serial,
        "fires only from the chat opcode handler, which runs on the world thread or in a serial step",
        "review:raised only in HandleMessagechatOpcode; CMSG_MESSAGECHAT is PROCESS_THREADUNSAFE and no code outside "
            "Handlers calls the handler", "cc95d312a" };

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
        HOOK(PLAYERHOOK_ON_BEFORE_SEND_CHAT_MESSAGE, PlayerChatOpcode),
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
        HOOK(PLAYERHOOK_CAN_PLAYER_USE_GROUP_CHAT, PlayerChatOpcode),
        HOOK(PLAYERHOOK_CAN_PLAYER_USE_GUILD_CHAT, PlayerChatOpcode),
        HOOK(PLAYERHOOK_CAN_PLAYER_USE_CHANNEL_CHAT, PlayerChatOpcode),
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

    constexpr HookWhy ServerNetwork { HookPass::WorldThread,
        "fires on the network threads or at network start and stop, never inside a map update",
        "review:raised only in WorldSocketMgr", "cc95d312a" };
    constexpr HookWhy ServerPacketSend { HookPass::ColourPass,
        "fires for every packet sent to a session, and grid tasks send packets",
        "review:WorldSession::SendPacket raises it", "cc95d312a" };
    constexpr HookWhy ServerPacketReceive { HookPass::Serial,
        "fires while a session with a socket handles a received packet: the world's session update, or a real "
            "player's session in the serial prologue; bot sessions have no socket",
        "review:WorldSession::Update raises it inside its m_Socket receive loop; Map::UpdateParallel updates real "
            "players' sessions in the prologue", "cc95d312a" };

    constexpr HookEntry ServerHookEntries[] =
    {
        HOOK(SERVERHOOK_ON_NETWORK_START, ServerNetwork),
        HOOK(SERVERHOOK_ON_NETWORK_STOP, ServerNetwork),
        HOOK(SERVERHOOK_ON_SOCKET_OPEN, ServerNetwork),
        HOOK(SERVERHOOK_ON_SOCKET_CLOSE, ServerNetwork),
        HOOK(SERVERHOOK_CAN_PACKET_SEND, ServerPacketSend),
        HOOK(SERVERHOOK_CAN_PACKET_RECEIVE, ServerPacketReceive),
        HOOK(SERVERHOOK_ON_PACKET_SENT, ServerPacketSend),
    };

    constexpr HookWhy GroupChange { HookPass::Serial,
        "fires when a group changes: group opcodes and logout on the world thread, battleground and arena maps, "
            "battlefield zone hooks at the end of a pass; bot AI queues its group changes for the world thread",
        "review:callers of Group::Create, AddInvite, AddMember, RemoveMember, ChangeLeader, Disband and "
            "CanJoinBattlegroundQueue; group opcodes are PROCESS_THREADUNSAFE; Player::UpdateZone defers zone hooks",
        "cc95d312a" };

    constexpr HookEntry GroupHookEntries[] =
    {
        HOOK(GROUPHOOK_ON_ADD_MEMBER, GroupChange),
        HOOK(GROUPHOOK_ON_INVITE_MEMBER, GroupChange),
        HOOK(GROUPHOOK_ON_REMOVE_MEMBER, GroupChange),
        HOOK(GROUPHOOK_ON_CHANGE_LEADER, GroupChange),
        HOOK(GROUPHOOK_ON_DISBAND, GroupChange),
        HOOK(GROUPHOOK_CAN_GROUP_JOIN_BATTLEGROUND_QUEUE, GroupChange),
        HOOK(GROUPHOOK_ON_CREATE, GroupChange),
    };

    constexpr HookWhy MiscObjectCode { HookPass::ColourPass,
        "fires from object, item, spell, loot, phase or instance-save code that grid tasks can run",
        "review:MiscScript callers in Object, Item, Spell, LootMgr and Player code", "cc95d312a" };
    constexpr HookWhy MiscPlayerLifetime { HookPass::WorldThread,
        "fires when a Player object is made or freed: login, logout and character creation on the world thread",
        "review:raised by Player::Player and Player::~Player; players are made and freed only by login, logout and "
            "the character screen", "cc95d312a" };

    constexpr HookEntry MiscHookEntries[] =
    {
        HOOK(MISCHOOK_ON_CONSTRUCT_OBJECT, MiscObjectCode),
        HOOK(MISCHOOK_ON_DESTRUCT_OBJECT, MiscObjectCode),
        HOOK(MISCHOOK_ON_CONSTRUCT_PLAYER, MiscPlayerLifetime),
        HOOK(MISCHOOK_ON_DESTRUCT_PLAYER, MiscPlayerLifetime),
        HOOK(MISCHOOK_ON_CONSTRUCT_GROUP, MiscObjectCode),
        HOOK(MISCHOOK_ON_DESTRUCT_GROUP, MiscObjectCode),
        HOOK(MISCHOOK_ON_CONSTRUCT_INSTANCE_SAVE, MiscObjectCode),
        HOOK(MISCHOOK_ON_DESTRUCT_INSTANCE_SAVE, MiscObjectCode),
        HOOK(MISCHOOK_ON_ITEM_CREATE, MiscObjectCode),
        HOOK(MISCHOOK_CAN_APPLY_SOULBOUND_FLAG, MiscObjectCode),
        HOOK(MISCHOOK_CAN_ITEM_APPLY_EQUIP_SPELL, MiscObjectCode),
        HOOK(MISCHOOK_CAN_SEND_AUCTIONHELLO, MiscObjectCode),
        HOOK(MISCHOOK_VALIDATE_SPELL_AT_CAST_SPELL, MiscObjectCode),
        HOOK(MISCHOOK_VALIDATE_SPELL_AT_CAST_SPELL_RESULT, MiscObjectCode),
        HOOK(MISCHOOK_ON_AFTER_LOOT_TEMPLATE_PROCESS, MiscObjectCode),
        HOOK(MISCHOOK_ON_PLAYER_SET_PHASE, MiscObjectCode),
        HOOK(MISCHOOK_ON_INSTANCE_SAVE, MiscObjectCode),
        HOOK(MISCHOOK_GET_DIALOG_STATUS, MiscObjectCode),
    };

    constexpr HookWhy GlobalGameCode { HookPass::ColourPass,
        "fires from item, loot, spell, phase or instance code that grid tasks can run",
        "review:GlobalScript callers in Item, LootMgr, Spell, Unit, WorldObject and InstanceScript code; not shown "
            "to stay outside colour passes", "cc95d312a" };
    constexpr HookWhy GlobalLfgProposal { HookPass::WorldThread,
        "fires while the LFG queue looks for groups: the world thread, or the LFG task of the map updater, never "
            "a grid task",
        "review:raised in LFGQueue::FindNewGroups from LFGMgr::Update, called by World::Update and MapUpdater",
        "cc95d312a" };

    constexpr HookEntry GlobalHookEntries[] =
    {
        HOOK(GLOBALHOOK_ON_ITEM_DEL_FROM_DB, GlobalGameCode),
        HOOK(GLOBALHOOK_ON_MIRRORIMAGE_DISPLAY_ITEM, GlobalGameCode),
        HOOK(GLOBALHOOK_ON_AFTER_REF_COUNT, GlobalGameCode),
        HOOK(GLOBALHOOK_ON_AFTER_CALCULATE_LOOT_GROUP_AMOUNT, GlobalGameCode),
        HOOK(GLOBALHOOK_ON_BEFORE_DROP_ADD_ITEM, GlobalGameCode),
        HOOK(GLOBALHOOK_ON_ITEM_ROLL, GlobalGameCode),
        HOOK(GLOBALHOOK_ON_BEFORE_LOOT_EQUAL_CHANCED, GlobalGameCode),
        HOOK(GLOBALHOOK_ON_INITIALIZE_LOCKED_DUNGEONS, GlobalGameCode),
        HOOK(GLOBALHOOK_ON_AFTER_INITIALIZE_LOCKED_DUNGEONS, GlobalGameCode),
        HOOK(GLOBALHOOK_ON_BEFORE_UPDATE_ARENA_POINTS, GlobalGameCode),
        HOOK(GLOBALHOOK_ON_ARENA_WEEK_RESET, GlobalGameCode),
        HOOK(GLOBALHOOK_ON_AFTER_UPDATE_ENCOUNTER_STATE, GlobalGameCode),
        HOOK(GLOBALHOOK_ON_BEFORE_WORLDOBJECT_SET_PHASEMASK, GlobalGameCode),
        HOOK(GLOBALHOOK_ON_IS_AFFECTED_BY_SPELL_MOD_CHECK, GlobalGameCode),
        HOOK(GLOBALHOOK_ON_SPELL_HEALING_BONUS_TAKEN_NEGATIVE_MODIFIERS, GlobalGameCode),
        HOOK(GLOBALHOOK_ON_LOAD_SPELL_CUSTOM_ATTR, GlobalGameCode),
        HOOK(GLOBALHOOK_ON_ALLOWED_FOR_PLAYER_LOOT_CHECK, GlobalGameCode),
        HOOK(GLOBALHOOK_ON_ALLOWED_TO_LOOT_CONTAINER_CHECK, GlobalGameCode),
        HOOK(GLOBALHOOK_ON_INSTANCEID_REMOVED, GlobalGameCode),
        HOOK(GLOBALHOOK_ON_BEFORE_SET_BOSS_STATE, GlobalGameCode),
        HOOK(GLOBALHOOK_AFTER_INSTANCE_GAME_OBJECT_CREATE, GlobalGameCode),
        HOOK(GLOBALHOOK_CAN_CREATE_LFG_PROPOSAL, GlobalLfgProposal),
        HOOK(GLOBALHOOK_CAN_LOOT_OTHER_FACTION_ITEM, GlobalGameCode),
    };

    constexpr HookWhy SessionUpdate { HookPass::WorldThread,
        "fires in the thread-unsafe part of a session's update, which only the world's session update runs",
        "review:WorldSession::Update raises it under updater.ProcessUnsafe(), false for MapSessionFilter",
        "cc95d312a" };
    constexpr HookWhy SessionWarden { HookPass::ColourPass,
        "fires from warden checks of a session; not shown to stay outside colour passes",
        "review:raised by the warden check code", "cc95d312a" };

    constexpr HookEntry SessionHookEntries[] =
    {
        HOOK(SESSIONHOOK_ON_UPDATE, SessionUpdate),
        HOOK(SESSIONHOOK_ON_WARDEN_CHECK_EXPECTED_RESULT, SessionWarden),
    };

    constexpr HookWhy UnitCode { HookPass::ColourPass,
        "fires from unit update, combat, damage, healing, aura or update-field code, which runs in grid tasks",
        "review:UnitScript callers in Unit, Creature, Player and SpellAuras code", "cc95d312a" };

    constexpr HookEntry UnitHookEntries[] =
    {
        HOOK(UNITHOOK_ON_HEAL, UnitCode),
        HOOK(UNITHOOK_ON_DAMAGE, UnitCode),
        HOOK(UNITHOOK_MODIFY_PERIODIC_DAMAGE_AURAS_TICK, UnitCode),
        HOOK(UNITHOOK_MODIFY_MELEE_DAMAGE, UnitCode),
        HOOK(UNITHOOK_MODIFY_SPELL_DAMAGE_TAKEN, UnitCode),
        HOOK(UNITHOOK_MODIFY_HEAL_RECEIVED, UnitCode),
        HOOK(UNITHOOK_ON_BEFORE_ROLL_MELEE_OUTCOME_AGAINST, UnitCode),
        HOOK(UNITHOOK_ON_AURA_APPLY, UnitCode),
        HOOK(UNITHOOK_ON_AURA_REMOVE, UnitCode),
        HOOK(UNITHOOK_IF_NORMAL_REACTION, UnitCode),
        HOOK(UNITHOOK_CAN_SET_PHASE_MASK, UnitCode),
        HOOK(UNITHOOK_IS_CUSTOM_BUILD_VALUES_UPDATE, UnitCode),
        HOOK(UNITHOOK_SHOULD_TRACK_VALUES_UPDATE_POS_BY_INDEX, UnitCode),
        HOOK(UNITHOOK_ON_PATCH_VALUES_UPDATE, UnitCode),
        HOOK(UNITHOOK_ON_UNIT_UPDATE, UnitCode),
        HOOK(UNITHOOK_ON_DISPLAYID_CHANGE, UnitCode),
        HOOK(UNITHOOK_ON_UNIT_ENTER_EVADE_MODE, UnitCode),
        HOOK(UNITHOOK_ON_UNIT_ENTER_COMBAT, UnitCode),
        HOOK(UNITHOOK_ON_UNIT_EXIT_COMBAT, UnitCode),
        HOOK(UNITHOOK_ON_UNIT_DEATH, UnitCode),
        HOOK(UNITHOOK_ON_UNIT_SET_SHAPESHIFT_FORM, UnitCode),
    };

    constexpr HookWhy WorldObjectCode { HookPass::ColourPass,
        "fires when a world object is made, freed, placed on a map or updated, which grid tasks do",
        "review:WorldObjectScript callers in WorldObject code", "cc95d312a" };

    constexpr HookEntry WorldObjectHookEntries[] =
    {
        HOOK(WORLDOBJECTHOOK_ON_WORLD_OBJECT_DESTROY, WorldObjectCode),
        HOOK(WORLDOBJECTHOOK_ON_WORLD_OBJECT_CREATE, WorldObjectCode),
        HOOK(WORLDOBJECTHOOK_ON_WORLD_OBJECT_SET_MAP, WorldObjectCode),
        HOOK(WORLDOBJECTHOOK_ON_WORLD_OBJECT_RESET_MAP, WorldObjectCode),
        HOOK(WORLDOBJECTHOOK_ON_WORLD_OBJECT_UPDATE, WorldObjectCode),
    };

    constexpr HookWhy FormulaCode { HookPass::ColourPass,
        "fires from experience, honor and rating formulas, which kills and quests in grid tasks use",
        "review:FormulaScript callers in Formulas.h, KillRewarder and Player code", "cc95d312a" };

    constexpr HookEntry FormulaHookEntries[] =
    {
        HOOK(FORMULAHOOK_ON_HONOR_CALCULATION, FormulaCode),
        HOOK(FORMULAHOOK_ON_GRAY_LEVEL_CALCULATION, FormulaCode),
        HOOK(FORMULAHOOK_ON_COLOR_CODE_CALCULATION, FormulaCode),
        HOOK(FORMULAHOOK_ON_ZERO_DIFFERENCE_CALCULATION, FormulaCode),
        HOOK(FORMULAHOOK_ON_BASE_GAIN_CALCULATION, FormulaCode),
        HOOK(FORMULAHOOK_ON_GAIN_CALCULATION, FormulaCode),
        HOOK(FORMULAHOOK_ON_GROUP_RATE_CALCULATION, FormulaCode),
        HOOK(FORMULAHOOK_ON_AFTER_ARENA_RATING_CALCULATION, FormulaCode),
        HOOK(FORMULAHOOK_ON_BEFORE_UPDATING_PERSONAL_RATING, FormulaCode),
    };

    constexpr HookWhy PetCode { HookPass::ColourPass,
        "fires from pet stats, talents, spells and summons, which grid tasks run",
        "review:PetScript callers in Pet and Player code", "cc95d312a" };

    constexpr HookEntry PetHookEntries[] =
    {
        HOOK(PETHOOK_ON_INIT_STATS_FOR_LEVEL, PetCode),
        HOOK(PETHOOK_ON_CALCULATE_MAX_TALENT_POINTS_FOR_LEVEL, PetCode),
        HOOK(PETHOOK_CAN_UNLEARN_SPELL_SET, PetCode),
        HOOK(PETHOOK_CAN_UNLEARN_SPELL_DEFAULT, PetCode),
        HOOK(PETHOOK_CAN_RESET_TALENTS, PetCode),
        HOOK(PETHOOK_ON_PET_ADD_TO_WORLD, PetCode),
    };

    constexpr HookWhy MovementCode { HookPass::ColourPass,
        "fires from the movement opcode handler, which bot AI reaches from its own update",
        "review:raised in MovementHandler; not shown to stay outside colour passes", "cc95d312a" };
    constexpr HookWhy LootCode { HookPass::ColourPass,
        "fires when a player loots money, which bot AI does from its own update",
        "review:raised in the loot money handler; not shown to stay outside colour passes", "cc95d312a" };
    constexpr HookWhy AchievementCode { HookPass::ColourPass,
        "fires from achievement criteria updates, which kills, quests and spells in grid tasks make",
        "review:AchievementScript callers in AchievementMgr", "cc95d312a" };
    constexpr HookWhy MailCode { HookPass::ColourPass,
        "fires when a mail is sent, which quest and item code in grid tasks can do",
        "review:raised by MailDraft::SendMailTo", "cc95d312a" };

    constexpr HookEntry MovementHookEntries[] =
    {
        HOOK(MOVEMENTHOOK_ON_PLAYER_MOVE, MovementCode),
    };

    constexpr HookEntry LootHookEntries[] =
    {
        HOOK(LOOTHOOK_ON_LOOT_MONEY, LootCode),
    };

    constexpr HookEntry AchievementHookEntries[] =
    {
        HOOK(ACHIEVEMENTHOOK_SET_REALM_COMPLETED, AchievementCode),
        HOOK(ACHIEVEMENTHOOK_IS_COMPLETED_CRITERIA, AchievementCode),
        HOOK(ACHIEVEMENTHOOK_IS_REALM_COMPLETED, AchievementCode),
        HOOK(ACHIEVEMENTHOOK_ON_BEFORE_CHECK_CRITERIA, AchievementCode),
        HOOK(ACHIEVEMENTHOOK_CAN_CHECK_CRITERIA, AchievementCode),
    };

    constexpr HookEntry MailHookEntries[] =
    {
        HOOK(MAILHOOK_ON_BEFORE_MAIL_DRAFT_SEND_MAIL_TO, MailCode),
    };

    constexpr HookWhy GameObjectCode { HookPass::ColourPass,
        "fires from gameobject update, use, loot and state code, which runs in grid tasks",
        "review:ScriptMgr::OnGameObject* callers in GameObject code", "cc95d312a" };
    constexpr HookWhy DynamicObjectCode { HookPass::ColourPass,
        "fires from each dynamic object's update, in the grid task that owns it",
        "review:DynamicObject::Update calls ScriptMgr::OnDynamicObjectUpdate", "cc95d312a" };

    constexpr char const* AllGameObjectHooksName = "every AllGameObjectScript hook";
    constexpr char const* DynamicObjectHooksName = "every DynamicObjectScript hook";

    constexpr HookEntry AllGameObjectHookEntries[] =
    {
        { Acore::MapThreading::ALL_SCRIPT_HOOKS, AllGameObjectHooksName, GameObjectCode.pass, GameObjectCode.reason,
            GameObjectCode.evidence, GameObjectCode.classifiedAt },
    };

    constexpr HookEntry DynamicObjectHookEntries[] =
    {
        { Acore::MapThreading::ALL_SCRIPT_HOOKS, DynamicObjectHooksName, DynamicObjectCode.pass,
            DynamicObjectCode.reason, DynamicObjectCode.evidence, DynamicObjectCode.classifiedAt },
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
    static_assert(std::size(AllItemHookEntries) == Acore::MapThreading::ALL_SCRIPT_HOOKS + 1,
        "AllItemScript table: one row for every hook");
    static_assert(std::size(ServerHookEntries) == SERVERHOOK_END, "ServerHook table: add a row for each new hook");
    static_assert(std::size(GroupHookEntries) == GROUPHOOK_END, "GroupHook table: add a row for each new hook");
    static_assert(std::size(MiscHookEntries) == MISCHOOK_END, "MiscHook table: add a row for each new hook");
    static_assert(std::size(GlobalHookEntries) == GLOBALHOOK_END, "GlobalHook table: add a row for each new hook");
    static_assert(std::size(SessionHookEntries) == SESSIONHOOK_END, "SessionHook table: add a row for each new hook");
    static_assert(std::size(UnitHookEntries) == UNITHOOK_END, "UnitHook table: add a row for each new hook");
    static_assert(std::size(WorldObjectHookEntries) == WORLDOBJECTHOOK_END,
        "WorldObjectHook table: add a row for each new hook");
    static_assert(std::size(FormulaHookEntries) == FORMULAHOOK_END, "FormulaHook table: add a row for each new hook");
    static_assert(std::size(PetHookEntries) == PETHOOK_END, "PetHook table: add a row for each new hook");
    static_assert(std::size(MovementHookEntries) == MOVEMENTHOOK_END,
        "MovementHook table: add a row for each new hook");
    static_assert(std::size(LootHookEntries) == LOOTHOOK_END, "LootHook table: add a row for each new hook");
    static_assert(std::size(AchievementHookEntries) == ACHIEVEMENTHOOK_END,
        "AchievementHook table: add a row for each new hook");
    static_assert(std::size(MailHookEntries) == MAILHOOK_END, "MailHook table: add a row for each new hook");
    static_assert(std::size(AllGameObjectHookEntries) == Acore::MapThreading::ALL_SCRIPT_HOOKS + 1 &&
        std::size(DynamicObjectHookEntries) == Acore::MapThreading::ALL_SCRIPT_HOOKS + 1,
        "AllGameObjectScript and DynamicObjectScript tables: one row for every hook");

    static_assert(IsValidHookTable(AllCreatureHookEntries) && IsValidHookTable(AllSpellHookEntries) &&
        IsValidHookTable(AllMapHookEntries) && IsValidHookTable(AllItemHookEntries) &&
        IsValidHookTable(PlayerHookEntries) && IsValidHookTable(ServerHookEntries) &&
        IsValidHookTable(GroupHookEntries) && IsValidHookTable(MiscHookEntries) &&
        IsValidHookTable(GlobalHookEntries) && IsValidHookTable(SessionHookEntries) &&
        IsValidHookTable(UnitHookEntries) && IsValidHookTable(WorldObjectHookEntries) &&
        IsValidHookTable(FormulaHookEntries) && IsValidHookTable(PetHookEntries) &&
        IsValidHookTable(MovementHookEntries) && IsValidHookTable(LootHookEntries) &&
        IsValidHookTable(AchievementHookEntries) && IsValidHookTable(MailHookEntries) &&
        IsValidHookTable(AllGameObjectHookEntries) && IsValidHookTable(DynamicObjectHookEntries),
        "hook tables: a row out of enum order, or a missing name, reason, evidence or commit");

    // In ScriptHookKind order
    constexpr Acore::MapThreading::HookTable HookTables[] =
    {
        { AllCreatureHookEntries, std::size(AllCreatureHookEntries) },
        { AllSpellHookEntries, std::size(AllSpellHookEntries) },
        { AllMapHookEntries, std::size(AllMapHookEntries) },
        { AllItemHookEntries, std::size(AllItemHookEntries) },
        { PlayerHookEntries, std::size(PlayerHookEntries) },
        { ServerHookEntries, std::size(ServerHookEntries) },
        { GroupHookEntries, std::size(GroupHookEntries) },
        { MiscHookEntries, std::size(MiscHookEntries) },
        { GlobalHookEntries, std::size(GlobalHookEntries) },
        { SessionHookEntries, std::size(SessionHookEntries) },
        { UnitHookEntries, std::size(UnitHookEntries) },
        { WorldObjectHookEntries, std::size(WorldObjectHookEntries) },
        { FormulaHookEntries, std::size(FormulaHookEntries) },
        { PetHookEntries, std::size(PetHookEntries) },
        { MovementHookEntries, std::size(MovementHookEntries) },
        { LootHookEntries, std::size(LootHookEntries) },
        { AchievementHookEntries, std::size(AchievementHookEntries) },
        { MailHookEntries, std::size(MailHookEntries) },
        { AllGameObjectHookEntries, std::size(AllGameObjectHookEntries) },
        { DynamicObjectHookEntries, std::size(DynamicObjectHookEntries) },
    };

    static_assert(std::size(HookTables) == static_cast<std::size_t>(ScriptHookKind::Max),
        "one hook table per ScriptHookKind, in enum order");

    // Scripts in this repository whose hooks can fire inside a colour pass. Uncertified rows record why, so the
    // startup report can say it; a script without a certified row for a colour-pass hook it enables is reported.
    constexpr ScriptAllowEntry ScriptEntries[] =
    {
        { "LFGPlayerScript", ScriptHookKind::Player, Acore::MapThreading::ANY_HOOK,
            Acore::MapThreading::AllowScope::Self,
            "in a colour pass the level, bind and map-change hooks queue their LFG manager and group work for the "
                "world thread at the end of the tick, finding the player again by GUID; at once otherwise",
            "review:LFGScripts.cpp gates on Map::InColourPass and queues with MapMgr::AtTickEnd; the map-change "
                "work is skipped unless the player is still in the world on the map it entered", "87af97f5c" },
        { "MidsummerPlayerScript", ScriptHookKind::Player, PLAYERHOOK_ON_UPDATE_ZONE,
            Acore::MapThreading::AllowScope::Self,
            "casts or removes Bonfire's Blessing on the player itself; besides the player it reads the holiday state, "
                "which changes only on the world thread outside map updates, and the bonfire flags, which are atomic",
            "review:OnPlayerUpdateZone changes only the player; BonfireStateStore is const and points at "
                "std::atomic flags; GameEventMgr::StartEvent and StopEvent queue AtTickEnd during a map update",
            "cc95d312a" },
        { "ChatLogScript", ScriptHookKind::Player, PLAYERHOOK_CAN_PLAYER_USE_CHAT,
            Acore::MapThreading::AllowScope::Self,
            "logs a say, yell or emote line of the player; reads the player's name and a config flag",
            "review:OnPlayerCanUseChat base overload; the chat log is a thread-safe logger", "cc95d312a" },
        { "ChatLogScript", ScriptHookKind::Player, PLAYERHOOK_CAN_PLAYER_USE_PRIVATE_CHAT,
            Acore::MapThreading::AllowScope::AnyDistance,
            "logs a whisper; besides the speaker it reads only the name of the receiver Player::Whisper already holds, "
                "which does not change while that player is online",
            "review:OnPlayerCanUseChat receiver overload; Player::Whisper passes the target it found", "cc95d312a" },
        { "QuestApprenticeAnglerPlayerScript", ScriptHookKind::Player, PLAYERHOOK_ON_PLAYER_COMPLETE_QUEST,
            Acore::MapThreading::AllowScope::Self,
            "pays the player, updates its own achievement criteria, saves it and sends it a packet, as the core's "
                "own quest reward and autosave do in the player's update",
            "review:OnPlayerCompleteQuest calls ModifyMoney, UpdateAchievementCriteria, SaveToDB and SendDirectMessage "
                "on the player only", "cc95d312a" },
    };

    constexpr bool IsValidScriptTable()
    {
        for (std::size_t i = 0; i < std::size(ScriptEntries); ++i)
        {
            ScriptAllowEntry const& entry = ScriptEntries[i];
            if (!entry.scriptName || !*entry.scriptName || entry.kind >= ScriptHookKind::Max)
                return false;

            if (entry.hook != Acore::MapThreading::ANY_HOOK
                && entry.hook >= HookTables[static_cast<uint8>(entry.kind)].count)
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

Acore::MapThreading::HookTable Acore::MapThreading::GetHookTable(ScriptHookKind kind)
{
    if (kind >= ScriptHookKind::Max)
        return { nullptr, 0 };

    return HookTables[static_cast<uint8>(kind)];
}

Acore::MapThreading::HookEntry const* Acore::MapThreading::FindHook(ScriptHookKind kind, uint16 hook)
{
    HookTable const table = GetHookTable(kind);
    if (hook >= table.count)
        return nullptr;

    return &table.entries[hook];
}

bool Acore::MapThreading::CanFireInColourPass(ScriptHookKind kind, uint16 hook)
{
    HookEntry const* entry = FindHook(kind, hook);
    return !entry || entry->pass == HookPass::ColourPass;
}

char const* Acore::MapThreading::GetScriptHookKindName(ScriptHookKind kind)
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
        case ScriptHookKind::Server:
            return "ServerScript";
        case ScriptHookKind::Group:
            return "GroupScript";
        case ScriptHookKind::Misc:
            return "MiscScript";
        case ScriptHookKind::Global:
            return "GlobalScript";
        case ScriptHookKind::Session:
            return "SessionScript";
        case ScriptHookKind::Unit:
            return "UnitScript";
        case ScriptHookKind::WorldObject:
            return "WorldObjectScript";
        case ScriptHookKind::Formula:
            return "FormulaScript";
        case ScriptHookKind::Pet:
            return "PetScript";
        case ScriptHookKind::MovementHandler:
            return "MovementHandlerScript";
        case ScriptHookKind::Loot:
            return "LootScript";
        case ScriptHookKind::Achievement:
            return "AchievementScript";
        case ScriptHookKind::Mail:
            return "MailScript";
        case ScriptHookKind::AllGameObject:
            return "AllGameObjectScript";
        case ScriptHookKind::DynamicObject:
            return "DynamicObjectScript";
        default:
            return "unknown script type";
    }
}

Acore::MapThreading::ScriptAllowTable Acore::MapThreading::GetScriptAllowTable()
{
    return { ScriptEntries, std::size(ScriptEntries) };
}

bool Acore::MapThreading::IsScriptEntryCertified(ScriptAllowEntry const& entry)
{
    return entry.scope != AllowScope::World && std::string_view(entry.certifiedAt) != UNCERTIFIED;
}

namespace
{
    using Acore::MapThreading::NamedScriptAllowEntry;

    using Acore::MapThreading::NamedScriptKind;

    // Scripts attached by name that are certified to run inside a colour pass. Any other creature or gameobject with a
    // ScriptName runs in the serial lane, and an aura script with interaction hooks makes its owner's hits and procs
    // run outside the colour passes. Scripts cannot use the threading API, so a certified script changes only the
    // object it runs for. Rows marked UNCERTIFIED record a review that refused the script.
    constexpr std::array NamedScriptEntries
    {
        NamedScriptAllowEntry{ "npc_chicken_cluck", NamedScriptKind::Creature, AllowScope::OwnedArea,
            "changes only itself (faction, quest-giver flag, evade); reads the emoting or questing player's quest status",
            "review:npc_chicken_cluckAI and its quest hooks write only me", "912541dea" },
        NamedScriptAllowEntry{ "npc_air_force_bots", NamedScriptKind::Creature, AllowScope::OwnedArea,
            "MoveInLineOfSight (run on the bot's owner) summons a guard (no script) at its own place; the guard's "
            "mark cast goes through Unit::CastSpell and its attack through Unit::AIAttackStartIfIdle, both of which "
            "run on the guard's owner; reads the guard's alive state, a stale answer costs one extra or skipped "
            "summon",
            "review:MoveInLineOfSight writes only SpawnedGUID and SpawnAssoc; the guard is changed only through "
            "owner-routed core calls", "6a66c39bd" },
        NamedScriptAllowEntry{ "npc_infernal_attacker", NamedScriptKind::Creature, AllowScope::Self,
            "changes only itself (display id, flags, random move); its caster learns of its death as its summoner",
            "review:Reset, SpellHit and UpdateAI write only me; no JustDied since 793515371", "793515371" },
        NamedScriptAllowEntry{ "npc_invis_infernal_caster", NamedScriptKind::Creature, AllowScope::OwnedArea,
            "summons at its own place; UpdateAI reads its attacker's display id and casts on it: an attacker close "
            "enough runs in the caster's grid task, a farther one runs serially on its own (the caster stays in its "
            "task), so the read sees no change during the pass and the cast's hit on it leaves the pass; the "
            "attacker's death reaches the caster on the caster's owner (SummonedCreatureDies)",
            "review:UpdateAI reads only its latest attacker's display id; Reset and SummonedCreatureDies summon here; "
            "a far summon gets LANE_CONTROLLER_GROUP itself (ControlledUnitFoldedLane), its root does not",
            "793515371" },
        NamedScriptAllowEntry{ "npc_mindless_ghoul", NamedScriptKind::Creature, AllowScope::OwnedArea,
            "changes only itself (corpse delay); reads the entry of the unit it may attack",
            "review:CanAIAttack and JustDied", "793515371" },
        NamedScriptAllowEntry{ "npc_q24545_wretched_ghoul", NamedScriptKind::Creature, AllowScope::OwnedArea,
            "changes only itself (flags, display, react state, self casts, its own events); reads the unit it may "
            "attack",
            "review:DoAction, Activate, Deactivate, JustDied and the SAC events write only me", "793515371" },
        NamedScriptAllowEntry{ "npc_enraged_spirit", NamedScriptKind::Creature, AllowScope::AnyDistance,
            "casts and schedules on itself; its death summons a soul (no script) at its place, sends it to a totem "
            "within 15 yd and casts on that totem, and credits the totem's owner, who can be far, on its owner",
            "review:JustDied writes only the new summon; DoKilledMonsterCredit queues through Map::RunOnOwner",
            "0b034845f" },
        NamedScriptAllowEntry{ "npc_rabid_thistle_bear", NamedScriptKind::Creature, AllowScope::AnyDistance,
            "changes only itself (entry, faction, follow, despawn); a trap within 5 yd credits the trap's owner, who "
            "can be far, on its owner; the follow check reads that player's distance (GetDistance2d, relaxed position "
            "loads) and its quest status only within 100 yd",
            "review:SpellHit and UpdateAI; DoKilledMonsterCredit queues through Map::RunOnOwner", "6a66c39bd" },
        NamedScriptAllowEntry{ "npc_mature_netherwing_drake", NamedScriptKind::Creature, AllowScope::AnyDistance,
            "changes only itself and the eaten carcass within 10 yd; looks for the carcass around its player only "
            "within 50 yd (GetDistance2d, relaxed position loads) and credits that player on its owner",
            "review:SpellHit, MovementInform and UpdateAI; DoKilledMonsterCredit queues through Map::RunOnOwner",
            "6a66c39bd" },
        NamedScriptAllowEntry{ "go_flames", NamedScriptKind::GameObject, AllowScope::OwnedArea,
            "every 3 s finds players within 0.3 yd and summons a world trigger (no script) at one of them, which "
            "casts Flames on itself",
            "review:go_flamesAI::UpdateAI writes only me and the new summon", "b04f03916" },
        NamedScriptAllowEntry{ "npc_aged_dying_ancient_kodo", NamedScriptKind::Creature, AllowScope::AnyDistance,
            "refused: makes its spell's caster cast, talks through Smeed's AI, credits group members at any distance",
            "review:SpellHit, MoveInLineOfSight and sGossipHello", Acore::MapThreading::UNCERTIFIED },
        NamedScriptAllowEntry{ "npc_nerubar_victim", NamedScriptKind::Creature, AllowScope::AnyDistance,
            "refused: its death makes the killing player, who can be far, cast and get quest credit",
            "review:JustDied calls player->CastSpell and KilledMonsterCredit", Acore::MapThreading::UNCERTIFIED },
        NamedScriptAllowEntry{ "npc_training_dummy", NamedScriptKind::Creature, AllowScope::AnyDistance,
            "refused: ends combat on both sides, its attacker's included, after 5 s without damage",
            "review:UpdateAI calls CombatReference::EndCombat", Acore::MapThreading::UNCERTIFIED },
    };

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

    // Spells a spell triggers are followed this deep
    constexpr uint32 TRIGGERED_SPELL_DEPTH = 2;

    // Whether every destination the spell's targets give comes from a nearest-entry search (TARGET_DEST_NEARBY_ENTRY).
    // When that search finds nothing the destination stays unset, at the map origin.
    bool HasOnlyNearbyDestination(SpellInfo const& spellInfo)
    {
        bool nearby = false;
        for (SpellEffectInfo const& effect : spellInfo.GetEffects())
        {
            if (!effect.IsEffect())
                continue;

            for (SpellImplicitTargetInfo const* target : { &effect.TargetA, &effect.TargetB })
            {
                if (target->GetObjectType() != TARGET_OBJECT_TYPE_DEST)
                    continue;

                if (target->GetSelectionCategory() != TARGET_SELECT_CATEGORY_NEARBY)
                    return false;

                nearby = true;
            }
        }

        return nearby;
    }

    // Whether the spell picks targets in an area or cone around its destination
    bool SearchesAroundDestination(uint32 spellId)
    {
        SpellInfo const* spellInfo = sSpellMgr->GetSpellInfo(spellId);
        if (!spellInfo)
            return false;

        for (SpellEffectInfo const& effect : spellInfo->GetEffects())
        {
            if (!effect.IsEffect())
                continue;

            for (SpellImplicitTargetInfo const* target : { &effect.TargetA, &effect.TargetB })
                if (target->GetReferenceType() == TARGET_REFERENCE_TYPE_DEST &&
                    (target->GetSelectionCategory() == TARGET_SELECT_CATEGORY_AREA ||
                        target->GetSelectionCategory() == TARGET_SELECT_CATEGORY_CONE))
                    return true;
        }

        return false;
    }

    // Whether casting the spell may search for targets farther than a grid task owns: a nearest-target search over
    // its range, or an area or cone search over its radius, wider than WidestSearchInOwnedArea, in the spell or in a
    // spell it triggers. Such a search reads grids other tasks change, and a cast with a cast time finishes from the
    // caster's own update, where it cannot be moved out of the pass.
    // A missile also counts when its destination comes only from a nearest-entry search and the spell it triggers
    // searches around that destination: Spell::EffectTriggerMissileSpell hands the destination on even when the
    // search found nothing, so the triggered spell searches around the map origin, from the caster's own update when
    // the missile lands.
    bool SearchesBeyondOwnedArea(uint32 spellId, uint32 depth)
    {
        SpellInfo const* spellInfo = sSpellMgr->GetSpellInfo(spellId);
        if (!spellInfo)
            return false;

        float const widest = Acore::MapThreading::WidestSearchInOwnedArea();
        float const range = std::max(spellInfo->GetMaxRange(false), spellInfo->GetMaxRange(true));
        bool const nearbyDestinationOnly = HasOnlyNearbyDestination(*spellInfo);
        for (SpellEffectInfo const& effect : spellInfo->GetEffects())
        {
            if (!effect.IsEffect())
                continue;

            for (SpellImplicitTargetInfo const* target : { &effect.TargetA, &effect.TargetB })
            {
                switch (target->GetSelectionCategory())
                {
                    case TARGET_SELECT_CATEGORY_NEARBY:
                        if (range > widest)
                            return true;
                        break;
                    case TARGET_SELECT_CATEGORY_AREA:
                    case TARGET_SELECT_CATEGORY_CONE:
                        if (effect.CalcRadius() > widest)
                            return true;
                        break;
                    default:
                        break;
                }
            }

            if (nearbyDestinationOnly && (effect.Effect == SPELL_EFFECT_TRIGGER_MISSILE ||
                effect.Effect == SPELL_EFFECT_TRIGGER_MISSILE_SPELL_WITH_VALUE) &&
                SearchesAroundDestination(effect.TriggerSpell))
                return true;

            if (effect.TriggerSpell && depth < TRIGGERED_SPELL_DEPTH &&
                SearchesBeyondOwnedArea(effect.TriggerSpell, depth + 1))
                return true;
        }

        return false;
    }

    // Timed action lists started by certified rows are followed this deep
    constexpr uint32 TIMED_ACTION_LIST_DEPTH = 2;

    // A random-range timed action list call over more ids than this counts as not certified
    constexpr uint32 TIMED_ACTION_LIST_RANGE = 64;

    bool AreRowsCertified(SmartAIEventList const& rows, uint32 depth);
    bool SummonsUncertifiedAI(uint32 spellId, uint32 depth, uint32 triggerDepth);

    // A creature a row summons enters the world inside the pass, so its AI's InitializeAI runs there before its own
    // lane applies, and its summon hooks run there when that lane is clear. The row is certified only when that AI
    // would be: a certified script or none, template spells inside the owned area that summon only certified AIs,
    // certified SmartAI rows. SmartAI rows are followed as deep as timed action lists.
    bool IsSummonedTemplateCertified(CreatureTemplate const& creatureTemplate, uint32 depth)
    {
        if (creatureTemplate.ScriptID && !Acore::MapThreading::IsNamedScriptCertified(
                Acore::MapThreading::NamedScriptKind::Creature, sObjectMgr->GetScriptName(creatureTemplate.ScriptID)))
            return false;

        for (uint32 const spellId : creatureTemplate.spells)
            if (spellId && (SearchesBeyondOwnedArea(spellId, 0) || SummonsUncertifiedAI(spellId, depth + 1, 0)))
                return false;

        if (creatureTemplate.AIName != "SmartAI")
            return true;

        if (depth >= TIMED_ACTION_LIST_DEPTH)
            return false;

        return AreRowsCertified(sSmartScriptMgr->GetScript(int32(creatureTemplate.Entry), SMART_SCRIPT_TYPE_CREATURE),
            depth + 1);
    }

    bool IsSummonedEntryCertified(uint32 entry, uint32 depth)
    {
        CreatureTemplate const* creatureTemplate = sObjectMgr->GetCreatureTemplate(entry);
        return !creatureTemplate || IsSummonedTemplateCertified(*creatureTemplate, depth);
    }

    // A summoned gameobject's AI starts in GameObject::Create, inside the pass, before its own lane applies
    bool IsGameObjectAICertified(GameObjectTemplate const& goTemplate, uint32 depth)
    {
        if (goTemplate.ScriptId && !Acore::MapThreading::IsNamedScriptCertified(
                Acore::MapThreading::NamedScriptKind::GameObject, sObjectMgr->GetScriptName(goTemplate.ScriptId)))
            return false;

        if (goTemplate.AIName != "SmartGameObjectAI")
            return true;

        if (depth >= TIMED_ACTION_LIST_DEPTH)
            return false;

        return AreRowsCertified(sSmartScriptMgr->GetScript(int32(goTemplate.entry), SMART_SCRIPT_TYPE_GAMEOBJECT),
            depth + 1);
    }

    // The row is certified only when the summoned gameobject's AI would be, and its linked trap's, which Create makes
    // too. A static transport is refused: it is a transport, not a plain gameobject.
    bool IsSummonedGameObjectCertified(uint32 entry, uint32 depth)
    {
        GameObjectTemplate const* goTemplate = sObjectMgr->GetGameObjectTemplate(entry);
        if (!goTemplate)
            return true;

        if (sObjectMgr->IsGameObjectStaticTransport(entry) || !IsGameObjectAICertified(*goTemplate, depth))
            return false;

        uint32 const linkedEntry = goTemplate->GetLinkedGameObjectEntry();
        if (!linkedEntry)
            return true;

        GameObjectTemplate const* linkedTemplate = sObjectMgr->GetGameObjectTemplate(linkedEntry);
        return !linkedTemplate || (!linkedTemplate->GetLinkedGameObjectEntry() &&
            !sObjectMgr->IsGameObjectStaticTransport(linkedEntry) && IsGameObjectAICertified(*linkedTemplate, depth));
    }

    // Whether the spell, or a spell it triggers (two deep), summons a creature or gameobject whose AI is not certified.
    // The summon's AI starts in the caster's task inside the pass, as for a row that summons it, before its own lane
    // applies. A summon followed deeper than timed action lists counts as not certified.
    bool SummonsUncertifiedAI(uint32 spellId, uint32 depth, uint32 triggerDepth)
    {
        SpellInfo const* spellInfo = sSpellMgr->GetSpellInfo(spellId);
        if (!spellInfo)
            return false;

        for (SpellEffectInfo const& effect : spellInfo->GetEffects())
        {
            if (!effect.IsEffect())
                continue;

            uint32 const entry = uint32(effect.MiscValue);
            switch (effect.Effect)
            {
                case SPELL_EFFECT_SUMMON:
                    if (entry && (depth > TIMED_ACTION_LIST_DEPTH || !IsSummonedEntryCertified(entry, depth)))
                        return true;
                    break;
                case SPELL_EFFECT_TRANS_DOOR:
                case SPELL_EFFECT_SUMMON_OBJECT_WILD:
                case SPELL_EFFECT_SUMMON_OBJECT_SLOT1:
                case SPELL_EFFECT_SUMMON_OBJECT_SLOT2:
                case SPELL_EFFECT_SUMMON_OBJECT_SLOT3:
                case SPELL_EFFECT_SUMMON_OBJECT_SLOT4:
                    if (entry && (depth > TIMED_ACTION_LIST_DEPTH || !IsSummonedGameObjectCertified(entry, depth)))
                        return true;
                    break;
                default:
                    break;
            }

            if (effect.TriggerSpell && triggerDepth < TRIGGERED_SPELL_DEPTH &&
                SummonsUncertifiedAI(effect.TriggerSpell, depth, triggerDepth + 1))
                return true;
        }

        return false;
    }

    // How far SmartScript::GetTargets searches the grid around the script's object for a target type, with the
    // defaults it applies; 0 for a type that searches nothing
    float GetTargetSearchRadius(SmartTarget const& target)
    {
        switch (target.type)
        {
            case SMART_TARGET_CREATURE_RANGE:
                return float(target.unitRange.maxDist);
            case SMART_TARGET_CREATURE_DISTANCE:
                return float(target.unitDistance.dist);
            case SMART_TARGET_GAMEOBJECT_RANGE:
                return float(target.goRange.maxDist);
            case SMART_TARGET_GAMEOBJECT_DISTANCE:
                return float(target.goDistance.dist);
            case SMART_TARGET_PLAYER_RANGE:
                return float(target.playerRange.maxDist);
            case SMART_TARGET_PLAYER_DISTANCE:
            case SMART_TARGET_CLOSEST_PLAYER:
            // searched with playerDistance.dist, which shares its field with playerWithAura.spellId
            case SMART_TARGET_PLAYER_WITH_AURA:
                return float(target.playerDistance.dist);
            case SMART_TARGET_CLOSEST_CREATURE:
                return float(target.unitClosest.dist ? target.unitClosest.dist : 100);
            case SMART_TARGET_CLOSEST_GAMEOBJECT:
                return float(target.goClosest.dist ? target.goClosest.dist : 100);
            case SMART_TARGET_CLOSEST_ENEMY:
                // Creature::SelectNearestTarget searches the visibility distance for 0
                return target.closestAttackable.maxDist ? float(target.closestAttackable.maxDist) :
                    MAX_VISIBILITY_DISTANCE;
            case SMART_TARGET_CLOSEST_FRIENDLY:
                return float(target.closestFriendly.maxDist);
            default:
                return 0.0f;
        }
    }

    // How far SmartScript::ProcessEvent searches the grid around the script's object to check the row's event; 0 for
    // an event that searches nothing
    float GetEventSearchRadius(SmartScriptHolder const& row)
    {
        switch (row.GetEventType())
        {
            case SMART_EVENT_FRIENDLY_HEALTH:
                return float(row.event.friendlyHealth.radius);
            case SMART_EVENT_FRIENDLY_IS_CC:
                return float(row.event.friendlyCC.radius);
            case SMART_EVENT_FRIENDLY_MISSING_BUFF:
                return float(row.event.missingBuff.radius);
            case SMART_EVENT_FRIENDLY_HEALTH_PCT:
                // the other target types search with the row's target, measured separately
                return row.GetTargetType() == SMART_TARGET_SELF || row.GetTargetType() == SMART_TARGET_ACTION_INVOKER ?
                    float(row.event.friendlyHealthPct.radius) : 0.0f;
            case SMART_EVENT_DISTANCE_CREATURE:
                // a spawn id is looked up in the map's store, an entry is searched for
                return row.event.distance.guid ? 0.0f : float(row.event.distance.dist);
            case SMART_EVENT_NEAR_PLAYERS:
                return float(row.event.nearPlayer.radius);
            case SMART_EVENT_NEAR_UNIT:
                return float(row.event.nearUnit.range);
            default:
                return 0.0f;
        }
    }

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
            if (!Acore::MapThreading::IsSmartEventCertified(static_cast<SMART_EVENT>(row.GetEventType())) ||
                !Acore::MapThreading::IsSmartActionCertified(static_cast<SMART_ACTION>(row.GetActionType())) ||
                !Acore::MapThreading::IsSmartTargetCertified(static_cast<SMARTAI_TARGETS>(row.GetTargetType())))
                return false;

            // A search wider than a grid task owns walks cells another task of the same colour changes
            float const widest = Acore::MapThreading::WidestSearchInOwnedArea();
            if (GetEventSearchRadius(row) > widest || GetTargetSearchRadius(row.target) > widest)
                return false;

            switch (row.GetActionType())
            {
                case SMART_ACTION_CAST:
                case SMART_ACTION_INVOKER_CAST:
                    if (SearchesBeyondOwnedArea(row.action.cast.spell, 0) ||
                        SummonsUncertifiedAI(row.action.cast.spell, depth, 0))
                        return false;
                    break;
                case SMART_ACTION_CROSS_CAST:
                {
                    // the casters are selected with a target type of their own
                    SmartTarget const casters(static_cast<SMARTAI_TARGETS>(row.action.crossCast.targetType),
                        row.action.crossCast.targetParam1, row.action.crossCast.targetParam2,
                        row.action.crossCast.targetParam3);
                    if (!Acore::MapThreading::IsSmartTargetCertified(casters.type) ||
                        GetTargetSearchRadius(casters) > widest ||
                        SearchesBeyondOwnedArea(row.action.crossCast.spell, 0) ||
                        SummonsUncertifiedAI(row.action.crossCast.spell, depth, 0))
                        return false;
                    break;
                }
                case SMART_ACTION_CALL_TIMED_ACTIONLIST:
                    if (!isListCertified(row.action.timedActionList.id))
                        return false;
                    break;
                case SMART_ACTION_SUMMON_CREATURE:
                    if (!IsSummonedEntryCertified(row.action.summonCreature.creature, depth))
                        return false;
                    break;
                case SMART_ACTION_SUMMON_GO:
                    if (!IsSummonedGameObjectCertified(row.action.summonGO.entry, depth))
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

bool Acore::MapThreading::IsNamedScriptCertified(NamedScriptKind kind, std::string_view scriptName)
{
    if (scriptName.empty())
        return false;

    for (NamedScriptAllowEntry const& entry : NamedScriptEntries)
        if (entry.kind == kind && scriptName == entry.scriptName)
            return entry.scope != AllowScope::World && std::string_view(entry.certifiedAt) != UNCERTIFIED;

    return false;
}

bool Acore::MapThreading::AreSmartRowsCertified(SmartAIEventList const& rows)
{
    return AreRowsCertified(rows, 0);
}

bool Acore::MapThreading::IsSummonedCreatureCertified(CreatureTemplate const& creatureTemplate)
{
    return IsSummonedTemplateCertified(creatureTemplate, 0);
}

bool Acore::MapThreading::SpellSearchesBeyondOwnedArea(uint32 spellId)
{
    return SearchesBeyondOwnedArea(spellId, 0);
}

uint8 Acore::MapThreading::GetScriptLaneReasons(Creature* creature, bool scriptedAI)
{
    uint8 reasons = 0;

    // A pet always gets PetAI; any other creature with a ScriptName runs its CreatureScript's hooks
    bool const scripted = scriptedAI || (!creature->IsPet() && creature->GetScriptId());
    if (scripted && !IsNamedScriptCertified(NamedScriptKind::Creature, creature->GetScriptName()))
        reasons |= LANE_SCRIPTED;

    // The generic AIs cast the creature's template spells
    for (uint32 const spellId : creature->m_spells)
        if (spellId && (SearchesBeyondOwnedArea(spellId, 0) || SummonsUncertifiedAI(spellId, 0, 0)))
            reasons |= LANE_SCRIPTED;

    // Every other AI is one of the core's generic classes (NullCreatureAI, AggressorAI, PetAI, TotemAI, CombatAI,
    // ...); SmartAI is generic only as far as its rows are
    if (SmartAI* smartAI = dynamic_cast<SmartAI*>(creature->AI()))
        if (!AreSmartRowsCertified(smartAI->GetScript()->GetEvents()))
            reasons |= LANE_SMART_ROWS;

    return reasons;
}

uint8 Acore::MapThreading::GetScriptLaneReasons(GameObject* go, bool scriptedAI)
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
