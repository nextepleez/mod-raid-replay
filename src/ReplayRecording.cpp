/*
 * mod-raid-replay: decides when a raid is recorded.
 * Released under GNU GPL v2, same as AzerothCore.
 */

#include "ReplayRecording.h"
#include "Group.h"
#include "Map.h"
#include "Player.h"
#include "RaidReplay.h"
#include "ReplayLibrary.h"
#include "ReplayRecorder.h"
#include "ReplayUi.h"
#include "StringFormat.h"
#include "Timer.h"
#include "WorldPacket.h"
#include "WorldSession.h"
#include <atomic>
#include <memory>
#include <shared_mutex>
#include <unordered_map>

namespace RaidReplay
{
    namespace
    {
        constexpr uint32 MANUAL_COOLDOWN = 5 * IN_MILLISECONDS;

        std::shared_mutex recordersLock;
        std::unordered_map<Map*, std::unique_ptr<Recorder>> recorders;
        std::atomic<uint32> recorderCount = 0;
        std::unordered_map<uint32, uint32> startedAt;       // manual recordings, by account

        /// Must not be called while recordersLock is held.
        void SendRecordButtons(Map* map)
        {
            for (MapReference const& ref : map->GetPlayers())
                if (Player* player = ref.GetSource())
                    SendRecordButton(player, map);
        }

        /// Must not be called while recordersLock is held.
        std::unique_ptr<Recorder> TakeRecorder(Map* map, bool onlyFinished)
        {
            std::unique_lock<std::shared_mutex> guard(recordersLock);
            auto const itr = recorders.find(map);
            if (itr == recorders.end() || (onlyFinished && !itr->second->IsFinished()))
                return nullptr;
            std::unique_ptr<Recorder> recorder = std::move(itr->second);
            recorders.erase(itr);
            recorderCount = static_cast<uint32>(recorders.size());
            return recorder;
        }
    }

    thread_local bool sendingReplay = false;

    bool MayRecord(Player const* player)
    {
        Group const* group = player->GetGroup();
        return IsStaff(player) || !group || group->IsLeader(player->GetGUID())
            || group->IsAssistant(player->GetGUID());
    }

    bool IsRecordedByHand(Map* map)
    {
        std::shared_lock<std::shared_mutex> guard(recordersLock);
        auto const itr = recorders.find(map);
        return itr != recorders.end() && itr->second->IsManual();
    }

    void SendRecordButton(Player* player, Map* map)
    {
        if (!GetSettings().Enabled)
            return;

        RecordingState state = map->IsDungeon() ? RecordingState::Idle : RecordingState::Unavailable;
        uint32 elapsed = 0;
        {
            std::shared_lock<std::shared_mutex> guard(recordersLock);
            auto const itr = recorders.find(map);
            if (itr != recorders.end())
            {
                state = itr->second->IsManual() ? RecordingState::Manual : RecordingState::Boss;
                elapsed = itr->second->Elapsed();
            }
        }

        SendingGuard sending;
        UiFeed::SendRecordingState(player, state, elapsed, MayRecord(player));
    }

    void StartBossRecording(Map* map, uint32 bossId)
    {
        if (!GetSettings().Enabled || !GetSettings().RecordBosses || !map || !map->IsRaid())
            return;

        std::unique_ptr<Recorder> before;
        {
            std::unique_lock<std::shared_mutex> guard(recordersLock);
            std::unique_ptr<Recorder>& recorder = recorders[map];
            // Two bosses at the same time are one fight.
            if (recorder && !recorder->IsManual() && !recorder->IsStopping())
                return;
            // Made by hand, or the end of the last try after a quick pull.
            before = std::exchange(recorder, std::make_unique<Recorder>(map, bossId, false));
            recorderCount = static_cast<uint32>(recorders.size());
        }
        if (before)
            SaveRecorder(*before, true);
        SendRecordButtons(map);
    }

    void EndBossRecording(Map* map, uint32 bossId, ReplayResult result)
    {
        if (!recorderCount)
            return;

        std::unique_lock<std::shared_mutex> guard(recordersLock);
        auto itr = recorders.find(map);
        if (itr != recorders.end() && !itr->second->IsManual() && itr->second->BossId() == bossId)
            itr->second->RequestStop(result, GetSettings().TailDuration);
    }

    std::string ToggleManualRecording(Player* player)
    {
        Map* map = player->GetMap();
        if (!GetSettings().Enabled)
            return "Модуль реплеїв вимкнено в налаштуваннях.";
        if (!map->IsDungeon())
            return "Запис працює лише в підземеллях і рейдах.";
        if (player->GetPhaseMask() == REPLAY_PHASE)
            return "Спершу закрий реплей.";
        if (!MayRecord(player))
            return "Записувати вручну може лідер групи або його помічник.";

        uint32 const author = player->GetSession()->GetAccountId();
        {
            std::unique_lock<std::shared_mutex> guard(recordersLock);
            auto const itr = recorders.find(map);
            if (itr != recorders.end())
            {
                if (!itr->second->IsManual())
                    return "Цей бій уже записується автоматично.";

                itr->second->RequestStop(RESULT_MANUAL, 0);
                return "Запис зупинено, зберігаю.";
            }

            // Every start ends in a file and a message to the whole raid.
            uint32 const now = getMSTime();
            std::erase_if(startedAt, [&](auto const& last) { return getMSTimeDiff(last.second, now) >= MANUAL_COOLDOWN; });
            if (!startedAt.try_emplace(author, now).second)
                return "Зачекай кілька секунд.";

            recorders.emplace(map, std::make_unique<Recorder>(map, 0, true)).first->second->SetAuthor(author);
            recorderCount = static_cast<uint32>(recorders.size());
        }
        SendRecordButtons(map);

        std::string answer = Acore::StringFormat("Запис почався. Сам зупиниться через {} хв.",
            GetSettings().ManualLimit / MINUTE / IN_MILLISECONDS);
        if (IsManualLimitReached(author))
            answer += Acore::StringFormat(" Твоїх ручних записів уже {}, тому цей замінить найстаріший.",
                GetSettings().ManualPerPlayer);
        return answer;
    }

    void RefreshRecordButton(Player* player)
    {
        if (Map* map = player->FindMap())
            SendRecordButton(player, map);
    }

    void RecordPacket(WorldSession* session, WorldPacket const& packet)
    {
        if (!recorderCount || sendingReplay)
            return;

        Player* player = session->GetPlayer();
        if (!player || !player->IsInWorld() || player->GetPhaseMask() == REPLAY_PHASE)
            return;

        std::shared_lock<std::shared_mutex> guard(recordersLock);
        auto itr = recorders.find(player->FindMap());
        if (itr != recorders.end())
            itr->second->OnPacket(session, packet);
    }

    void UpdateRecording(Map* map)
    {
        if (!recorderCount)
            return;

        {
            std::shared_lock<std::shared_mutex> guard(recordersLock);
            auto const itr = recorders.find(map);
            if (itr == recorders.end())
                return;
            itr->second->Sample(map);
            if (!itr->second->IsFinished())
                return;
        }
        if (std::unique_ptr<Recorder> const finished = TakeRecorder(map, true))
        {
            SendRecordButtons(map);
            SaveRecorder(*finished);
        }
    }

    void OnMapDestroy(Map* map)
    {
        if (std::unique_ptr<Recorder> const finished = TakeRecorder(map, false))
            SaveRecorder(*finished);
    }
}
