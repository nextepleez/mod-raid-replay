/*
 * mod-raid-replay: recording format and replay state.
 * Released under GNU GPL v2, same as AzerothCore.
 */

#include "ReplayData.h"
#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <tuple>
#include <zlib.h>

namespace RaidReplay
{
    namespace
    {
        constexpr uint32_t FILE_MAGIC = 0x50525252;         // "RRRP"
        constexpr uint16_t OLD_FILE_VERSION = 1;            // not compressed, no accounts
        constexpr uint16_t NO_GUESTS_VERSION = 2;
        constexpr uint16_t NO_AUTHOR_VERSION = 3;
        constexpr uint16_t FILE_VERSION = 4;
        constexpr std::size_t MAX_EVENTS = std::size_t(1) << 30;
        constexpr std::size_t MAX_ACCOUNTS = 1000;
        constexpr std::size_t HEADER_LIMIT = 80000;
        constexpr std::size_t EVENT_HEADER_SIZE = 4 + 1 + 4;
        constexpr uint32_t KEYFRAME_INTERVAL = 10000;
        constexpr std::size_t MAX_FIELDS = 2048;

        void WriteAura(Writer& out, uint8_t slot, AuraInfo const& aura)
        {
            out.Put(slot);
            out.Put(aura.SpellId);
            if (!aura.SpellId)
                return;

            out.Put(aura.Flags);
            out.Put(aura.Level);
            out.Put(aura.Stack);
            out.Put(aura.Caster);
            out.Put(aura.MaxDuration);
            out.Put(aura.Duration);
        }

        AuraInfo ReadAura(Reader& in)
        {
            AuraInfo aura;
            aura.SpellId = in.Get<uint32_t>();
            if (!aura.SpellId)
                return aura;

            aura.Flags = in.Get<uint8_t>();
            aura.Level = in.Get<uint8_t>();
            aura.Stack = in.Get<uint8_t>();
            aura.Caster = in.Get<uint64_t>();
            aura.MaxDuration = in.Get<uint32_t>();
            aura.Duration = in.Get<uint32_t>();
            return aura;
        }

        void WriteValues(Writer& out, FieldValues const& values)
        {
            out.Put(static_cast<uint16_t>(values.size()));
            for (auto const& [index, value] : values)
            {
                out.Put(index);
                out.Put(value);
            }
        }

        FieldValues ReadValues(Reader& in)
        {
            FieldValues values(in.Get<uint16_t>());
            for (auto& [index, value] : values)
            {
                index = in.Get<uint16_t>();
                value = in.Get<uint32_t>();
            }
            return values;
        }

        Header ReadHeader(Reader& in)
        {
            if (in.Get<uint32_t>() != FILE_MAGIC)
                throw std::out_of_range("raid replay: unknown file format");
            uint16_t const version = in.Get<uint16_t>();
            if (version < OLD_FILE_VERSION || version > FILE_VERSION)
                throw std::out_of_range("raid replay: unknown file format");

            Header header;
            header.IsOldFormat = version == OLD_FILE_VERSION;
            if (!header.IsOldFormat)
                in.Get<uint8_t>();                          // once a protection from deletion
            header.MapId = in.Get<uint32_t>();
            header.Difficulty = in.Get<uint8_t>();
            header.Result = in.Get<uint8_t>();
            header.BossId = in.Get<uint32_t>();
            header.Duration = in.Get<uint32_t>();
            header.StartedAt = in.Get<uint64_t>();
            header.Players = in.Get<uint16_t>();
            header.X = in.Get<float>();
            header.Y = in.Get<float>();
            header.Z = in.Get<float>();
            header.O = in.Get<float>();
            header.BossName = in.GetString();
            if (header.IsOldFormat)
                return header;

            header.Leader = in.Get<uint32_t>();
            uint16_t const accounts = in.Get<uint16_t>();
            for (uint16_t i = 0; i < accounts; ++i)
                header.Accounts.push_back(in.Get<uint32_t>());
            if (version == NO_GUESTS_VERSION)
                return header;

            uint16_t const guests = in.Get<uint16_t>();
            for (uint16_t i = 0; i < guests; ++i)
                header.Guests.push_back(in.Get<uint64_t>());
            if (version > NO_AUTHOR_VERSION)
                header.Author = in.Get<uint32_t>();
            return header;
        }

        Writer WriteHeader(Header const& header)
        {
            Writer out;
            out.Put(FILE_MAGIC);
            out.Put(FILE_VERSION);
            out.Put(static_cast<uint8_t>(0));
            out.Put(header.MapId);
            out.Put(header.Difficulty);
            out.Put(header.Result);
            out.Put(header.BossId);
            out.Put(header.Duration);
            out.Put(header.StartedAt);
            out.Put(header.Players);
            out.Put(header.X);
            out.Put(header.Y);
            out.Put(header.Z);
            out.Put(header.O);
            out.PutString(header.BossName);
            out.Put(header.Leader);
            uint16_t const accounts = static_cast<uint16_t>(std::min(header.Accounts.size(), MAX_ACCOUNTS));
            out.Put(accounts);
            for (uint16_t i = 0; i < accounts; ++i)
                out.Put(header.Accounts[i]);
            uint16_t const guests = static_cast<uint16_t>(std::min(header.Guests.size(), MAX_ACCOUNTS));
            out.Put(guests);
            for (uint16_t i = 0; i < guests; ++i)
                out.Put(header.Guests[i]);
            out.Put(header.Author);
            return out;
        }

        bool WriteFile(std::string const& path, Writer const& header, uint8_t const* body, std::size_t size)
        {
            // Write to a temporary name first, so a crash never leaves half a recording in the list.
            std::string const temporary = path + ".tmp";
            {
                std::ofstream file(temporary, std::ios::binary | std::ios::trunc);
                file.write(reinterpret_cast<char const*>(header.Data().data()),
                    static_cast<std::streamsize>(header.Data().size()));
                file.write(reinterpret_cast<char const*>(body), static_cast<std::streamsize>(size));
                file.close();
                if (!file)
                {
                    std::remove(temporary.c_str());
                    return false;
                }
            }
            // Unlike rename from the C library, this one replaces an existing file on Windows too.
            std::error_code error;
            std::filesystem::rename(temporary, path, error);
            return !error;
        }

        bool Compress(std::vector<uint8_t> const& data, std::vector<uint8_t>& out)
        {
            uLongf size = compressBound(static_cast<uLong>(data.size()));
            out.resize(size);
            if (compress2(out.data(), &size, data.data(), static_cast<uLong>(data.size()), Z_DEFAULT_COMPRESSION) != Z_OK)
                return false;
            out.resize(size);
            return true;
        }

        /// Reads the events that follow the header.
        std::vector<uint8_t> ReadEvents(Reader& in, bool compressed)
        {
            if (!compressed)
            {
                std::size_t const size = in.Left();
                uint8_t const* bytes = in.Take(size);
                return { bytes, bytes + size };
            }

            uint64_t const expected = in.Get<uint64_t>();
            if (expected > MAX_EVENTS)
                throw std::out_of_range("raid replay: too large");

            std::vector<uint8_t> events(static_cast<std::size_t>(expected));
            uLongf size = static_cast<uLongf>(events.size());
            uLong const packed = static_cast<uLong>(in.Left());
            uint8_t dummy = 0;
            int const result = uncompress(events.empty() ? &dummy : events.data(), &size, in.Take(packed), packed);
            if (result != Z_OK && !(events.empty() && result == Z_BUF_ERROR))
                throw std::out_of_range("raid replay: damaged data");
            if (size != events.size())
                throw std::out_of_range("raid replay: truncated data");
            return events;
        }

        bool ReadFile(std::string const& path, std::size_t limit, std::vector<uint8_t>& data)
        {
            std::ifstream file(path, std::ios::binary | std::ios::ate);
            if (!file)
                return false;

            std::size_t size = static_cast<std::size_t>(file.tellg());
            if (size > limit)
                size = limit;

            data.resize(size);
            file.seekg(0);
            file.read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(size));
            return static_cast<bool>(file);
        }
    }

    void Writer::PutString(std::string const& value)
    {
        uint16_t const size = static_cast<uint16_t>(value.size() > 0xFFFF ? 0xFFFF : value.size());
        Put(size);
        PutBytes(reinterpret_cast<uint8_t const*>(value.data()), size);
    }

    uint64_t Reader::GetPackedGuid()
    {
        uint8_t const mask = Get<uint8_t>();
        uint64_t guid = 0;
        for (int i = 0; i < 8; ++i)
            if (mask & (1 << i))
                guid |= static_cast<uint64_t>(Get<uint8_t>()) << (i * 8);
        return guid;
    }

    std::string Reader::GetString()
    {
        uint16_t const size = Get<uint16_t>();
        return std::string(reinterpret_cast<char const*>(Take(size)), size);
    }

    uint8_t const* Reader::Take(std::size_t size)
    {
        Need(size);
        uint8_t const* at = _data + _pos;
        _pos += size;
        return at;
    }

    void Motion::Write(Writer& out) const
    {
        out.Put(X);
        out.Put(Y);
        out.Put(Z);
        out.Put(O);
        out.Put(Flags);
        out.Put(Flags2);
        out.Put(Pitch);
        out.Put(FallTime);
        for (float value : Jump)
            out.Put(value);
    }

    Motion Motion::Read(Reader& in)
    {
        Motion motion;
        motion.X = in.Get<float>();
        motion.Y = in.Get<float>();
        motion.Z = in.Get<float>();
        motion.O = in.Get<float>();
        motion.Flags = in.Get<uint32_t>();
        motion.Flags2 = in.Get<uint16_t>();
        motion.Pitch = in.Get<float>();
        motion.FallTime = in.Get<uint32_t>();
        for (float& value : motion.Jump)
            value = in.Get<float>();
        return motion;
    }

    uint64_t PacketTemplate::FirstGuid() const
    {
        for (PacketPart const& part : Parts)
            if (part.Type == PacketPart::PackedGuid || part.Type == PacketPart::RawGuid)
                return part.Guid;
        return 0;
    }

    void EventLog::Add(uint32_t time, EventType type, Writer const& body)
    {
        _out.Put(time);
        _out.Put(static_cast<uint8_t>(type));
        _out.Put(static_cast<uint32_t>(body.Data().size()));
        _out.PutBytes(body.Data().data(), body.Data().size());
    }

    void EventLog::AddName(uint32_t time, uint64_t guid, NameInfo const& name)
    {
        Writer body;
        body.Put(guid);
        body.PutString(name.Name);
        body.Put(name.Race);
        body.Put(name.Gender);
        body.Put(name.Class);
        Add(time, EventType::Name, body);
    }

    void EventLog::AddCreate(uint32_t time, uint64_t guid, ObjectState const& object)
    {
        Writer body;
        body.Put(guid);
        body.Put(object.TypeId);
        body.Put(object.GoType);
        object.Pos.Write(body);
        for (float speed : object.Speeds)
            body.Put(speed);
        body.Put(object.Rotation);
        body.Put(static_cast<uint16_t>(object.Fields.size()));

        FieldValues values;
        for (std::size_t i = 0; i < object.Fields.size(); ++i)
            if (object.Fields[i])
                values.emplace_back(static_cast<uint16_t>(i), object.Fields[i]);
        WriteValues(body, values);
        Add(time, EventType::Create, body);
    }

    void EventLog::AddValues(uint32_t time, uint64_t guid, FieldValues const& values)
    {
        Writer body;
        body.Put(guid);
        WriteValues(body, values);
        Add(time, EventType::Values, body);
    }

    void EventLog::AddMove(uint32_t time, uint64_t guid, MoveKind kind, Motion const& motion)
    {
        Writer body;
        body.Put(guid);
        body.Put(static_cast<uint8_t>(kind));
        motion.Write(body);
        Add(time, EventType::Move, body);
    }

    void EventLog::AddSpeed(uint32_t time, uint64_t guid, float runSpeed)
    {
        Writer body;
        body.Put(guid);
        body.Put(runSpeed);
        Add(time, EventType::Speed, body);
    }

    void EventLog::AddRemove(uint32_t time, uint64_t guid)
    {
        Writer body;
        body.Put(guid);
        Add(time, EventType::Remove, body);
    }

    void EventLog::AddAuras(uint32_t time, uint64_t guid, bool full,
        std::vector<std::pair<uint8_t, AuraInfo>> const& auras)
    {
        Writer body;
        body.Put(guid);
        body.Put(static_cast<uint8_t>(full));
        body.Put(static_cast<uint16_t>(auras.size()));
        for (auto const& [slot, aura] : auras)
            WriteAura(body, slot, aura);
        Add(time, EventType::Auras, body);
    }

    void EventLog::AddPacket(uint32_t time, PacketTemplate const& packet)
    {
        Writer body;
        body.Put(packet.Opcode);
        body.Put(static_cast<uint16_t>(packet.Parts.size()));
        for (PacketPart const& part : packet.Parts)
        {
            body.Put(static_cast<uint8_t>(part.Type));
            if (part.Type == PacketPart::Bytes)
            {
                body.Put(static_cast<uint32_t>(part.Data.size()));
                body.PutBytes(part.Data.data(), part.Data.size());
            }
            else if (part.Type == PacketPart::PackedGuid || part.Type == PacketPart::RawGuid)
                body.Put(part.Guid);
        }
        Add(time, EventType::Packet, body);
    }

    uint32_t Recording::PeekTime(std::size_t offset) const
    {
        if (offset >= Events.size() || Events.size() - offset < EVENT_HEADER_SIZE)
            return std::numeric_limits<uint32_t>::max();

        return Reader(Events.data() + offset, Events.size() - offset).Get<uint32_t>();
    }

    bool Recording::Next(std::size_t& offset, Event& event) const
    {
        if (offset >= Events.size())
            return false;

        Reader outer(Events.data() + offset, Events.size() - offset);
        event = Event();
        event.Time = outer.Get<uint32_t>();
        event.Type = static_cast<EventType>(outer.Get<uint8_t>());
        uint32_t const size = outer.Get<uint32_t>();
        Reader in(outer.Take(size), size);
        offset += outer.Pos();

        if (event.Type != EventType::Packet)
            event.Guid = in.Get<uint64_t>();

        switch (event.Type)
        {
            case EventType::Name:
                event.Name.Name = in.GetString();
                event.Name.Race = in.Get<uint8_t>();
                event.Name.Gender = in.Get<uint8_t>();
                event.Name.Class = in.Get<uint8_t>();
                break;
            case EventType::Create:
            {
                ObjectState& object = event.Created;
                object.TypeId = in.Get<uint8_t>();
                object.GoType = in.Get<uint8_t>();
                object.Pos = Motion::Read(in);
                for (float& speed : object.Speeds)
                    speed = in.Get<float>();
                object.Rotation = in.Get<int64_t>();
                uint16_t const count = in.Get<uint16_t>();
                if (count > MAX_FIELDS)
                    throw std::out_of_range("raid replay: bad field count");
                object.Fields.assign(count, 0);
                for (auto const& [index, value] : ReadValues(in))
                    object.Fields.at(index) = value;
                break;
            }
            case EventType::Values:
                event.Values = ReadValues(in);
                break;
            case EventType::Move:
                event.Kind = static_cast<MoveKind>(in.Get<uint8_t>());
                event.Pos = Motion::Read(in);
                break;
            case EventType::Speed:
                event.RunSpeed = in.Get<float>();
                break;
            case EventType::Remove:
                break;
            case EventType::Auras:
            {
                event.FullAuras = in.Get<uint8_t>() != 0;
                uint16_t const count = in.Get<uint16_t>();
                for (uint16_t i = 0; i < count; ++i)
                {
                    uint8_t const slot = in.Get<uint8_t>();
                    event.Auras.emplace_back(slot, ReadAura(in));
                }
                break;
            }
            case EventType::Packet:
            {
                event.Packet.Opcode = in.Get<uint16_t>();
                uint16_t const count = in.Get<uint16_t>();
                for (uint16_t i = 0; i < count; ++i)
                {
                    PacketPart part;
                    part.Type = static_cast<PacketPart::Kind>(in.Get<uint8_t>());
                    if (part.Type == PacketPart::Bytes)
                    {
                        uint32_t const length = in.Get<uint32_t>();
                        uint8_t const* bytes = in.Take(length);
                        part.Data.assign(bytes, bytes + length);
                    }
                    else if (part.Type == PacketPart::PackedGuid || part.Type == PacketPart::RawGuid)
                        part.Guid = in.Get<uint64_t>();
                    event.Packet.Parts.push_back(std::move(part));
                }
                event.Guid = event.Packet.FirstGuid();
                break;
            }
            default:
                throw std::out_of_range("raid replay: unknown event");
        }

        return true;
    }

    bool SaveRecording(std::string const& path, Header const& header, std::vector<uint8_t> const& events)
    {
        std::vector<uint8_t> packed;
        if (events.size() > MAX_EVENTS || !Compress(events, packed))
            return false;

        Writer out = WriteHeader(header);
        out.Put(static_cast<uint64_t>(events.size()));
        return WriteFile(path, out, packed.data(), packed.size());
    }

    bool RewriteHeader(std::string const& path, Header const& header)
    {
        std::vector<uint8_t> data;
        if (!ReadFile(path, std::numeric_limits<std::size_t>::max(), data))
            return false;

        try
        {
            Reader in(data.data(), data.size());
            if (ReadHeader(in).IsOldFormat)
                return SaveRecording(path, header, ReadEvents(in, false));
            // Compressing the fight again would stop the whole server for a tenth of a second.
            std::size_t const at = in.Pos();
            return WriteFile(path, WriteHeader(header), data.data() + at, data.size() - at);
        }
        catch (std::out_of_range const&)
        {
            return false;
        }
    }

    bool LoadHeader(std::string const& path, Header& header)
    {
        std::vector<uint8_t> data;
        if (!ReadFile(path, HEADER_LIMIT, data))
            return false;

        try
        {
            Reader in(data.data(), data.size());
            uint32_t const id = header.Id;
            header = ReadHeader(in);
            header.Id = id;
            return true;
        }
        catch (std::out_of_range const&)
        {
            return false;
        }
    }

    bool LoadRecording(std::string const& path, Recording& recording)
    {
        std::vector<uint8_t> data;
        if (!ReadFile(path, std::numeric_limits<std::size_t>::max(), data))
            return false;

        try
        {
            Reader in(data.data(), data.size());
            uint32_t const id = recording.Info.Id;
            recording.Info = ReadHeader(in);
            recording.Info.Id = id;
            recording.Events = ReadEvents(in, !recording.Info.IsOldFormat);
            std::vector<uint8_t>().swap(data);

            // Decode everything once, so a damaged file is refused before anyone is teleported.
            std::size_t offset = 0;
            Event event;
            recording.Roster.clear();
            recording.Keyframes.clear();
            WorldState world;
            uint32_t nextKeyframe = 0;
            while (offset < recording.Events.size())
            {
                uint32_t const time = recording.PeekTime(offset);
                if (time > nextKeyframe)
                {
                    recording.Keyframes.push_back({ time - 1, offset, world });
                    nextKeyframe = time + KEYFRAME_INTERVAL;
                }
                if (!recording.Next(offset, event))
                    break;
                world.Apply(event);
                if (event.Type == EventType::Name)
                    recording.Roster.emplace_back(event.Guid, event.Name);
            }

            std::sort(recording.Roster.begin(), recording.Roster.end(), [](auto const& a, auto const& b)
            {
                return std::tie(a.second.Class, a.second.Name) < std::tie(b.second.Class, b.second.Name);
            });
            return true;
        }
        catch (std::out_of_range const&)
        {
            return false;
        }
    }

    void WorldState::Apply(Event const& event)
    {
        if (event.Type == EventType::Name)
        {
            Names[event.Guid] = event.Name;
            return;
        }

        if (event.Type == EventType::Create)
        {
            Objects[event.Guid] = event.Created;
            return;
        }

        if (event.Type == EventType::Remove)
        {
            Objects.erase(event.Guid);
            return;
        }

        auto itr = Objects.find(event.Guid);
        if (itr == Objects.end())
            return;

        ObjectState& object = itr->second;
        switch (event.Type)
        {
            case EventType::Values:
                for (auto const& [index, value] : event.Values)
                    if (index < object.Fields.size())
                        object.Fields[index] = value;
                break;
            case EventType::Move:
                object.Pos = event.Pos;
                break;
            case EventType::Speed:
                object.Speeds[1] = event.RunSpeed;
                break;
            case EventType::Auras:
                if (event.FullAuras)
                    object.Auras.clear();
                for (auto const& [slot, aura] : event.Auras)
                {
                    if (!aura.SpellId)
                    {
                        object.Auras.erase(slot);
                        continue;
                    }
                    AuraInfo& stored = object.Auras[slot];
                    stored = aura;
                    stored.AppliedAt = event.Time;
                }
                break;
            default:
                break;
        }
    }

    std::size_t WorldState::Rebuild(Recording const& recording, uint32_t time)
    {
        Objects.clear();
        Names.clear();

        std::size_t offset = 0;
        auto const later = std::upper_bound(recording.Keyframes.begin(), recording.Keyframes.end(), time,
            [](uint32_t moment, Keyframe const& keyframe) { return moment < keyframe.Time; });
        if (later != recording.Keyframes.begin())
        {
            Keyframe const& keyframe = *std::prev(later);
            Objects = keyframe.World.Objects;
            Names = keyframe.World.Names;
            offset = keyframe.Offset;
        }

        Event event;
        while (offset < recording.Events.size() && recording.PeekTime(offset) <= time)
        {
            recording.Next(offset, event);
            Apply(event);
        }

        for (auto& [guid, object] : Objects)
            object.Drifting = object.IsUnit();
        return offset;
    }

    uint64_t GuidMapper::Map(uint64_t guid)
    {
        if (!guid)
            return 0;
        if (guid >> 24 == GUEST_GUIDS >> 24 || (guid >> 48 == 0xF110 && (guid & 0xFFFF00) == MARK_GUIDS))
            return guid;

        auto const itr = _known.find(guid);
        if (itr != _known.end())
            return itr->second;

        uint32_t const index = static_cast<uint32_t>(_known.size()) + 1;
        uint16_t const high = static_cast<uint16_t>(guid >> 48);
        uint64_t mapped = guid;
        switch (high)
        {
            case 0xF110:                                    // GameObject
            case 0xF120:                                    // Transport
            case 0xF130:                                    // Unit
            case 0xF140:                                    // Pet
            case 0xF150:                                    // Vehicle
                mapped = (guid & 0xFFFFFFFFFF000000ULL) | (0xE00000u + index);
                break;
            case 0x0000:                                    // Player
            case 0xF100:                                    // DynamicObject
                mapped = (guid & 0xFFFFFFFF00000000ULL) | (0x7F000000u + index);
                break;
            default:                                        // items, corpses: never created on the client
                break;
        }

        _known.emplace(guid, mapped);
        return mapped;
    }
}
