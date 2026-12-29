/*
 * mod-raid-replay: the recordings on the disk and who may see them.
 * Released under GNU GPL v2, same as AzerothCore.
 */

#include "ReplayLibrary.h"
#include "CharacterCache.h"
#include "Chat.h"
#include "GameTime.h"
#include "Log.h"
#include "ObjectAccessor.h"
#include "ObjectMgr.h"
#include "Player.h"
#include "RaidReplay.h"
#include "ReplayMoments.h"
#include "ReplayRecorder.h"
#include "StringFormat.h"
#include "Timer.h"
#include "WorldSession.h"
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <future>
#include <mutex>
#include <unordered_map>

namespace RaidReplay
{
    bool IsStaff(Player const* player)
    {
        return player->GetSession()->GetSecurity() >= SEC_GAMEMASTER;
    }

    namespace
    {
        constexpr uint32 CLEANUP_INTERVAL = HOUR * IN_MILLISECONDS;
        constexpr std::size_t MAX_GUESTS = 100;

        struct Notice
        {
            std::vector<uint64> Players;
            std::string Text;
        };

        std::mutex indexLock;
        std::vector<Header> index;
        uint32 lastId = 0;

        std::mutex openedLock;
        std::unordered_map<uint32, std::weak_ptr<Recording const>> opened;  // everyone shares one copy

        std::mutex savesLock;
        std::vector<std::future<void>> saves;
        std::vector<Notice> notices;
        std::unordered_map<ObjectGuid, std::vector<std::string>> gifts;     // told when the player comes online
        bool shuttingDown = false;
        uint32 cleanedAt = 0;

        std::string PathOf(uint32 id)
        {
            return (std::filesystem::path(GetSettings().Directory) / Acore::StringFormat("{}.rpl", id)).string();
        }

        template <class List, class Value>
        bool Contains(List const& list, Value const& value)
        {
            return std::find(list.begin(), list.end(), value) != list.end();
        }

        bool IsAllowed(Player const* player, Header const& info)
        {
            uint32 const account = player->GetSession()->GetAccountId();
            if (IsStaff(player))
                return true;
            if (Contains(info.Hidden, account))
                return false;
            return Contains(info.Accounts, account)
                || std::any_of(info.Guests.begin(), info.Guests.end(), [&](uint64 guest)
                {
                    return sCharacterCache->GetCharacterAccountIdByGuid(ObjectGuid(guest)) == account;
                });
        }

        /// The leader of that raid and game masters decide who else sees it and whether it is kept.
        bool IsManager(Player const* player, Header const& info)
        {
            return IsStaff(player) || (info.Leader && info.Leader == player->GetSession()->GetAccountId());
        }

        /// Must be called while indexLock is held.
        Header* Find(uint32 id)
        {
            auto const itr = std::lower_bound(index.begin(), index.end(), id,
                [](Header const& info, uint32 wanted) { return info.Id < wanted; });
            return itr != index.end() && itr->Id == id ? &*itr : nullptr;
        }

        Header* FindAllowed(Player const* player, uint32 id)
        {
            Header* info = Find(id);
            return info && IsAllowed(player, *info) ? info : nullptr;
        }

        void EraseFromIndex(uint32 id)
        {
            std::erase_if(index, [&](Header const& info) { return info.Id == id; });
        }

        /// Must be called while indexLock is held.
        std::size_t CountManual(uint32 author)
        {
            return std::count_if(index.begin(), index.end(), [&](Header const& info)
            {
                return info.Author == author && info.Result == RESULT_MANUAL;
            });
        }

        std::vector<std::string> GuestNames(Header const& info)
        {
            std::vector<std::string> names;
            for (uint64 guest : info.Guests)
            {
                std::string name;
                if (sCharacterCache->GetCharacterNameByGuid(ObjectGuid(guest), name))
                    names.push_back(std::move(name));
            }
            return names;
        }

        std::string NoSuchReplay(uint32 id)
        {
            return Acore::StringFormat("Реплею {} немає серед твоїх боїв.", id);
        }

        std::string HiddenPathOf(uint32 id)
        {
            return PathOf(id) + ".hidden";
        }

        /// The recording itself stays untouched: rewriting megabytes for every click would slow the server down.
        bool SaveHidden(Header const& info)
        {
            std::ofstream file(HiddenPathOf(info.Id), std::ios::trunc);
            for (uint32 account : info.Hidden)
                file << account << '\n';
            file.close();
            return bool(file);
        }

        void LoadHidden(Header& info)
        {
            std::ifstream file(HiddenPathOf(info.Id));
            uint32 account = 0;
            while (file >> account)
                info.Hidden.push_back(account);
        }

        /// Everyone who could watch it has deleted it.
        bool IsUnwanted(Header const& info)
        {
            auto const hidden = [&](uint32 account)
            {
                return Contains(info.Hidden, account);
            };
            return !info.Accounts.empty() && std::all_of(info.Accounts.begin(), info.Accounts.end(), hidden)
                && std::all_of(info.Guests.begin(), info.Guests.end(), [&](uint64 guest)
                {
                    uint32 const account = sCharacterCache->GetCharacterAccountIdByGuid(ObjectGuid(guest));
                    return !account || hidden(account);
                });
        }

        /// Must be called while indexLock is held.
        bool RemoveFile(Header const& info, std::string_view reason)
        {
            std::error_code error;
            std::filesystem::remove(PathOf(info.Id), error);
            if (error)
            {
                LOG_WARN("module.raidreplay", "Could not delete replay {}: {}", info.Id, error.message());
                return false;
            }
            std::filesystem::remove(HiddenPathOf(info.Id), error);
            LOG_INFO("module.raidreplay", "Removed replay {} ({}): {}", info.Id, info.BossName, reason);
            return true;
        }

        /// Keeps the latest recordings one player has made by hand.
        void LimitManual(uint32 author)
        {
            if (!author || !GetSettings().ManualPerPlayer)
                return;

            std::lock_guard<std::mutex> guard(indexLock);
            std::size_t extra = CountManual(author);
            extra -= std::min<std::size_t>(extra, GetSettings().ManualPerPlayer);
            std::erase_if(index, [&](Header const& info)
            {
                if (!extra || info.Author != author || info.Result != RESULT_MANUAL)
                    return false;
                --extra;
                return RemoveFile(info, "the player has newer ones");
            });
        }

        /// Makes room for the newest recording: first wipes and those made by hand, then kills, the oldest first.
        void LimitFolder(uint32 newest)
        {
            if (!GetSettings().FolderLimit)
                return;

            std::lock_guard<std::mutex> guard(indexLock);
            uint64 total = 0;
            for (Header const& info : index)
                total += info.Size;
            for (bool const kills : { false, true })
                std::erase_if(index, [&](Header const& info)
                {
                    if (total <= GetSettings().FolderLimit || info.Id == newest
                        || (info.Result == RESULT_KILL) != kills || !RemoveFile(info, "the folder is full"))
                        return false;
                    total -= info.Size;
                    return true;
                });
        }

        void AddNotice(std::vector<uint64> players, std::string text)
        {
            std::lock_guard<std::mutex> guard(savesLock);
            notices.push_back({ std::move(players), std::move(text) });
        }

        void WriteRecording(Header header, std::vector<uint8> const& events, std::vector<uint64> players,
            std::string_view reason)
        {
            std::string const path = PathOf(header.Id);
            if (!SaveRecording(path, header, events))
            {
                LOG_ERROR("module.raidreplay", "Could not write {}", path);
                AddNotice(std::move(players), "Не вдалося зберегти реплей, деталі в журналі сервера.");
                return;
            }

            std::error_code error;
            std::uintmax_t const size = std::filesystem::file_size(path, error);
            header.Size = error ? 0 : size;
            std::filesystem::remove(HiddenPathOf(header.Id), error);
            {
                std::lock_guard<std::mutex> guard(indexLock);
                index.insert(std::upper_bound(index.begin(), index.end(), header,
                    [](Header const& a, Header const& b) { return a.Id < b.Id; }), header);
            }

            LOG_INFO("module.raidreplay", "Saved replay {}: {}, {}, {} KB, compressed to {} KB", header.Id,
                header.BossName, FormatTime(header.Duration), events.size() / 1024, header.Size / 1024);
            LimitManual(header.Author);
            LimitFolder(header.Id);
            AddNotice(std::move(players), Acore::StringFormat("{}Реплей {} збережено: {}, {}. Дивитися: /replay",
                reason, header.Id, header.BossName,
                FormatTime(header.Duration)));
        }

        /// Files written before accounts were stored only have the characters.
        void AddAccounts(Header& header)
        {
            Recording recording;
            recording.Info.Id = header.Id;
            if (!LoadRecording(PathOf(header.Id), recording))
                return;

            for (auto const& [guid, name] : recording.Roster)
                if (uint32 const account = sCharacterCache->GetCharacterAccountIdByGuid(ObjectGuid(guid)))
                    if (std::find(header.Accounts.begin(), header.Accounts.end(), account) == header.Accounts.end())
                        header.Accounts.push_back(account);
            if (header.Accounts.size() == 1)
                header.Leader = header.Accounts.front();
        }

        void RemoveOldRecordings()
        {
            if (!GetSettings().KeepDays)
                return;

            uint64 const now = static_cast<uint64>(GameTime::GetGameTime().count());
            std::lock_guard<std::mutex> guard(indexLock);
            std::erase_if(index, [&](Header const& info)
            {
                if (info.Result == RESULT_KILL || info.StartedAt + GetSettings().KeepDays * DAY > now)
                    return false;

                return RemoveFile(info, "too old");
            });
        }
    }

    bool MayWatch(Player const* player, uint32 id)
    {
        std::lock_guard<std::mutex> guard(indexLock);
        return FindAllowed(player, id) != nullptr;
    }

    bool MayManage(Player const* player, uint32 id)
    {
        std::lock_guard<std::mutex> guard(indexLock);
        Header const* info = Find(id);
        return info && IsManager(player, *info);
    }

    std::optional<std::vector<std::string>> ListGuests(Player const* player, uint32 id)
    {
        std::lock_guard<std::mutex> guard(indexLock);
        Header const* info = FindAllowed(player, id);
        if (!info || !IsManager(player, *info))
            return std::nullopt;
        return GuestNames(*info);
    }

    std::shared_ptr<Recording const> OpenRecording(uint32 id)
    {
        std::lock_guard<std::mutex> guard(openedLock);
        std::erase_if(opened, [](auto const& entry) { return entry.second.expired(); });
        if (std::shared_ptr<Recording const> known = opened[id].lock())
            return known;

        auto recording = std::make_shared<Recording>();
        recording->Info.Id = id;
        if (!LoadRecording(PathOf(id), *recording))
            return nullptr;
        FindMoments(*recording);
        opened[id] = recording;
        return recording;
    }

    void SaveRecorder(Recorder& recorder, bool replaced)
    {
        Header header = recorder.Finish();
        // Someone who starts a recording right before the pull does not want those few seconds on their own.
        if ((!recorder.IsManual() || replaced) && header.Duration < GetSettings().MinDuration)
            return;
        if (header.BossName.empty())
            header.BossName = "Без боса";
        {
            std::lock_guard<std::mutex> guard(indexLock);
            header.Id = ++lastId;
        }

        std::vector<uint64> players(recorder.Players().begin(), recorder.Players().end());
        std::string_view const reason = recorder.IsAbandoned() ? "Рейд порожній, тому запис зупинився. "
            : recorder.IsManual() && replaced ? "Почався бос, тому ручний запис закінчено, а бій пишеться окремо. " : "";
        std::vector<uint8> events = recorder.TakeEvents();

        std::unique_lock<std::mutex> guard(savesLock);
        if (shuttingDown)
        {
            guard.unlock();
            WriteRecording(header, events, std::move(players), reason);
            return;
        }
        saves.push_back(std::async(std::launch::async,
            [header = std::move(header), events = std::move(events), players = std::move(players), reason]
            {
                WriteRecording(header, events, players, reason);
            }));
    }

    bool IsManualLimitReached(uint32 account)
    {
        std::lock_guard<std::mutex> guard(indexLock);
        return GetSettings().ManualPerPlayer && CountManual(account) >= GetSettings().ManualPerPlayer;
    }

    void UpdateLibrary()
    {
        std::vector<Notice> ready;
        {
            std::lock_guard<std::mutex> guard(savesLock);
            ready.swap(notices);
            std::erase_if(saves, [](std::future<void> const& save)
            {
                return save.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
            });
        }
        for (Notice const& notice : ready)
            for (uint64 guid : notice.Players)
                if (Player* player = ObjectAccessor::FindConnectedPlayer(ObjectGuid(guid)))
                    ChatHandler(player->GetSession()).SendSysMessage(notice.Text);

        if (GetSettings().Enabled && getMSTimeDiff(cleanedAt, getMSTime()) > CLEANUP_INTERVAL)
        {
            cleanedAt = getMSTime();
            RemoveOldRecordings();
        }
    }

    void FinishSaving()
    {
        std::vector<std::future<void>> last;
        {
            std::lock_guard<std::mutex> guard(savesLock);
            shuttingDown = true;
            last.swap(saves);
        }
        // Destroying a future of std::async waits for it.
        last.clear();
    }

    void DeliverGifts(Player* player)
    {
        std::lock_guard<std::mutex> guard(savesLock);
        auto const itr = gifts.find(player->GetGUID());
        if (itr == gifts.end())
            return;
        for (std::string const& gift : itr->second)
            ChatHandler(player->GetSession()).SendSysMessage(Acore::StringFormat(
                "Поки тебе не було, тобі відкрили реплей {}. Дивитися: /replay", gift));
        gifts.erase(itr);
    }

    void LoadIndex()
    {
        if (!GetSettings().Enabled)
            return;

        std::unique_lock<std::mutex> guard(indexLock);
        index.clear();
        lastId = 0;

        std::error_code error;
        std::filesystem::create_directories(GetSettings().Directory, error);
        std::filesystem::directory_iterator files(GetSettings().Directory, error);
        if (error)
        {
            LOG_ERROR("module.raidreplay", "Cannot open replay directory {}: {}", GetSettings().Directory, error.message());
            return;
        }

        for (std::filesystem::directory_entry const& file : files)
        {
            if (file.path().extension() != ".rpl")
                continue;

            std::string const name = file.path().stem().string();
            if (name.empty() || name.size() > 9 || name.find_first_not_of("0123456789") != std::string::npos)
                continue;

            Header header;
            header.Id = static_cast<uint32>(std::stoul(name));
            // Count damaged files too, so a new recording never overwrites one.
            lastId = std::max(lastId, header.Id);
            if (LoadHeader(file.path().string(), header))
            {
                if (header.IsOldFormat)
                    AddAccounts(header);
                std::uintmax_t const size = file.file_size(error);
                header.Size = error ? 0 : size;
                LoadHidden(header);
                index.push_back(header);
            }
            else
                LOG_WARN("module.raidreplay", "Skipping unreadable replay {}", file.path().string());
        }

        std::sort(index.begin(), index.end(), [](Header const& a, Header const& b) { return a.Id < b.Id; });
        LOG_INFO("server.loading", ">> Loaded {} raid replays from {}", index.size(), GetSettings().Directory);
        guard.unlock();
        RemoveOldRecordings();
        LimitFolder(0);
    }

    std::vector<Header> ListRecordings(Player* player)
    {
        std::vector<Header> list;
        std::lock_guard<std::mutex> guard(indexLock);
        std::copy_if(index.begin(), index.end(), std::back_inserter(list),
            [&](Header const& info) { return IsAllowed(player, info); });
        return list;
    }

    std::string GiveAccess(Player* player, uint32 id, std::string name)
    {
        std::string bossName;
        ObjectGuid guest;
        {
            std::lock_guard<std::mutex> guard(indexLock);
            Header* info = FindAllowed(player, id);
            if (!info)
                return NoSuchReplay(id);
            if (!IsManager(player, *info))
                return "Відкрити бій іншим може лише лідер того рейду.";

            if (name.empty())
            {
                std::string names;
                for (std::string const& known : GuestNames(*info))
                    names += (names.empty() ? "" : ", ") + known;
                return names.empty() ? Acore::StringFormat("Реплей {} бачать лише учасники бою.", id)
                    : Acore::StringFormat("Реплей {} відкрито ще для: {}.", id, names);
            }

            if (normalizePlayerName(name))
                guest = sCharacterCache->GetCharacterGuidByName(name);
            uint32 const account = guest ? sCharacterCache->GetCharacterAccountIdByGuid(guest) : 0;
            if (!account)
                return Acore::StringFormat("Персонажа {} не існує.", name);
            bool const returned = std::erase(info->Hidden, account) && SaveHidden(*info);
            if (Contains(info->Accounts, account) || Contains(info->Guests, guest.GetRawValue()))
                return returned ? Acore::StringFormat("{} видаляв цей бій, але тепер знову його бачить.", name)
                    : Acore::StringFormat("{} і так бачить цей бій.", name);
            if (info->Guests.size() >= MAX_GUESTS)
                return "Забагато людей для одного бою.";

            Header header = *info;
            header.Guests.push_back(guest.GetRawValue());
            header.IsOldFormat = false;
            if (!RewriteHeader(PathOf(id), header))
                return "Не вдалося змінити файл запису.";
            *info = header;
            bossName = header.BossName;
        }

        if (Player* online = ObjectAccessor::FindConnectedPlayer(guest))
            ChatHandler(online->GetSession()).SendSysMessage(Acore::StringFormat(
                "{} відкрив тобі реплей {}: {}. Дивитися: /replay", player->GetName(), id, bossName));
        else
        {
            std::lock_guard<std::mutex> guard(savesLock);
            gifts[guest].push_back(Acore::StringFormat("{}: {}", id, bossName));
        }
        return Acore::StringFormat("Тепер {} бачить реплей {}.", name, id);
    }

    std::string TakeAccess(Player* player, uint32 id, std::string name)
    {
        std::lock_guard<std::mutex> guard(indexLock);
        Header* info = FindAllowed(player, id);
        if (!info)
            return NoSuchReplay(id);
        if (!IsManager(player, *info))
            return "Забрати доступ може лише лідер того рейду.";

        ObjectGuid const guest = normalizePlayerName(name) ? sCharacterCache->GetCharacterGuidByName(name)
            : ObjectGuid::Empty;
        Header header = *info;
        if (!guest || !std::erase(header.Guests, guest.GetRawValue()))
            return Acore::StringFormat("{} не має окремого доступу до цього бою.", name);

        header.IsOldFormat = false;
        if (!RewriteHeader(PathOf(id), header))
            return "Не вдалося змінити файл запису.";
        *info = header;
        return Acore::StringFormat("{} більше не бачить реплей {}.", name, id);
    }

    std::string Delete(Player* player, uint32 id)
    {
        std::lock_guard<std::mutex> guard(indexLock);
        Header* info = FindAllowed(player, id);
        if (!info)
            return NoSuchReplay(id);

        if (IsStaff(player))
        {
            if (!RemoveFile(*info, "deleted by a game master"))
                return "Не вдалося видалити файл запису.";
            EraseFromIndex(id);
            return Acore::StringFormat("Реплей {} видалено для всіх.", id);
        }

        uint32 const account = player->GetSession()->GetAccountId();
        info->Hidden.push_back(account);
        if (!SaveHidden(*info))
        {
            info->Hidden.pop_back();
            return "Не вдалося видалити реплей.";
        }
        if (IsUnwanted(*info) && RemoveFile(*info, "everyone has deleted it"))
            EraseFromIndex(id);
        return Acore::StringFormat("Реплей {} видалено з твого списку.", id);
    }
}
