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

#ifndef __WORLDSESSIONMGR_H
#define __WORLDSESSIONMGR_H

#include "Common.h"
#include "Duration.h"
#include "IWorld.h"
#include "LockedQueue.h"
#include "ObjectGuid.h"
#include <atomic>
#include <list>
#include <map>
#include <unordered_map>

class Player;
class WorldPacket;
class WorldSession;

struct AccountPlayHistory
{
    Seconds logoutTime = Seconds::zero();
    Seconds playedTime = Seconds::zero(); // reset after 5 hours offline time
};

class WorldSessionMgr
{
public:
    static WorldSessionMgr* Instance();

    WorldSessionMgr();
    ~WorldSessionMgr();

    WorldSession* FindSession(uint32 id) const;
    WorldSession* FindOfflineSession(uint32 id) const;
    WorldSession* FindOfflineSessionForCharacterGUID(ObjectGuid::LowType guidLow) const;

    void UpdateSessions(uint32 const diff);

    bool KickSession(uint32 id);
    void KickAll();
    void KickAllLess(AccountTypes sec);
    void AddSession(WorldSession* session);

    void AddQueuedPlayer(WorldSession* session);
    bool RemoveQueuedPlayer(WorldSession* session);
    int32 GetQueuePos(WorldSession* session);
    bool HasRecentlyDisconnected(WorldSession* session);

    typedef std::unordered_map<uint32, WorldSession*> SessionMap;
    SessionMap const& GetAllSessions() const { return _sessions; }

    /// Get the number of current active sessions
    void UpdateMaxSessionCounters();
    uint32 GetActiveAndQueuedSessionCount() const { return _sessions.size(); }
    uint32 GetActiveSessionCount() const { return _sessions.size() - _queuedPlayer.size(); }
    uint32 GetQueuedSessionCount() const { return _queuedPlayer.size(); }
    /// Get the maximum number of parallel sessions on the server since last reboot
    uint32 GetMaxQueuedSessionCount() const { return _maxQueuedSessionCount; }
    uint32 GetMaxActiveSessionCount() const { return _maxActiveSessionCount; }
    /// Get number of players
    inline uint32 GetPlayerCount() const { return _playerCount.load(std::memory_order_relaxed); }
    inline uint32 GetMaxPlayerCount() const { return _maxPlayerCount.load(std::memory_order_relaxed); }
    /// Active session server limit
    void SetPlayerAmountLimit(uint32 limit) { _playerLimit = limit; }
    uint32 GetPlayerAmountLimit() const { return _playerLimit; }

    /// Increase/Decrease number of players. Players are created and freed on map threads too (modules' bots).
    inline void IncreasePlayerCount()
    {
        uint32 const count = _playerCount.fetch_add(1, std::memory_order_relaxed) + 1;
        // compare_exchange_weak reloads max when another thread changed it first
        uint32 max = _maxPlayerCount.load(std::memory_order_relaxed);
        while (max < count)
            if (_maxPlayerCount.compare_exchange_weak(max, count, std::memory_order_relaxed))
                break;
    }
    inline void DecreasePlayerCount() { _playerCount.fetch_sub(1, std::memory_order_relaxed); }

    // During a tick of maps updated in colour passes (Acore::MapThreading::IsMapUpdateRunning), the packet is copied
    // and sent on the world thread at the end of the tick, so the session list and the receivers are read there
    void SendGlobalMessage(WorldPacket const* packet, WorldSession* self = nullptr, TeamId teamId = TEAM_NEUTRAL);
    void SendGlobalGMMessage(WorldPacket const* packet, WorldSession* self = nullptr, TeamId teamId = TEAM_NEUTRAL);
    void SendServerMessage(ServerMessageType messageID, std::string stringParam = "", Player* player = nullptr);

    void DoForAllOnlinePlayers(std::function<void(Player*)> exec);

private:
    void SendGlobalMessageNow(WorldPacket const* packet, WorldSession* self, TeamId teamId);

    LockedQueue<WorldSession*> _addSessQueue;
    void AddSession_(WorldSession* session);

    SessionMap _sessions;
    SessionMap _offlineSessions;
    std::map<uint32 /*accountId*/, AccountPlayHistory> _accountsPlayHistory;

    typedef std::unordered_map<uint32, time_t> DisconnectMap;
    DisconnectMap _disconnects;

    typedef std::list<WorldSession*> Queue;
    Queue _queuedPlayer;

    uint32 _playerLimit;
    uint32 _maxActiveSessionCount;
    uint32 _maxQueuedSessionCount;
    std::atomic<uint32> _playerCount;
    std::atomic<uint32> _maxPlayerCount;
    uint32 _stalePruneTimer;
};

#define sWorldSessionMgr WorldSessionMgr::Instance()

#endif
