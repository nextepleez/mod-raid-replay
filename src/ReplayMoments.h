/*
 * mod-raid-replay: finds the moments of a fight that the time bar points out.
 * Released under GNU GPL v2, same as AzerothCore.
 */

#ifndef MOD_RAID_REPLAY_MOMENTS_H
#define MOD_RAID_REPLAY_MOMENTS_H

namespace RaidReplay
{
    struct Recording;

    /// Deaths of players, casts of bosses and their deaths, and what every player did.
    void FindMoments(Recording& recording);
}

#endif
