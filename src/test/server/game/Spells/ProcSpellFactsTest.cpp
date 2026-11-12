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

// A proc that runs after its spell may be gone reads the spell's facts from a copy instead of the spell

#include "ProcEventInfoHelper.h"
#include "SpellInfoTestHelper.h"
#include "gtest/gtest.h"

namespace
{
    // Aura pointers in the facts are only compared, so any two distinct addresses stand in for two auras
    Aura* FakeAura(int& slot) { return reinterpret_cast<Aura*>(&slot); }
}

TEST(ProcSpellFactsTest, NoSpellAndNoFacts_ReadsAsNoSpell)
{
    ProcEventInfo eventInfo = ProcEventInfoBuilder().Build();
    int slot = 0;

    EXPECT_FALSE(eventInfo.HasProcSpell());
    EXPECT_EQ(eventInfo.GetProcSpellInfo(), nullptr);
    EXPECT_EQ(eventInfo.GetProcSpellTriggeredByAuraSpellInfo(), nullptr);
    EXPECT_FALSE(eventInfo.IsProcSpellTriggered());
    EXPECT_FALSE(eventInfo.IsProcSpellCastByItem());
    EXPECT_FALSE(eventInfo.IsProcSpellProcDisabled());
    EXPECT_EQ(eventInfo.GetProcSpellCastTime(), 0);
    EXPECT_FALSE(eventInfo.IsProcSpellModifiedBy(FakeAura(slot)));
    EXPECT_EQ(eventInfo.GetProcSpellOriginalTarget(), nullptr);
    EXPECT_EQ(eventInfo.GetSpellInfo(), nullptr);
}

TEST(ProcSpellFactsTest, FactsWithoutSpell_ReadAsTheSpell)
{
    auto spellInfo = SpellInfoBuilder().WithId(133).WithSchoolMask(SPELL_SCHOOL_MASK_FIRE).BuildUnique();
    auto channel = SpellInfoBuilder().WithId(5143).BuildUnique();
    int usedSlot = 0;
    int otherSlot = 0;

    ProcSpellFacts facts;
    facts.spellInfo = spellInfo.get();
    facts.triggeredByAuraSpellInfo = channel.get();
    facts.triggered = true;
    facts.castByItem = true;
    facts.procDisabled = true;
    facts.castTime = 2500;
    facts.appliedMods.insert(FakeAura(usedSlot));

    ProcEventInfo eventInfo = ProcEventInfoBuilder().Build();
    eventInfo.SetProcSpellFacts(&facts);

    EXPECT_TRUE(eventInfo.HasProcSpell());
    EXPECT_EQ(eventInfo.GetProcSpell(), nullptr);
    EXPECT_EQ(eventInfo.GetProcSpellInfo(), spellInfo.get());
    EXPECT_EQ(eventInfo.GetProcSpellTriggeredByAuraSpellInfo(), channel.get());
    EXPECT_TRUE(eventInfo.IsProcSpellTriggered());
    EXPECT_TRUE(eventInfo.IsProcSpellCastByItem());
    EXPECT_TRUE(eventInfo.IsProcSpellProcDisabled());
    EXPECT_EQ(eventInfo.GetProcSpellCastTime(), 2500);
    EXPECT_TRUE(eventInfo.IsProcSpellModifiedBy(FakeAura(usedSlot)));
    EXPECT_FALSE(eventInfo.IsProcSpellModifiedBy(FakeAura(otherSlot)));
    EXPECT_EQ(eventInfo.GetSpellInfo(), spellInfo.get());
    EXPECT_EQ(eventInfo.GetSchoolMask(), SPELL_SCHOOL_MASK_FIRE);
}

TEST(ProcSpellFactsTest, FactsWithoutActor_NoOriginalTarget)
{
    auto spellInfo = SpellInfoBuilder().WithId(133).BuildUnique();
    ProcSpellFacts facts;
    facts.spellInfo = spellInfo.get();
    facts.originalTargetGUID = ObjectGuid::Create<HighGuid::Player>(1);

    ProcEventInfo eventInfo = ProcEventInfoBuilder().Build();
    eventInfo.SetProcSpellFacts(&facts);

    EXPECT_EQ(eventInfo.GetProcSpellOriginalTarget(), nullptr);
}
