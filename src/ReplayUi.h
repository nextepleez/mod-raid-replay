/*
 * mod-raid-replay: feeds the RaidReplayUI addon.
 * Released under GNU GPL v2, same as AzerothCore.
 */

#ifndef MOD_RAID_REPLAY_UI_H
#define MOD_RAID_REPLAY_UI_H

#include "Define.h"
#include "ReplayData.h"
#include <string>
#include <vector>

class Player;

namespace RaidReplay
{
    class Playback;

    enum class RecordingState : int32
    {
        Unavailable = -1,                                   ///< recording is not possible on this map
        Idle        = 0,
        Manual      = 1,
        Boss        = 2
    };

    /// Tells one viewer's addon what to draw. Without the addon the client ignores these messages.
    class UiFeed
    {
    public:
        void Begin(Player* viewer, Playback& show, bool walking);
        void Update(Player* viewer, Playback& show, bool walking, bool force);

        /// Whose log to send: place in the roster from 1, or 0 for nobody.
        void Select(uint32 player) { _selected = player; }
        uint32 Selected() const { return _selected; }

        static void End(Player* viewer);
        /// Who watches together. The first name is the one in control.
        static void SendParty(Player* viewer, bool leads, std::vector<std::string> const& names);
        static void SendInvitation(Player* player, std::string const& host, std::string const& bossName);
        static void SendRecordingState(Player* player, RecordingState state, uint32 elapsed, bool mayPress);
        /// Who has been given access to a recording.
        static void SendGuests(Player* player, uint32 id, std::vector<std::string> const& names);
        /// staff: may keep and delete every recording. Others keep only those of raids they led.
        static void SendList(Player* viewer, std::vector<Header> const& recordings, uint32 account, bool staff);

    private:
        void SendCasts(Player* viewer, Playback& show);
        void SendLog(Player* viewer, Playback const& show);

        uint32 _sentAt = 0;
        std::vector<int32> _health;
        uint32 _selected = 0;
        uint32 _logOf = 0;                                  // whose log the addon has
        std::size_t _logSent = 0;                           // and how much of it
    };
}

#endif
