/*
 * This file is part of the AzerothCore Project. See AUTHORS file for Copyright information
 *
 * This program is free software; you can redistribute it and/or modify it under
 * the terms of the GNU General Public License as published by the Free Software
 * Foundation; either version 2 of the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
 * FOR A PARTICULAR PURPOSE. See the GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License along with
 * this program. If not, see <http://www.gnu.org/licenses/>.
 */

#include "GridDefines.h"
#include "IntegrationTestFixture.h"
#include "MapThreading.h"
#include "Opcodes.h"
#include "WorldSession.h"
#include "gtest/gtest.h"

// The real-player lane of a player follows what its session takes (WorldSession::TakesClientPackets): every test
// session here is headless, as a server-driven character's is. Tests read the player's lane, never
// Player::AnyHasClient: the fixture never frees its players, so that count only grows over the run.

namespace
{

constexpr uint8 REAL_PLAYER = Acore::MapThreading::LANE_REAL_PLAYER;

// The grid task the colour-pass test runs as
constexpr int32 TASK_X = 33;
constexpr int32 TASK_Y = 30;

// World coordinate of a point gridUnits into the map, as in MapThreadingTest
float WorldCoord(float gridUnits)
{
    return (float(CENTER_GRID_ID) - gridUnits) * SIZE_OF_GRIDS;
}

// A packet interest without object updates; it outlives every session that points at it
OpcodeSet const& SomeInterest()
{
    static OpcodeSet const interest = []
    {
        OpcodeSet set;
        set.set(SMSG_FORCE_MOVE_ROOT);
        return set;
    }();
    return interest;
}

class PlayerLaneTest : public IntegrationTestFixture
{
};

// A headless session with no packet interest takes object updates as a client does: its player runs where a
// client's does, in the serial prologue
// cppcheck-suppress syntaxError
TEST_F(PlayerLaneTest, HeadlessWithoutInterest_HasRealPlayerLane)
{
    TestPlayer* player = CreateTestPlayer(1, "Recorded");
    WorldSession* session = player->GetSession();

    ASSERT_TRUE(session->IsHeadless());
    EXPECT_EQ(session->GetPacketInterest(), nullptr);
    EXPECT_TRUE(session->TakesClientPackets());
    EXPECT_TRUE(player->GetLaneReasons() & REAL_PLAYER);
    EXPECT_TRUE(player->IsSerialLane());
}

// A headless session with a packet interest drops object updates: its player stays in the colour passes
TEST_F(PlayerLaneTest, HeadlessWithInterest_RunsInColourPasses)
{
    TestPlayer* player = CreateTestPlayer(1, "Filtered");
    WorldSession* session = player->GetSession();

    session->SetPacketInterest(&SomeInterest());

    EXPECT_FALSE(session->TakesClientPackets());
    EXPECT_FALSE(player->GetLaneReasons() & REAL_PLAYER);
    EXPECT_FALSE(player->IsSerialLane());
}

// SetPacketInterest re-derives the lane of the session's player each time
TEST_F(PlayerLaneTest, SetPacketInterest_RederivesTheLane)
{
    TestPlayer* player = CreateTestPlayer(1, "Toggled");
    WorldSession* session = player->GetSession();

    session->SetPacketInterest(&SomeInterest());
    EXPECT_FALSE(player->GetLaneReasons() & REAL_PLAYER);

    session->SetPacketInterest(nullptr);
    EXPECT_TRUE(player->GetLaneReasons() & REAL_PLAYER);

    session->SetPacketInterest(&SomeInterest());
    EXPECT_FALSE(player->GetLaneReasons() & REAL_PLAYER);
}

// An interest set on the session before the player is created, as a server-driven login does, gives the new player
// no real-player lane from its constructor on
TEST_F(PlayerLaneTest, InterestSetBeforeLogin_PlayerCreatedWithoutTheLane)
{
    // Leaked on purpose, as the fixture's: their destructors reach the database
    auto* session = new WorldSession(1, std::string("Login"), 0, nullptr, SEC_PLAYER,
        EXPANSION_WRATH_OF_THE_LICH_KING, 0, LOCALE_enUS, 0, false, false, 0);
    session->InitRBACDataForTest();
    session->SetPacketInterest(&SomeInterest());

    auto* player = new TestPlayer(session);

    EXPECT_EQ(player->GetSession(), session);
    EXPECT_FALSE(player->GetLaneReasons() & REAL_PLAYER);
}

// The lane is the player's own and stays with it while it is out of the world, as across a map change
TEST_F(PlayerLaneTest, RealPlayerLane_KeptOutOfTheWorld)
{
    TestPlayer* player = CreateTestPlayer(1, "Traveller");
    ASSERT_TRUE(player->GetLaneReasons() & REAL_PLAYER);

    player->RemoveFromWorld();
    EXPECT_TRUE(player->GetLaneReasons() & REAL_PLAYER);

    player->AddToWorld();
    EXPECT_TRUE(player->GetLaneReasons() & REAL_PLAYER);
}

// In a colour pass, a grid task that owns the area such a player stands in may write it but not run its code:
// interactions with it are queued for a serial step, as with a client's player
TEST_F(PlayerLaneTest, RealPlayerLane_OwnedPlayerWritableButNotChangeable)
{
    TestPlayer* player = CreateTestPlayer(1, "Owned");
    player->Relocate(WorldCoord(TASK_X + 0.5f), WorldCoord(TASK_Y + 0.5f), 0.0f);
    ASSERT_TRUE(player->IsSerialLane());

    Acore::MapThreading::ScopedColourPass pass(GetTestMap(), Acore::MapThreading::GridColourIndex(TASK_X, TASK_Y),
        TASK_X, TASK_Y);
    EXPECT_TRUE(Acore::MapThreading::IsWritable(player));
    EXPECT_FALSE(Acore::MapThreading::CanChange(player));
}

// The same player with a packet interest is the running task's to change
TEST_F(PlayerLaneTest, FilteredPlayer_OwnedPlayerChangeable)
{
    TestPlayer* player = CreateTestPlayer(1, "Bot");
    player->GetSession()->SetPacketInterest(&SomeInterest());
    player->Relocate(WorldCoord(TASK_X + 0.5f), WorldCoord(TASK_Y + 0.5f), 0.0f);
    ASSERT_FALSE(player->IsSerialLane());

    Acore::MapThreading::ScopedColourPass pass(GetTestMap(), Acore::MapThreading::GridColourIndex(TASK_X, TASK_Y),
        TASK_X, TASK_Y);
    EXPECT_TRUE(Acore::MapThreading::CanChange(player));
}

} // namespace
