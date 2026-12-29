/*
 * mod-raid-replay: module-wide settings and entry points.
 * Released under GNU GPL v2, same as AzerothCore.
 */

#ifndef MOD_RAID_REPLAY_H
#define MOD_RAID_REPLAY_H

#include "Define.h"
#include "ReplayData.h"
#include <optional>
#include <string>
#include <vector>

class Map;
class Player;
class WorldPacket;
class WorldSession;

namespace RaidReplay
{
    /// Viewers are moved to a phase of their own, so live creatures neither show up nor attack.
    constexpr uint32 REPLAY_PHASE = 0x40000000;

    /// A spell without cost and with unlimited range that asks for a place on the ground. Viewers have it in their
    /// client only, for the sake of the cursor, and it is never cast.
    constexpr uint32 AIM_SPELL = 53349;

    struct Settings
    {
        bool Enabled = true;
        bool RecordBosses = true;
        std::string Directory = "replays";
        float Radius = 120.0f;
        uint32 MinDuration = 10000;
        uint32 TailDuration = 5000;
        std::size_t MaxSize = 128 * 1024 * 1024;
        uint32 ManualLimit = 15 * 60 * 1000;
        uint32 KeepDays = 14;                               ///< 0 keeps everything
        uint64 FolderLimit = 5120ull * 1024 * 1024;         ///< 0 means no limit
        uint32 ManualPerPlayer = 10;                        ///< 0 means no limit
        uint32 MaxCopies = 20;                              ///< raids made for viewers at the same time, 0 means no limit
    };

    Settings const& GetSettings();
    void LoadSettings();
    /// Puts characters back in place after a crash and reads the list of recordings.
    void OnServerStart();
    void LoadIndex();
    void OnWorldUpdate();
    void OnShutdown();

    // Recording
    void StartBossRecording(Map* map, uint32 bossId);
    void EndBossRecording(Map* map, uint32 bossId, ReplayResult result);
    std::string ToggleManualRecording(Player* player);
    void OnPacketSent(WorldSession* session, WorldPacket const& packet);
    /// Viewers cannot be thrown out by portals and cannot use anything of their own.
    bool IsPacketAllowed(Player* player, WorldPacket const& packet);
    void OnMapUpdate(Map* map);
    void OnMapDestroy(Map* map);
    /// Only fights the account took part in. Game masters get all of them.
    std::vector<Header> ListRecordings(Player* player);
    /// Takes it off the list of this player. Game masters delete it for everyone.
    std::string Delete(Player* player, uint32 id);
    /// Lets someone watch a fight on their own, whether they are online or not. An empty name lists those who can.
    std::string GiveAccess(Player* player, uint32 id, std::string name);
    std::string TakeAccess(Player* player, uint32 id, std::string name);

    // Watching. Every function returns a message for the viewer.
    std::string Watch(Player* viewer, uint32 id);
    std::string StopWatching(Player* viewer);
    std::string TogglePause(Player* viewer);
    std::string SetSpeed(Player* viewer, float rate);
    std::string SeekTo(Player* viewer, uint32 seconds);
    std::string FollowPlayer(Player* viewer, std::string const& name);
    std::string Status(Player* viewer);
    /// Asks one player to watch together. Only the leader can invite and control.
    std::string Invite(Player* viewer, std::string name);
    std::string AnswerInvitation(Player* player, bool accept);
    std::string PassLead(Player* viewer, std::string const& name);
    /// Puts a mark where the leader stands, or clears all marks.
    /// Colors count from 1. Zero stands for a free color here, and for all of them in ClearMarks.
    std::string SetMark(Player* viewer, uint32 color);
    /// The next click on the ground puts the mark there.
    std::string AimMark(Player* viewer, uint32 color);
    std::string ClearMarks(Player* viewer, uint32 color);
    /// Between flying and walking on the ground.
    std::string ToggleWalking(Player* viewer);
    /// Sends the list of recordings and the current replay to the addon.
    void RefreshUi(Player* viewer);
    /// Tells the addon who has been given access to a recording.
    void RefreshAccess(Player* player, uint32 id);
    /// Sends the state of the record button to the addon.
    void RefreshRecordButton(Player* player);
    void OnPlayerEnterMap(Player* player, Map* map);
    void OnPlayerLeaveMap(Player* player);
    /// Called right before a player who has been sent to another map appears there.
    void OnPlayerArriving(Player* player);
    void OnMapCreated(Map* map);
    void OnPlayerTeleport(Player* player);
    void OnPlayerSave(Player* player);
    void OnPlayerLogin(Player* player);
    void OnPlayerLogout(Player* player);

    /// The addon has answered, so this player does not need dialog windows.
    void NoteAddon(Player* player);
    /// Whose log the addon shows. An empty name closes it.
    std::string SelectLog(Player* viewer, std::string const& name);

    /// What the simple control has to know about the replay.
    struct WatchedFight
    {
        std::string BossName;
        uint32 Position = 0;
        uint32 Duration = 0;
        bool Paused = false;
        bool Leads = false;
        uint32 Followed = 0;                                ///< place in Players from 1
        std::vector<std::string> Players;
        std::vector<Moment> Moments;
    };

    std::optional<WatchedFight> GetWatched(Player* viewer);
    /// Latest lines of the log of the player who is being followed.
    std::vector<std::string> RecentActions(Player* viewer);

    std::string Describe(Player* viewer, Moment const& moment, std::vector<std::string> const& players);
    /// Where to jump to see what led to it.
    uint32 SecondsBefore(Moment const& moment);

    char const* ResultName(uint8 result);
    std::string FormatTime(uint32 milliseconds);
    /// Accepts "95" and "1:35".
    std::optional<uint32> ParseTime(std::string_view text);
}

#endif
