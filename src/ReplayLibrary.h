/*
 * mod-raid-replay: the recordings on the disk and who may see them.
 * Released under GNU GPL v2, same as AzerothCore.
 */

#ifndef MOD_RAID_REPLAY_LIBRARY_H
#define MOD_RAID_REPLAY_LIBRARY_H

#include "Define.h"
#include "ReplayData.h"
#include <memory>
#include <optional>
#include <string>
#include <vector>

class Player;

namespace RaidReplay
{
    class Recorder;

    bool IsStaff(Player const* player);
    /// Whether this recording is there and the player may see it.
    bool MayWatch(Player const* player, uint32 id);
    /// Whether the player may open it to others: the leader of that raid and game masters.
    bool MayManage(Player const* player, uint32 id);

    /// Who has been given access. Nothing if this player has no say in it.
    std::optional<std::vector<std::string>> ListGuests(Player const* player, uint32 id);

    /// Reads a recording, or takes the copy somebody is watching already. Empty if the file is damaged.
    std::shared_ptr<Recording const> OpenRecording(uint32 id);

    /// Compressing takes a moment, so it happens in the background and the fight goes on.
    /// replaced: a boss has started before the recording was over.
    void SaveRecorder(Recorder& recorder, bool replaced = false);
    /// Whether the next recording this account makes by hand takes the place of an older one.
    bool IsManualLimitReached(uint32 account);

    /// Tells players about finished recordings and deletes old ones.
    void UpdateLibrary();
    /// Waits until every recording is on the disk.
    void FinishSaving();
    /// Tells a player who has just come online what was opened to them in the meantime.
    void DeliverGifts(Player* player);
}

#endif
