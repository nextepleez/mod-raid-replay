/*
 * mod-raid-replay: hooks and chat commands.
 * Released under GNU GPL v2, same as AzerothCore.
 */

#include "Chat.h"
#include "ChatCommand.h"
#include "CommandScript.h"
#include "InstanceScript.h"
#include "Map.h"
#include "Opcodes.h"
#include "Player.h"
#include "RaidReplay.h"
#include "ReplaySimple.h"
#include "ScriptMgr.h"
#include "WorldPacket.h"
#include "WorldSession.h"
#include <algorithm>
#include <optional>

using namespace Acore::ChatCommands;

namespace
{
    constexpr std::size_t REPLAYS_PER_PAGE = 10;
}

class RaidReplayWorldScript : public WorldScript
{
public:
    RaidReplayWorldScript() : WorldScript("RaidReplayWorldScript",
        { WORLDHOOK_ON_AFTER_CONFIG_LOAD, WORLDHOOK_ON_STARTUP, WORLDHOOK_ON_UPDATE, WORLDHOOK_ON_SHUTDOWN }) { }

    void OnAfterConfigLoad(bool /*reload*/) override { RaidReplay::LoadSettings(); }
    void OnStartup() override { RaidReplay::OnServerStart(); }
    void OnUpdate(uint32 /*diff*/) override { RaidReplay::OnWorldUpdate(); }
    void OnShutdown() override { RaidReplay::OnShutdown(); }
};

class RaidReplayServerScript : public ServerScript
{
public:
    RaidReplayServerScript() : ServerScript("RaidReplayServerScript",
        { SERVERHOOK_ON_PACKET_SENT, SERVERHOOK_CAN_PACKET_RECEIVE }) { }

    void OnPacketSent(WorldSession* session, WorldPacket const& packet) override
    {
        RaidReplay::OnPacketSent(session, packet);
    }

    bool CanPacketReceive(WorldSession* session, WorldPacket const& packet) override
    {
        if (session && packet.GetOpcode() == MSG_MOVE_WORLDPORT_ACK && session->GetPlayer())
            RaidReplay::OnPlayerArriving(session->GetPlayer());
        return !session || RaidReplay::IsPacketAllowed(session->GetPlayer(), packet);
    }
};

class RaidReplayGlobalScript : public GlobalScript
{
public:
    RaidReplayGlobalScript() : GlobalScript("RaidReplayGlobalScript", { GLOBALHOOK_ON_BEFORE_SET_BOSS_STATE }) { }

    void OnBeforeSetBossState(uint32 id, EncounterState newState, EncounterState oldState, Map* instance) override
    {
        if (newState == oldState)
            return;

        if (newState == IN_PROGRESS)
            RaidReplay::StartBossRecording(instance, id);
        else if (oldState == IN_PROGRESS)
            RaidReplay::EndBossRecording(instance, id,
                newState == DONE ? RaidReplay::RESULT_KILL : RaidReplay::RESULT_WIPE);
    }
};

class RaidReplayMapScript : public AllMapScript
{
public:
    RaidReplayMapScript() : AllMapScript("RaidReplayMapScript",
        { ALLMAPHOOK_ON_PLAYER_ENTER_ALL, ALLMAPHOOK_ON_PLAYER_LEAVE_ALL, ALLMAPHOOK_ON_MAP_UPDATE,
          ALLMAPHOOK_ON_CREATE_MAP, ALLMAPHOOK_ON_DESTROY_MAP }) { }

    void OnCreateMap(Map* map) override { RaidReplay::OnMapCreated(map); }
    void OnPlayerEnterAll(Map* map, Player* player) override { RaidReplay::OnPlayerEnterMap(player, map); }
    void OnPlayerLeaveAll(Map* /*map*/, Player* player) override { RaidReplay::OnPlayerLeaveMap(player); }
    void OnMapUpdate(Map* map, uint32 /*diff*/) override { RaidReplay::OnMapUpdate(map); }
    void OnDestroyMap(Map* map) override { RaidReplay::OnMapDestroy(map); }
};

class RaidReplayPlayerScript : public PlayerScript
{
public:
    RaidReplayPlayerScript() : PlayerScript("RaidReplayPlayerScript",
        { PLAYERHOOK_ON_LOGIN, PLAYERHOOK_ON_BEFORE_LOGOUT, PLAYERHOOK_ON_SAVE, PLAYERHOOK_ON_BEFORE_TELEPORT,
          PLAYERHOOK_NOT_VISIBLE_GLOBALLY_FOR, PLAYERHOOK_ON_GOSSIP_SELECT, PLAYERHOOK_ON_GOSSIP_SELECT_CODE }) { }

    /// Friends and guild mates see a viewer online, even if the body is hidden from the others in the replay.
    bool OnPlayerNotVisibleGloballyFor(Player* player, Player const* /*other*/) override
    {
        return player->GetPhaseMask() != RaidReplay::REPLAY_PHASE || !player->isGMVisible();
    }

    void OnPlayerSave(Player* player) override { RaidReplay::OnPlayerSave(player); }

    bool OnPlayerBeforeTeleport(Player* player, uint32 /*mapid*/, float /*x*/, float /*y*/, float /*z*/,
        float /*orientation*/, uint32 /*options*/, Unit* /*target*/) override
    {
        RaidReplay::OnPlayerTeleport(player);
        return true;
    }

    void OnPlayerLogin(Player* player) override { RaidReplay::OnPlayerLogin(player); }
    void OnPlayerBeforeLogout(Player* player) override { RaidReplay::OnPlayerLogout(player); }

    void OnPlayerGossipSelect(Player* player, uint32 menuId, uint32 sender, uint32 action) override
    {
        RaidReplay::Simple::OnMenuSelect(player, menuId, sender, action, nullptr);
    }

    void OnPlayerGossipSelectCode(Player* player, uint32 menuId, uint32 sender, uint32 action, char const* code) override
    {
        RaidReplay::Simple::OnMenuSelect(player, menuId, sender, action, code);
    }
};

class RaidReplayCommandScript : public CommandScript
{
public:
    RaidReplayCommandScript() : CommandScript("RaidReplayCommandScript") { }

    ChatCommandTable GetCommands() const override
    {
        static ChatCommandTable replayTable =
        {
            { "list",   HandleList,   SEC_PLAYER, Console::No },
            { "play",   HandlePlay,   SEC_PLAYER, Console::No },
            { "stop",   HandleStop,   SEC_PLAYER, Console::No },
            { "pause",  HandlePause,  SEC_PLAYER, Console::No },
            { "seek",   HandleSeek,   SEC_PLAYER, Console::No },
            { "speed",  HandleSpeed,  SEC_PLAYER, Console::No },
            { "ui",     HandleUi,     SEC_PLAYER, Console::No },
            { "button", HandleButton, SEC_PLAYER, Console::No },
            { "menu",   HandleMenu,   SEC_PLAYER, Console::No },
            { "log",    HandleLog,    SEC_PLAYER, Console::No },
            { "hello",  HandleHello,  SEC_PLAYER, Console::No },
            { "follow", HandleFollow, SEC_PLAYER, Console::No },
            { "status", HandleStatus, SEC_PLAYER, Console::No },
            { "record", HandleRecord, SEC_PLAYER, Console::No },
            { "walk",   HandleWalk,   SEC_PLAYER, Console::No },
            { "invite", HandleInvite, SEC_PLAYER, Console::No },
            { "join",   HandleJoin,   SEC_PLAYER, Console::No },
            { "decline", HandleDecline, SEC_PLAYER, Console::No },
            { "lead",   HandleLead,   SEC_PLAYER, Console::No },
            { "mark aim", HandleMarkAim, SEC_PLAYER, Console::No },
            { "mark clear", HandleMarkClear, SEC_PLAYER, Console::No },
            { "mark",   HandleMark,   SEC_PLAYER, Console::No },
            { "give",   HandleGive,   SEC_PLAYER, Console::No },
            { "take",   HandleTake,   SEC_PLAYER, Console::No },
            { "access", HandleAccess, SEC_PLAYER, Console::No },
            { "delete", HandleDelete, SEC_PLAYER, Console::No }
        };
        static ChatCommandTable commandTable =
        {
            { "replay", replayTable }
        };
        return commandTable;
    }

    static bool Say(ChatHandler* handler, std::string const& message)
    {
        handler->SendSysMessage(message);
        return true;
    }

    static bool HandleList(ChatHandler* handler, Optional<uint32> page)
    {
        std::vector<RaidReplay::Header> const replays = RaidReplay::ListRecordings(handler->GetSession()->GetPlayer());
        if (replays.empty())
            return Say(handler, "Записів твоїх боїв ще немає.");

        std::size_t const pages = (replays.size() + REPLAYS_PER_PAGE - 1) / REPLAYS_PER_PAGE;
        std::size_t const current = std::clamp<std::size_t>(page.value_or(1), 1, pages);
        std::size_t const skip = (current - 1) * REPLAYS_PER_PAGE;
        handler->PSendSysMessage("Реплеї, сторінка {} з {}:", current, pages);
        for (std::size_t i = skip; i < std::min(skip + REPLAYS_PER_PAGE, replays.size()); ++i)
        {
            RaidReplay::Header const& replay = replays[replays.size() - 1 - i];
            handler->PSendSysMessage("{}. {}, {}, {}, гравців: {}", replay.Id, replay.BossName,
                RaidReplay::ResultName(replay.Result), RaidReplay::FormatTime(replay.Duration), replay.Players);
        }
        return true;
    }

    static bool HandlePlay(ChatHandler* handler, uint32 id)
    {
        return Say(handler, RaidReplay::Watch(handler->GetSession()->GetPlayer(), id));
    }

    static bool HandleStop(ChatHandler* handler)
    {
        return Say(handler, RaidReplay::StopWatching(handler->GetSession()->GetPlayer()));
    }

    static bool HandlePause(ChatHandler* handler)
    {
        return Say(handler, RaidReplay::TogglePause(handler->GetSession()->GetPlayer()));
    }

    static bool HandleSeek(ChatHandler* handler, std::string time)
    {
        std::optional<uint32> const seconds = RaidReplay::ParseTime(time);
        if (!seconds)
            return Say(handler, "Вкажи час як 95 або 1:35.");
        return Say(handler, RaidReplay::SeekTo(handler->GetSession()->GetPlayer(), *seconds));
    }

    static bool HandleSpeed(ChatHandler* handler, float rate)
    {
        return Say(handler, RaidReplay::SetSpeed(handler->GetSession()->GetPlayer(), rate));
    }

    static bool HandleUi(ChatHandler* handler)
    {
        RaidReplay::RefreshUi(handler->GetSession()->GetPlayer());
        return true;
    }

    static bool HandleButton(ChatHandler* handler)
    {
        RaidReplay::RefreshRecordButton(handler->GetSession()->GetPlayer());
        return true;
    }

    static bool HandleFollow(ChatHandler* handler, Optional<std::string> name)
    {
        return Say(handler, RaidReplay::FollowPlayer(handler->GetSession()->GetPlayer(), name.value_or("")));
    }

    static bool HandleStatus(ChatHandler* handler)
    {
        return Say(handler, RaidReplay::Status(handler->GetSession()->GetPlayer()));
    }

    static bool HandleWalk(ChatHandler* handler)
    {
        return Say(handler, RaidReplay::ToggleWalking(handler->GetSession()->GetPlayer()));
    }

    static bool HandleInvite(ChatHandler* handler, std::string name)
    {
        return Say(handler, RaidReplay::Invite(handler->GetSession()->GetPlayer(), name));
    }

    static bool HandleJoin(ChatHandler* handler)
    {
        return Say(handler, RaidReplay::AnswerInvitation(handler->GetSession()->GetPlayer(), true));
    }

    static bool HandleDecline(ChatHandler* handler)
    {
        return Say(handler, RaidReplay::AnswerInvitation(handler->GetSession()->GetPlayer(), false));
    }

    static bool HandleLead(ChatHandler* handler, std::string name)
    {
        return Say(handler, RaidReplay::PassLead(handler->GetSession()->GetPlayer(), name));
    }

    static bool HandleMenu(ChatHandler* handler)
    {
        RaidReplay::Simple::ShowMenu(handler->GetSession()->GetPlayer());
        return true;
    }

    static bool HandleLog(ChatHandler* handler, Optional<std::string> name)
    {
        RaidReplay::SelectLog(handler->GetSession()->GetPlayer(), name.value_or(""));
        return true;
    }

    /// The addon answers with this, so that the server knows about it.
    static bool HandleHello(ChatHandler* handler)
    {
        RaidReplay::NoteAddon(handler->GetSession()->GetPlayer());
        return true;
    }

    static bool HandleMark(ChatHandler* handler, Optional<uint32> color)
    {
        return Say(handler, RaidReplay::SetMark(handler->GetSession()->GetPlayer(), color.value_or(0)));
    }

    static bool HandleMarkAim(ChatHandler* handler, uint32 color)
    {
        return Say(handler, RaidReplay::AimMark(handler->GetSession()->GetPlayer(), color));
    }

    static bool HandleMarkClear(ChatHandler* handler, Optional<uint32> color)
    {
        return Say(handler, RaidReplay::ClearMarks(handler->GetSession()->GetPlayer(), color.value_or(0)));
    }

    static bool HandleGive(ChatHandler* handler, uint32 id, Optional<std::string> name)
    {
        Player* player = handler->GetSession()->GetPlayer();
        std::string const answer = RaidReplay::GiveAccess(player, id, name.value_or(""));
        RaidReplay::RefreshAccess(player, id);
        return Say(handler, answer);
    }

    static bool HandleTake(ChatHandler* handler, uint32 id, std::string name)
    {
        Player* player = handler->GetSession()->GetPlayer();
        std::string const answer = RaidReplay::TakeAccess(player, id, name);
        RaidReplay::RefreshAccess(player, id);
        return Say(handler, answer);
    }

    /// For the addon, which shows the answer in a window of its own.
    static bool HandleAccess(ChatHandler* handler, uint32 id)
    {
        RaidReplay::RefreshAccess(handler->GetSession()->GetPlayer(), id);
        return true;
    }

    static bool HandleDelete(ChatHandler* handler, uint32 id)
    {
        return Say(handler, RaidReplay::Delete(handler->GetSession()->GetPlayer(), id));
    }

    static bool HandleRecord(ChatHandler* handler)
    {
        return Say(handler, RaidReplay::ToggleManualRecording(handler->GetSession()->GetPlayer()));
    }
};

void AddRaidReplayScripts()
{
    new RaidReplayWorldScript();
    new RaidReplayServerScript();
    new RaidReplayGlobalScript();
    new RaidReplayMapScript();
    new RaidReplayPlayerScript();
    new RaidReplayCommandScript();
}
