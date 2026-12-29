/*
 * mod-raid-replay: recording format and replay state.
 * Released under GNU GPL v2, same as AzerothCore.
 *
 * This file does not depend on the game library, so it can be tested on its own.
 */

#ifndef MOD_RAID_REPLAY_DATA_H
#define MOD_RAID_REPLAY_DATA_H

#include <array>
#include <cstdint>
#include <cstring>
#include <map>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace RaidReplay
{
    class Writer
    {
    public:
        template <class T>
        void Put(T value)
        {
            static_assert(std::is_arithmetic_v<T>);
            std::size_t const at = _data.size();
            _data.resize(at + sizeof(T));
            std::memcpy(_data.data() + at, &value, sizeof(T));
        }

        void PutBytes(uint8_t const* data, std::size_t size) { _data.insert(_data.end(), data, data + size); }
        void PutString(std::string const& value);

        std::vector<uint8_t> const& Data() const { return _data; }
        std::vector<uint8_t> Take() { return std::move(_data); }

    private:
        std::vector<uint8_t> _data;
    };

    /// Bounds-checked reader. Throws std::out_of_range on truncated data.
    class Reader
    {
    public:
        Reader(uint8_t const* data, std::size_t size) : _data(data), _size(size) { }

        template <class T>
        T Get()
        {
            static_assert(std::is_arithmetic_v<T>);
            Need(sizeof(T));
            T value;
            std::memcpy(&value, _data + _pos, sizeof(T));
            _pos += sizeof(T);
            return value;
        }

        uint64_t GetPackedGuid();
        std::string GetString();
        uint8_t const* Take(std::size_t size);

        std::size_t Pos() const { return _pos; }
        std::size_t Left() const { return _size - _pos; }

    private:
        void Need(std::size_t size) const
        {
            if (size > _size - _pos)
                throw std::out_of_range("raid replay: truncated data");
        }

        uint8_t const* _data;
        std::size_t _size;
        std::size_t _pos = 0;
    };

    enum class EventType : uint8_t
    {
        Name    = 1,
        Create  = 2,
        Values  = 3,
        Move    = 4,
        Speed   = 5,
        Remove  = 6,
        Auras   = 7,
        Packet  = 8
    };

    enum class MoveKind : uint8_t
    {
        Silent   = 0,                                       ///< state only, the client gets a spline
        Normal   = 1,
        Teleport = 2
    };

    using FieldValues = std::vector<std::pair<uint16_t, uint32_t>>;

    struct NameInfo
    {
        std::string Name;
        uint8_t Race = 0;
        uint8_t Gender = 0;
        uint8_t Class = 0;

        bool operator==(NameInfo const&) const = default;
    };

    struct Motion
    {
        float X = 0.f;
        float Y = 0.f;
        float Z = 0.f;
        float O = 0.f;
        uint32_t Flags = 0;
        uint16_t Flags2 = 0;
        float Pitch = 0.f;
        uint32_t FallTime = 0;
        std::array<float, 4> Jump{};                        ///< zspeed, sin, cos, xyspeed

        void Write(Writer& out) const;
        static Motion Read(Reader& in);
        bool operator==(Motion const&) const = default;
    };

    struct AuraInfo
    {
        uint32_t SpellId = 0;                               ///< 0 removes the slot
        uint8_t Flags = 0;
        uint8_t Level = 0;
        uint8_t Stack = 0;
        uint64_t Caster = 0;
        uint32_t MaxDuration = 0;
        uint32_t Duration = 0;
        uint32_t AppliedAt = 0;                             ///< replay time, not stored in the file
    };

    /// A client packet cut into pieces, so that guids can be replaced during playback.
    struct PacketPart
    {
        enum Kind : uint8_t { Bytes = 0, PackedGuid = 1, RawGuid = 2, ServerTime = 3, SplineId = 4 };

        Kind Type = Bytes;
        uint64_t Guid = 0;
        std::vector<uint8_t> Data;
    };

    struct PacketTemplate
    {
        uint16_t Opcode = 0;
        std::vector<PacketPart> Parts;

        uint64_t FirstGuid() const;
    };

    struct ObjectState
    {
        uint8_t TypeId = 0;
        uint8_t GoType = 0;
        bool Drifting = false;                              ///< after a jump in time, until the next real spline
        Motion Pos;
        std::array<float, 9> Speeds{};
        int64_t Rotation = 0;
        std::vector<uint32_t> Fields;
        std::map<uint8_t, AuraInfo> Auras;

        bool IsUnit() const { return TypeId == 3 || TypeId == 4; }
    };

    struct Event
    {
        uint32_t Time = 0;
        EventType Type = EventType::Name;
        uint64_t Guid = 0;
        NameInfo Name;
        ObjectState Created;
        FieldValues Values;
        MoveKind Kind = MoveKind::Silent;
        Motion Pos;
        float RunSpeed = 0.f;
        bool FullAuras = false;
        std::vector<std::pair<uint8_t, AuraInfo>> Auras;
        PacketTemplate Packet;
    };

    struct Header
    {
        uint32_t Id = 0;                                    ///< taken from the file name
        uint32_t MapId = 0;
        uint8_t Difficulty = 0;
        uint8_t Result = 0;                                 ///< see ReplayResult
        uint32_t BossId = 0;
        uint32_t Duration = 0;
        uint64_t StartedAt = 0;
        uint16_t Players = 0;
        float X = 0.f;
        float Y = 0.f;
        float Z = 0.f;
        float O = 0.f;
        std::string BossName;

        // Known since file version 2.
        uint32_t Leader = 0;                                ///< account of the raid leader, 0 if unknown
        std::vector<uint32_t> Accounts;                     ///< accounts of everyone who was in the fight
        std::vector<uint64_t> Guests;                       ///< characters who were given access later
        uint32_t Author = 0;                                ///< account that recorded by hand, since file version 4
        std::vector<uint32_t> Hidden;                       ///< accounts that deleted it for themselves, kept in a file of its own
        uint64_t Size = 0;                                  ///< of the file in bytes, not stored
        bool IsOldFormat = false;                           ///< has no accounts, look at the names inside
    };

    enum ReplayResult : uint8_t
    {
        RESULT_UNKNOWN = 0,
        RESULT_KILL    = 1,
        RESULT_WIPE    = 2,
        RESULT_MANUAL  = 3
    };

    /// Appends encoded events. All writes must come in time order.
    class EventLog
    {
    public:
        void AddName(uint32_t time, uint64_t guid, NameInfo const& name);
        void AddCreate(uint32_t time, uint64_t guid, ObjectState const& object);
        void AddValues(uint32_t time, uint64_t guid, FieldValues const& values);
        void AddMove(uint32_t time, uint64_t guid, MoveKind kind, Motion const& motion);
        void AddSpeed(uint32_t time, uint64_t guid, float runSpeed);
        void AddRemove(uint32_t time, uint64_t guid);
        void AddAuras(uint32_t time, uint64_t guid, bool full, std::vector<std::pair<uint8_t, AuraInfo>> const& auras);
        void AddPacket(uint32_t time, PacketTemplate const& packet);

        std::vector<uint8_t> const& Data() const { return _out.Data(); }
        std::vector<uint8_t> Take() { return _out.Take(); }

    private:
        void Add(uint32_t time, EventType type, Writer const& body);

        Writer _out;
    };

    struct Recording;

    /// Everything that exists at one moment of the fight.
    struct WorldState
    {
        std::unordered_map<uint64_t, ObjectState> Objects;
        std::unordered_map<uint64_t, NameInfo> Names;

        void Apply(Event const& event);
        /// Replays the log silently up to and including the given time. Returns the offset of the next event.
        std::size_t Rebuild(Recording const& recording, uint32_t time);
    };

    struct Keyframe
    {
        uint32_t Time = 0;                                  ///< everything up to and including this moment is applied
        std::size_t Offset = 0;                             ///< first event after it
        WorldState World;
    };

    struct Moment
    {
        enum Type : char { Death = 'd', BossDeath = 'k', Cast = 'c' };

        uint32_t Time = 0;
        Type Kind = Death;
        uint32_t Value = 0;                                 ///< place in the roster from 1, or the spell
    };

    /// What one player did, and what was done to them.
    struct LogLine
    {
        enum Type : char
        {
            Cast = 'c',                                     ///< neither damage nor healing followed
            Damage = 'd',
            Healing = 'l',
            Hurt = 'r',
            Healed = 'h',                                   ///< by somebody else
            Died = 'x'
        };

        uint32_t Time = 0;
        Type Kind = Cast;
        uint32_t SpellId = 0;                               ///< 0 is a blow with a weapon
        uint32_t Other = 0;                                 ///< who healed: place in the roster from 1
        uint32_t Amount = 0;
    };

    struct Recording
    {
        Header Info;
        std::vector<uint8_t> Events;
        /// Everyone who was in the fight at any moment. Filled by LoadRecording.
        std::vector<std::pair<uint64_t, NameInfo>> Roster;

        /// Snapshots every few seconds, so that jumping in time stays cheap. Filled by LoadRecording.
        std::vector<Keyframe> Keyframes;

        /// These two are filled by FindMoments, because only the core knows who is a boss.
        std::vector<Moment> Moments;
        std::vector<std::vector<LogLine>> Logs;             ///< one for everyone in the roster, in the same order

        /// Decodes the event at offset and moves offset to the next one. Returns false at the end.
        bool Next(std::size_t& offset, Event& event) const;
        /// Time of the event at offset, or UINT32_MAX at the end.
        uint32_t PeekTime(std::size_t offset) const;
    };

    /// Always writes the newest format, with the events compressed.
    bool SaveRecording(std::string const& path, Header const& header, std::vector<uint8_t> const& events);
    /// Keeps the events and replaces everything else. Old files become new ones.
    bool RewriteHeader(std::string const& path, Header const& header);
    bool LoadHeader(std::string const& path, Header& header);
    bool LoadRecording(std::string const& path, Recording& recording);

    /// Guids of people who watch together, and of the marks they set. The mapper leaves them as they are.
    constexpr uint64_t GUEST_GUIDS = 0x7E000000u;
    constexpr uint64_t MARK_GUIDS = 0xD00000u;
    constexpr uint64_t GuestGuid(uint32_t counter) { return GUEST_GUIDS | (counter & 0xFFFFFFu); }
    constexpr uint64_t MarkGuid(uint32_t entry, uint32_t index)
    {
        return 0xF110000000000000ULL | (uint64_t(entry) << 24) | (MARK_GUIDS + index);
    }

    /// Gives every recorded object a guid that cannot clash with a live one.
    class GuidMapper
    {
    public:
        uint64_t Map(uint64_t guid);

    private:
        std::unordered_map<uint64_t, uint64_t> _known;
    };

    /// Fields that hold the low half of a guid, by object type.
    bool IsGuidField(uint8_t typeId, uint16_t index);

    /// Splits a server packet into parts. Returns false if the opcode is not recorded or the packet is malformed.
    bool ParsePacket(uint16_t opcode, uint8_t const* data, std::size_t size, PacketTemplate& out);
    /// Shortens or stretches cast times and creature movement to match the playback speed.
    void ScaleDurations(PacketTemplate& packet, float rate);
    /// What a packet says about someone using an ability.
    struct CastInfo
    {
        enum Kind : char { None = 0, Start = 's', Done = 'g', Failed = 'f', Channel = 'c', ChannelEnd = 'e' };

        Kind Type = None;
        uint64_t Caster = 0;
        uint32_t SpellId = 0;
        uint32_t Time = 0;                                  ///< cast or channel time in milliseconds
    };

    /// Casts triggered by other spells and effects are reported as None, since nobody pressed a button for them.
    CastInfo ReadCast(PacketTemplate const& packet);

    /// One hit or one heal.
    struct Effect
    {
        uint64_t Source = 0;
        uint64_t Target = 0;
        uint32_t SpellId = 0;
        uint32_t Amount = 0;                                ///< healing without the part that was not needed
        bool Heals = false;
        bool Periodic = false;
    };

    /// Reads SMSG_SPELLNONMELEEDAMAGELOG, SMSG_SPELLHEALLOG, SMSG_PERIODICAURALOG and SMSG_ATTACKERSTATEUPDATE.
    /// Source and Target stay empty if there was neither damage nor healing.
    Effect ReadEffect(PacketTemplate const& packet);

    /// Decodes SMSG_AURA_UPDATE and SMSG_AURA_UPDATE_ALL.
    bool ParseAuras(uint8_t const* data, std::size_t size, uint64_t& target,
        std::vector<std::pair<uint8_t, AuraInfo>>& auras);
}

#endif
