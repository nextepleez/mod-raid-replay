/*
 * mod-raid-replay: pause, time, camera and what the viewer can read about the fight.
 * Released under GNU GPL v2, same as AzerothCore.
 */

#include "ReplayViewers.h"
#include "Player.h"
#include "RaidReplay.h"
#include "ReplayLibrary.h"
#include "SpellInfo.h"
#include "SpellMgr.h"
#include "StringFormat.h"
#include "Timer.h"
#include "WorldSession.h"
#include <algorithm>

namespace RaidReplay
{
    namespace
    {
        constexpr std::size_t RECENT_ACTIONS = 15;

        std::string SpellNameFor(Player* viewer, uint32 spellId)
        {
            SpellInfo const* spell = sSpellMgr->GetSpellInfo(spellId);
            if (!spell)
                return "?";
            char const* name = spell->SpellName[viewer->GetSession()->GetSessionDbcLocale()];
            return name && *name ? name : spell->SpellName[LOCALE_enUS] ? spell->SpellName[LOCALE_enUS] : "?";
        }
    }

    std::string TogglePause(Player* viewer)
    {
        WatchedReplay const replay(viewer, WatchedReplay::LEADER_ONLY);
        if (!replay)
            return replay.Refusal();

        bool const paused = !replay->Show->IsPaused();
        ForEveryone(*replay, [&](Player* player, Viewer& member) { member.Show->SetPaused(player, paused); });
        return (replay->Show->IsPaused() ? "Пауза: " : "Далі: ") + FormatTime(replay->Show->Position());
    }

    std::string SetSpeed(Player* viewer, float rate)
    {
        WatchedReplay const replay(viewer, WatchedReplay::LEADER_ONLY);
        if (!replay)
            return replay.Refusal();

        float const wanted = std::clamp(rate, 0.25f, 8.0f);
        ForEveryone(*replay, [&](Player* player, Viewer& member) { member.Show->SetRate(player, wanted); });
        return Acore::StringFormat("Швидкість: {}%", replay->Show->RatePercent());
    }

    std::string SeekTo(Player* viewer, uint32 seconds)
    {
        WatchedReplay const replay(viewer, WatchedReplay::LEADER_ONLY);
        if (!replay)
            return replay.Refusal();

        uint32 const wanted = std::min<uint32>(seconds, 24 * HOUR) * IN_MILLISECONDS;
        // Every jump rebuilds the whole scene, so of several quick ones only the last counts.
        if (getMSTimeDiff(replay->SoughtAt, getMSTime()) < SEEK_INTERVAL)
        {
            replay->SeekLater = wanted;
            return "Перехід на " + FormatTime(std::min(wanted, replay->Show->Info().Duration));
        }
        Seek(*replay, wanted);
        return "Перехід на " + FormatTime(replay->Show->Position());
    }

    std::string FollowPlayer(Player* viewer, std::string const& name)
    {
        WatchedReplay const replay(viewer, WatchedReplay::ANYONE);
        if (!replay)
            return replay.Refusal();

        SendingGuard sending;
        std::string const found = replay->Show->Follow(viewer, name);
        // The log stays when only the camera is let go.
        if (!found.empty())
            replay->Ui.Select(replay->Show->FollowedIndex());
        replay->Ui.Update(viewer, *replay->Show, replay->Walking, true);
        if (name.empty())
            return "Камера знову вільна.";
        if (found.empty())
            return Acore::StringFormat("Гравця {} у цьому записі немає.", name);
        return Acore::StringFormat("Стежу за: {}", found);
    }

    std::string SelectLog(Player* viewer, std::string const& name)
    {
        WatchedReplay const replay(viewer, WatchedReplay::ANYONE);
        if (!replay)
            return replay.Refusal();

        uint32 selected = 0;
        auto const& roster = replay->Show->Roster();
        for (std::size_t i = 0; i < roster.size(); ++i)
            if (!name.empty() && roster[i].second.Name == name)
                selected = static_cast<uint32>(i) + 1;
        if (!name.empty() && !selected)
            return Acore::StringFormat("Гравця {} у цьому записі немає.", name);

        SendingGuard sending;
        replay->Ui.Select(selected);
        replay->Ui.Update(viewer, *replay->Show, replay->Walking, true);
        return selected ? "Лог гравця: " + name : "Лог закрито.";
    }

    std::string Status(Player* viewer)
    {
        WatchedReplay const replay(viewer, WatchedReplay::ANYONE);
        if (!replay)
            return replay.Refusal();

        return Acore::StringFormat("{}: {} з {}{}", replay->Show->Info().BossName,
            FormatTime(replay->Show->Position()), FormatTime(replay->Show->Info().Duration),
            replay->Show->IsPaused() ? ", пауза" : "");
    }

    void RefreshAccess(Player* player, uint32 id)
    {
        SendingGuard sending;
        if (std::optional<std::vector<std::string>> const names = ListGuests(player, id))
            UiFeed::SendGuests(player, id, *names);
    }

    void RefreshUi(Player* viewer)
    {
        RefreshRecordButton(viewer);

        SendingGuard sending;
        UiFeed::SendList(viewer, ListRecordings(viewer), viewer->GetSession()->GetAccountId(), IsStaff(viewer));

        std::lock_guard<std::recursive_mutex> guard(viewersLock);
        if (Viewer* entry = FindWatching(viewer))
        {
            entry->Ui.Begin(viewer, *entry->Show, entry->Walking);
            entry->SeenVersion = 0;                         // the panel has been reset, so it needs the names again
        }
    }

    std::optional<WatchedFight> GetWatched(Player* viewer)
    {
        std::lock_guard<std::recursive_mutex> guard(viewersLock);
        Viewer* entry = FindWatching(viewer);
        if (!entry)
            return std::nullopt;

        WatchedFight fight;
        fight.BossName = entry->Show->Info().BossName;
        fight.Position = entry->Show->Position();
        fight.Duration = entry->Show->Info().Duration;
        fight.Paused = entry->Show->IsPaused();
        fight.Leads = Leads(viewer, *entry);
        fight.Followed = entry->Show->FollowedIndex();
        for (auto const& [guid, info] : entry->Show->Roster())
            fight.Players.push_back(info.Name);
        fight.Moments = entry->Show->Moments();
        return fight;
    }

    std::vector<std::string> RecentActions(Player* viewer)
    {
        std::lock_guard<std::recursive_mutex> guard(viewersLock);
        Viewer* entry = FindWatching(viewer);
        uint32 const followed = entry ? entry->Show->FollowedIndex() : 0;
        if (!followed || followed > entry->Show->Logs().size())
            return {};

        auto const& roster = entry->Show->Roster();
        std::vector<std::string> lines;
        for (LogLine const& line : entry->Show->Logs()[followed - 1])
        {
            if (line.Time > entry->Show->Position())
                break;
            std::string const spell = line.SpellId ? SpellNameFor(viewer, line.SpellId) : "Удар";
            std::string text;
            switch (line.Kind)
            {
                case LogLine::Died:
                    text = "гине";
                    break;
                case LogLine::Hurt:
                    text = Acore::StringFormat("отримує {}: {}", line.Amount, spell);
                    break;
                case LogLine::Healed:
                    text = Acore::StringFormat("{} лікує на {}: {}", line.Other && line.Other <= roster.size()
                        ? roster[line.Other - 1].second.Name : "?", line.Amount, spell);
                    break;
                case LogLine::Damage:
                    text = Acore::StringFormat("{}, шкода {}", spell, line.Amount);
                    break;
                case LogLine::Healing:
                    text = Acore::StringFormat("{}, лікування {}", spell, line.Amount);
                    break;
                default:
                    text = spell;
                    break;
            }
            lines.push_back(Acore::StringFormat("{}  {}", FormatTime(line.Time), text));
        }
        if (lines.size() > RECENT_ACTIONS)
            lines.erase(lines.begin(), lines.end() - RECENT_ACTIONS);
        lines.insert(lines.begin(), roster[followed - 1].second.Name + ":");
        return lines;
    }

    std::string Describe(Player* viewer, Moment const& moment, std::vector<std::string> const& players)
    {
        switch (moment.Kind)
        {
            case Moment::Death:
                return (moment.Value && moment.Value <= players.size() ? players[moment.Value - 1] : "?") + " гине";
            case Moment::BossDeath:
                return "Боса вбито";
            default:
                return SpellNameFor(viewer, moment.Value);
        }
    }

    uint32 SecondsBefore(Moment const& moment)
    {
        uint32 const lead = moment.Kind == Moment::Cast ? 1000 : 5000;
        return (moment.Time - std::min(moment.Time, lead)) / IN_MILLISECONDS;
    }
}
