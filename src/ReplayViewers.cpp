/*
 * mod-raid-replay: sends people to a replay, keeps them there and brings them back.
 * Released under GNU GPL v2, same as AzerothCore.
 */

#include "ReplayViewers.h"
#include "Chat.h"
#include "Group.h"
#include "InstanceSaveMgr.h"
#include "InstanceScript.h"
#include "LFGMgr.h"
#include "Map.h"
#include "RaidReplay.h"
#include "ReplayLibrary.h"
#include "ReplayRecorder.h"
#include "StringFormat.h"
#include "Timer.h"
#include "WorldPacket.h"
#include "WorldSession.h"
#include <algorithm>
#include <unordered_set>

namespace RaidReplay
{
    namespace
    {
        constexpr uint32 ARRIVAL_DELAY = 2000;
        constexpr float VIEWER_FLIGHT_SPEED = 3.0f;
        constexpr uint32 WATCH_COOLDOWN = 3000;

        std::string const NOT_WATCHING = "Ти зараз не дивишся реплей.";

        std::unordered_map<ObjectGuid, uint32> watchedAt;
        std::unordered_set<ObjectGuid> withAddon;
        std::unordered_set<uint32> walkers;                 // accounts that prefer to stay on the ground
        /// Left the raid while watching. They get their normal state back as soon as they arrive somewhere.
        std::unordered_map<ObjectGuid, Before> leftovers;
        /// The core sent them home instead of to the replay.
        std::unordered_map<ObjectGuid, Place> strays;
        /// The one the core is making a raid for right now.
        std::atomic<Player const*> arriving = nullptr;

        void HideBody(Player* player, Viewer& viewer, bool hide)
        {
            if (viewer.Hidden == hide)
                return;
            viewer.Hidden = hide;
            SetBodyHidden(player, hide);
        }

        void ReturnBorrowed(Player* player, Viewer& viewer)
        {
            if (viewer.OldDifficulty)
                SetDifficulty(player, viewer.Show->Info().MapId, *std::exchange(viewer.OldDifficulty, std::nullopt));
        }

        void RestoreLeftover(Player* player)
        {
            auto const itr = leftovers.find(player->GetGUID());
            if (itr == leftovers.end())
                return;

            Before const old = itr->second;
            leftovers.erase(itr);
            RestorePlayer(player, old);
        }

        void TeachAiming(Player* player, bool teach)
        {
            WorldPacket data(teach ? SMSG_LEARNED_SPELL : SMSG_REMOVED_SPELL, 6);
            data << uint32(AIM_SPELL);
            if (teach)
                data << uint16(0);
            player->SendDirectMessage(&data);
        }

        void EnterReplayMode(Player* player, Viewer& viewer)
        {
            viewer.Look = CaptureGuest(player);
            viewer.OldFlightSpeed = player->GetSpeedRate(MOVE_FLIGHT);
            viewer.CouldFly = player->CanFly();
            // Half-transparent, exactly as the other viewers see this one.
            player->SetStandFlags(UNIT_STAND_FLAGS_CREEP);
            SetWalking(player, viewer, walkers.count(player->GetSession()->GetAccountId()) != 0);
            player->SetSpeed(MOVE_FLIGHT, VIEWER_FLIGHT_SPEED, true);
            TeachAiming(player, true);
            viewer.Watching = true;
        }

        void LeaveReplayMode(Player* player, Viewer& viewer)
        {
            if (!viewer.Watching)
                return;

            SendingGuard guard;
            bool const inWorld = player->IsInWorld();
            TeachAiming(player, false);
            UiFeed::End(player);
            if (inWorld)
                viewer.Show->Stop(player);
            else
                player->SetGuidValue(PLAYER_FARSIGHT, ObjectGuid::Empty);

            viewer.Watching = false;
            if (!player->HasStealthAura())
                player->RemoveStandFlags(UNIT_STAND_FLAGS_CREEP);
            player->SetSpeed(MOVE_FLIGHT, viewer.OldFlightSpeed, true);
            player->SetCanFly(viewer.CouldFly);
            if (viewer.Walking)
                player->SetFeatherFall(player->HasFeatherFallAura());
        }

        void LeaveSession(ObjectGuid guid, Viewer& viewer)
        {
            std::shared_ptr<Session> const session = std::exchange(viewer.Party, nullptr);
            if (!session)
                return;

            bool const led = !session->Members.empty() && session->Members.front() == guid;
            std::erase(session->Members, guid);
            ++session->Version;
            if (led && !session->Members.empty())
                for (ObjectGuid member : session->Members)
                    TellViewer(member, Acore::StringFormat("Реплеєм тепер керує {}.",
                        NameOf(session->Members.front())));
        }

        void EraseViewer(ObjectGuid guid)
        {
            auto const itr = viewers.find(guid);
            if (itr != viewers.end())
                LeaveSession(guid, itr->second);
            viewers.erase(guid);
            viewerCount = static_cast<uint32>(viewers.size());
        }

        /// Why the core would not let this player watch right now, or an empty string.
        std::string FindObstacle(Player* player)
        {
            if (!player->IsAlive())
                return "Мертвим дивитися не можна, спершу воскресни.";
            if (player->IsInCombat())
                return "Вийди з бою й спробуй ще раз.";
            if (player->InBattleground() || player->InBattlegroundQueue())
                return "Спершу вийди з поля бою, арени або черги на них.";
            if (sLFGMgr->GetState(player->GetGUID()) == lfg::LFG_STATE_QUEUED
                || sLFGMgr->GetState(player->GetGUID()) == lfg::LFG_STATE_PROPOSAL)
                return "Спершу вийди з черги в підземелля.";
            if (player->IsInFlight() || player->GetTransport() || player->GetVehicle())
                return "Спершу стань на землю.";
            if (player->duel)
                return "Спершу закінчи дуель.";
            if (player->IsBeingTeleported())
                return "Зачекай кілька секунд.";
            InstanceMap* raid = player->GetMap()->ToInstanceMap();
            if (raid && raid->GetInstanceScript() && raid->GetInstanceScript()->IsEncounterInProgress())
                return "У твоєму рейді зараз бій. Дочекайся кінця.";
            if (IsRecordedByHand(player->GetMap()) && MayRecord(player))
                return "Зараз іде ручний запис. Спершу зупини його.";
            return "";
        }

        /// Raids that are in use by viewers or will be in a moment.
        std::size_t CountCopies()
        {
            std::unordered_set<uint32> used;
            std::size_t coming = 0;
            for (auto const& [guid, viewer] : viewers)
                if (uint32 const copy = viewer.Copy ? viewer.Copy : viewer.Target)
                    used.insert(copy);
                else
                    ++coming;
            return used.size() + coming;
        }
    }

    std::recursive_mutex viewersLock;
    std::unordered_map<ObjectGuid, Viewer> viewers;
    std::atomic<uint32> viewerCount = 0;

    Player* FindViewer(ObjectGuid guid)
    {
        return ObjectAccessor::FindConnectedPlayer(guid);
    }

    void TellViewer(ObjectGuid guid, std::string const& text)
    {
        if (Player* player = FindViewer(guid))
            ChatHandler(player->GetSession()).SendSysMessage(text);
    }

    std::string NameOf(ObjectGuid guid)
    {
        auto const itr = viewers.find(guid);
        return itr != viewers.end() ? itr->second.Name.Name : "";
    }

    Viewer* FindWatching(Player* player)
    {
        auto itr = viewers.find(player->GetGUID());
        return itr != viewers.end() && itr->second.Watching ? &itr->second : nullptr;
    }

    bool Leads(Player const* player, Viewer const& viewer)
    {
        return viewer.Party && viewer.Party->Members.front() == player->GetGUID();
    }

    bool HasAddon(ObjectGuid guid)
    {
        return withAddon.count(guid) != 0;
    }

    WatchedReplay::WatchedReplay(Player* viewer, Rule rule) : _guard(viewersLock), _viewer(FindWatching(viewer))
    {
        if (!_viewer)
            _refusal = NOT_WATCHING;
        else if (rule == LEADER_ONLY && !Leads(viewer, *_viewer))
            _refusal = Acore::StringFormat("Реплеєм керує {}.", NameOf(_viewer->Party->Members.front()));
    }

    void SetWalking(Player* player, Viewer& viewer, bool walking)
    {
        viewer.Walking = walking;
        // Coming down from the air has to be gentle.
        viewer.Landing = walking;
        viewer.LandingAt = getMSTime();
        player->SetFeatherFall(walking);
        player->SetCanFly(!walking);
    }

    void Seek(Viewer& leader, uint32 wanted)
    {
        leader.SoughtAt = getMSTime();
        leader.SeekLater.reset();
        ForEveryone(leader, [&](Player* player, Viewer& member)
        {
            member.Show->Seek(player, wanted);
        });
    }

    void UpdateViewers(Map* map)
    {
        if (!viewerCount)
            return;

        std::lock_guard<std::recursive_mutex> guard(viewersLock);
        std::vector<Player*> present;
        for (MapReference const& ref : map->GetPlayers())
            if (Player* player = ref.GetSource())
                if (player->IsInWorld() && viewers.count(player->GetGUID()))
                    present.push_back(player);

        for (Player* player : present)
        {
            auto itr = viewers.find(player->GetGUID());
            if (itr == viewers.end())
                continue;

            Viewer& viewer = itr->second;
            SendingGuard sending;
            if (viewer.Entered)
            {
                Protect(player);
                HideBody(player, viewer, viewer.Party->Members.size() > 1);
                // Whoever loses the group would be thrown out of the raid after a minute.
                player->m_InstanceValid = true;
                if (!player->IsAlive())
                {
                    player->ResurrectPlayer(1.0f);
                    player->SpawnCorpseBones();
                }
            }
            if (!viewer.Watching)
            {
                // Give the loading screen a moment, or the client drops the first packets.
                if (!viewer.Entered || getMSTimeDiff(viewer.EnteredAt, getMSTime()) < ARRIVAL_DELAY)
                    continue;
                EnterReplayMode(player, viewer);
                Playback const* host = nullptr;
                for (ObjectGuid guid : viewer.Party->Members)
                    if (auto const other = viewers.find(guid); other != viewers.end() && other->second.Watching
                        && guid != player->GetGUID() && !host)
                        host = other->second.Show.get();
                viewer.Show->Start(player, host);
                viewer.Ui.Begin(player, *viewer.Show, viewer.Walking);
                viewer.StartedAt = getMSTime();
                continue;
            }

            if (!viewer.Greeted && getMSTimeDiff(viewer.StartedAt, getMSTime()) > ADDON_ANSWER_TIME)
            {
                viewer.Greeted = true;
                if (!HasAddon(player->GetGUID()))
                    ChatHandler(player->GetSession()).SendSysMessage("Реплей почався. Меню: .replay menu");
            }

            if (viewer.SeekLater && getMSTimeDiff(viewer.SoughtAt, getMSTime()) >= SEEK_INTERVAL)
            {
                uint32 const wanted = *std::exchange(viewer.SeekLater, std::nullopt);
                if (Leads(player, viewer))
                    Seek(viewer, wanted);
            }

            viewer.Show->Update(player);
            WatchFeet(player, viewer);
            UpdateParty(player, viewer);
            viewer.Ui.Update(player, *viewer.Show, viewer.Walking, false);
            // Someone who paused at the very end is looking at something there.
            if (viewer.Show->IsAtEnd() && !viewer.Show->IsPaused() && Leads(player, viewer))
            {
                ForEveryone(viewer, [](Player* watcher, Viewer& member)
                {
                    member.Show->SetPaused(watcher, true);
                    member.Show->Seek(watcher, 0);
                });
                ChatHandler(player->GetSession()).SendSysMessage("Кінець реплею, повертаю на початок.");
            }
        }
    }

    std::string WhyNotNow(Player* player)
    {
        uint32 const now = getMSTime();
        auto const [last, first] = watchedAt.try_emplace(player->GetGUID(), now);
        if (!first && getMSTimeDiff(last->second, now) < WATCH_COOLDOWN)
            return "Зачекай кілька секунд.";
        last->second = now;
        return FindObstacle(player);
    }

    std::string Begin(Player* viewer, std::shared_ptr<Recording const> const& recording,
        std::shared_ptr<Session> const& session)
    {
        Header const& info = recording->Info;
        bool const guest = !session->Members.empty();
        uint32 target = 0;
        if (guest)
        {
            if (std::string const reason = WhyNotTogether(viewer, *session, info); !reason.empty())
                return reason;
            if (FindCopy(info.MapId, session->Copy))
                target = session->Copy;
        }
        if (!target && GetSettings().MaxCopies && !viewers.count(viewer->GetGUID())
            && CountCopies() >= GetSettings().MaxCopies)
            return "Зараз забагато реплеїв одночасно. Спробуй трохи пізніше.";

        Place origin = { viewer->GetWorldLocation(), viewer->GetInstanceId() };
        std::optional<Before> before;
        bool hidden = false;
        uint32 copy = 0;                                    // to stay in, if the next fight is in the same raid
        auto const old = viewers.find(viewer->GetGUID());
        if (old != viewers.end())
        {
            origin = old->second.Origin;
            before = old->second.Old;
            hidden = old->second.Hidden;
            // Those who go on with the old replay keep the raid for themselves.
            if (old->second.Entered && viewer->GetMapId() == info.MapId
                && (guest ? target == old->second.Copy : old->second.Party->Members.size() == 1))
                copy = old->second.Copy;
            LeaveReplayMode(viewer, old->second);
            EraseViewer(viewer->GetGUID());
        }
        else
            NotePlace(viewer->GetGUID(), origin);

        Viewer& entry = viewers[viewer->GetGUID()];
        entry.Show = std::make_unique<Playback>(recording);
        entry.Origin = origin;
        entry.Name = { viewer->GetName(), viewer->getRace(), viewer->getGender(), viewer->getClass() };
        entry.Party = session;
        entry.Hidden = hidden;
        session->Members.push_back(viewer->GetGUID());
        ++session->Version;
        viewerCount = static_cast<uint32>(viewers.size());

        if (copy)
        {
            entry.Copy = copy;
            entry.Entered = true;
            entry.EnteredAt = getMSTime();
            session->Copy = copy;
        }
        else
            entry.Target = target;

        if (before)
            entry.Old = *before;
        else
            entry.Old = TurnIntoViewer(viewer);
        HideBody(viewer, entry, guest);
        // The flag skips the demand for a raid group and the count of raids per hour. The raid is new or belongs to the host.
        if (!viewer->TeleportTo(info.MapId, info.X, info.Y, info.Z + 3.0f, info.O, TELE_TO_GM_MODE, nullptr, !copy))
        {
            Before const state = entry.Old;
            EraseViewer(viewer->GetGUID());
            RestorePlayer(viewer, state);
            if (before)
                GoBack(viewer, origin);
            return "Не вдалося перенести тебе в цей рейд.";
        }
        return Acore::StringFormat("Відкриваю реплей {}: {}, {}.", info.Id, info.BossName,
            FormatTime(info.Duration));
    }

    std::string Watch(Player* viewer, uint32 id)
    {
        if (!GetSettings().Enabled)
            return "Модуль реплеїв вимкнено в налаштуваннях.";
        if (!MayWatch(viewer, id))
            return Acore::StringFormat("Реплею {} немає серед твоїх боїв.", id);

        std::lock_guard<std::recursive_mutex> guard(viewersLock);
        // Reading a file holds up the whole server, so refusals come first.
        if (std::string const reason = WhyNotNow(viewer); !reason.empty())
            return reason;
        std::shared_ptr<Recording const> const recording = OpenRecording(id);
        if (!recording)
            return "Файл запису пошкоджено.";
        return Begin(viewer, recording, std::make_shared<Session>());
    }

    std::string StopWatching(Player* viewer)
    {
        std::lock_guard<std::recursive_mutex> guard(viewersLock);
        auto itr = viewers.find(viewer->GetGUID());
        if (itr == viewers.end())
            return NOT_WATCHING;

        Place const origin = itr->second.Origin;
        // Protected until the next map: this raid is full of living monsters.
        leftovers[viewer->GetGUID()] = itr->second.Old;
        LeaveReplayMode(viewer, itr->second);
        EraseViewer(viewer->GetGUID());
        GoBack(viewer, origin);
        if (!viewer->IsBeingTeleportedFar())
            RestoreLeftover(viewer);
        return "Реплей закрито.";
    }

    void UpdateWaiting()
    {
        std::lock_guard<std::recursive_mutex> guard(viewersLock);
        AttachAllGroups();
        CloseEmptyCopies([](uint32 copy)
        {
            return std::any_of(viewers.begin(), viewers.end(),
                [&](auto const& entry) { return entry.second.Copy == copy || entry.second.Target == copy; });
        });

        for (auto itr = strays.begin(); itr != strays.end();)
        {
            Player* player = ObjectAccessor::FindPlayer(itr->first);
            if (!player || player->IsBeingTeleported())
            {
                ++itr;
                continue;
            }
            Place const place = itr->second;
            itr = strays.erase(itr);
            ChatHandler(player->GetSession()).SendSysMessage("Не вдалося відкрити реплей, повертаю тебе назад.");
            GoBack(player, place);
        }
        UpdateInvitations();
    }

    void BindQuietly(Player* player)
    {
        if (arriving != player)
            return;
        arriving = nullptr;
        std::lock_guard<std::recursive_mutex> guard(viewersLock);
        auto const itr = viewers.find(player->GetGUID());
        if (itr != viewers.end())
            if (InstanceSave* save = sInstanceSaveMgr->GetInstanceSave(itr->second.Copy))
                sInstanceSaveMgr->PlayerBindToInstance(player->GetGUID(), save, false, nullptr);
    }

    void OnPlayerArriving(Player* player)
    {
        if (!viewerCount)
            return;

        std::lock_guard<std::recursive_mutex> guard(viewersLock);
        auto const itr = viewers.find(player->GetGUID());
        if (itr == viewers.end() || itr->second.Entered || !player->IsBeingTeleportedFar()
            || player->GetTeleportDest().GetMapId() != itr->second.Show->Info().MapId)
            return;

        Viewer& viewer = itr->second;
        uint32 const mapId = viewer.Show->Info().MapId;
        HideBinds(player, mapId);
        DetachGroup(player);
        if (viewer.Target)
            viewer.OldDifficulty = PointToCopy(player, mapId, viewer.Target);
        if (viewer.OldDifficulty)
            viewer.Copy = viewer.Target;
        else
            viewer.Target = 0;
    }

    void OnMapCreated(Map* map)
    {
        if (!viewerCount || !map->IsDungeon())
            return;

        std::lock_guard<std::recursive_mutex> guard(viewersLock);
        for (auto& [guid, viewer] : viewers)
        {
            if (viewer.Entered || viewer.Show->Info().MapId != map->GetId())
                continue;
            // Neither on the old map nor waiting for the loading screen: the core is making this raid for them.
            Player* player = FindViewer(guid);
            if (!player || player->IsInWorld() || player->IsBeingTeleportedFar())
                continue;
            viewer.Copy = map->GetInstanceId();
            SkipHourlyLimit(player, viewer.Copy);
            arriving = player;
            return;
        }
    }

    void OnPlayerTeleport(Player* player)
    {
        if (!viewerCount)
            return;

        // The core changed its mind in the middle of the arrival.
        std::lock_guard<std::recursive_mutex> guard(viewersLock);
        arriving = nullptr;
        auto const itr = viewers.find(player->GetGUID());
        if (itr != viewers.end())
            ReturnBorrowed(player, itr->second);
        if (IsInMeeting(player->GetGUID()))
            EndMeeting();
        if (itr != viewers.end() && !itr->second.Entered && itr->second.Copy)
            ForgetCopy(player->GetGUID(), itr->second.Show->Info().MapId, itr->second.Copy);
        ShowBinds(player);
    }

    void OnPlayerSave(Player* player)
    {
        std::lock_guard<std::recursive_mutex> guard(viewersLock);
        ObjectGuid const guid = player->GetGUID();
        if (IsNoted(guid) && !viewers.count(guid) && !leftovers.count(guid) && !strays.count(guid))
            DropNote(guid);
    }

    void OnPlayerEnterMap(Player* player, Map* map)
    {
        SendRecordButton(player, map);

        std::lock_guard<std::recursive_mutex> guard(viewersLock);
        if (arriving == player)
            arriving = nullptr;
        auto itr = viewers.find(player->GetGUID());
        if (itr != viewers.end())
            ReturnBorrowed(player, itr->second);
        EndMeeting();
        if (itr != viewers.end() && !itr->second.Entered && itr->second.Copy)
        {
            uint32 const mapId = itr->second.Show->Info().MapId;
            ForgetCopy(player->GetGUID(), mapId, itr->second.Copy);
            // The core ties the leader as well, if it has seen the group.
            if (Group const* group = player->GetGroup())
                ForgetCopy(group->GetLeaderGUID(), mapId, itr->second.Copy);
        }
        ShowBinds(player);
        AttachGroup(player);
        RestoreLeftover(player);

        if (itr == viewers.end())
            return;

        // Not the raid that was made for this viewer.
        if (!itr->second.Copy || itr->second.Copy != map->GetInstanceId()
            || itr->second.Show->Info().MapId != map->GetId())
        {
            // At home because the core refused, or in a real raid. Anywhere else somebody has called this player.
            if (map->GetId() == itr->second.Show->Info().MapId || map->GetId() == player->m_homebindMapId)
                strays[player->GetGUID()] = itr->second.Origin;
            Before const old = itr->second.Old;
            EraseViewer(player->GetGUID());
            RestorePlayer(player, old);
            return;
        }

        itr->second.Entered = true;
        itr->second.EnteredAt = getMSTime();
        itr->second.Target = 0;
        if (!FindCopy(map->GetId(), itr->second.Party->Copy))
            itr->second.Party->Copy = itr->second.Copy;
        RememberCopy(map->GetId(), itr->second.Copy);
    }

    void OnPlayerLeaveMap(Player* player)
    {
        if (!viewerCount)
            return;

        std::lock_guard<std::recursive_mutex> guard(viewersLock);
        auto itr = viewers.find(player->GetGUID());
        // A viewer who is only on the way to the raid has to stay in the list.
        if (itr == viewers.end() || !itr->second.Watching)
            return;

        // Summoned away, for example. The rest changes back on the next map: right now the player is on none.
        leftovers[player->GetGUID()] = itr->second.Old;
        LeaveReplayMode(player, itr->second);
        EraseViewer(player->GetGUID());
    }

    void OnPlayerLogin(Player* player)
    {
        // Older versions made viewers game masters, and a crash could leave a character that way.
        if (player->IsGameMaster() && !IsStaff(player))
            player->SetGameMaster(false);

        DeliverGifts(player);
    }

    void OnPlayerLogout(Player* player)
    {
        std::lock_guard<std::recursive_mutex> guard(viewersLock);
        watchedAt.erase(player->GetGUID());
        ForgetInvitation(player->GetGUID());
        withAddon.erase(player->GetGUID());
        ShowBinds(player);
        AttachGroup(player);
        RestoreLeftover(player);
        if (viewers.count(player->GetGUID()))
            StopWatching(player);
        else if (auto const itr = strays.find(player->GetGUID()); itr != strays.end())
        {
            Place const place = itr->second;
            strays.erase(itr);
            GoBack(player, place);
        }
    }

    void NoteAddon(Player* player)
    {
        std::lock_guard<std::recursive_mutex> guard(viewersLock);
        withAddon.insert(player->GetGUID());
    }

    std::string ToggleWalking(Player* viewer)
    {
        WatchedReplay const replay(viewer, WatchedReplay::ANYONE);
        if (!replay)
            return replay.Refusal();

        SendingGuard sending;
        SetWalking(viewer, *replay, !replay->Walking);
        uint32 const account = viewer->GetSession()->GetAccountId();
        if (replay->Walking)
            walkers.insert(account);
        else
            walkers.erase(account);
        replay->Ui.Update(viewer, *replay->Show, replay->Walking, true);
        return replay->Walking ? "Тепер ти ходиш по землі." : "Тепер ти літаєш.";
    }
}
