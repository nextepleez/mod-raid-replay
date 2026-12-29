/*
 * mod-raid-replay: brings a player to an empty raid and back, without a trace in the lockouts.
 * Released under GNU GPL v2, same as AzerothCore.
 */

#ifndef MOD_RAID_REPLAY_ARRIVAL_H
#define MOD_RAID_REPLAY_ARRIVAL_H

#include "DBCEnums.h"
#include "Define.h"
#include "ObjectGuid.h"
#include "Position.h"
#include <functional>
#include <optional>

class InstanceMap;
class Player;

namespace RaidReplay
{
    // Everything here must be called while viewersLock is held.

    /// What a player was before the replay and gets back afterwards.
    struct Before
    {
        bool GameMaster = false;                            ///< staff who had switched it on
        bool Invulnerable = false;
    };

    struct Place
    {
        WorldLocation Where;
        uint32 InstanceId = 0;
    };

    void Protect(Player* player);
    Before TurnIntoViewer(Player* player);
    void RestorePlayer(Player* player, Before const& old);
    /// Viewers in the same raid must not run into each other's bodies. They get pictures of each other.
    void SetBodyHidden(Player* player, bool hide);

    /// The core sends members of a group to the raid of their leader and may tie them to it. For the moment of
    /// arrival the group is out of sight.
    void DetachGroup(Player* player);
    void AttachGroup(Player* player);
    /// Whoever could not enter the map after all still gets the group back.
    void AttachAllGroups();
    /// Ends what PointToCopy has begun.
    void EndMeeting();
    bool IsInMeeting(ObjectGuid guid);

    void HideBinds(Player* player, uint32 mapId);
    void ShowBinds(Player* player);
    /// Nobody is saved to the raid of a replay, not even until they leave it.
    void ForgetCopy(ObjectGuid guid, uint32 mapId, uint32 copy);
    /// The core counts raids per hour. This one will not be among them.
    void SkipHourlyLimit(Player* player, uint32 copy);

    InstanceMap* FindCopy(uint32 mapId, uint32 copy);
    /// Makes the core lead a guest to the raid of the host. Returns the difficulty to give back with SetDifficulty,
    /// or nothing if that raid is gone.
    std::optional<Difficulty> PointToCopy(Player* player, uint32 mapId, uint32 copy);
    void SetDifficulty(Player* player, uint32 mapId, Difficulty difficulty);
    void RememberCopy(uint32 mapId, uint32 copy);
    /// The core would keep an empty raid for half an hour.
    void CloseEmptyCopies(std::function<bool(uint32)> const& isUsed);

    /// Writes down where the player stood, in case the server goes down.
    void NotePlace(ObjectGuid guid, Place const& place);
    bool IsNoted(ObjectGuid guid);
    void DropNote(ObjectGuid guid);
    /// After a crash. Runs before anyone can log in, so the characters simply wake up where they stood.
    void ReturnFromNotes();
    /// Back to the very same raid or to its entrance: a new one must not be entered in the middle.
    void GoBack(Player* player, Place const& place);
}

#endif
