/*
 * mod-raid-replay: feeds the RaidReplayUI addon.
 * Released under GNU GPL v2, same as AzerothCore.
 */

#include "ReplayUi.h"
#include "Opcodes.h"
#include "Player.h"
#include "ReplayPlayback.h"
#include "SharedDefines.h"
#include "StringFormat.h"
#include "Timer.h"
#include "WorldPacket.h"
#include <algorithm>
#include <utility>

namespace RaidReplay
{
    namespace
    {
        constexpr uint32 UPDATE_INTERVAL = 500;
        constexpr std::size_t MAX_MESSAGE = 220;
        constexpr std::size_t MAX_LISTED = 100;
        constexpr std::size_t LOG_LINES = 150;              // as many as the addon keeps

        void Send(Player* viewer, std::string const& body)
        {
            std::string const message = "RaidReplay\t" + body;
            WorldPacket data(SMSG_MESSAGECHAT, 32 + message.size());
            data << uint8(CHAT_MSG_WHISPER);
            data << uint32(LANG_ADDON);
            data << uint64(0);
            data << uint32(0);
            data << uint64(0);
            data << uint32(message.size() + 1);
            data << message;
            data << uint8(0);
            viewer->SendDirectMessage(&data);
        }
    }

    void UiFeed::Begin(Player* viewer, Playback& show, bool walking)
    {
        Header const& info = show.Info();
        Send(viewer, Acore::StringFormat("B~{}~{}~{}", info.Id, info.Duration, info.BossName));

        auto const& roster = show.Roster();
        for (std::size_t i = 0; i < roster.size(); ++i)
            Send(viewer, Acore::StringFormat("P~{}~{}~{}", i + 1, roster[i].second.Class, roster[i].second.Name));

        std::string moments;
        for (Moment const& moment : show.Moments())
        {
            moments += Acore::StringFormat("{},{},{};", moment.Time, char(moment.Kind), moment.Value);
            if (moments.size() > MAX_MESSAGE - 25)
            {
                Send(viewer, "M~" + moments);
                moments.clear();
            }
        }
        if (!moments.empty())
            Send(viewer, "M~" + moments);

        _logOf = 0;
        _health.assign(roster.size(), -2);
        Update(viewer, show, walking, true);
    }

    void UiFeed::SendCasts(Player* viewer, Playback& show)
    {
        bool reset = false;
        std::vector<CastInfo> const casts = show.TakeCasts(reset);
        if (reset)
            Send(viewer, "R");

        std::string message;
        auto const& roster = show.Roster();
        for (CastInfo const& cast : casts)
        {
            auto const itr = std::find_if(roster.begin(), roster.end(), [&](auto const& entry)
            {
                return entry.first == cast.Caster;
            });
            if (itr == roster.end())
                continue;

            message += Acore::StringFormat("{},{},{},{};", itr - roster.begin() + 1, char(cast.Type), cast.SpellId,
                cast.Time);
            if (message.size() > MAX_MESSAGE - 20)
            {
                Send(viewer, "C~" + message);
                message.clear();
            }
        }
        if (!message.empty())
            Send(viewer, "C~" + message);
    }

    void UiFeed::SendLog(Player* viewer, Playback const& show)
    {
        if (!_selected || _selected > show.Logs().size())
        {
            if (std::exchange(_logOf, 0))
                Send(viewer, "G~0");
            return;
        }

        std::vector<LogLine> const& log = show.Logs()[_selected - 1];
        std::size_t const last = std::upper_bound(log.begin(), log.end(), show.Position(),
            [](uint32 time, LogLine const& line) { return time < line.Time; }) - log.begin();
        // Back in time, far ahead or somebody else: start over.
        if (_logOf != _selected || last < _logSent || last - _logSent > LOG_LINES)
        {
            Send(viewer, Acore::StringFormat("G~{}", _selected));
            _logOf = _selected;
            _logSent = last > LOG_LINES ? last - LOG_LINES : 0;
        }

        std::string lines;
        for (; _logSent < last; ++_logSent)
        {
            LogLine const& line = log[_logSent];
            lines += Acore::StringFormat("{},{},{},{},{};", line.Time, char(line.Kind), line.SpellId, line.Other,
                line.Amount);
            if (lines.size() > MAX_MESSAGE - 40)
            {
                Send(viewer, "N~" + lines);
                lines.clear();
            }
        }
        if (!lines.empty())
            Send(viewer, "N~" + lines);
    }

    void UiFeed::Update(Player* viewer, Playback& show, bool walking, bool force)
    {
        // Casts go out at once, everything else twice a second.
        SendCasts(viewer, show);
        SendLog(viewer, show);

        uint32 const now = getMSTime();
        if (!force && getMSTimeDiff(_sentAt, now) < UPDATE_INTERVAL)
            return;
        _sentAt = now;

        Send(viewer, Acore::StringFormat("T~{}~{}~{}~{}~{}~{}", show.Position(),
            show.IsPaused() || show.IsAtEnd() ? 1 : 0, show.RatePercent(), show.FollowedIndex(),
            walking ? 1 : 0, _selected));

        std::string changes;
        auto const& roster = show.Roster();
        for (std::size_t i = 0; i < roster.size(); ++i)
        {
            int32 const health = show.HealthPercent(roster[i].first);
            if (health == _health[i])
                continue;
            _health[i] = health;
            changes += Acore::StringFormat("{},{};", i + 1, health);
            if (changes.size() > MAX_MESSAGE)
            {
                Send(viewer, "H~" + changes);
                changes.clear();
            }
        }
        if (!changes.empty())
            Send(viewer, "H~" + changes);
    }

    void UiFeed::SendGuests(Player* player, uint32 id, std::vector<std::string> const& names)
    {
        // The first message starts the list over, the others add to it.
        bool first = true;
        std::string list;
        auto const send = [&]
        {
            Send(player, Acore::StringFormat("A~{}~{}~{}", id, first ? 1 : 0, list));
            first = false;
            list.clear();
        };
        for (std::string const& name : names)
        {
            if (list.size() + name.size() > MAX_MESSAGE - 20)
                send();
            list += (list.empty() ? "" : ",") + name;
        }
        if (first || !list.empty())
            send();
    }

    void UiFeed::SendParty(Player* viewer, bool leads, std::vector<std::string> const& names)
    {
        std::string list;
        for (std::string const& name : names)
            if (list.size() + name.size() < MAX_MESSAGE)
                list += (list.empty() ? "" : ",") + name;
        Send(viewer, Acore::StringFormat("V~{}~{}", leads ? 1 : 0, list));
    }

    void UiFeed::SendInvitation(Player* player, std::string const& host, std::string const& bossName)
    {
        Send(player, Acore::StringFormat("I~{}~{}", host, bossName));
    }

    void UiFeed::End(Player* viewer)
    {
        Send(viewer, "E");
    }

    void UiFeed::SendRecordingState(Player* player, RecordingState state, uint32 elapsed, bool mayPress)
    {
        Send(player, Acore::StringFormat("Q~{}~{}~{}", static_cast<int32>(state), elapsed, mayPress ? 1 : 0));
    }

    void UiFeed::SendList(Player* viewer, std::vector<Header> const& recordings, uint32 account, bool staff)
    {
        Send(viewer, "S");
        std::size_t const count = std::min(recordings.size(), MAX_LISTED);
        for (std::size_t i = 0; i < count; ++i)
        {
            Header const& info = recordings[recordings.size() - 1 - i];
            Send(viewer, Acore::StringFormat("L~{}~{}~{}~{}~{}~{}~{}~{}", info.Id, info.Result, info.Duration,
                info.Players, 0, staff || (account && info.Leader == account) ? 1 : 0, staff ? 2 : 1,
                info.BossName));
        }
        Send(viewer, "F");
    }
}
