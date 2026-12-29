/*
 * mod-raid-replay: settings and hooks. The work is done in the other files.
 * Released under GNU GPL v2, same as AzerothCore.
 */

#include "RaidReplay.h"
#include "Config.h"
#include "Player.h"
#include "ReplayArrival.h"
#include "ReplayLibrary.h"
#include "ReplayRecording.h"
#include "ReplayViewers.h"
#include "StringConvert.h"
#include "StringFormat.h"
#include "Tokenize.h"
#include "WorldSession.h"
#include <algorithm>

namespace RaidReplay
{
    namespace
    {
        Settings settings;
    }

    Settings const& GetSettings()
    {
        return settings;
    }

    void LoadSettings()
    {
        settings.Enabled = sConfigMgr->GetOption<bool>("RaidReplay.Enable", true);
        settings.RecordBosses = sConfigMgr->GetOption<bool>("RaidReplay.RecordBosses", true);
        settings.Directory = sConfigMgr->GetOption<std::string>("RaidReplay.Directory", "replays");
        settings.Radius = std::clamp(sConfigMgr->GetOption<float>("RaidReplay.Radius", 120.0f), 20.0f, 300.0f);
        settings.MinDuration = sConfigMgr->GetOption<uint32>("RaidReplay.MinDuration", 10) * IN_MILLISECONDS;
        settings.TailDuration = sConfigMgr->GetOption<uint32>("RaidReplay.TailDuration", 5) * IN_MILLISECONDS;
        settings.ManualLimit = std::clamp<uint32>(sConfigMgr->GetOption<uint32>("RaidReplay.ManualLimit", 15), 1, 120)
            * MINUTE * IN_MILLISECONDS;
        settings.KeepDays = sConfigMgr->GetOption<uint32>("RaidReplay.KeepDays", 14);
        settings.FolderLimit = uint64(sConfigMgr->GetOption<uint32>("RaidReplay.FolderLimitMB", 5120, false)) * 1024 * 1024;
        settings.ManualPerPlayer = sConfigMgr->GetOption<uint32>("RaidReplay.ManualPerPlayer", 10, false);
        settings.MaxCopies = sConfigMgr->GetOption<uint32>("RaidReplay.MaxCopies", 20, false);
        settings.MaxSize = std::size_t(sConfigMgr->GetOption<uint32>("RaidReplay.MaxSizeMB", 128)) * 1024 * 1024;
    }

    void OnServerStart()
    {
        ReturnFromNotes();
        LoadIndex();
    }

    void OnWorldUpdate()
    {
        UpdateLibrary();
        UpdateWaiting();
    }

    void OnShutdown()
    {
        FinishSaving();
    }

    void OnMapUpdate(Map* map)
    {
        UpdateRecording(map);
        UpdateViewers(map);
    }

    void OnPacketSent(WorldSession* session, WorldPacket const& packet)
    {
        if (Player* player = session->GetPlayer())
            BindQuietly(player);
        RecordPacket(session, packet);
    }

    char const* ResultName(uint8 result)
    {
        switch (result)
        {
            case RESULT_KILL:   return "убито";
            case RESULT_WIPE:   return "вайп";
            case RESULT_MANUAL: return "вручну";
            default:            return "обірвано";
        }
    }

    std::optional<uint32> ParseTime(std::string_view text)
    {
        std::vector<std::string_view> const parts = Acore::Tokenize(text, ':', true);
        if (parts.empty() || parts.size() > 2)
            return std::nullopt;

        Optional<uint32> const first = Acore::StringTo<uint32>(parts[0]);
        if (!first || *first > 100000)
            return std::nullopt;
        if (parts.size() == 1)
            return *first;

        Optional<uint32> const second = Acore::StringTo<uint32>(parts[1]);
        if (!second || *second > 59)
            return std::nullopt;
        return *first * MINUTE + *second;
    }

    std::string FormatTime(uint32 milliseconds)
    {
        uint32 const seconds = milliseconds / IN_MILLISECONDS;
        return Acore::StringFormat("{}:{:02}", seconds / MINUTE, seconds % MINUTE);
    }
}
