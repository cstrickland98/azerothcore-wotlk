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

#ifndef ACORE_SPELLAURAS_H
#define ACORE_SPELLAURAS_H

#include "ProtectionTags.h"
#include "SpellAuraDefines.h"
#include "Synchronized.h"
#include "Unit.h"
#include <cstddef>
#include <optional>
#include <utility>

class Unit;
class SpellInfo;
struct SpellModifier;
struct ProcTriggerSpell;
struct SpellProcEntry;

// forward decl
class AuraEffect;
class Aura;
class DynamicObject;
class AuraScript;

namespace Acore::MapThreading::Detail
{
    struct Deleter;
}

class AuraApplication
{
    friend class Aura; // Aura::UpdateTargetMap manages paladin aura effect suppression
    // freed through Acore::MapThreading::DeferDelete or with its aura
    friend struct Acore::MapThreading::Detail::Deleter;
    friend void Unit::_ApplyAura(AuraApplication* aurApp, uint8 effMask);
    friend void Unit::_UnapplyAura(AuraApplicationMap::iterator& i, AuraRemoveMode removeMode);
    friend void Unit::_ApplyAuraEffect(Aura* aura, uint8 effIndex);
    friend void Unit::RemoveAura(AuraApplication* aurApp, AuraRemoveMode mode);
    friend AuraApplication* Unit::_CreateAuraApplication(Aura* aura, uint8 effMask);
private:
    ACORE_OWNER_ONLY Unit* const _target;
    ACORE_OWNER_ONLY Aura* const _base;
    AuraRemoveMode _removeMode: 8;                 // Store info for know remove aura reason
    uint8 _slot;                                   // Aura slot on unit
    uint8 _flags;                                  // Aura info flag
    uint8 _effectsToApply;                         // Used only at spell hit to determine which effect should be applied
    bool _needClientUpdate: 1;

    // xinef: stacking
    uint8 _disableMask;

    explicit AuraApplication(Unit* target, Unit* caster, Aura* base, uint8 effMask);
    void _Remove();
protected:
    // Not public: an application removed from its target may still be held by another thread of a map update
    ~AuraApplication() = default;
private:
    void _InitFlags(Unit* caster, uint8 effMask);
    void _HandleEffect(uint8 effIndex, bool apply);
public:
    Unit* GetTarget() const { return _target; }
    Aura* GetBase() const { return _base; }

    uint8 GetSlot() const { return _slot; }
    uint8 GetFlags() const { return _flags; }
    uint8 GetEffectMask() const { return _flags & (AFLAG_EFF_INDEX_0 | AFLAG_EFF_INDEX_1 | AFLAG_EFF_INDEX_2); }
    bool HasEffect(uint8 effect) const { ASSERT(effect < MAX_SPELL_EFFECTS); return (_flags & (1 << effect)) != 0; }
    bool IsPositive() const { return (_flags & AFLAG_POSITIVE) != 0; }
    bool IsSelfcasted() const { return (_flags & AFLAG_CASTER) != 0; }
    uint8 GetEffectsToApply() const { return _effectsToApply; }

    void SetRemoveMode(AuraRemoveMode mode) { _removeMode = mode; }
    AuraRemoveMode GetRemoveMode() const {return _removeMode;}

    void SetNeedClientUpdate() { _needClientUpdate = true; _target->SetNeedAuraClientUpdate(); }
    bool IsNeedClientUpdate() const { return _needClientUpdate;}
    void BuildUpdatePacket(ByteBuffer& data, bool remove) const;
    void ClientUpdate(bool remove = false);

    // xinef: stacking
    bool IsActive(uint8 effIdx) { return ((1 << effIdx) & _disableMask) == 0; }
    void SetDisableMask(uint8 effIdx) { _disableMask |= 1 << effIdx; }
    void RemoveDisableMask(uint8 effIdx) { _disableMask &= ~(1 << effIdx); }
};

class Aura
{
    friend Aura* Unit::_TryStackingOrRefreshingExistingAura(SpellInfo const* newAura, uint8 effMask, Unit* caster, int32* baseAmount, Item* castItem, ObjectGuid casterGUID, bool noPeriodicReset);
    // freed through Acore::MapThreading::DeferDelete or with its owner
    friend struct Acore::MapThreading::Detail::Deleter;
public:
    typedef std::map<ObjectGuid, AuraApplication*> ApplicationMap;

    // The applications as GetApplicationMap hands them out: the aura's own map where only one thread reaches it, a
    // copy taken under the lock where several can. Iterate it within the call that got it; never change the aura's
    // applications while iterating it (use CopyApplicationMap for that).
    class ApplicationMapView
    {
    public:
        explicit ApplicationMapView(ApplicationMap const& applications) : _applications(&applications) { }
        explicit ApplicationMapView(ApplicationMap&& copy) : _copy(std::move(copy)), _applications(&*_copy) { }

        // Neither copied nor moved: _applications may point into _copy
        ApplicationMapView(ApplicationMapView const&) = delete;
        ApplicationMapView& operator=(ApplicationMapView const&) = delete;

        [[nodiscard]] ApplicationMap::const_iterator begin() const { return _applications->begin(); }
        [[nodiscard]] ApplicationMap::const_iterator end() const { return _applications->end(); }
        [[nodiscard]] bool empty() const { return _applications->empty(); }
        [[nodiscard]] std::size_t size() const { return _applications->size(); }

        // For callers that store an ApplicationMap: they get their own copy
        operator ApplicationMap const&() const { return *_applications; }

    private:
        std::optional<ApplicationMap> _copy;
        ApplicationMap const* _applications;
    };

    static uint8 BuildEffectMaskForOwner(SpellInfo const* spellProto, uint8 avalibleEffectMask, WorldObject* owner);
    static Aura* TryRefreshStackOrCreate(SpellInfo const* spellproto, uint8 tryEffMask, WorldObject* owner, Unit* caster, int32* baseAmount = nullptr, Item* castItem = nullptr, ObjectGuid casterGUID = ObjectGuid::Empty, bool* refresh = nullptr, bool periodicReset = false);
    static Aura* TryCreate(SpellInfo const* spellproto, uint8 effMask, WorldObject* owner, Unit* caster, int32* baseAmount = nullptr, Item* castItem = nullptr, ObjectGuid casterGUID = ObjectGuid::Empty, ObjectGuid itemGUID = ObjectGuid::Empty);
    static Aura* Create(SpellInfo const* spellproto, uint8 effMask, WorldObject* owner, Unit* caster, int32* baseAmount, Item* castItem, ObjectGuid casterGUID, ObjectGuid itemGUID = ObjectGuid::Empty);
    explicit Aura(SpellInfo const* spellproto, WorldObject* owner, Unit* caster, Item* castItem, ObjectGuid casterGUID, ObjectGuid itemGUID = ObjectGuid::Empty);
    void _InitEffects(uint8 effMask, Unit* caster, int32* baseAmount);

    SpellInfo const* GetSpellInfo() const { return m_spellInfo; }
    uint32 GetId() const;

    ObjectGuid GetCastItemGUID() const { return m_castItemGuid; }
    uint32 GetCastItemEntry() const { return m_castItemEntry; }
    ObjectGuid GetCasterGUID() const { return m_casterGuid; }
    Unit* GetCaster() const;
    WorldObject* GetOwner() const { return m_owner; }
    Unit* GetUnitOwner() const { ASSERT(GetType() == UNIT_AURA_TYPE); return (Unit*)m_owner; }
    DynamicObject* GetDynobjOwner() const { ASSERT(GetType() == DYNOBJ_AURA_TYPE); return (DynamicObject*)m_owner; }

    AuraObjectType GetType() const;

    virtual void _ApplyForTarget(Unit* target, Unit* caster, AuraApplication* auraApp);
    virtual void _UnapplyForTarget(Unit* target, Unit* caster, AuraApplication* auraApp);
    void _Remove(AuraRemoveMode removeMode);
    virtual void Remove(AuraRemoveMode removeMode = AURA_REMOVE_BY_DEFAULT) = 0;

    virtual void FillTargetMap(std::map<Unit*, uint8>& targets, Unit* caster) = 0;
    void UpdateTargetMap(Unit* caster, bool apply = true);

    void _RegisterForTargets() {Unit* caster = GetCaster(); UpdateTargetMap(caster, false);}
    void ApplyForTargets() {Unit* caster = GetCaster(); UpdateTargetMap(caster, true);}
    void _ApplyEffectForTargets(uint8 effIndex);

    void UpdateOwner(uint32 diff, WorldObject* owner);
    void Update(uint32 diff, Unit* caster);

    time_t GetApplyTime() const { return m_applyTime; }
    bool HasCasterDiedSinceApply(Unit const* caster) const;
    int32 GetMaxDuration() const { return m_maxDuration; }
    void SetMaxDuration(int32 duration) { m_maxDuration = duration; }
    int32 CalcMaxDuration() const { return CalcMaxDuration(GetCaster()); }
    int32 CalcMaxDuration(Unit* caster) const;
    int32 GetDuration() const { return m_duration; }
    void SetDuration(int32 duration, bool withMods = false);    /// @todo - Look to convert to std::chrono
    void RefreshDuration(bool withMods = false);
    void RefreshTimers(bool periodicReset = false);
    void RefreshTimersWithMods();
    bool IsExpired() const { return !GetDuration();}
    bool IsPermanent() const { return GetMaxDuration() == -1; }

    uint8 GetCharges() const { return m_procCharges; }
    void SetCharges(uint8 charges);
    uint8 CalcMaxCharges(Unit* caster) const;
    uint8 CalcMaxCharges() const { return CalcMaxCharges(GetCaster()); }
    bool ModCharges(int32 num, AuraRemoveMode removeMode = AURA_REMOVE_BY_DEFAULT);
    bool DropCharge(AuraRemoveMode removeMode = AURA_REMOVE_BY_DEFAULT) { return ModCharges(-1, removeMode); }

    uint8 GetStackAmount() const { return m_stackAmount; }
    void SetStackAmount(uint8 num);
    bool ModStackAmount(int32 num, AuraRemoveMode removeMode = AURA_REMOVE_BY_DEFAULT, bool periodicReset = false);

    void RefreshSpellMods();

    uint8 GetCasterLevel() const { return m_casterLevel; }

    bool HasMoreThanOneEffectForType(AuraType auraType) const;
    bool IsArea() const;
    bool IsOwnerOnlyUnitAura() const; // every effect is SPELL_EFFECT_APPLY_AURA, so the owner is the only target
    bool IsStaticOnOwner() const; // permanent, applied to the owner alone, nothing to update per tick
    void InvalidateStaticOnOwner(); // called by every writer of what IsStaticOnOwner reads
    bool IsKnownStaticOnOwner() const { return m_staticOnOwner == 1; }
    bool IsPassive() const;
    bool IsDeathPersistent() const;
    bool IsRemovedOnShapeLost(Unit* target) const;
    bool CanBeSaved() const;
    bool IsRemoved() const { return m_isRemoved; }
    bool CanBeSentToClient() const;
    // Single cast aura helpers
    bool IsSingleTarget() const {return m_isSingleTarget; }
    bool IsSingleTargetWith(Aura const* aura) const;
    void SetIsSingleTarget(bool val) { m_isSingleTarget = val; }
    void UnregisterSingleTarget();
    int32 CalcDispelChance(Unit* auraTarget, bool offensive) const;

    void SetLoadedState(int32 maxduration, int32 duration, int32 charges, uint8 stackamount, uint8 recalculateMask, int32* amount);

    // helpers for aura effects
    bool HasEffect(uint8 effIndex) const { return bool(GetEffect(effIndex)); }
    bool HasEffectType(AuraType type) const;
    AuraEffect* GetEffect(uint8 effIndex) const { ASSERT (effIndex < MAX_SPELL_EFFECTS); return m_effects[effIndex]; }
    uint8 GetEffectMask() const { uint8 effMask = 0; for (uint8 i = 0; i < MAX_SPELL_EFFECTS; ++i) if (m_effects[i]) effMask |= 1 << i; return effMask; }
    void RecalculateAmountOfEffects();
    void HandleAllEffects(AuraApplication* aurApp, uint8 mode, bool apply);

    // Helpers for targets
    // m_applications is written by the owner's task and, through Unit::_UnapplyAura, by the
    // task of every application target (which may be far from the owner on a map updated by
    // several threads), so every access goes through its lock. The accessors below copy or
    // look up under the lock; never call into a target while holding it.
    // GetApplicationMap copies only when the owner's map updates in colour passes, and iterates in place otherwise.
    ApplicationMapView GetApplicationMap() const;
    // Always a copy taken under the lock: for loops that may remove applications while they run
    ApplicationMap CopyApplicationMap() const { return m_applications.Lock()->map; }
    void GetApplicationList(std::list<AuraApplication*>& applicationList) const;
    // applications having effect effIndex (AuraEffect::GetApplicationList / GetTargetList)
    void GetApplicationListForEffect(uint8 effIndex, std::list<AuraApplication*>& applicationList) const;
    void GetTargetListForEffect(uint8 effIndex, std::list<Unit*>& targetList) const;
    // Like GetApplicationMap, these take the lock only when the owner's map updates in colour passes
    AuraApplication const* GetApplicationOfTarget(ObjectGuid guid) const;
    AuraApplication* GetApplicationOfTarget(ObjectGuid guid);
    bool IsAppliedOnTarget(ObjectGuid guid) const { return GetApplicationOfTarget(guid) != nullptr; }
    // an unapply of an application whose target the running map task may not write was queued
    // to the end of the pass; the aura must not be deleted before it ran (Unit::_DeleteRemovedAuras)
    bool HasPendingRemoteUnapply() const { return m_pendingRemoteUnapplies != 0; }
    // A periodic tick of this aura was queued to the end of the colour pass (AuraEffect::Update). Until it ran the
    // aura is not deleted (Unit::_DeleteRemovedAuras) nor removed on expiry by its owner's update, so the tick lands
    // on the same effect and application as it would have inline, even as the aura's last tick.
    bool HasPendingDeferredTick() const { return m_pendingDeferredTicks != 0; }
    void HoldForDeferredTick() { ++m_pendingDeferredTicks; }
    // Called by the queued tick once it ran; the last one removes an expired aura, as its owner's update would have
    void ReleaseDeferredTick();

    void SetNeedClientUpdateForTargets() const;
    void HandleAuraSpecificMods(AuraApplication const* aurApp, Unit* caster, bool apply, bool onReapply);
    bool CanBeAppliedOn(Unit* target);
    bool CheckAreaTarget(Unit* target);
    bool CanStackWith(Aura const* existingAura) const;
    bool IsAuraStronger(Aura const* newAura) const;

    // Proc system
    bool IsProcOnCooldown(TimePoint now) const;
    void AddProcCooldown(TimePoint cooldownEnd);
    void AddProcCooldown(SpellProcEntry const* procEntry, TimePoint now);
    void ResetProcCooldown();
    bool IsUsingCharges() const { return m_isUsingCharges; }
    void SetUsingCharges(bool val) { m_isUsingCharges = val; }
    void PrepareProcToTrigger(AuraApplication* aurApp, ProcEventInfo& eventInfo, TimePoint now);
    uint8 GetProcEffectMask(AuraApplication* aurApp, ProcEventInfo& eventInfo, TimePoint now) const;
    float CalcProcChance(SpellProcEntry const& procEntry, ProcEventInfo& eventInfo) const;
    void TriggerProcOnEvent(uint8 procEffectMask, AuraApplication* aurApp, ProcEventInfo& eventInfo);
    void ConsumeProcCharges(SpellProcEntry const* procEntry);

    // AuraScript
    void LoadScripts();
    // Whether a loaded script runs code while the aura interacts (proc, absorb, amount, periodic) without an entry on
    // the map-threading allowlist; the owner counts such auras (Unit::HasSerialInteractionAuras). Set by LoadScripts,
    // only while colour passes are configured.
    [[nodiscard]] bool HasSerialInteractionScripts() const { return m_serialInteractionScripts; }
    bool CallScriptCheckAreaTargetHandlers(Unit* target);
    void CallScriptDispel(DispelInfo* dispelInfo);
    void CallScriptAfterDispel(DispelInfo* dispelInfo);
    bool CallScriptEffectApplyHandlers(AuraEffect const* aurEff, AuraApplication const* aurApp, AuraEffectHandleModes mode);
    bool CallScriptEffectRemoveHandlers(AuraEffect const* aurEff, AuraApplication const* aurApp, AuraEffectHandleModes mode);
    void CallScriptAfterEffectApplyHandlers(AuraEffect const* aurEff, AuraApplication const* aurApp, AuraEffectHandleModes mode);
    void CallScriptAfterEffectRemoveHandlers(AuraEffect const* aurEff, AuraApplication const* aurApp, AuraEffectHandleModes mode);
    // The After apply (apply) or After remove handlers of aurEff: now, or at the end of the pass when they may act on
    // a caster the running grid task may not change (on another map: at the end of the tick)
    void CallScriptAfterEffectHandlers(AuraEffect const* aurEff, AuraApplication const* aurApp,
        AuraEffectHandleModes mode, bool apply);
    // Whether a loaded script has an After apply (apply) or After remove handler for aurEff
    [[nodiscard]] bool HasAfterEffectHandler(AuraEffect const* aurEff, bool apply) const;
    bool CallScriptEffectPeriodicHandlers(AuraEffect const* aurEff, AuraApplication const* aurApp);
    void CallScriptEffectUpdatePeriodicHandlers(AuraEffect* aurEff);
    void CallScriptEffectCalcAmountHandlers(AuraEffect const* aurEff, int32& amount, bool& canBeRecalculated);
    void CallScriptEffectCalcPeriodicHandlers(AuraEffect const* aurEff, bool& isPeriodic, int32& amplitude);
    void CallScriptEffectCalcSpellModHandlers(AuraEffect const* aurEff, SpellModifier*& spellMod);
    void CallScriptEffectAbsorbHandlers(AuraEffect* aurEff, AuraApplication const* aurApp, DamageInfo& dmgInfo, uint32& absorbAmount, bool& defaultPrevented);
    void CallScriptEffectAfterAbsorbHandlers(AuraEffect* aurEff, AuraApplication const* aurApp, DamageInfo& dmgInfo, uint32& absorbAmount);
    void CallScriptEffectManaShieldHandlers(AuraEffect* aurEff, AuraApplication const* aurApp, DamageInfo& dmgInfo, uint32& absorbAmount, bool& defaultPrevented);
    void CallScriptEffectAfterManaShieldHandlers(AuraEffect* aurEff, AuraApplication const* aurApp, DamageInfo& dmgInfo, uint32& absorbAmount);
    void CallScriptEffectSplitHandlers(AuraEffect* aurEff, AuraApplication const* aurApp, DamageInfo& dmgInfo, uint32& splitAmount);

    // Spell Proc Hooks
    bool CallScriptCheckProcHandlers(AuraApplication const* aurApp, ProcEventInfo& eventInfo);
    bool CallScriptCheckEffectProcHandlers(AuraEffect const* aurEff, AuraApplication const* aurApp, ProcEventInfo& eventInfo);
    bool CallScriptPrepareProcHandlers(AuraApplication const* aurApp, ProcEventInfo& eventInfo);
    bool CallScriptProcHandlers(AuraApplication const* aurApp, ProcEventInfo& eventInfo);
    void CallScriptAfterProcHandlers(AuraApplication const* aurApp, ProcEventInfo& eventInfo);
    bool CallScriptEffectProcHandlers(AuraEffect const* aurEff, AuraApplication const* aurApp, ProcEventInfo& eventInfo);
    void CallScriptAfterEffectProcHandlers(AuraEffect const* aurEff, AuraApplication const* aurApp, ProcEventInfo& eventInfo);

    AuraScript* GetScriptByName(std::string const& scriptName) const;

    template <class Script>
    Script* GetScript(std::string const& scriptName) const
    {
        return dynamic_cast<Script*>(GetScriptByName(scriptName));
    }

    ACORE_OWNER_ONLY std::list<AuraScript*> m_loadedScripts;

    virtual std::string GetDebugInfo() const;

    void SetTriggeredByAuraSpellInfo(SpellInfo const* triggeredByAuraSpellInfo);
    SpellInfo const* GetTriggeredByAuraSpellInfo() const;

private:
    // Frees the applications removed from their targets. A target in another grid task may still hold one during
    // the running pass, so they go through Acore::MapThreading::DeferDelete; from the destructor (ownerDestroyed) they
    // are the aura's private sub-objects and are freed at once.
    void _DeleteRemovedApplications(bool ownerDestroyed = false);

protected:
    // Not public: a removed aura may still be held by another thread of a map update. Freed through
    // Acore::MapThreading::DeferDelete, or by its owner's destructor (Acore::MapThreading::FreeWithOwner).
    virtual ~Aura();

    SpellInfo const* const m_spellInfo;
    ObjectGuid const m_casterGuid;
    ObjectGuid const m_castItemGuid;                    // it is NOT safe to keep a pointer to the item because it may get deleted
    uint32 const m_castItemEntry;                       // when deleted, we could retrieve some information from template instead
    time_t const m_applyTime;
    Milliseconds m_refreshTime;                         // last apply or refresh, m_applyTime stays at the first one
    ACORE_OWNER_ONLY WorldObject* const m_owner;

    int32 m_maxDuration;                                // Max aura duration
    int32 m_duration;                                   // Current time
    int32 m_timeCla;                                    // Timer for power per sec calcultion
    int32 m_updateTargetMapInterval;                    // Timer for UpdateTargetMapOfEffect

    uint8 const m_casterLevel;                          // Aura level (store caster level for correct show level dep amount)
    uint8 m_procCharges;                                // Aura charges (0 for infinite)
    uint8 m_stackAmount;                                // Aura stack amount
    int8 m_staticOnOwner = -1;                          // cached IsStaticOnOwner(): -1 unknown, 0 no, 1 yes
    bool m_serialInteractionScripts = false;            // see HasSerialInteractionScripts

    ACORE_OWNER_ONLY AuraEffect* m_effects[3];
    // The applications by target, and those unapplied but not freed yet (_DeleteRemovedApplications)
    struct Applications
    {
        ApplicationMap map;
        Unit::AuraApplicationList removed;
    };
    Acore::Synchronized<Applications> m_applications;
    // Whether reading m_applications needs its lock: only where a far target's task can unapply concurrently, on a
    // map that updates in colour passes (a per-map constant), or for an owner without a map
    [[nodiscard]] bool ApplicationsNeedLock() const;
    // queued ops that hold this aura and have not run yet: QueueRemoteUnapply, QueueSerialRetarget,
    // CallScriptAfterEffectHandlers (owner task / serial step only)
    uint32 m_pendingRemoteUnapplies = 0;
    bool m_serialRetargetQueued = false;                // a QueueSerialRetarget op is queued (owner task only)
    uint32 m_pendingDeferredTicks = 0;                  // queued periodic ticks not run yet (owner task / serial step)

    // whether the running map task may write target now (always true outside a colour pass)
    bool CanWriteTargetNow(Unit const* target) const;
    // unapplies aurApp from its target, which the running task may not write, in the end of the pass
    void QueueRemoteUnapply(AuraApplication* aurApp, AuraRemoveMode removeMode);
    // UpdateTargetMap again at the end of the pass, once per pass: for a target in the serial lane inside the task's
    // owned area, whose code may not run in the pass (applying, re-adding or removing the aura runs its scripts)
    void QueueSerialRetarget();

    bool m_isRemoved: 1;
    bool m_isSingleTarget: 1;                       // true if it's a single target spell and registered at caster - can change at spell steal for example
    bool m_isUsingCharges: 1;

    TimePoint m_procCooldown;

private:
    SpellInfo const* m_triggeredByAuraSpellInfo;
};

class UnitAura : public Aura
{
    friend Aura* Aura::Create(SpellInfo const* spellproto, uint8 effMask, WorldObject* owner, Unit* caster, int32* baseAmount, Item* castItem, ObjectGuid casterGUID, ObjectGuid itemGUID);

protected:
    explicit UnitAura(SpellInfo const* spellproto, uint8 effMask, WorldObject* owner, Unit* caster, int32* baseAmount, Item* castItem, ObjectGuid casterGUID, ObjectGuid itemGUID = ObjectGuid::Empty);

public:
    void _ApplyForTarget(Unit* target, Unit* caster, AuraApplication* aurApp) override;
    void _UnapplyForTarget(Unit* target, Unit* caster, AuraApplication* aurApp) override;

    void Remove(AuraRemoveMode removeMode = AURA_REMOVE_BY_DEFAULT) override;

    void FillTargetMap(std::map<Unit*, uint8>& targets, Unit* caster) override;

    // Allow Apply Aura Handler to modify and access m_AuraDRGroup
    void SetDiminishGroup(DiminishingGroup group) { m_AuraDRGroup = group; }
    DiminishingGroup GetDiminishGroup() const { return m_AuraDRGroup; }

private:
    DiminishingGroup m_AuraDRGroup: 8;              // Diminishing
};

class DynObjAura : public Aura
{
    friend Aura* Aura::Create(SpellInfo const* spellproto, uint8 effMask, WorldObject* owner, Unit* caster, int32* baseAmount, Item* castItem, ObjectGuid casterGUID, ObjectGuid itemGUID);

protected:
    explicit DynObjAura(SpellInfo const* spellproto, uint8 effMask, WorldObject* owner, Unit* caster, int32* baseAmount, Item* castItem, ObjectGuid casterGUID, ObjectGuid itemGUID = ObjectGuid::Empty);

public:
    void Remove(AuraRemoveMode removeMode = AURA_REMOVE_BY_DEFAULT) override;

    void FillTargetMap(std::map<Unit*, uint8>& targets, Unit* caster) override;
};
#endif
