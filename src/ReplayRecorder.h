/*
 * mod-raid-replay: records what happens around a raid.
 * Released under GNU GPL v2, same as AzerothCore.
 */

#ifndef MOD_RAID_REPLAY_RECORDER_H
#define MOD_RAID_REPLAY_RECORDER_H

#include "ObjectGuid.h"
#include "ReplayData.h"
#include <mutex>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <vector>

class DynamicObject;
class GameObject;
class Map;
class Player;
class Unit;
class WorldObject;
class WorldPacket;
class WorldSession;

namespace RaidReplay
{
    Motion CaptureMotion(Player const* player);
    /// How other viewers see someone who watches with them: half transparent and untouchable.
    ObjectState CaptureGuest(Player const* player);

    /// One recording in progress. Sampled on the map thread, fed with packets from any thread.
    class Recorder
    {
    public:
        Recorder(Map* map, uint32 bossId, bool manual);

        void OnPacket(WorldSession const* session, WorldPacket const& packet);
        /// Must be called at the end of every map update.
        void Sample(Map* map);

        void RequestStop(ReplayResult result, uint32 delay);
        bool IsFinished() const;
        /// The fight is over, only the few seconds after it are still being recorded.
        bool IsStopping() const { return _stopAt.has_value(); }
        bool IsManual() const { return _manual; }
        void SetAuthor(uint32 account) { _header.Author = account; }
        bool IsAbandoned() const { return _abandoned; }
        std::unordered_set<uint64> const& Players() const { return _players; }
        uint32 BossId() const { return _header.BossId; }
        uint32 Elapsed() const;

        /// Completes the header. Call once, after the last sample.
        Header const& Finish();
        std::vector<uint8> TakeEvents() { return _log.Take(); }

    private:
        struct Tracked
        {
            ObjectState State;
            uint32 MovedAt = 0;
            uint32 SeenAt = 0;
        };

        struct Pending
        {
            uint32 Time = 0;
            bool IsAura = false;
            bool FullAuras = false;
            uint64 Target = 0;
            std::vector<std::pair<uint8, AuraInfo>> Auras;
            PacketTemplate Packet;
        };

        friend struct SampleVisitor;

        bool IsInRange(WorldObject const* object, bool tracked) const;
        void SampleUnit(Unit* unit);
        void SampleGameObject(GameObject* go);
        void SampleDynamicObject(DynamicObject* object);
        bool Track(uint64 guid, ObjectState&& state);
        void CompareFields(uint64 guid, Tracked& tracked, std::vector<uint32> const& fields);
        void NoteBoss(Unit* unit);
        void NoteLeader();

        bool const _manual;
        uint32 const _startedAt;
        Header _header;
        EventLog _log;
        std::unordered_map<uint64, Tracked> _tracked;
        std::unordered_map<uint64, NameInfo> _names;
        std::unordered_set<uint64> _players;
        std::unordered_set<uint32> _accounts;
        ObjectGuid _leader;

        // Valid only while a sample is taken.
        std::vector<Player*> _anchors;
        uint32 _now = 0;
        uint32 _createTime = 0;
        uint32 _sampleId = 0;
        uint32 _phaseMask = 1;
        std::vector<std::pair<uint64, FieldValues>> _changedValues;
        struct ChangedMove { uint64 Guid; MoveKind Kind; Motion Pos; };
        std::vector<ChangedMove> _changedMoves;

        uint32 _bossHealth = 0;
        bool _bossIsReal = false;
        bool _abandoned = false;
        std::optional<uint32> _stopAt;

        std::mutex _pendingLock;
        std::vector<Pending> _pending;
        std::unordered_set<std::size_t> _seenPackets;
        ObjectGuid _chatListener;
    };
}

#endif
