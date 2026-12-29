/*
 * mod-raid-replay: shows a recording to one viewer.
 * Released under GNU GPL v2, same as AzerothCore.
 */

#ifndef MOD_RAID_REPLAY_PLAYBACK_H
#define MOD_RAID_REPLAY_PLAYBACK_H

#include "Define.h"
#include "ReplayData.h"
#include <memory>
#include <string>
#include <unordered_map>

class ByteBuffer;
class Player;
class UpdateData;

namespace RaidReplay
{
    /// Leaves out creatures, passive effects and the automatic shot.
    bool IsButtonPress(CastInfo const& cast);

    class Playback
    {
    public:
        explicit Playback(std::shared_ptr<Recording const> recording) : _recording(std::move(recording)) { }

        /// Starts from the beginning, or from where the host is at the moment.
        void Start(Player* viewer, Playback const* host);
        void Update(Player* viewer);
        void Stop(Player* viewer);

        /// Jumps to another moment at once.
        void Seek(Player* viewer, uint32 time);
        void SetPaused(Player* viewer, bool paused);
        void SetRate(Player* viewer, float rate);
        /// An empty name returns the camera to the viewer. Returns the full name that was matched, if any.
        std::string Follow(Player* viewer, std::string const& name);

        Header const& Info() const { return _recording->Info; }
        std::vector<Moment> const& Moments() const { return _recording->Moments; }
        std::vector<std::vector<LogLine>> const& Logs() const { return _recording->Logs; }
        uint32 Position() const { return _position; }
        bool IsPaused() const { return _paused; }
        bool IsAtEnd() const { return _position >= _recording->Info.Duration; }
        uint32 RatePercent() const { return static_cast<uint32>(_rate * 100.0f + 0.5f); }
        std::vector<std::pair<uint64, NameInfo>> const& Roster() const { return _recording->Roster; }
        /// 0 is dead, -1 is not around right now.
        int32 HealthPercent(uint64 guid) const;
        /// Casts since the last call. Sets reset if the time has jumped and older casts no longer apply.
        std::vector<CastInfo> TakeCasts(bool& reset);
        /// Where the raid is now: its lowest member, and a place next to someone alive.
        float LowestPlayer() const;
        Motion MeetingPoint() const;
        /// Position in the roster starting from 1, or 0 when the camera is free.
        uint32 FollowedIndex() const;

        /// People and marks that are not part of the recording. Their guids come from GuestGuid and MarkGuid.
        void ShowGuest(Player* viewer, uint64 guid, NameInfo const& name, ObjectState guest);
        void MoveGuest(Player* viewer, uint64 guid, Motion const& to);
        void ShowMark(Player* viewer, uint64 guid, uint32 entry, uint32 displayId, float scale, Motion const& place);
        void HideGuest(Player* viewer, uint64 guid);

    private:
        struct Guest
        {
            Motion Pos;
            uint32 SentAt = 0;
        };

        struct Drift
        {
            Motion Pos;
            uint32 SentAt = 0;
        };

        void ChangeWorld(Player* viewer, WorldState&& next);
        void FreezeEveryone(Player* viewer);
        /// Units that have just been created dead must not be frozen: they would never get to lie down.
        void FreezePoses(Player* viewer, bool withDead);
        void SendFreeze(Player* viewer, uint64 guid, ObjectState const& object, bool frozen);
        void ReleaseEveryone(Player* viewer);
        void ShowWorld(Player* viewer);
        void HideWorld(Player* viewer);
        void Play(Player* viewer, Event& event, UpdateData& updates);
        void Flush(Player* viewer, UpdateData& updates);
        void Vanish(Player* viewer, uint64 guid);

        void SendName(Player* viewer, uint64 guid, NameInfo const& name);
        void AddCreateBlock(UpdateData& updates, uint64 guid, ObjectState const& object);
        void AddValuesBlock(UpdateData& updates, uint64 guid, ObjectState const& object, FieldValues const& values);
        void SendAuras(Player* viewer, uint64 guid, bool full,
            std::vector<std::pair<uint8, AuraInfo>> const& auras);
        void SendAllAuras(Player* viewer, uint64 guid, ObjectState const& object);
        void SendRunSpeed(Player* viewer, uint64 guid, float speed);
        void SendMotion(Player* viewer, uint16 opcode, uint64 guid, Motion const& motion, bool frozen);
        void SendSlide(Player* viewer, uint64 guid, Motion const& from, Motion const& to, uint32 duration,
            uint32 flags, bool turn);
        void SendMove(Player* viewer, uint64 guid, Motion const& before, Event const& event);
        void SendDrift(Player* viewer, uint64 guid, Motion const& before, Motion const& after);
        void SendPacket(Player* viewer, PacketTemplate const& packet);
        void WriteMotion(ByteBuffer& out, Motion const& motion, bool frozen) const;
        uint32 FieldForClient(uint8 typeId, std::vector<uint32> const& fields, uint16 index);

        std::shared_ptr<Recording const> _recording;
        WorldState _world;
        GuidMapper _guids;
        std::unordered_map<uint64, Drift> _drifts;
        std::unordered_map<uint64, Guest> _guests;
        std::vector<CastInfo> _casts;
        bool _castsReset = false;
        std::size_t _offset = 0;
        uint32 _position = 0;
        uint32 _lastTick = 0;
        uint32 _splineId = 0;
        uint64 _followed = 0;
        float _rate = 1.0f;
        float _leftover = 0.0f;
        bool _cameraPending = false;
        bool _paused = false;
    };
}

#endif
