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

#include "IntegrationTestFixture.h"
#include "SpellInfoTestHelper.h"
#include "gtest/gtest.h"

/*
 * A target deferred to the end of a colour pass is processed after the cast's finish phase would have run on one
 * thread. While it is processed, Unit::GetComboPoints() returns the combo points the spell had at cast
 * (BeginComboPointsReplay), so the formulas that read them (SpellEffectInfo::CalcValue, CalcSpellDuration, spell
 * scripts) give the one-thread result. Outside a replay it returns the live combo points, unchanged.
 */

namespace
{

constexpr int32 BASE_DAMAGE = 100;
constexpr float DAMAGE_PER_COMBO_POINT = 10.0f;

class DeferredReplayTest : public IntegrationTestFixture
{
protected:
    void SetUp() override
    {
        IntegrationTestFixture::SetUp();

        _finisher = SpellInfoBuilder()
            .WithId(900001)
            .WithEffect(0, SPELL_EFFECT_SCHOOL_DAMAGE)
            .WithEffectBasePoints(0, BASE_DAMAGE)
            .BuildUnique();
        _finisher->Effects[EFFECT_0].PointsPerComboPoint = DAMAGE_PER_COMBO_POINT;

        // 6 s at no combo point up to 16 s at five
        _durationEntry = {};
        _durationEntry.ID = 1;
        _durationEntry.Duration[0] = 6000;
        _durationEntry.Duration[1] = 0;
        _durationEntry.Duration[2] = 16000;
        _finisher->DurationEntry = &_durationEntry;

        _rogue = CreateTestPlayer(1, "Rogue");
        _target = CreateTestPlayer(2, "Target");
        _other = CreateTestPlayer(3, "Other");
    }

    void TearDown() override
    {
        // detach the combo points from their target before the players go away
        _rogue->EndComboPointsReplay();
        _rogue->ClearComboPoints();
        IntegrationTestFixture::TearDown();
    }

    std::unique_ptr<SpellInfo> _finisher;
    SpellDurationEntry _durationEntry;
    TestPlayer* _rogue = nullptr;
    TestPlayer* _target = nullptr;
    TestPlayer* _other = nullptr;
};

TEST_F(DeferredReplayTest, OutsideAReplayTheLiveComboPointsAreRead)
{
    _rogue->AddComboPoints(_target, 3);

    EXPECT_EQ(_rogue->GetComboPoints(), 3);
    EXPECT_EQ(_rogue->GetComboPoints(_target), 3);
    EXPECT_EQ(_rogue->GetComboPoints(_other), 0);
    EXPECT_EQ(_rogue->GetComboPoints(_target->GetGUID()), 3);
    EXPECT_EQ(_rogue->GetComboPoints(_other->GetGUID()), 0);
    EXPECT_EQ(_finisher->Effects[EFFECT_0].CalcValue(_rogue), BASE_DAMAGE + 3 * int32(DAMAGE_PER_COMBO_POINT));
}

TEST_F(DeferredReplayTest, ReplayReadsTheComboPointsOfTheCast)
{
    _rogue->AddComboPoints(_target, 5);
    ObjectGuid const comboTarget = _rogue->GetComboTargetGUID();
    int8 const atCast = int8(_rogue->GetComboPoints());

    // the finish phase cleared them before the deferred target is processed (the bug the snapshot fixes)
    _rogue->ClearComboPoints();
    ASSERT_EQ(_rogue->GetComboPoints(), 0);

    _rogue->BeginComboPointsReplay(atCast, comboTarget);

    EXPECT_EQ(_rogue->GetComboPoints(), 5);
    EXPECT_EQ(_rogue->GetComboPoints(_target), 5);
    EXPECT_EQ(_rogue->GetComboPoints(_other), 0);
    EXPECT_EQ(_rogue->GetComboPoints(_target->GetGUID()), 5);
    EXPECT_EQ(_rogue->GetComboPoints(_other->GetGUID()), 0);
    EXPECT_EQ(_finisher->Effects[EFFECT_0].CalcValue(_rogue), BASE_DAMAGE + 5 * int32(DAMAGE_PER_COMBO_POINT));
    EXPECT_EQ(_rogue->CalcSpellDuration(_finisher.get()), 16000);

    _rogue->EndComboPointsReplay();

    EXPECT_EQ(_rogue->GetComboPoints(), 0);
    EXPECT_EQ(_finisher->Effects[EFFECT_0].CalcValue(_rogue), BASE_DAMAGE);
    EXPECT_EQ(_rogue->CalcSpellDuration(_finisher.get()), 6000);
}

TEST_F(DeferredReplayTest, ChangesDuringAReplayKeepTheLiveComboPoints)
{
    _rogue->AddComboPoints(_target, 2);
    _rogue->BeginComboPointsReplay(int8(_rogue->GetComboPoints()), _rogue->GetComboTargetGUID());

    // a proc of the replayed hit (Seal Fate, Ruthlessness) adds a point to the real ones
    _rogue->AddComboPoints(_target, 1);
    EXPECT_EQ(_rogue->GetComboPoints(), 2);

    _rogue->EndComboPointsReplay();
    EXPECT_EQ(_rogue->GetComboPoints(), 3);
}

TEST_F(DeferredReplayTest, ReplayWithoutComboPointsAtCastReadsNone)
{
    _rogue->AddComboPoints(_target, 4);
    _rogue->BeginComboPointsReplay(0, ObjectGuid::Empty);

    EXPECT_EQ(_rogue->GetComboPoints(), 0);
    EXPECT_EQ(_rogue->GetComboPoints(_target), 0);
    EXPECT_EQ(_rogue->GetComboPoints(_target->GetGUID()), 0);
    EXPECT_EQ(_finisher->Effects[EFFECT_0].CalcValue(_rogue), BASE_DAMAGE);

    _rogue->EndComboPointsReplay();
    EXPECT_EQ(_rogue->GetComboPoints(), 4);
}

} // namespace
