/*
 * mod-raid-replay: control of a replay for viewers without the addon.
 * Released under GNU GPL v2, same as AzerothCore.
 */

#include "ReplaySimple.h"
#include "Chat.h"
#include "Player.h"
#include "RaidReplay.h"
#include "ScriptedGossip.h"
#include "StringFormat.h"
#include "WorldPacket.h"
#include "WorldSession.h"
#include <algorithm>

namespace RaidReplay::Simple
{
    namespace
    {
        constexpr uint32 MENU_ID = 9900731;
        constexpr uint32 MENU_TEXT = 9900731;
        constexpr uint32 LINES_PER_PAGE = 24;               // the client accepts 32 lines at most
        constexpr uint32 MAX_TEXT_OPTIONS = 8;

        /// Sender of a menu line: which page it belongs to or what it does.
        enum Page : uint32
        {
            PAGE_MAIN = 1,
            PAGE_EVENTS,
            PAGE_PLAYERS,
            PAGE_FIGHTS,
            DO_PAUSE,
            DO_WALK,
            DO_SEEK,
            DO_SEEK_TEXT,
            DO_FOLLOW,
            DO_ACTIONS,
            DO_INVITE,
            DO_MARK,
            DO_CLEAR_MARKS,
            DO_WATCH,
            DO_CLOSE,
            DO_ANSWER
        };

        void Begin(Player* player)
        {
            ClearGossipMenuFor(player);
            player->PlayerTalkClass->GetGossipMenu().SetMenuId(MENU_ID);
        }

        void Line(Player* player, uint32 page, uint32 value, std::string const& text)
        {
            AddGossipItemFor(player, GOSSIP_ICON_CHAT, text, page, value);
        }

        void Question(Player* player, uint32 page, std::string const& text, std::string const& question)
        {
            AddGossipItemFor(player, GOSSIP_ICON_CHAT, text, page, 0, question, 0, true);
        }

        void Send(Player* player)
        {
            SendGossipMenuFor(player, MENU_TEXT, player->GetGUID());
        }

        /// Lines of one page, and the way to the others.
        template <class Add>
        void Paged(Player* player, uint32 page, uint32 number, std::size_t count, Add&& add)
        {
            std::size_t const first = std::size_t(number) * LINES_PER_PAGE;
            std::size_t const last = std::min(first + LINES_PER_PAGE, count);
            for (std::size_t i = first; i < last; ++i)
                add(i);
            if (last < count)
                Line(player, page, number + 1, "Далі...");
            if (number)
                Line(player, page, number - 1, "Назад...");
        }

        void ShowControls(Player* player, WatchedFight const& fight)
        {
            Begin(player);
            Line(player, PAGE_MAIN, 0, Acore::StringFormat("{}: {} з {}{}", fight.BossName, FormatTime(fight.Position),
                FormatTime(fight.Duration), fight.Paused ? ", пауза" : ""));
            if (fight.Leads)
                Line(player, DO_PAUSE, 0, fight.Paused ? "Продовжити" : "Пауза");
            Line(player, PAGE_PLAYERS, 0, "Стежити за гравцем");
            Line(player, DO_WALK, 0, "Літати чи ходити");
            if (fight.Followed)
                Line(player, DO_ACTIONS, 0, Acore::StringFormat("Що робив {} (у чат)", fight.Players[fight.Followed - 1]));
            if (fight.Leads)
            {
                Line(player, PAGE_EVENTS, 0, "Події бою");
                Question(player, DO_SEEK_TEXT, "Перейти на час...", "Впиши час, наприклад 1:30");
                Question(player, DO_INVITE, "Запросити гравця...", "Впиши ім'я персонажа");
                Line(player, DO_MARK, 0, "Поставити мітку там, де я стою");
                Line(player, DO_CLEAR_MARKS, 0, "Прибрати мітки");
            }
            Line(player, PAGE_FIGHTS, 0, "Інші записи");
            Line(player, DO_CLOSE, 0, "Закрити реплей");
            Send(player);
        }

        void ShowEvents(Player* player, WatchedFight const& fight, uint32 number)
        {
            Begin(player);
            if (fight.Moments.empty())
                Line(player, PAGE_MAIN, 0, "У цьому бою нічого особливого не сталося.");
            Paged(player, PAGE_EVENTS, number, fight.Moments.size(), [&](std::size_t i)
            {
                Moment const& moment = fight.Moments[i];
                Line(player, DO_SEEK, SecondsBefore(moment),
                    Acore::StringFormat("{}  {}", FormatTime(moment.Time), Describe(player, moment, fight.Players)));
            });
            Line(player, PAGE_MAIN, 0, "До керування");
            Send(player);
        }

        void ShowPlayers(Player* player, WatchedFight const& fight, uint32 number)
        {
            Begin(player);
            if (fight.Followed)
                Line(player, DO_FOLLOW, 0, "Відпустити камеру");
            Paged(player, PAGE_PLAYERS, number, fight.Players.size(), [&](std::size_t i)
            {
                Line(player, DO_FOLLOW, static_cast<uint32>(i) + 1, fight.Players[i]);
            });
            Line(player, PAGE_MAIN, 0, "До керування");
            Send(player);
        }

        void ShowFights(Player* player, bool watching, uint32 number)
        {
            std::vector<Header> const fights = ListRecordings(player);
            Begin(player);
            if (fights.empty())
                Line(player, PAGE_FIGHTS, 0, "Записів твоїх боїв ще немає.");
            Paged(player, PAGE_FIGHTS, number, fights.size(), [&](std::size_t i)
            {
                Header const& fight = fights[fights.size() - 1 - i];
                Line(player, DO_WATCH, fight.Id, Acore::StringFormat("{}. {}, {}, {}", fight.Id, fight.BossName,
                    ResultName(fight.Result), FormatTime(fight.Duration)));
            });
            if (watching)
                Line(player, PAGE_MAIN, 0, "До керування");
            Send(player);
        }
    }

    void Notify(Player* viewer, std::string const& text)
    {
        viewer->GetSession()->SendAreaTriggerMessage(std::string_view(text));
    }

    void ShowMenu(Player* player)
    {
        if (std::optional<WatchedFight> const fight = GetWatched(player))
            ShowControls(player, *fight);
        else
            ShowFights(player, false, 0);
    }

    void ShowInvitation(Player* player, std::string const& host, std::string const& bossName)
    {
        Begin(player);
        Line(player, DO_ANSWER, 1, Acore::StringFormat("Дивитися з {}: {}", host, bossName));
        Line(player, DO_ANSWER, 0, "Відмовитися");
        Send(player);
    }

    void OnMenuSelect(Player* player, uint32 menuId, uint32 page, uint32 value, char const* text)
    {
        if (menuId != MENU_ID)
            return;

        std::optional<WatchedFight> const fight = GetWatched(player);
        CloseGossipMenuFor(player);
        std::string const typed = text ? text : "";
        std::string answer;
        switch (page)
        {
            case DO_ANSWER:
                answer = AnswerInvitation(player, value != 0);
                break;
            case DO_WATCH:
                answer = Watch(player, value);
                break;
            case PAGE_FIGHTS:
                ShowFights(player, fight.has_value(), value);
                return;
            default:
                if (!fight)
                    return;
                break;
        }

        switch (page)
        {
            case PAGE_MAIN:
                ShowControls(player, *fight);
                return;
            case PAGE_EVENTS:
                ShowEvents(player, *fight, value);
                return;
            case PAGE_PLAYERS:
                ShowPlayers(player, *fight, value);
                return;
            case DO_PAUSE:
                answer = TogglePause(player);
                break;
            case DO_WALK:
                answer = ToggleWalking(player);
                break;
            case DO_SEEK:
                answer = SeekTo(player, value);
                break;
            case DO_SEEK_TEXT:
                if (std::optional<uint32> const time = ParseTime(typed))
                    answer = SeekTo(player, *time);
                else
                    answer = "Час пиши так: 1:30";
                break;
            case DO_FOLLOW:
                answer = FollowPlayer(player, value && value <= fight->Players.size() ? fight->Players[value - 1] : "");
                break;
            case DO_ACTIONS:
                for (std::string const& line : RecentActions(player))
                    ChatHandler(player->GetSession()).SendSysMessage(line);
                return;
            case DO_INVITE:
                answer = Invite(player, typed);
                break;
            case DO_MARK:
                answer = SetMark(player, 0);
                break;
            case DO_CLEAR_MARKS:
                answer = ClearMarks(player, 0);
                break;
            case DO_CLOSE:
                answer = StopWatching(player);
                break;
            default:
                break;
        }
        if (!answer.empty())
            Notify(player, answer);
    }

    bool SendHeading(Player* player, WorldPacket const& query)
    {
        if (query.size() < 4 || query.read<uint32>(0) != MENU_TEXT)
            return false;

        std::string const heading = "Реплей рейду";
        WorldPacket data(SMSG_NPC_TEXT_UPDATE, 400);
        data << uint32(MENU_TEXT);
        for (uint32 i = 0; i < MAX_TEXT_OPTIONS; ++i)
        {
            data << float(i ? 0.0f : 1.0f);
            data << (i ? std::string() : heading);
            data << (i ? std::string() : heading);
            data << uint32(0);                              // language
            for (uint32 emote = 0; emote < 6; ++emote)
                data << uint32(0);
        }
        player->SendDirectMessage(&data);
        return true;
    }
}
