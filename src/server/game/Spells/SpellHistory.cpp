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

#include "SpellHistory.h"
#include "ArenaSpectator.h"
#include "DBCStores.h"
#include "DatabaseEnv.h"
#include "Item.h"
#include "MapThreading.h"
#include "ObjectMgr.h"
#include "Pet.h"
#include "Player.h"
#include "Spell.h"
#include "SpellInfo.h"
#include "SpellMgr.h"
#include <set>

SpellHistory::Clock::duration const SpellHistory::InfinityCooldownDelay = std::chrono::duration_cast<SpellHistory::Clock::duration>(std::chrono::seconds(MONTH));

template<>
struct SpellHistory::PersistenceHelper<Player>
{
    static CharacterDatabaseStatements const CooldownsDeleteStatement = CHAR_DEL_CHAR_SPELL_COOLDOWN;
    static CharacterDatabaseStatements const CooldownsInsertStatement = CHAR_INS_CHAR_SPELL_COOLDOWN;

    static void SetIdentifier(PreparedStatementBase* stmt, uint8 index, Unit* owner) { stmt->SetData(index, owner->GetGUID().GetCounter()); }

    static bool ReadCooldown(Field* fields, uint32* spellId, CooldownEntry* cooldownEntry)
    {
        *spellId = fields[0].Get<uint32>();
        if (!sSpellMgr->GetSpellInfo(*spellId))
            return false;

        cooldownEntry->SpellId = *spellId;
        cooldownEntry->CooldownEnd = Clock::from_time_t(time_t(fields[2].Get<uint32>()));
        cooldownEntry->ItemId = fields[1].Get<uint32>();
        cooldownEntry->CategoryId = fields[3].Get<uint32>();
        cooldownEntry->CategoryEnd = Clock::from_time_t(time_t(fields[4].Get<uint32>()));
        return true;
    }

    static void WriteCooldown(PreparedStatementBase* stmt, uint8& index, CooldownStorageType::value_type const& cooldown)
    {
        stmt->SetData(index++, cooldown.first);
        stmt->SetData(index++, cooldown.second.ItemId);
        stmt->SetData(index++, uint32(Clock::to_time_t(cooldown.second.CooldownEnd)));
        stmt->SetData(index++, cooldown.second.CategoryId);
        stmt->SetData(index++, uint32(Clock::to_time_t(cooldown.second.CategoryEnd)));
    }
};

template<>
struct SpellHistory::PersistenceHelper<Pet>
{
    static CharacterDatabaseStatements const CooldownsDeleteStatement = CHAR_DEL_PET_SPELL_COOLDOWNS;
    static CharacterDatabaseStatements const CooldownsInsertStatement = CHAR_INS_PET_SPELL_COOLDOWN;

    static void SetIdentifier(PreparedStatementBase* stmt, uint8 index, Unit* owner) { stmt->SetData(index, owner->GetCharmInfo()->GetPetNumber()); }

    static bool ReadCooldown(Field* fields, uint32* spellId, CooldownEntry* cooldownEntry)
    {
        *spellId = fields[0].Get<uint32>();
        if (!sSpellMgr->GetSpellInfo(*spellId))
            return false;

        cooldownEntry->SpellId = *spellId;
        cooldownEntry->CooldownEnd = Clock::from_time_t(time_t(fields[1].Get<uint32>()));
        cooldownEntry->ItemId = 0;
        cooldownEntry->CategoryId = fields[2].Get<uint32>();
        cooldownEntry->CategoryEnd = Clock::from_time_t(time_t(fields[3].Get<uint32>()));
        return true;
    }

    static void WriteCooldown(PreparedStatementBase* stmt, uint8& index, CooldownStorageType::value_type const& cooldown)
    {
        stmt->SetData(index++, cooldown.first);
        stmt->SetData(index++, uint32(Clock::to_time_t(cooldown.second.CooldownEnd)));
        stmt->SetData(index++, cooldown.second.CategoryId);
        stmt->SetData(index++, uint32(Clock::to_time_t(cooldown.second.CategoryEnd)));
    }
};

template<class OwnerType>
void SpellHistory::LoadFromDB(PreparedQueryResult cooldownsResult)
{
    typedef PersistenceHelper<OwnerType> StatementInfo;

    if (cooldownsResult)
    {
        do
        {
            uint32 spellId;
            CooldownEntry cooldown;
            if (StatementInfo::ReadCooldown(cooldownsResult->Fetch(), &spellId, &cooldown))
            {
                WithData([spellId, &cooldown](Data& data)
                {
                    CooldownEntry& entry = data.SpellCooldowns[spellId];
                    entry = cooldown;
                    LinkCategoryCooldown(data, entry);
                });
            }
        } while (cooldownsResult->NextRow());
    }
}

template<class OwnerType>
void SpellHistory::SaveToDB(CharacterDatabaseTransaction trans)
{
    typedef PersistenceHelper<OwnerType> StatementInfo;

    uint8 index = 0;
    CharacterDatabasePreparedStatement* stmt = CharacterDatabase.GetPreparedStatement(StatementInfo::CooldownsDeleteStatement);
    StatementInfo::SetIdentifier(stmt, index++, _owner);
    trans->Append(stmt);

    std::vector<CooldownStorageType::value_type> const cooldowns = WithData([](Data const& data)
    {
        std::vector<CooldownStorageType::value_type> saved;
        for (auto const& p : data.SpellCooldowns)
            if (!p.second.OnHold)
                saved.push_back(p);

        return saved;
    });

    for (auto const& p : cooldowns)
    {
        index = 0;
        stmt = CharacterDatabase.GetPreparedStatement(StatementInfo::CooldownsInsertStatement);
        StatementInfo::SetIdentifier(stmt, index++, _owner);
        StatementInfo::WriteCooldown(stmt, index, p);
        trans->Append(stmt);
    }
}

void SpellHistory::Update()
{
    Clock::time_point now = GameTime::GetSystemTime();
    WithData([now](Data& data)
    {
        for (auto itr = data.CategoryCooldowns.begin(); itr != data.CategoryCooldowns.end();)
        {
            if (itr->second->CategoryEnd < now)
                itr = data.CategoryCooldowns.erase(itr);
            else
                ++itr;
        }

        for (auto itr = data.SpellCooldowns.begin(); itr != data.SpellCooldowns.end();)
        {
            if (itr->second.CooldownEnd < now)
                itr = EraseCooldown(data, itr);
            else
                ++itr;
        }
    });
}

void SpellHistory::HandleCooldowns(SpellInfo const* spellInfo, Item const* item, Spell* spell /*= nullptr*/)
{
    HandleCooldowns(spellInfo, item ? item->GetEntry() : 0, spell);
}

void SpellHistory::HandleCooldowns(SpellInfo const* spellInfo, uint32 itemID, Spell* spell /*= nullptr*/)
{
    if (Player* player = _owner->ToPlayer())
    {
        // potions start cooldown until exiting combat
        if (ItemTemplate const* itemTemplate = sObjectMgr->GetItemTemplate(itemID))
        {
            if (itemTemplate->IsPotion() || spellInfo->IsCooldownStartedOnEvent())
            {
                player->SetLastPotionId(itemID);
                return;
            }
        }
    }

    if (spellInfo->IsCooldownStartedOnEvent() || spellInfo->IsPassive())
        return;

    // Triggered casts start no cooldown, unless an item was used (Reincarnation relies on this)
    if (spell && ((spell->IsIgnoringCooldowns() && !itemID) || spell->HasTriggeredCastFlag(TRIGGERED_IGNORE_EFFECTS)))
        return;

    StartCooldown(spellInfo, itemID, spell);
}

bool SpellHistory::IsReady(SpellInfo const* spellInfo, uint32 itemId /*= 0*/, bool ignoreCategoryCooldown /*= false*/) const
{
    if (spellInfo->PreventionType == SPELL_PREVENTION_TYPE_SILENCE)
        if (IsSchoolLocked(spellInfo->GetSchoolMask()))
            return false;

    if (HasCooldown(spellInfo->Id, itemId, ignoreCategoryCooldown))
        return false;

    return true;
}

template<>
void SpellHistory::WritePacket<Pet>(WorldPacket& packet) const
{
    Clock::time_point now = GameTime::GetSystemTime();

    // only writes into the local packet under the lock
    WithData([&packet, now](Data const& data)
    {
        uint8 cooldownsCount = uint8(data.SpellCooldowns.size());
        packet << uint8(cooldownsCount);

        for (auto const& spellCooldown : data.SpellCooldowns)
        {
            packet << uint32(spellCooldown.first);              // spell ID
            packet << uint16(spellCooldown.second.CategoryId);  // spell category

            // send infinity cooldown in special format
            if (spellCooldown.second.OnHold)
            {
                packet << uint32(1);                            // cooldown
                packet << uint32(0x80000000);                   // category cooldown
                continue;
            }

            std::chrono::milliseconds cooldownDuration = std::chrono::duration_cast<std::chrono::milliseconds>(spellCooldown.second.CooldownEnd - now);
            if (cooldownDuration.count() <= 0)
            {
                packet << uint32(0);
                packet << uint32(0);
                continue;
            }

            // The own recovery outlasting the category one is sent too, as in WritePacket<Player>
            std::chrono::milliseconds categoryDuration = std::chrono::duration_cast<std::chrono::milliseconds>(spellCooldown.second.CategoryEnd - now);
            packet << uint32(cooldownDuration > categoryDuration ? cooldownDuration.count() : 0);
            packet << uint32(categoryDuration.count() > 0 ? categoryDuration.count() : 0);
        }
    });
}

template<>
void SpellHistory::WritePacket<Player>(WorldPacket& packet) const
{
    Clock::time_point now = GameTime::GetSystemTime();

    std::size_t countPos = packet.wpos();
    packet << uint16(0);

    // only writes into the local packet under the lock
    uint16 const cooldownsCount = WithData([&packet, now](Data const& data)
    {
        uint16 count = 0;
        for (auto const& spellCooldown : data.SpellCooldowns)
        {
            uint32 recoveryTime = 0;
            uint32 categoryRecoveryTime = 0;

            if (!spellCooldown.second.OnHold)
            {
                std::chrono::milliseconds cooldownDuration = std::chrono::duration_cast<std::chrono::milliseconds>(spellCooldown.second.CooldownEnd - now);
                if (cooldownDuration.count() <= 0)
                    continue;

                std::chrono::milliseconds categoryDuration = std::chrono::duration_cast<std::chrono::milliseconds>(spellCooldown.second.CategoryEnd - now);
                if (categoryDuration.count() >= 0)
                    categoryRecoveryTime = uint32(categoryDuration.count());

                if (cooldownDuration > categoryDuration)
                    recoveryTime = uint32(cooldownDuration.count());
            }

            packet << uint32(spellCooldown.first);
            packet << uint16(spellCooldown.second.ItemId);      // cast item id
            packet << uint16(spellCooldown.second.CategoryId);  // spell category

            // send infinity cooldown in special format
            if (spellCooldown.second.OnHold)
            {
                packet << uint32(1);                            // cooldown
                packet << uint32(0x80000000);                   // category cooldown
            }
            else
            {
                packet << uint32(recoveryTime);
                packet << uint32(categoryRecoveryTime);
            }

            ++count;
        }

        return count;
    });

    packet.put<uint16>(countPos, cooldownsCount);
}

void SpellHistory::StartCooldown(SpellInfo const* spellInfo, uint32 itemId, Spell* spell /*= nullptr*/, bool onHold /*= false*/)
{
    // init cooldown values
    uint32 categoryId = 0;
    int32 cooldown = -1;
    int32 categoryCooldown = -1;

    GetCooldownDurations(spellInfo, itemId, &cooldown, &categoryId, &categoryCooldown);

    Clock::time_point curTime = GameTime::GetSystemTime();
    Clock::time_point catrecTime;
    Clock::time_point recTime;
    bool needsCooldownPacket = false;

    // overwrite time for selected category
    if (onHold)
    {
        // use +MONTH as infinite cooldown marker
        catrecTime = categoryCooldown > 0 ? (curTime + InfinityCooldownDelay) : curTime;
        recTime = cooldown > 0 ? (curTime + InfinityCooldownDelay) : catrecTime;
    }
    else
    {
        // shoot spells used equipped item cooldown values already assigned in GetAttackTime(RANGED_ATTACK)
        // prevent 0 cooldowns set by another way
        if (cooldown <= 0 && categoryCooldown <= 0 && (categoryId == 76 || (spellInfo->IsAutoRepeatRangedSpell() && spellInfo->Id != 75)))
            cooldown = _owner->GetAttackTime(RANGED_ATTACK);

        // Now we have cooldown data (if found any), time to apply mods
        if (Player* modOwner = _owner->GetSpellModOwner())
        {
            if (cooldown > 0)
                modOwner->ApplySpellMod(spellInfo->Id, SPELLMOD_COOLDOWN, cooldown, spell);

            if (categoryCooldown > 0 && !spellInfo->HasAttribute(SPELL_ATTR6_NO_CATEGORY_COOLDOWN_MODS))
                modOwner->ApplySpellMod(spellInfo->Id, SPELLMOD_COOLDOWN, categoryCooldown, spell);
        }

        if (int32 cooldownMod = _owner->GetTotalAuraModifier(SPELL_AURA_MOD_COOLDOWN))
        {
            // Apply SPELL_AURA_MOD_COOLDOWN only to own spells
            Player* playerOwner = GetPlayerOwner();
            if (!playerOwner || playerOwner->HasSpell(spellInfo->Id))
            {
                needsCooldownPacket = true;
                cooldown += cooldownMod * IN_MILLISECONDS;   // SPELL_AURA_MOD_COOLDOWN does not affect category cooldows, verified with shaman shocks
            }
        }

        // replace negative cooldowns by 0
        if (cooldown < 0)
            cooldown = 0;

        if (categoryCooldown < 0)
            categoryCooldown = 0;

        // no cooldown after applying spell mods
        if (cooldown == 0 && categoryCooldown == 0)
            return;

        catrecTime = categoryCooldown ? curTime + std::chrono::duration_cast<Clock::duration>(std::chrono::milliseconds(categoryCooldown)) : curTime;
        recTime = cooldown ? curTime + std::chrono::duration_cast<Clock::duration>(std::chrono::milliseconds(cooldown)) : catrecTime;
    }

    // self spell cooldown
    if (recTime != curTime)
    {
        AddCooldown(spellInfo->Id, itemId, recTime, categoryId, catrecTime, onHold);

        if (needsCooldownPacket)
        {
            if (Player* playerOwner = GetPlayerOwner())
            {
                WorldPacket data;
                _owner->BuildCooldownPacket(data, SPELL_COOLDOWN_FLAG_NONE, spellInfo->Id, uint32(cooldown));
                playerOwner->SendDirectMessage(&data);
            }
        }

        if (!onHold)
        {
            AnnounceToSpectators(spellInfo->Id, uint32(std::chrono::duration_cast<std::chrono::milliseconds>(recTime - curTime).count()));

            // The client applies DBC category cooldowns itself; spells with modded category cooldowns need them sent
            if (categoryCooldown && spellInfo->HasAttribute(SPELL_ATTR0_CU_FORCE_SEND_CATEGORY_COOLDOWNS))
            {
                if (Player* playerOwner = GetPlayerOwner())
                {
                    PacketCooldowns categoryCooldowns;
                    SpellCategoryStore::const_iterator categoryItr = sSpellsByCategoryStore.find(categoryId);
                    if (categoryItr != sSpellsByCategoryStore.end())
                    {
                        for (auto const& [itemBased, categorySpellId] : categoryItr->second)
                        {
                            if (categorySpellId == spellInfo->Id || (itemId != 0) != itemBased)
                                continue;

                            SpellInfo const* categorySpellInfo = sSpellMgr->GetSpellInfo(categorySpellId);
                            if (!categorySpellInfo || categorySpellInfo->SpellFamilyName != spellInfo->SpellFamilyName)
                                continue;

                            categoryCooldowns[categorySpellId] = uint32(categoryCooldown);
                        }
                    }

                    if (!categoryCooldowns.empty())
                    {
                        WorldPacket data;
                        _owner->BuildCooldownPacket(data, SPELL_COOLDOWN_FLAG_NONE, categoryCooldowns);
                        playerOwner->SendDirectMessage(&data);
                    }
                }
            }
        }

        if (!onHold && !_owner->IsPlayer())
            SendCreatureCooldowns(spellInfo, categoryId);
    }
}

void SpellHistory::SendCooldownEvent(SpellInfo const* spellInfo, uint32 itemId /*= 0*/, Spell* spell /*= nullptr*/, bool startCooldown /*= true*/)
{
    // Send activate cooldown timer (possible 0) at client side
    if (Player* player = GetPlayerOwner())
    {
        uint32 const categorySpellId = WithData([spellInfo, itemId](Data const& data) -> uint32
        {
            CooldownEntry const* categoryEntry = GetBlockingCategoryCooldown(data, spellInfo, itemId);
            return categoryEntry ? categoryEntry->SpellId : 0;
        });

        if (categorySpellId && categorySpellId != spellInfo->Id)
        {
            WorldPacket data(SMSG_COOLDOWN_EVENT, 4 + 8);
            data << uint32(categorySpellId);
            data << _owner->GetGUID();
            player->SendDirectMessage(&data);

            if (startCooldown)
                StartCooldown(sSpellMgr->AssertSpellInfo(categorySpellId), itemId, spell);
        }

        WorldPacket data(SMSG_COOLDOWN_EVENT, 4 + 8);
        data << uint32(spellInfo->Id);
        data << _owner->GetGUID();
        player->SendDirectMessage(&data);
    }

    // start cooldowns at server side, if any
    if (startCooldown)
        StartCooldown(spellInfo, itemId, spell);
}

void SpellHistory::AddCooldown(uint32 spellId, uint32 itemId, Clock::time_point cooldownEnd, uint32 categoryId, Clock::time_point categoryEnd, bool onHold /*= false*/)
{
    AssertOwned();
    WithData([spellId, itemId, cooldownEnd, categoryId, categoryEnd, onHold](Data& data)
    {
        StoreCooldown(data, spellId, itemId, cooldownEnd, categoryId, categoryEnd, onHold);
    });
}

void SpellHistory::StoreCooldown(Data& data, uint32 spellId, uint32 itemId, Clock::time_point cooldownEnd,
    uint32 categoryId, Clock::time_point categoryEnd, bool onHold)
{
    CooldownEntry& cooldownEntry = data.SpellCooldowns[spellId];
    UnlinkCategoryCooldown(data, cooldownEntry);

    cooldownEntry.SpellId = spellId;
    cooldownEntry.CooldownEnd = cooldownEnd;
    cooldownEntry.ItemId = itemId;
    cooldownEntry.CategoryId = categoryId;
    cooldownEntry.CategoryEnd = categoryEnd;
    cooldownEntry.OnHold = onHold;
    cooldownEntry.SpectatorDuration = 0;

    LinkCategoryCooldown(data, cooldownEntry);
}

void SpellHistory::AnnounceToSpectators(uint32 spellId, uint32 durationMs)
{
    Player* player = _owner->ToPlayer();
    if (!player || durationMs < SPECTATOR_COOLDOWN_MIN * IN_MILLISECONDS || durationMs > SPECTATOR_COOLDOWN_MAX * IN_MILLISECONDS)
        return;

    // the entry's item id, if it has an entry
    Optional<uint32> const itemId = WithData([spellId](Data const& data) -> Optional<uint32>
    {
        auto itr = data.SpellCooldowns.find(spellId);
        if (itr == data.SpellCooldowns.end())
            return std::nullopt;

        return itr->second.ItemId;
    });

    if (!itemId || !player->NeedSendSpectatorData() || (!*itemId && !player->HasActiveSpell(spellId)))
        return;

    WithData([spellId, durationMs](Data& data)
    {
        auto itr = data.SpellCooldowns.find(spellId);
        if (itr != data.SpellCooldowns.end())
            itr->second.SpectatorDuration = durationMs;
    });

    ArenaSpectator::SendCommand_Cooldown(player->FindMap(), player->GetGUID(), "ACD", spellId, durationMs / IN_MILLISECONDS, durationMs / IN_MILLISECONDS);
}

void SpellHistory::ModifyCooldown(uint32 spellId, int32 cooldownModMs)
{
    if (!cooldownModMs)
        return;

    AssertOwned();
    Clock::time_point now = GameTime::GetSystemTime();
    Clock::duration offset = std::chrono::duration_cast<Clock::duration>(std::chrono::milliseconds(cooldownModMs));
    bool const found = WithData([spellId, now, offset](Data& data)
    {
        auto itr = data.SpellCooldowns.find(spellId);
        if (itr == data.SpellCooldowns.end())
            return false;

        if (itr->second.CooldownEnd + offset > now)
            itr->second.CooldownEnd += offset;
        else
            EraseCooldown(data, itr);

        return true;
    });

    if (!found)
        return;

    if (Player* playerOwner = GetPlayerOwner())
    {
        WorldPacket data(SMSG_MODIFY_COOLDOWN, 4 + 8 + 4);
        data << uint32(spellId);
        data << _owner->GetGUID();
        data << int32(cooldownModMs);
        playerOwner->SendDirectMessage(&data);
    }
}

void SpellHistory::ResetCooldown(uint32 spellId, bool update /*= false*/)
{
    AssertOwned();
    bool const found = WithData([spellId](Data& data)
    {
        auto itr = data.SpellCooldowns.find(spellId);
        if (itr == data.SpellCooldowns.end())
            return false;

        EraseCooldown(data, itr);
        return true;
    });

    if (found && update)
        if (Player* playerOwner = GetPlayerOwner())
            playerOwner->SendClearCooldown(spellId, _owner);
}

void SpellHistory::ResetAllCooldowns()
{
    AssertOwned();
    std::vector<int32> const cooldowns = WithData([](Data& data)
    {
        std::vector<int32> cleared;
        cleared.reserve(data.SpellCooldowns.size());
        for (auto const& p : data.SpellCooldowns)
            cleared.push_back(p.first);

        data.CategoryCooldowns.clear();
        data.SpellCooldowns.clear();
        return cleared;
    });

    SendClearCooldowns(cooldowns);
}

bool SpellHistory::HasCooldown(SpellInfo const* spellInfo, uint32 itemId /*= 0*/, bool ignoreCategoryCooldown /*= false*/) const
{
    return WithData([spellInfo, itemId, ignoreCategoryCooldown](Data const& data)
    {
        return HasCooldownIn(data, spellInfo, itemId, ignoreCategoryCooldown);
    });
}

bool SpellHistory::HasCooldownIn(Data const& data, SpellInfo const* spellInfo, uint32 itemId,
    bool ignoreCategoryCooldown)
{
    // Expired entries linger until the owner's next Update
    Clock::time_point now = GameTime::GetSystemTime();
    auto itr = data.SpellCooldowns.find(spellInfo->Id);
    if (itr != data.SpellCooldowns.end() && itr->second.CooldownEnd > now)
        return true;

    if (ignoreCategoryCooldown)
        return false;

    CooldownEntry const* categoryEntry = GetBlockingCategoryCooldown(data, spellInfo, itemId);
    return categoryEntry && categoryEntry->CategoryEnd > now;
}

SpellHistory::CooldownEntry const* SpellHistory::GetBlockingCategoryCooldown(Data const& data,
    SpellInfo const* spellInfo, uint32 itemId)
{
    uint32 category = 0;
    GetCooldownDurations(spellInfo, itemId, nullptr, &category, nullptr);
    if (!category)
        return nullptr;

    auto categoryItr = data.CategoryCooldowns.find(CategoryKey(category, spellInfo->Id, itemId));
    return categoryItr != data.CategoryCooldowns.end() ? categoryItr->second : nullptr;
}

uint64 SpellHistory::CategoryKey(uint32 categoryId, uint32 spellId, uint32 itemId)
{
    // Only spells of the same source (item or spell) and spell family block each other
    SpellInfo const* spellInfo = sSpellMgr->GetSpellInfo(spellId);
    uint32 familyName = spellInfo ? spellInfo->SpellFamilyName : 0;
    return (uint64(categoryId) << 32) | (uint64(itemId != 0) << 31) | familyName;
}

void SpellHistory::LinkCategoryCooldown(Data& data, CooldownEntry& entry)
{
    if (entry.CategoryId)
        data.CategoryCooldowns[CategoryKey(entry.CategoryId, entry.SpellId, entry.ItemId)] = &entry;
}

void SpellHistory::UnlinkCategoryCooldown(Data& data, CooldownEntry const& entry)
{
    if (!entry.CategoryId)
        return;

    // Another spell may hold the category by now
    auto categoryItr = data.CategoryCooldowns.find(CategoryKey(entry.CategoryId, entry.SpellId, entry.ItemId));
    if (categoryItr != data.CategoryCooldowns.end() && categoryItr->second == &entry)
        data.CategoryCooldowns.erase(categoryItr);
}

bool SpellHistory::HasCooldown(uint32 spellId, uint32 itemId /*= 0*/, bool ignoreCategoryCooldown /*= false*/) const
{
    if (SpellInfo const* spellInfo = sSpellMgr->GetSpellInfo(spellId))
        return HasCooldown(spellInfo, itemId, ignoreCategoryCooldown);

    // Scripts also track cooldowns on ids missing from Spell.dbc
    return WithData([spellId](Data const& data)
    {
        auto itr = data.SpellCooldowns.find(spellId);
        return itr != data.SpellCooldowns.end() && itr->second.CooldownEnd > GameTime::GetSystemTime();
    });
}

bool SpellHistory::HasItemCooldown(uint32 spellId, uint32 itemId) const
{
    return WithData([spellId, itemId](Data const& data)
    {
        auto itr = data.SpellCooldowns.find(spellId);
        return itr != data.SpellCooldowns.end() && itr->second.ItemId == itemId
            && itr->second.CooldownEnd > GameTime::GetSystemTime();
    });
}

uint32 SpellHistory::GetRemainingCooldown(SpellInfo const* spellInfo, uint32 itemId /*= 0*/) const
{
    return WithData([spellInfo, itemId](Data const& data) { return GetRemainingCooldownIn(data, spellInfo, itemId); });
}

uint32 SpellHistory::GetRemainingCooldownIn(Data const& data, SpellInfo const* spellInfo, uint32 itemId)
{
    Clock::time_point end;
    auto itr = data.SpellCooldowns.find(spellInfo->Id);
    if (itr != data.SpellCooldowns.end())
        end = itr->second.CooldownEnd;
    else if (CooldownEntry const* categoryEntry = GetBlockingCategoryCooldown(data, spellInfo, itemId))
        end = categoryEntry->CategoryEnd;
    else
        return 0;

    Clock::time_point now = GameTime::GetSystemTime();
    if (end < now)
        return 0;

    Clock::duration remaining = end - now;
    return uint32(std::chrono::duration_cast<std::chrono::milliseconds>(remaining).count());
}

uint32 SpellHistory::GetRemainingCooldown(uint32 spellId) const
{
    if (SpellInfo const* spellInfo = sSpellMgr->GetSpellInfo(spellId))
        return GetRemainingCooldown(spellInfo);

    // Scripts also track cooldowns on ids missing from Spell.dbc
    return WithData([spellId](Data const& data) -> uint32
    {
        auto itr = data.SpellCooldowns.find(spellId);
        if (itr == data.SpellCooldowns.end())
            return 0;

        Clock::time_point now = GameTime::GetSystemTime();
        if (itr->second.CooldownEnd < now)
            return 0;

        return uint32(std::chrono::duration_cast<std::chrono::milliseconds>(itr->second.CooldownEnd - now).count());
    });
}

void SpellHistory::LockSpellSchool(SpellSchoolMask schoolMask, uint32 lockoutTime)
{
    AssertOwned();
    Clock::time_point now = GameTime::GetSystemTime();
    Clock::time_point lockoutEnd = now + std::chrono::duration_cast<Clock::duration>(std::chrono::milliseconds(lockoutTime));

    std::set<uint32> knownSpells;
    if (Player* plrOwner = _owner->ToPlayer())
    {
        for (auto const& p : plrOwner->GetSpellMap())
            if (p.second->State != PLAYERSPELL_REMOVED)
                knownSpells.insert(p.first);
    }
    else if (Pet* petOwner = _owner->ToPet())
    {
        for (auto const& p : petOwner->m_spells)
            if (p.second.state != PETSPELL_REMOVED)
                knownSpells.insert(p.first);
    }
    else if (Creature* creatureOwner = _owner->ToCreature())
    {
        for (uint8 i = 0; i < MAX_CREATURE_SPELLS; ++i)
            if (creatureOwner->m_spells[i])
                knownSpells.insert(creatureOwner->m_spells[i]);
    }

    PacketCooldowns const cooldowns = WithData([&](Data& data)
    {
        for (uint32 i = 0; i < MAX_SPELL_SCHOOL; ++i)
            if (SpellSchoolMask(1 << i) & schoolMask)
                data.SchoolLockouts[i] = lockoutEnd;

        PacketCooldowns locked;
        for (uint32 spellId : knownSpells)
        {
            SpellInfo const* spellInfo = sSpellMgr->GetSpellInfo(spellId);
            if (!spellInfo)
                continue;

            if (spellInfo->IsCooldownStartedOnEvent())
                continue;

            if (spellInfo->PreventionType != SPELL_PREVENTION_TYPE_SILENCE)
                continue;

            if ((schoolMask & spellInfo->GetSchoolMask()) && GetRemainingCooldownIn(data, spellInfo, 0) < lockoutTime)
            {
                locked[spellId] = lockoutTime;
                StoreCooldown(data, spellId, 0, lockoutEnd, 0, now, false);
            }
        }

        return locked;
    });

    if (Player* player = GetPlayerOwner())
    {
        if (!cooldowns.empty())
        {
            WorldPacket data;
            _owner->BuildCooldownPacket(data, SPELL_COOLDOWN_FLAG_NONE, cooldowns);
            player->SendDirectMessage(&data);
        }
    }
}

bool SpellHistory::IsSchoolLocked(SpellSchoolMask schoolMask) const
{
    Clock::time_point now = GameTime::GetSystemTime();
    return WithData([schoolMask, now](Data const& data)
    {
        for (uint32 i = 0; i < MAX_SPELL_SCHOOL; ++i)
            if (SpellSchoolMask(1 << i) & schoolMask)
                if (data.SchoolLockouts[i] > now)
                    return true;

        return false;
    });
}

void SpellHistory::ResetSchoolLockouts()
{
    WithData([](Data& data)
    {
        for (Clock::time_point& lockoutEnd : data.SchoolLockouts)
            lockoutEnd = Clock::time_point();
    });
}

bool SpellHistory::HasGlobalCooldown(SpellInfo const* spellInfo) const
{
    return WithData([spellInfo](Data const& data)
    {
        auto itr = data.GlobalCooldowns.find(spellInfo->StartRecoveryCategory);
        return itr != data.GlobalCooldowns.end() && itr->second > GameTime::GetSystemTime();
    });
}

uint32 SpellHistory::GetRemainingGlobalCooldown(SpellInfo const* spellInfo) const
{
    return WithData([spellInfo](Data const& data) -> uint32
    {
        auto itr = data.GlobalCooldowns.find(spellInfo->StartRecoveryCategory);
        if (itr == data.GlobalCooldowns.end())
            return 0;

        Clock::time_point now = GameTime::GetSystemTime();
        if (itr->second <= now)
            return 0;

        return uint32(std::chrono::duration_cast<std::chrono::milliseconds>(itr->second - now).count());
    });
}

void SpellHistory::AddGlobalCooldown(SpellInfo const* spellInfo, uint32 duration)
{
    Clock::time_point const end = GameTime::GetSystemTime()
        + std::chrono::duration_cast<Clock::duration>(std::chrono::milliseconds(duration));
    WithData([spellInfo, end](Data& data) { data.GlobalCooldowns[spellInfo->StartRecoveryCategory] = end; });
}

void SpellHistory::CancelGlobalCooldown(SpellInfo const* spellInfo)
{
    WithData([spellInfo](Data& data)
    {
        data.GlobalCooldowns[spellInfo->StartRecoveryCategory] = Clock::time_point(Clock::duration(0));
    });
}

SpellHistory::CooldownStorageType SpellHistory::GetSpellCooldowns() const
{
    return WithData([](Data const& data) { return data.SpellCooldowns; });
}

SpellHistory::CooldownStorageType::size_type SpellHistory::GetCooldownsSizeForPacket() const
{
    return WithData([](Data const& data) { return data.SpellCooldowns.size(); });
}

bool SpellHistory::IsLockNeeded() const
{
    return _owner->IsLinkLockNeeded();
}

void SpellHistory::AssertOwned() const
{
    // as before SpellHistory: a player's cooldowns are changed only by a task that may change the player
    if (_owner->IsPlayer())
        ACORE_ASSERT_OWNED(_owner);
}

Player* SpellHistory::GetPlayerOwner() const
{
    return _owner->GetCharmerOrOwnerPlayerOrPlayerItself();
}

void SpellHistory::SendClearCooldowns(std::vector<int32> const& cooldowns) const
{
    if (Player* playerOwner = GetPlayerOwner())
        for (int32 spell : cooldowns)
            playerOwner->SendClearCooldown(spell, _owner);
}

void SpellHistory::SendCreatureCooldowns(SpellInfo const* spellInfo, uint32 categoryId) const
{
    // The controlling player only learns creature cooldowns from us, category spells included
    Player* player = GetPlayerOwner();
    if (!player)
        return;

    PacketCooldowns cooldowns;
    if (categoryId)
    {
        SpellCategoryStore::const_iterator categoryItr = sSpellsByCategoryStore.find(categoryId);
        if (categoryItr != sSpellsByCategoryStore.end())
        {
            for (auto const& [itemBased, categorySpellId] : categoryItr->second)
            {
                if (!_owner->HasSpell(categorySpellId))
                    continue;

                if (SpellInfo const* categorySpellInfo = sSpellMgr->GetSpellInfo(categorySpellId))
                    if (uint32 remaining = GetRemainingCooldown(categorySpellInfo))
                        cooldowns[categorySpellId] = remaining;
            }
        }
    }

    if (uint32 remaining = GetRemainingCooldown(spellInfo))
        cooldowns[spellInfo->Id] = remaining;

    if (cooldowns.empty())
        return;

    WorldPacket data;
    _owner->BuildCooldownPacket(data, SPELL_COOLDOWN_FLAG_NONE, cooldowns);
    player->SendDirectMessage(&data);
}

void SpellHistory::GetCooldownDurations(SpellInfo const* spellInfo, uint32 itemId, int32* cooldown, uint32* categoryId, int32* categoryCooldown)
{
    ASSERT(cooldown || categoryId || categoryCooldown);
    int32 tmpCooldown = -1;
    uint32 tmpCategoryId = 0;
    int32 tmpCategoryCooldown = -1;

    // some special item spells without correct cooldown in SpellInfo
    // cooldown information stored in item prototype
    if (itemId)
    {
        if (ItemTemplate const* proto = sObjectMgr->GetItemTemplate(itemId))
        {
            for (uint8 idx = 0; idx < MAX_ITEM_SPELLS; ++idx)
            {
                if (uint32(proto->Spells[idx].SpellId) == spellInfo->Id)
                {
                    tmpCooldown = proto->Spells[idx].SpellCooldown;
                    tmpCategoryId = proto->Spells[idx].SpellCategory;
                    tmpCategoryCooldown = proto->Spells[idx].SpellCategoryCooldown;
                    break;
                }
            }
        }
    }

    // if no cooldown found above then base at DBC data
    if (tmpCooldown < 0 && tmpCategoryCooldown < 0)
    {
        tmpCooldown = spellInfo->RecoveryTime;
        tmpCategoryId = spellInfo->GetCategory();
        tmpCategoryCooldown = spellInfo->CategoryRecoveryTime;
    }

    if (cooldown)
        *cooldown = tmpCooldown;

    if (categoryId)
        *categoryId = tmpCategoryId;

    if (categoryCooldown)
        *categoryCooldown = tmpCategoryCooldown;
}

void SpellHistory::SaveCooldownStateBeforeDuel()
{
    WithData([](Data& data) { data.SpellCooldownsBeforeDuel = data.SpellCooldowns; });
}

void SpellHistory::RestoreCooldownStateAfterDuel()
{
    // category cooldows are not preserved.
    if (Player* player = _owner->ToPlayer())
    {
        PacketCooldowns const cooldowns = WithData([](Data& data)
        {
            // add all profession CDs created while in duel (if any)
            for (auto itr = data.SpellCooldowns.begin(); itr != data.SpellCooldowns.end(); ++itr)
            {
                SpellInfo const* spellInfo = sSpellMgr->GetSpellInfo(itr->first);
                if (!spellInfo)
                    continue;

                if (spellInfo->RecoveryTime > 10 * MINUTE * IN_MILLISECONDS ||
                    spellInfo->CategoryRecoveryTime > 10 * MINUTE * IN_MILLISECONDS)
                    data.SpellCooldownsBeforeDuel[itr->first] = data.SpellCooldowns[itr->first];
            }

            // check for spell with onHold active before and during the duel
            for (auto itr = data.SpellCooldownsBeforeDuel.begin(); itr != data.SpellCooldownsBeforeDuel.end(); ++itr)
            {
                if (itr->second.OnHold)
                    continue;

                CooldownEntry& entry = data.SpellCooldowns[itr->first];
                if (entry.OnHold)
                    continue;

                UnlinkCategoryCooldown(data, entry);
                entry = itr->second;
                LinkCategoryCooldown(data, entry);
            }

            // update the client: restore old cooldowns
            PacketCooldowns restored;
            Clock::time_point now = GameTime::GetSystemTime();
            for (auto itr = data.SpellCooldowns.begin(); itr != data.SpellCooldowns.end(); ++itr)
            {
                uint32 cooldownDuration = itr->second.CooldownEnd > now ? uint32(std::chrono::duration_cast<std::chrono::milliseconds>(itr->second.CooldownEnd - now).count()) : 0;

                // cooldownDuration must be between 0 and 10 minutes in order to avoid any visual bugs
                if (!cooldownDuration || cooldownDuration > 10 * MINUTE * IN_MILLISECONDS || itr->second.OnHold)
                    continue;

                restored[itr->first] = cooldownDuration;
            }

            return restored;
        });

        WorldPacket data;
        _owner->BuildCooldownPacket(data, SPELL_COOLDOWN_FLAG_INCLUDE_EVENT_COOLDOWNS, cooldowns);
        player->SendDirectMessage(&data);
    }
}

template void SpellHistory::LoadFromDB<Player>(PreparedQueryResult cooldownsResult);
template void SpellHistory::LoadFromDB<Pet>(PreparedQueryResult cooldownsResult);
template void SpellHistory::SaveToDB<Player>(CharacterDatabaseTransaction trans);
template void SpellHistory::SaveToDB<Pet>(CharacterDatabaseTransaction trans);
