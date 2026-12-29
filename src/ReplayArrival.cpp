/*
 * mod-raid-replay: brings a player to an empty raid and back, without a trace in the lockouts.
 * Released under GNU GPL v2, same as AzerothCore.
 */

#include "ReplayArrival.h"
#include "Chat.h"
#include "DBCStores.h"
#include "DatabaseEnv.h"
#include "GameTime.h"
#include "Group.h"
#include "GroupMgr.h"
#include "InstanceSaveMgr.h"
#include "InstanceScript.h"
#include "Log.h"
#include "Map.h"
#include "MapMgr.h"
#include "ObjectAccessor.h"
#include "ObjectMgr.h"
#include "Player.h"
#include "RaidReplay.h"
#include "StringConvert.h"
#include "StringFormat.h"
#include "Timer.h"
#include "WorldSession.h"
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace RaidReplay
{
    namespace
    {
        constexpr uint32 EMPTY_COPY_TIME = 10 * IN_MILLISECONDS;

        struct Detached
        {
            ObjectGuid::LowType GroupId = 0;
            uint8 Subgroup = 0;
        };

        struct EmptyRaid
        {
            uint32 MapId = 0;
            std::optional<uint32> EmptySince;
        };

        struct HiddenBind
        {
            Difficulty Mode = REGULAR_DIFFICULTY;
            uint32 MapId = 0;
            InstancePlayerBind Bind;
        };

        std::unordered_map<ObjectGuid, Detached> detached;
        std::unordered_map<ObjectGuid, std::vector<HiddenBind>> hiddenBinds;
        std::unordered_map<uint32, EmptyRaid> copies;       // by instance
        /// Those whose way back is on the disk.
        std::unordered_set<ObjectGuid> noted;

        /// The core lets nobody into a raid with strangers inside. For the moment of arrival the guest and the one it
        /// checks are in this group, which exists nowhere else.
        std::unique_ptr<Group> meeting;
        std::vector<ObjectGuid> meetingMembers;

        void Meet(Player* guest, Map* map)
        {
            EndMeeting();
            meeting = std::make_unique<Group>();
            auto const join = [](Player* player)
            {
                DetachGroup(player);
                player->SetGroup(meeting.get(), 0);
                meetingMembers.push_back(player->GetGUID());
            };
            for (MapReference const& ref : map->GetPlayers())
                if (Player* player = ref.GetSource(); player && !player->IsGameMaster())
                {
                    join(player);
                    break;
                }
            join(guest);
        }

        BoundInstancesMap& BindsOf(Player const* player, uint8 mode)
        {
            return const_cast<BoundInstancesMap&>(
                sInstanceSaveMgr->PlayerGetBoundInstances(player->GetGUID(), Difficulty(mode)));
        }

        void GoHome(Player* player)
        {
            player->TeleportTo(player->m_homebindMapId, player->m_homebindX, player->m_homebindY, player->m_homebindZ,
                player->GetOrientation());
        }

        std::filesystem::path NoteOf(ObjectGuid guid)
        {
            return std::filesystem::path(GetSettings().Directory) / "return"
                / Acore::StringFormat("{}.txt", guid.GetCounter());
        }
    }

    /// A viewer stays an ordinary player. The phase keeps the living world away, the rest is for lava and falls.
    void Protect(Player* player)
    {
        player->SetCommandStatusOn(CHEAT_GOD);
        if (player->GetPhaseMask() != REPLAY_PHASE)
            player->SetPhaseMask(REPLAY_PHASE, player->IsInWorld());
    }

    Before TurnIntoViewer(Player* player)
    {
        Before const old{ player->IsGameMaster(), player->GetCommandStatus(CHEAT_GOD) };
        if (old.GameMaster)
            player->SetGameMaster(false);
        Protect(player);
        return old;
    }

    void SetBodyHidden(Player* player, bool hide)
    {
        player->SetServerSideVisibility(SERVERSIDE_VISIBILITY_GM, hide ? SEC_GAMEMASTER
            : player->isGMVisible() ? SEC_PLAYER : player->GetSession()->GetSecurity());
    }

    void RestorePlayer(Player* player, Before const& old)
    {
        if (!old.Invulnerable)
            player->SetCommandStatusOff(CHEAT_GOD);
        SetBodyHidden(player, false);
        if (old.GameMaster || player->IsGameMaster())
        {
            player->SetGameMaster(true);
            return;
        }
        uint32 const phase = player->GetPhaseByAuras();
        player->SetPhaseMask(phase ? phase : uint32(PHASEMASK_NORMAL), player->IsInWorld());
    }

    void DetachGroup(Player* player)
    {
        Group* group = player->GetGroup();
        if (!group || detached.count(player->GetGUID()))
            return;
        detached[player->GetGUID()] = { group->GetGUID().GetCounter(), player->GetSubGroup() };
        player->SetGroup(nullptr);
    }

    void AttachGroup(Player* player)
    {
        auto const itr = detached.find(player->GetGUID());
        if (itr == detached.end())
            return;

        Group* group = sGroupMgr->GetGroupByGUID(itr->second.GroupId);
        if (group && !player->GetGroup() && group->IsMember(player->GetGUID()))
        {
            player->SetGroup(group, static_cast<int8>(itr->second.Subgroup));
            // Changed by the leader in the meantime.
            if (player->GetRaidDifficulty() != group->GetRaidDifficulty())
            {
                player->SetRaidDifficulty(group->GetRaidDifficulty());
                player->SendRaidDifficulty(true);
            }
            if (player->GetDungeonDifficulty() != group->GetDungeonDifficulty())
            {
                player->SetDungeonDifficulty(group->GetDungeonDifficulty());
                player->SendDungeonDifficulty(true);
            }
        }
        detached.erase(itr);
    }

    void AttachAllGroups()
    {
        EndMeeting();
        std::vector<ObjectGuid> waiting;
        for (auto const& [guid, group] : detached)
            waiting.push_back(guid);
        for (ObjectGuid guid : waiting)
            if (Player* player = ObjectAccessor::FindConnectedPlayer(guid))
                AttachGroup(player);
    }

    void EndMeeting()
    {
        if (!meeting)
            return;
        for (ObjectGuid guid : std::exchange(meetingMembers, {}))
            if (Player* player = ObjectAccessor::FindConnectedPlayer(guid))
            {
                if (player->GetGroup() == meeting.get())
                    player->SetGroup(nullptr);
                AttachGroup(player);
            }
        meeting.reset();
    }

    bool IsInMeeting(ObjectGuid guid)
    {
        return std::find(meetingMembers.begin(), meetingMembers.end(), guid) != meetingMembers.end();
    }

    /// Raids the player is saved to are out of sight while the core looks for the one to enter. This never lasts
    /// longer than the handling of a single packet.
    void HideBinds(Player* player, uint32 mapId)
    {
        std::vector<HiddenBind> hidden;
        for (uint8 mode = 0; mode < MAX_DIFFICULTY; ++mode)
        {
            BoundInstancesMap& binds = BindsOf(player, mode);
            auto const itr = binds.find(mapId);
            if (itr == binds.end())
                continue;
            hidden.push_back({ Difficulty(mode), mapId, itr->second });
            binds.erase(itr);
        }
        if (!hidden.empty())
            hiddenBinds[player->GetGUID()] = std::move(hidden);
    }

    void ShowBinds(Player* player)
    {
        auto const itr = hiddenBinds.find(player->GetGUID());
        if (itr == hiddenBinds.end())
            return;

        for (HiddenBind const& hidden : itr->second)
            BindsOf(player, hidden.Mode)[hidden.MapId] = hidden.Bind;
        hiddenBinds.erase(itr);
    }

    void ForgetCopy(ObjectGuid guid, uint32 mapId, uint32 copy)
    {
        for (uint8 mode = 0; mode < MAX_DIFFICULTY; ++mode)
        {
            BoundInstancesMap const& binds = sInstanceSaveMgr->PlayerGetBoundInstances(guid, Difficulty(mode));
            auto const itr = binds.find(mapId);
            if (itr != binds.end() && itr->second.save->GetInstanceId() == copy)
                sInstanceSaveMgr->PlayerUnbindInstance(guid, mapId, Difficulty(mode), true);
        }
    }

    void SkipHourlyLimit(Player* player, uint32 copy)
    {
        // The core never changes an entry it has, and this one is already too old to count.
        player->AddInstanceEnterTime(copy, GameTime::GetGameTime().count() - HOUR - 1);
    }

    InstanceMap* FindCopy(uint32 mapId, uint32 copy)
    {
        Map* map = copy ? sMapMgr->FindMap(mapId, copy) : nullptr;
        return map ? map->ToInstanceMap() : nullptr;
    }

    std::optional<Difficulty> PointToCopy(Player* player, uint32 mapId, uint32 copy)
    {
        InstanceMap* map = FindCopy(mapId, copy);
        InstanceSave* save = map ? sInstanceSaveMgr->GetInstanceSave(copy) : nullptr;
        if (!save)
            return std::nullopt;

        Meet(player, map);
        Difficulty const old = player->GetDifficulty(map->IsRaid());
        SetDifficulty(player, mapId, map->GetDifficulty());
        // The core always goes for the raid the player is saved to for good. The mark exists in memory only and is
        // gone when the guest appears there.
        sInstanceSaveMgr->PlayerBindToInstance(player->GetGUID(), save, false, nullptr)->perm = true;
        SkipHourlyLimit(player, copy);
        return old;
    }

    void SetDifficulty(Player* player, uint32 mapId, Difficulty difficulty)
    {
        if (sMapStore.LookupEntry(mapId)->IsRaid())
            player->SetRaidDifficulty(difficulty);
        else
            player->SetDungeonDifficulty(difficulty);
    }

    void RememberCopy(uint32 mapId, uint32 copy)
    {
        copies.try_emplace(copy, EmptyRaid{ mapId, std::nullopt });
    }

    void CloseEmptyCopies(std::function<bool(uint32)> const& isUsed)
    {
        for (auto itr = copies.begin(); itr != copies.end();)
        {
            auto& [copy, raid] = *itr;
            InstanceMap* map = FindCopy(raid.MapId, copy);
            if (!map)
            {
                itr = copies.erase(itr);
                continue;
            }
            bool const used = map->HavePlayers() || isUsed(copy);
            if (used)
                raid.EmptySince.reset();
            else if (!raid.EmptySince)
                raid.EmptySince = getMSTime();
            else if (getMSTimeDiff(*raid.EmptySince, getMSTime()) >= EMPTY_COPY_TIME)
            {
                map->Reset(INSTANCE_RESET_ALL);
                itr = copies.erase(itr);
                continue;
            }
            ++itr;
        }
    }

    void NotePlace(ObjectGuid guid, Place const& place)
    {
        std::filesystem::path const path = NoteOf(guid);
        std::error_code error;
        std::filesystem::create_directories(path.parent_path(), error);
        std::ofstream file(path, std::ios::trunc);
        file << Acore::StringFormat("{} {} {} {} {} {}\n", place.Where.GetMapId(), place.InstanceId,
            place.Where.GetPositionX(), place.Where.GetPositionY(), place.Where.GetPositionZ(),
            place.Where.GetOrientation());
        file.close();
        if (!file)
            LOG_WARN("module.raidreplay", "Could not write {}", path.string());
        noted.insert(guid);
    }

    bool IsNoted(ObjectGuid guid)
    {
        return noted.count(guid) != 0;
    }

    void DropNote(ObjectGuid guid)
    {
        noted.erase(guid);
        std::error_code error;
        std::filesystem::remove(NoteOf(guid), error);
    }

    void ReturnFromNotes()
    {
        std::error_code error;
        std::filesystem::directory_iterator files(std::filesystem::path(GetSettings().Directory) / "return", error);
        if (error)
            return;

        std::vector<std::filesystem::path> done;
        for (std::filesystem::directory_entry const& entry : files)
        {
            if (entry.path().extension() != ".txt")
                continue;
            done.push_back(entry.path());
            Optional<uint32> const guid = Acore::StringTo<uint32>(entry.path().stem().string());
            std::ifstream file(entry.path());
            uint32 mapId = 0;
            uint32 instanceId = 0;
            float x = 0.0f, y = 0.0f, z = 0.0f, o = 0.0f;
            if (!guid || !(file >> mapId >> instanceId >> x >> y >> z >> o)
                || !MapMgr::IsValidMapCoord(mapId, x, y, z, o))
                continue;
            CharacterDatabase.DirectExecute("UPDATE characters SET map = {}, instance_id = {}, position_x = {}, "
                "position_y = {}, position_z = {}, orientation = {}, transguid = 0 WHERE guid = {}",
                mapId, instanceId, x, y, z, o, *guid);
            LOG_INFO("module.raidreplay", "Character {} was watching a replay when the server stopped and is back "
                "in place", *guid);
        }
        for (std::filesystem::path const& path : done)
            std::filesystem::remove(path, error);
    }

    void GoBack(Player* player, Place const& place)
    {
        WorldLocation const& where = place.Where;
        MapEntry const* entry = sMapStore.LookupEntry(where.GetMapId());
        if (entry && entry->IsDungeon())
        {
            Map* map = sMapMgr->FindMap(where.GetMapId(), place.InstanceId);
            InstanceMap* raid = map ? map->ToInstanceMap() : nullptr;
            bool const fighting = raid && raid->GetInstanceScript()
                && raid->GetInstanceScript()->IsEncounterInProgress();
            if (fighting || sInstanceSaveMgr->PlayerGetDestinationInstanceId(player, where.GetMapId(),
                player->GetDifficulty(entry->IsRaid())) != place.InstanceId)
            {
                ChatHandler(player->GetSession()).SendSysMessage(fighting
                    ? "У твоєму рейді зараз бій, тому чекай біля входу."
                    : "Твого рейду вже немає, тому ти біля входу.");
                AreaTriggerTeleport const* gate = sObjectMgr->GetGoBackTrigger(where.GetMapId());
                if (gate && player->TeleportTo(gate->target_mapId, gate->target_X, gate->target_Y, gate->target_Z,
                    gate->target_Orientation))
                    return;
                GoHome(player);
                return;
            }
        }

        // The replay may have been in another copy of the same raid.
        if (!player->TeleportTo(where.GetMapId(), where.GetPositionX(), where.GetPositionY(), where.GetPositionZ(),
            where.GetOrientation(), 0, nullptr, true))
            GoHome(player);
    }
}
