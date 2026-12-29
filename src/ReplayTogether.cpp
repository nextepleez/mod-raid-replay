/*
 * mod-raid-replay: invitations, marks and everything else people do in one replay together.
 * Released under GNU GPL v2, same as AzerothCore.
 */

#include "ReplayViewers.h"
#include "Chat.h"
#include "Map.h"
#include "ObjectMgr.h"
#include "RaidReplay.h"
#include "ReplayLibrary.h"
#include "ReplayRecorder.h"
#include "ReplaySimple.h"
#include "SocialMgr.h"
#include "StringFormat.h"
#include "Timer.h"
#include "WorldPacket.h"
#include "WorldSession.h"
#include <algorithm>
#include <array>

namespace RaidReplay
{
    namespace
    {
        constexpr uint32 INVITATION_INTERVAL = 45 * IN_MILLISECONDS;
        constexpr uint32 INVITATION_TIME = 60 * IN_MILLISECONDS;
        constexpr std::size_t MAX_MARKS = 5;
        constexpr uint32 MARK_ENTRY = 187692;               // any harmless object, the model comes from below
        constexpr float MARK_SCALE = 2.0f;

        std::string const UNKNOWN_COLOR = "Кольори міток: від 1 до 5.";

        struct MarkColor
        {
            uint32 Model;
            char const* Name;
        };

        /// Solid crystals: columns of light would linger for seconds after they are gone.
        constexpr std::array<MarkColor, MAX_MARKS> MARK_COLORS =
        {{
            { 2977, "Червону" },
            { 2975, "Синю" },
            { 2976, "Зелену" },
            { 2978, "Жовту" },
            { 5011, "Фіолетову" }
        }};

        struct Invitation
        {
            std::weak_ptr<Session> To;
            std::shared_ptr<Recording const> What;
            uint32 SentAt = 0;
            std::string Host;
            bool Asked = false;                             // with a dialog, for those without the addon
        };

        std::unordered_map<ObjectGuid, Invitation> invitations;
        std::unordered_map<ObjectGuid, uint32> invitedAt;

        uint32 FreeColor(Session const& session)
        {
            for (uint32 color = 0; color < MAX_MARKS; ++color)
                if (std::none_of(session.Marks.begin(), session.Marks.end(),
                    [&](Mark const& mark) { return mark.Color == color; }))
                    return color;
            return session.Marks.front().Color;
        }

        /// A mark that already stands somewhere is moved.
        void PlaceMark(Session& session, uint32 color, Motion const& place)
        {
            std::erase_if(session.Marks, [&](Mark const& mark) { return mark.Color == color; });
            // Always a new guid, so the client cannot take it for the old one.
            session.Marks.push_back({ place, color, MarkGuid(MARK_ENTRY, session.MarksMade++) });
            ++session.Version;
        }
    }

    std::string WhyNotTogether(Player const* guest, Session const& session, Header const& info)
    {
        // Those who may give access may also show the fight to anyone once.
        Player const* host = FindViewer(session.Members.front());
        if (!MayWatch(guest, info.Id) && !(host && MayManage(host, info.Id)))
            return Acore::StringFormat("{} не має доступу до цього бою. Відкрити його може лідер того рейду.",
                guest->GetName());

        InstanceMap* map = FindCopy(info.MapId, session.Copy);
        if (map && session.Members.size() >= map->GetMaxPlayers())
            return "У цьому реплеї вже немає місця.";
        return "";
    }

    void UpdateParty(Player* player, Viewer& viewer)
    {
        viewer.Look.Pos = CaptureMotion(player);
        Session const& session = *viewer.Party;

        for (ObjectGuid guid : session.Members)
        {
            auto const itr = viewers.find(guid);
            if (guid == player->GetGUID() || itr == viewers.end() || !itr->second.Watching)
                continue;

            auto const [known, added] = viewer.Guests.try_emplace(guid, GuestGuid(guid.GetCounter()));
            if (added)
                viewer.Show->ShowGuest(player, known->second, itr->second.Name, itr->second.Look);
            else
                viewer.Show->MoveGuest(player, known->second, itr->second.Look.Pos);
        }

        if (viewer.SeenVersion == session.Version)
            return;
        viewer.SeenVersion = session.Version;

        std::erase_if(viewer.Guests, [&](auto const& guest)
        {
            if (std::find(session.Members.begin(), session.Members.end(), guest.first) != session.Members.end())
                return false;
            viewer.Show->HideGuest(player, guest.second);
            return true;
        });

        std::vector<uint64> const shown = std::exchange(viewer.MarksShown, {});
        for (Mark const& mark : session.Marks)
            viewer.MarksShown.push_back(mark.Guid);
        for (uint64 guid : shown)
            if (std::find(viewer.MarksShown.begin(), viewer.MarksShown.end(), guid) == viewer.MarksShown.end())
                viewer.Show->HideGuest(player, guid);
        for (Mark const& mark : session.Marks)
            if (std::find(shown.begin(), shown.end(), mark.Guid) == shown.end())
                viewer.Show->ShowMark(player, mark.Guid, MARK_ENTRY, MARK_COLORS[mark.Color].Model, MARK_SCALE,
                    mark.Place);

        std::vector<std::string> names;
        for (ObjectGuid guid : session.Members)
            names.push_back(NameOf(guid));
        UiFeed::SendParty(player, Leads(player, viewer), names);
    }

    void TakeAim(Player* player, Viewer& viewer, WorldPacket packet)
    {
        uint32 color = std::exchange(viewer.Aim, 0);
        if (!Leads(player, viewer))
            return;
        if (!color)
            color = FreeColor(*viewer.Party) + 1;

        Motion place;
        place.O = player->GetOrientation();
        try
        {
            uint32 targets = 0;
            ObjectGuid transport;
            packet.rpos(1 + 4 + 1);                         // cast counter, spell, flags
            packet >> targets;
            if (targets != TARGET_FLAG_DEST_LOCATION)
                return;
            packet >> transport.ReadAsPacked();
            packet >> place.X >> place.Y >> place.Z;
            if (transport || !Acore::IsValidMapCoord(place.X, place.Y, place.Z))
                return;
        }
        catch (ByteBufferException const&)
        {
            return;
        }
        PlaceMark(*viewer.Party, color - 1, place);
    }

    void UpdateInvitations()
    {
        for (auto& [guid, invitation] : invitations)
        {
            if (invitation.Asked || HasAddon(guid) || invitation.To.expired()
                || getMSTimeDiff(invitation.SentAt, getMSTime()) < ADDON_ANSWER_TIME)
                continue;
            invitation.Asked = true;
            if (Player* player = ObjectAccessor::FindPlayer(guid))
                Simple::ShowInvitation(player, invitation.Host, invitation.What->Info.BossName);
        }
    }

    void ForgetInvitation(ObjectGuid guid)
    {
        invitations.erase(guid);
    }

    std::string Invite(Player* viewer, std::string name)
    {
        WatchedReplay const replay(viewer, WatchedReplay::LEADER_ONLY);
        if (!replay)
            return replay.Refusal();

        Player* guest = normalizePlayerName(name) ? ObjectAccessor::FindPlayerByName(name) : nullptr;
        if (!guest)
            return Acore::StringFormat("Гравця {} зараз немає в грі.", name);
        if (guest == viewer)
            return "Ти вже дивишся.";
        std::vector<ObjectGuid> const& members = replay->Party->Members;
        if (std::find(members.begin(), members.end(), guest->GetGUID()) != members.end())
            return Acore::StringFormat("{} уже дивиться разом із тобою.", name);

        if (std::string const reason = WhyNotTogether(guest, *replay->Party, replay->Show->Info()); !reason.empty())
            return reason;

        // Nobody gets asked again and again, and nobody is bothered by those they ignore.
        auto const pending = invitations.find(guest->GetGUID());
        if (pending != invitations.end() && !pending->second.To.expired()
            && getMSTimeDiff(pending->second.SentAt, getMSTime()) < INVITATION_TIME)
            return Acore::StringFormat("{} уже має запрошення, зачекай на відповідь.", name);
        if (guest->GetSocial() && guest->GetSocial()->HasIgnore(viewer->GetGUID()))
            return Acore::StringFormat("Гравця {} запросити не можна.", name);

        std::erase_if(invitedAt, [](auto const& last)
        {
            return getMSTimeDiff(last.second, getMSTime()) >= INVITATION_INTERVAL;
        });
        if (auto const last = invitedAt.find(guest->GetGUID()); last != invitedAt.end())
            return Acore::StringFormat("{} нещодавно вже мав запрошення. Спробуй через {} с.", name,
                (INVITATION_INTERVAL - getMSTimeDiff(last->second, getMSTime())) / IN_MILLISECONDS + 1);

        auto const recording = OpenRecording(replay->Show->Info().Id);
        if (!recording)
            return "Файл запису пошкоджено.";

        invitedAt[guest->GetGUID()] = getMSTime();
        invitations[guest->GetGUID()] = { replay->Party, recording, getMSTime(), viewer->GetName(), false };
        UiFeed::SendInvitation(guest, viewer->GetName(), recording->Info.BossName);
        ChatHandler(guest->GetSession()).SendSysMessage(Acore::StringFormat(
            "{} запрошує подивитися реплей: {}. Погодитися: .replay join, відмовитися: .replay decline",
            viewer->GetName(), recording->Info.BossName));
        return Acore::StringFormat("Запрошення надіслано: {}.", name);
    }

    std::string AnswerInvitation(Player* player, bool accept)
    {
        std::lock_guard<std::recursive_mutex> guard(viewersLock);
        auto const itr = invitations.find(player->GetGUID());
        if (itr == invitations.end())
            return "Запрошення немає.";

        Invitation const invitation = itr->second;
        invitations.erase(itr);
        std::shared_ptr<Session> const session = invitation.To.lock();
        if (!session || session->Members.empty() || getMSTimeDiff(invitation.SentAt, getMSTime()) > INVITATION_TIME)
            return "Запрошення вже не діє.";

        if (!accept)
        {
            TellViewer(session->Members.front(), Acore::StringFormat("{} не дивитиметься.", player->GetName()));
            return "Запрошення відхилено.";
        }

        std::string answer = WhyNotNow(player);
        if (answer.empty())
            answer = Begin(player, invitation.What, session);
        // Something in the way, like combat. The invitation is still good.
        if (!viewers.count(player->GetGUID()) || viewers[player->GetGUID()].Party != session)
            invitations[player->GetGUID()] = invitation;
        else
        {
            invitedAt.erase(player->GetGUID());
            TellViewer(session->Members.front(), Acore::StringFormat("{} приєднується.", player->GetName()));
        }
        return answer;
    }

    std::string PassLead(Player* viewer, std::string const& name)
    {
        WatchedReplay const replay(viewer, WatchedReplay::LEADER_ONLY);
        if (!replay)
            return replay.Refusal();

        std::vector<ObjectGuid>& members = replay->Party->Members;
        auto const chosen = std::find_if(members.begin(), members.end(),
            [&](ObjectGuid guid) { return NameOf(guid) == name; });
        if (chosen == members.end())
            return Acore::StringFormat("{} не дивиться разом із тобою.", name);

        std::rotate(members.begin(), chosen, chosen + 1);
        ++replay->Party->Version;
        for (ObjectGuid member : members)
            if (member != viewer->GetGUID())
                TellViewer(member, Acore::StringFormat("Реплеєм тепер керує {}.", name));
        return Acore::StringFormat("Реплеєм тепер керує {}.", name);
    }

    std::string SetMark(Player* viewer, uint32 color)
    {
        WatchedReplay const replay(viewer, WatchedReplay::LEADER_ONLY);
        if (!replay)
            return replay.Refusal();
        if (color > MAX_MARKS)
            return UNKNOWN_COLOR;

        Motion place;
        place.X = viewer->GetPositionX();
        place.Y = viewer->GetPositionY();
        place.O = viewer->GetOrientation();
        place.Z = viewer->GetPositionZ();
        // Under someone who flies the mark goes to the floor.
        float const floor = viewer->GetMap()->GetHeight(place.X, place.Y, place.Z + 1.0f, true, 100.0f);
        if (floor > INVALID_HEIGHT)
            place.Z = floor;
        color = color ? color - 1 : FreeColor(*replay->Party);
        PlaceMark(*replay->Party, color, place);
        return Acore::StringFormat("{} мітку поставлено.", MARK_COLORS[color].Name);
    }

    std::string AimMark(Player* viewer, uint32 color)
    {
        WatchedReplay const replay(viewer, WatchedReplay::LEADER_ONLY);
        if (!replay)
            return replay.Refusal();
        if (!color || color > MAX_MARKS)
            return UNKNOWN_COLOR;

        replay->Aim = color;
        return "Клікни місце на підлозі.";
    }

    std::string ClearMarks(Player* viewer, uint32 color)
    {
        WatchedReplay const replay(viewer, WatchedReplay::LEADER_ONLY);
        if (!replay)
            return replay.Refusal();
        if (color > MAX_MARKS)
            return UNKNOWN_COLOR;

        ++replay->Party->Version;
        if (!color)
        {
            replay->Party->Marks.clear();
            return "Мітки прибрано.";
        }
        if (!std::erase_if(replay->Party->Marks, [&](Mark const& mark) { return mark.Color == color - 1; }))
            return "Такої мітки немає.";
        return Acore::StringFormat("{} мітку прибрано.", MARK_COLORS[color - 1].Name);
    }
}
