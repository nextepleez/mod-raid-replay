/*
 * mod-raid-replay: decides when a raid is recorded.
 * Released under GNU GPL v2, same as AzerothCore.
 */

#ifndef MOD_RAID_REPLAY_RECORDING_H
#define MOD_RAID_REPLAY_RECORDING_H

#include "Define.h"
#include <utility>

class Map;
class Player;
class WorldPacket;
class WorldSession;

namespace RaidReplay
{
    /// What we send to a viewer must not end up in a recording.
    extern thread_local bool sendingReplay;

    struct SendingGuard
    {
        SendingGuard() : WasSending(std::exchange(sendingReplay, true)) { }
        ~SendingGuard() { sendingReplay = WasSending; }
        bool const WasSending;
    };

    bool MayRecord(Player const* player);
    bool IsRecordedByHand(Map* map);
    void SendRecordButton(Player* player, Map* map);
    void RecordPacket(WorldSession* session, WorldPacket const& packet);
    /// Takes the next sample, and saves the recording once it is over.
    void UpdateRecording(Map* map);
}

#endif
