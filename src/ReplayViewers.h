/*
 * mod-raid-replay: everyone who is watching right now.
 * Released under GNU GPL v2, same as AzerothCore.
 */

#ifndef MOD_RAID_REPLAY_VIEWERS_H
#define MOD_RAID_REPLAY_VIEWERS_H

#include "Define.h"
#include "ObjectAccessor.h"
#include "ObjectGuid.h"
#include "Player.h"
#include "ReplayArrival.h"
#include "ReplayData.h"
#include "ReplayPlayback.h"
#include "ReplayRecording.h"
#include "ReplayUi.h"
#include <atomic>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

class Map;
class WorldPacket;

namespace RaidReplay
{
    constexpr uint32 ADDON_ANSWER_TIME = 2000;              ///< whoever stays silent this long has no addon
    constexpr uint32 SEEK_INTERVAL = 250;

    struct Mark
    {
        Motion Place;
        uint32 Color = 0;                                   // place in MARK_COLORS
        uint64 Guid = 0;
    };

    /// People who watch the same thing at the same time. Someone who watches alone has one as well.
    struct Session
    {
        std::vector<ObjectGuid> Members;                    // the first one is in control
        std::vector<Mark> Marks;                            // the oldest one first, one of each color
        uint8 MarksMade = 0;
        uint32 Version = 1;                                 // grows with every change of the two lists
        uint32 Copy = 0;                                    // the empty raid they are in
    };

    struct Viewer
    {
        std::unique_ptr<Playback> Show;
        UiFeed Ui;
        std::shared_ptr<Session> Party;
        uint32 SeenVersion = 0;
        std::vector<uint64> MarksShown;
        uint32 Aim = 0;                                     // color of the mark that waits for a click, from 1
        std::unordered_map<ObjectGuid, uint64> Guests;      // other viewers, and the guids they have for this one
        NameInfo Name;
        ObjectState Look;                                   // how the others see this viewer
        bool Watching = false;
        bool Entered = false;
        bool Greeted = false;
        uint32 StartedAt = 0;
        uint32 EnteredAt = 0;
        bool Walking = false;
        bool Landing = false;
        uint32 LandingAt = 0;
        uint32 RescuedAt = 0;
        uint32 SoughtAt = 0;
        std::optional<uint32> SeekLater;                    // asked for too soon after the last one
        float OldFlightSpeed = 1.0f;
        bool CouldFly = false;
        Before Old;
        Place Origin;
        uint32 Copy = 0;                                    // the empty raid made for this viewer or the host
        uint32 Target = 0;                                  // the raid of the host, on the way there
        std::optional<Difficulty> OldDifficulty;            // while the difficulty of that raid is borrowed
        bool Hidden = false;
    };

    // Recursive, because sending a viewer away makes the core call us back from the same thread.
    extern std::recursive_mutex viewersLock;
    extern std::unordered_map<ObjectGuid, Viewer> viewers;
    extern std::atomic<uint32> viewerCount;

    // Everything below must be called while viewersLock is held.

    Player* FindViewer(ObjectGuid guid);
    void TellViewer(ObjectGuid guid, std::string const& text);
    std::string NameOf(ObjectGuid guid);
    Viewer* FindWatching(Player* player);
    bool Leads(Player const* player, Viewer const& viewer);
    bool HasAddon(ObjectGuid guid);

    void SetWalking(Player* player, Viewer& viewer, bool walking);
    void Seek(Viewer& leader, uint32 wanted);
    /// Moves every replay on this map forward.
    void UpdateViewers(Map* map);
    /// Looks after those who are neither here nor there.
    void UpdateWaiting();
    /// The core is about to tie an arriving viewer to the new raid. Done a moment earlier, the visit does not get into
    /// the statistics.
    void BindQuietly(Player* player);
    /// Why this player cannot open a replay right now, or an empty string. Asks for a pause between two attempts, no
    /// matter how the first one ended. Goes before Begin.
    std::string WhyNotNow(Player* player);
    /// Sends a player to the replay, or to those who watch it already. Returns a message for the player.
    std::string Begin(Player* viewer, std::shared_ptr<Recording const> const& recording,
        std::shared_ptr<Session> const& session);

    // Watching together
    /// Why this player cannot join those who watch already, or an empty string.
    std::string WhyNotTogether(Player const* guest, Session const& session, Header const& info);
    /// Shows this viewer the other ones and the marks of the leader.
    void UpdateParty(Player* player, Viewer& viewer);
    /// The click on the ground that follows the choice of a color.
    void TakeAim(Player* player, Viewer& viewer, WorldPacket packet);
    /// Asks those without the addon with a dialog.
    void UpdateInvitations();
    void ForgetInvitation(ObjectGuid guid);

    // Safety
    /// Ends the slow fall on the ground, and brings back whoever fell off the edge.
    void WatchFeet(Player* player, Viewer& viewer);

    /// The replay of a player for the time of one command. Keeps viewersLock.
    class WatchedReplay
    {
    public:
        enum Rule { ANYONE, LEADER_ONLY };

        WatchedReplay(Player* viewer, Rule rule);

        explicit operator bool() const { return _refusal.empty(); }
        std::string const& Refusal() const { return _refusal; }
        Viewer* operator->() const { return _viewer; }
        Viewer& operator*() const { return *_viewer; }

    private:
        std::lock_guard<std::recursive_mutex> _guard;
        Viewer* _viewer;
        std::string _refusal;
    };

    /// Runs the same action for everyone who watches together.
    template <class Action>
    void ForEveryone(Viewer const& viewer, Action&& action)
    {
        SendingGuard sending;
        std::vector<ObjectGuid> const members = viewer.Party->Members;
        for (ObjectGuid guid : members)
        {
            auto const itr = viewers.find(guid);
            Player* player = FindViewer(guid);
            if (itr == viewers.end() || !itr->second.Watching || !player || !player->IsInWorld())
                continue;
            action(player, itr->second);
            itr->second.Ui.Update(player, *itr->second.Show, itr->second.Walking, true);
        }
    }
}

#endif
