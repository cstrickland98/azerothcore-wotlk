/*
 * This file is part of the AzerothCore Project. See AUTHORS file for Copyright information
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
 * FOR A PARTICULAR PURPOSE. See the GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License along
 * with this program. If not, see <http://www.gnu.org/licenses/>.
 */

#include "IntegrationTestFixture.h"
#include "TemporarySummon.h"
#include "gtest/gtest.h"
#include <memory>

namespace
{

class ControllerLinkTest : public IntegrationTestFixture
{
};

// cppcheck-suppress syntaxError
TEST_F(ControllerLinkTest, PlainCreatureHasNoLink)
{
    TestCreature* creature = CreateTestCreature(1, 90001, 14);
    EXPECT_FALSE(creature->HasControllerLink());

    creature->SetCharmerGUID(ObjectGuid::Empty);
    creature->SetOwnerGUID(ObjectGuid::Empty);
    EXPECT_FALSE(creature->HasControllerLink());
}

// cppcheck-suppress syntaxError
TEST_F(ControllerLinkTest, CharmerSetsLinkAndClearingKeepsIt)
{
    TestCreature* charmer = CreateTestCreature(1, 90001, 14);
    TestCreature* creature = CreateTestCreature(2, 90002, 14);

    creature->SetCharmerGUID(charmer->GetGUID());
    EXPECT_TRUE(creature->HasControllerLink());

    creature->SetCharmerGUID(ObjectGuid::Empty);
    EXPECT_TRUE(creature->HasControllerLink());
    EXPECT_FALSE(charmer->HasControllerLink());
}

// cppcheck-suppress syntaxError
TEST_F(ControllerLinkTest, OwnerSetsLink)
{
    TestCreature* owner = CreateTestCreature(1, 90001, 14);
    TestCreature* creature = CreateTestCreature(2, 90002, 14);

    creature->SetOwnerGUID(owner->GetGUID());
    EXPECT_TRUE(creature->HasControllerLink());
    EXPECT_FALSE(owner->HasControllerLink());
}

// The path a real charm takes
// cppcheck-suppress syntaxError
TEST_F(ControllerLinkTest, CharmSetsLinkOnTheCharmedUnit)
{
    TestCreature* charmer = CreateTestCreature(1, 90001, 14);
    TestCreature* creature = CreateTestCreature(2, 90002, 14);

    charmer->SetCharm(creature, true);
    EXPECT_TRUE(creature->HasControllerLink());
    EXPECT_FALSE(charmer->HasControllerLink());

    charmer->SetCharm(creature, false);
    EXPECT_TRUE(creature->HasControllerLink());
}

// cppcheck-suppress syntaxError
TEST_F(ControllerLinkTest, SummonerSetsLink)
{
    TestCreature* summoner = CreateTestCreature(1, 90001, 14);

    auto summoned = std::make_unique<TempSummon>(nullptr, summoner->GetGUID());
    EXPECT_TRUE(summoned->HasControllerLink());

    auto unowned = std::make_unique<TempSummon>(nullptr, ObjectGuid::Empty);
    EXPECT_FALSE(unowned->HasControllerLink());
}

} // namespace
