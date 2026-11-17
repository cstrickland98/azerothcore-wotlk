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

#include "CombatManager.h"
#include "DBCStores.h"
#include "TestCreature.h"
#include "TestMap.h"
#include "UnitAI.h"
#include "WorldMock.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include <functional>

using namespace testing;

namespace
{

// Calls the given functions from the combat hooks, the way an AI or script that reacts to combat start or end does
class HookAI : public UnitAI
{
public:
    explicit HookAI(Unit* unit) : UnitAI(unit) { }

    void UpdateAI(uint32 /*diff*/) override { }
    void OnCharmed(bool /*apply*/) override { }
    void JustEnteredCombat(Unit* /*who*/) override
    {
        if (onEnter)
            onEnter();
    }
    void JustExitedCombat() override
    {
        if (onExit)
            onExit();
    }

    std::function<void()> onEnter;
    std::function<void()> onExit;
};

// Combat hooks that end other combat while a combat or threat walk runs: the walk must look each reference up again
// instead of reading one the hook freed. A and C (faction 1) are hostile to B and D (faction 2).
class CombatReentrancyTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        _previousWorld = std::move(sWorld);
        _worldMock = new NiceMock<WorldMock>();

        ON_CALL(*_worldMock, getIntConfig(_)).WillByDefault(Return(0));
        ON_CALL(*_worldMock, getFloatConfig(_)).WillByDefault(Return(1.0f));
        ON_CALL(*_worldMock, getBoolConfig(_)).WillByDefault(Return(false));
        static std::string emptyString;
        ON_CALL(*_worldMock, GetDataPath()).WillByDefault(ReturnRef(emptyString));

        sWorld.reset(_worldMock);

        AddFaction(90001, 1, 2);
        AddFaction(90002, 2, 1);

        TestMap::EnsureDBC();
        _map = new TestMap();

        uint32 entry = 12345;
        for (std::size_t i = 0; i < _units.size(); ++i)
        {
            _units[i] = new TestCreature();
            _units[i]->SetupForCombatTest(_map, i + 1, entry++);
            _units[i]->SetFaction(i % 2 == 0 ? 90001 : 90002);
            _ais[i] = new HookAI(_units[i]);
            _units[i]->SetAI(_ais[i]);
        }
    }

    void TearDown() override
    {
        for (HookAI* ai : _ais)
            ai->onEnter = ai->onExit = nullptr;
        for (TestCreature* unit : _units)
            unit->CleanupCombatState();
        for (std::size_t i = 0; i < _units.size(); ++i)
        {
            _units[i]->SetAI(nullptr);
            delete _ais[i];
            delete _units[i];
        }
        delete _map;
        sWorld = std::move(_previousWorld);
    }

    static void AddFaction(uint32 id, uint32 ourMask, uint32 hostileMask)
    {
        auto* faction = new FactionTemplateEntry{};
        faction->ID = id;
        faction->faction = id;
        faction->factionFlags = 0;
        faction->ourMask = ourMask;
        faction->friendlyMask = 0;
        faction->hostileMask = hostileMask;
        for (auto& e : faction->enemyFaction) e = 0;
        for (auto& f : faction->friendFaction) f = 0;
        sFactionTemplateStore.SetEntry(id, faction);
    }

    TestCreature* A() { return _units[0]; }
    TestCreature* B() { return _units[1]; }
    TestCreature* C() { return _units[2]; }
    TestCreature* D() { return _units[3]; }
    HookAI* AiOf(TestCreature* unit)
    {
        for (std::size_t i = 0; i < _units.size(); ++i)
            if (_units[i] == unit)
                return _ais[i];
        return nullptr;
    }

    std::unique_ptr<IWorld> _previousWorld;
    NiceMock<WorldMock>* _worldMock = nullptr;
    TestMap* _map = nullptr;
    std::array<TestCreature*, 4> _units{};
    std::array<HookAI*, 4> _ais{};
};

// D inherits B's combat with A and C; entering combat, D's hook ends all of B's combat
// cppcheck-suppress syntaxError
TEST_F(CombatReentrancyTest, InheritCombatStatesFrom_HookEndsWhosCombat)
{
    B()->TestGetCombatMgr().SetInCombatWith(A());
    B()->TestGetCombatMgr().SetInCombatWith(C());
    AiOf(D())->onEnter = [this]() { B()->TestGetCombatMgr().EndAllCombat(); };

    D()->TestGetCombatMgr().InheritCombatStatesFrom(B());

    EXPECT_FALSE(B()->TestGetCombatMgr().HasCombat());
    // the first reference was inherited; the second was gone by its turn
    EXPECT_NE(D()->TestGetCombatMgr().IsInCombatWith(A()), D()->TestGetCombatMgr().IsInCombatWith(C()));
}

// B is in combat with A and C; ending them, each exit hook ends the other one's combat, which the walk had collected
TEST_F(CombatReentrancyTest, EndCombatIf_HookEndsAnotherCollectedReference)
{
    B()->TestGetCombatMgr().SetInCombatWith(A());
    B()->TestGetCombatMgr().SetInCombatWith(C());
    AiOf(A())->onExit = [this]() { C()->TestGetCombatMgr().EndAllCombat(); };
    AiOf(C())->onExit = [this]() { A()->TestGetCombatMgr().EndAllCombat(); };

    B()->TestGetCombatMgr().EndCombatIf([](CombatReference const&) { return true; }, true);

    EXPECT_FALSE(A()->TestGetCombatMgr().HasCombat());
    EXPECT_FALSE(B()->TestGetCombatMgr().HasCombat());
    EXPECT_FALSE(C()->TestGetCombatMgr().HasCombat());
}

// Two expired PvP references: ending the first, the hook ends the second
TEST_F(CombatReentrancyTest, Update_HookEndsTheNextExpiredReference)
{
    for (TestCreature* unit : _units)
        unit->SetControlledByPlayer(true);
    B()->TestGetCombatMgr().SetInCombatWith(A());
    B()->TestGetCombatMgr().SetInCombatWith(C());
    ASSERT_EQ(B()->TestGetCombatMgr().GetPvPCombatRefs().size(), 2u);
    AiOf(A())->onExit = [this]() { C()->TestGetCombatMgr().EndAllCombat(); };
    AiOf(C())->onExit = [this]() { A()->TestGetCombatMgr().EndAllCombat(); };

    B()->TestGetCombatMgr().Update(PvPCombatReference::PVP_COMBAT_TIMEOUT + 1);

    EXPECT_FALSE(B()->TestGetCombatMgr().HasCombat());
    EXPECT_FALSE(A()->TestGetCombatMgr().HasCombat());
    EXPECT_FALSE(C()->TestGetCombatMgr().HasCombat());
}

// Ending combat beyond range, a hook ends the other far reference
TEST_F(CombatReentrancyTest, EndCombatBeyondRange_HookEndsAnotherFarReference)
{
    B()->TestGetCombatMgr().SetInCombatWith(A());
    B()->TestGetCombatMgr().SetInCombatWith(C());
    A()->Relocate(100.0f, 0.0f, 0.0f);
    C()->Relocate(0.0f, 100.0f, 0.0f);
    AiOf(A())->onExit = [this]() { C()->TestGetCombatMgr().EndAllCombat(); };
    AiOf(C())->onExit = [this]() { A()->TestGetCombatMgr().EndAllCombat(); };

    B()->TestGetCombatMgr().EndCombatBeyondRange(10.0f);

    EXPECT_FALSE(B()->TestGetCombatMgr().HasCombat());
}

}
