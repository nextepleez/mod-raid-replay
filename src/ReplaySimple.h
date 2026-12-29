/*
 * mod-raid-replay: control of a replay for viewers without the addon.
 * Released under GNU GPL v2, same as AzerothCore.
 */

#ifndef MOD_RAID_REPLAY_SIMPLE_H
#define MOD_RAID_REPLAY_SIMPLE_H

#include "Define.h"
#include <string>

class Player;
class WorldPacket;

/// The client can draw nothing new without an addon, but it has dialog windows.
namespace RaidReplay::Simple
{
    /// In the middle of the screen.
    void Notify(Player* viewer, std::string const& text);

    /// Controls of the current replay, or the list of fights if there is none.
    void ShowMenu(Player* player);
    void ShowInvitation(Player* player, std::string const& host, std::string const& bossName);
    void OnMenuSelect(Player* player, uint32 menuId, uint32 page, uint32 value, char const* text);
    /// Answers when the client asks for the heading of the menu. Returns false for any other text.
    bool SendHeading(Player* player, WorldPacket const& query);
}

#endif
