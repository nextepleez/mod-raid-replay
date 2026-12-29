/*
 * mod-raid-replay: what the client of a viewer may do, and what happens at the edge of the world.
 * Released under GNU GPL v2, same as AzerothCore.
 */

#include "ReplayViewers.h"
#include "Chat.h"
#include "Group.h"
#include "Map.h"
#include "Opcodes.h"
#include "RaidReplay.h"
#include "ReplaySimple.h"
#include "SharedDefines.h"
#include "Timer.h"
#include "WorldPacket.h"
#include "WorldSession.h"
#include <bit>

namespace RaidReplay
{
    namespace
    {
        constexpr uint32 LANDING_TIME = 1500;               // feather fall lasts at least this long
        constexpr uint32 RESCUE_INTERVAL = 3000;
        constexpr float RESCUE_DEPTH = 40.0f;               // this far below the raid there is only the void

        bool IsMovement(uint16 opcode)
        {
            switch (opcode)
            {
                case MSG_MOVE_START_FORWARD:
                case MSG_MOVE_START_BACKWARD:
                case MSG_MOVE_STOP:
                case MSG_MOVE_START_STRAFE_LEFT:
                case MSG_MOVE_START_STRAFE_RIGHT:
                case MSG_MOVE_STOP_STRAFE:
                case MSG_MOVE_JUMP:
                case MSG_MOVE_START_TURN_LEFT:
                case MSG_MOVE_START_TURN_RIGHT:
                case MSG_MOVE_STOP_TURN:
                case MSG_MOVE_START_PITCH_UP:
                case MSG_MOVE_START_PITCH_DOWN:
                case MSG_MOVE_STOP_PITCH:
                case MSG_MOVE_SET_RUN_MODE:
                case MSG_MOVE_SET_WALK_MODE:
                case MSG_MOVE_FALL_LAND:
                case MSG_MOVE_START_SWIM:
                case MSG_MOVE_STOP_SWIM:
                case MSG_MOVE_SET_FACING:
                case MSG_MOVE_SET_PITCH:
                case MSG_MOVE_HEARTBEAT:
                case MSG_MOVE_START_ASCEND:
                case MSG_MOVE_STOP_ASCEND:
                case MSG_MOVE_START_DESCEND:
                case CMSG_MOVE_FALL_RESET:
                case CMSG_MOVE_SET_FLY:
                case CMSG_MOVE_CHNG_TRANSPORT:
                    return true;
                default:
                    return false;
            }
        }

        bool IsDifficultyChange(uint16 opcode)
        {
            return opcode == MSG_SET_DUNGEON_DIFFICULTY || opcode == MSG_SET_RAID_DIFFICULTY;
        }

        /// Things of the living world that a viewer has no business with.
        bool IsForbidden(uint16 opcode)
        {
            switch (opcode)
            {
                case CMSG_CAST_SPELL:
                case CMSG_USE_ITEM:
                case CMSG_AREATRIGGER:
                case CMSG_ATTACKSWING:
                case CMSG_PET_ACTION:
                case CMSG_PET_CAST_SPELL:
                case CMSG_GAMEOBJ_USE:
                case CMSG_GAMEOBJ_REPORT_USE:
                case CMSG_LOOT:
                case CMSG_SPELLCLICK:
                case CMSG_INITIATE_TRADE:
                case CMSG_BATTLEMASTER_JOIN:
                case CMSG_BATTLEMASTER_JOIN_ARENA:
                case CMSG_LFG_JOIN:
                    return true;
                default:
                    return false;
            }
        }

        void Rescue(Player* player, Viewer& viewer)
        {
            viewer.RescuedAt = getMSTime();
            if (viewer.Watching && viewer.Walking)
                SetWalking(player, viewer, true);
            Motion const place = viewer.Show->MeetingPoint();
            player->TeleportTo(player->GetMapId(), place.X, place.Y, place.Z + 1.0f, place.O);
        }

        /// The core kills whoever is below the bottom of the map, invulnerable or not, so it must not hear about it.
        bool FellIntoVoid(Player* player, WorldPacket const& packet)
        {
            if (packet.empty() || !player->IsInWorld())
                return false;

            // Packed guid, flags, more flags, time.
            std::size_t const at = 1 + std::popcount(packet.read<uint8>(0)) + 4 + 2 + 4;
            if (packet.size() < at + 3 * sizeof(float))
                return false;
            float const x = packet.read<float>(at);
            float const y = packet.read<float>(at + 4);
            float const z = packet.read<float>(at + 8);
            return Acore::IsValidMapCoord(x, y, z) && z < player->GetMap()->GetMinHeight(x, y);
        }

        bool IsMoveAllowed(Player* player, WorldPacket const& packet)
        {
            std::lock_guard<std::recursive_mutex> guard(viewersLock);
            auto const itr = viewers.find(player->GetGUID());
            if (itr == viewers.end() || !itr->second.Entered || !FellIntoVoid(player, packet))
                return true;
            if (!player->IsBeingTeleported()
                && getMSTimeDiff(itr->second.RescuedAt, getMSTime()) >= RESCUE_INTERVAL)
                Rescue(player, itr->second);
            return false;
        }

        bool IsDifficultyChangeAllowed(Player* player)
        {
            std::lock_guard<std::recursive_mutex> guard(viewersLock);
            if (viewers.count(player->GetGUID()))
            {
                player->SendDungeonDifficulty(player->GetGroup() != nullptr);
                player->SendRaidDifficulty(player->GetGroup() != nullptr);
                ChatHandler(player->GetSession()).SendSysMessage("Спершу закрий реплей.");
                return false;
            }
            // The core refuses while members are in different raids. Viewers are back in the group right after it.
            Group const* group = player->GetGroup();
            if (group && group->IsLeader(player->GetGUID()))
                for (auto const& [guid, viewer] : viewers)
                    if (Player* member = FindViewer(guid); member && member->GetGroup() == group)
                        DetachGroup(member);
            return true;
        }

        /// Without an answer the client would wait forever and show the spell as being cast.
        void RefuseCast(Player* player, WorldPacket const& packet)
        {
            // Behind the cast counter comes the spell. Items have their bag and slot in front of it.
            std::size_t const at = packet.GetOpcode() == CMSG_USE_ITEM ? 2 : 0;
            if (packet.size() < at + 1 + 4)
                return;
            WorldPacket data(SMSG_CAST_FAILED, 1 + 4 + 1);
            data << uint8(packet.read<uint8>(at));
            data << uint32(packet.read<uint32>(at + 1));
            data << uint8(SPELL_FAILED_DONT_REPORT);
            player->SendDirectMessage(&data);
        }
    }

    void WatchFeet(Player* player, Viewer& viewer)
    {
        uint32 const now = getMSTime();
        if (viewer.Landing && getMSTimeDiff(viewer.LandingAt, now) > LANDING_TIME && !player->IsFalling())
        {
            viewer.Landing = false;
            player->SetFeatherFall(false);
        }

        if (player->GetPositionZ() > viewer.Show->LowestPlayer() - RESCUE_DEPTH
            || !viewer.Walking || player->IsBeingTeleported()
            || getMSTimeDiff(viewer.RescuedAt, now) < RESCUE_INTERVAL)
            return;

        Rescue(player, viewer);
    }

    bool IsPacketAllowed(Player* player, WorldPacket const& packet)
    {
        if (!player)
            return true;
        uint16 const opcode = packet.GetOpcode();
        if (opcode == CMSG_NPC_TEXT_QUERY)
            return !Simple::SendHeading(player, packet);
        if (!viewerCount)
            return true;
        if (IsMovement(opcode))
            return IsMoveAllowed(player, packet);
        if (IsDifficultyChange(opcode))
            return IsDifficultyChangeAllowed(player);
        if (!IsForbidden(opcode))
            return true;

        std::lock_guard<std::recursive_mutex> guard(viewersLock);
        auto const itr = viewers.find(player->GetGUID());
        if (itr == viewers.end())
            return true;
        if (!itr->second.Watching)
            return opcode != CMSG_AREATRIGGER;

        SendingGuard sending;
        if (opcode == CMSG_CAST_SPELL && packet.size() >= 1 + 4 && packet.read<uint32>(1) == AIM_SPELL)
            TakeAim(player, itr->second, packet);
        if (opcode == CMSG_CAST_SPELL || opcode == CMSG_USE_ITEM)
            RefuseCast(player, packet);
        else if (opcode == CMSG_ATTACKSWING)
            player->SendMeleeAttackStop();
        return false;
    }
}
