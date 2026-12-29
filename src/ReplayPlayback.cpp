/*
 * mod-raid-replay: shows a recording to one viewer.
 * Released under GNU GPL v2, same as AzerothCore.
 */

#include "ReplayPlayback.h"
#include "GameObject.h"
#include "GameTime.h"
#include "ObjectGuid.h"
#include "Opcodes.h"
#include "Player.h"
#include "SpellInfo.h"
#include "SpellMgr.h"
#include "Timer.h"
#include "UpdateData.h"
#include "UpdateMask.h"
#include "Util.h"
#include "WorldPacket.h"
#include "WorldSession.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <utility>

namespace RaidReplay
{
    namespace
    {
        constexpr uint32 OBJECTS_PER_PACKET = 40;
        constexpr uint32 DRIFT_INTERVAL = 250;

        /// The client stops the animation of whoever has this aura. Statues in the game use it.
        constexpr uint32 SPELL_FREEZE_ANIMATION = 16245;
        constexpr uint8 FREEZE_SLOT = 60;                   // far above the auras anyone really has
        constexpr uint32 GUEST_MOVE_INTERVAL = 100;

        ByteBuffer& AppendPacked(ByteBuffer& out, uint64 guid)
        {
            out.appendPackGUID(guid);
            return out;
        }

        uint16 MoveOpcode(Motion const& before, Motion const& after)
        {
            if ((after.Flags & MOVEMENTFLAG_FALLING) && !(before.Flags & MOVEMENTFLAG_FALLING))
                return MSG_MOVE_JUMP;
            if (!(after.Flags & MOVEMENTFLAG_FALLING) && (before.Flags & MOVEMENTFLAG_FALLING))
                return MSG_MOVE_FALL_LAND;
            if (!(after.Flags & MOVEMENTFLAG_MASK_MOVING) && (before.Flags & MOVEMENTFLAG_MASK_MOVING))
                return MSG_MOVE_STOP;
            return MSG_MOVE_HEARTBEAT;
        }

        void WriteAuraSlot(ByteBuffer& out, uint8 slot, AuraInfo const& aura, uint64 caster)
        {
            out << uint8(slot);
            out << uint32(aura.SpellId);
            if (!aura.SpellId)
                return;

            out << uint8(aura.Flags);
            out << uint8(aura.Level);
            out << uint8(aura.Stack);
            if (!(aura.Flags & AFLAG_CASTER))
                AppendPacked(out, caster);
            if (aura.Flags & AFLAG_DURATION)
            {
                out << uint32(aura.MaxDuration);
                out << uint32(aura.Duration);
            }
        }
    }

    bool IsButtonPress(CastInfo const& cast)
    {
        if (cast.Type == CastInfo::None || !ObjectGuid(cast.Caster).IsPlayer())
            return false;
        if (cast.Type == CastInfo::ChannelEnd)
            return true;

        SpellInfo const* spell = sSpellMgr->GetSpellInfo(cast.SpellId);
        return spell && !spell->IsPassive() && !spell->IsAutoRepeatRangedSpell()
            && !spell->HasAttribute(SPELL_ATTR0_DO_NOT_DISPLAY);
    }

    static bool IsDead(ObjectState const& object)
    {
        return UNIT_FIELD_HEALTH < object.Fields.size() && !object.Fields[UNIT_FIELD_HEALTH];
    }

    void Playback::Start(Player* viewer, Playback const* host)
    {
        _splineId = getMSTime();
        if (host)
        {
            _position = host->_position;
            _rate = host->_rate;
            _paused = host->_paused;
        }
        _offset = _world.Rebuild(*_recording, _position);
        _lastTick = getMSTime();
        ShowWorld(viewer);
        if (_paused)
            FreezePoses(viewer, false);
    }

    void Playback::Stop(Player* viewer)
    {
        Follow(viewer, "");
        HideWorld(viewer);
        _world.Objects.clear();
    }

    void Playback::Seek(Player* viewer, uint32 time)
    {
        uint32 const position = std::min(time, _recording->Info.Duration);
        if (position == _position)
            return;

        WorldState next;
        _offset = next.Rebuild(*_recording, position);
        _position = position;
        _leftover = 0.0f;
        _lastTick = getMSTime();
        _drifts.clear();
        _casts.clear();
        _castsReset = true;
        ChangeWorld(viewer, std::move(next));
        if (_paused)
            FreezePoses(viewer, false);
    }

    void Playback::ChangeWorld(Player* viewer, WorldState&& next)
    {
        WorldState previous = std::exchange(_world, std::move(next));

        for (auto const& [guid, name] : _world.Names)
            if (!previous.Names.count(guid))
                SendName(viewer, guid, name);

        for (auto const& [guid, object] : previous.Objects)
        {
            if (_world.Objects.count(guid))
                continue;
            if (guid == _followed)
                viewer->SetGuidValue(PLAYER_FARSIGHT, ObjectGuid::Empty);
            Vanish(viewer, guid);
        }

        // The client does not move the dead, and a body keeps its last pose. Such units have to be made anew.
        for (auto const& [guid, object] : _world.Objects)
        {
            auto const old = previous.Objects.find(guid);
            if (old == previous.Objects.end() || !object.IsUnit() || (!IsDead(object) && !IsDead(old->second)))
                continue;
            if (guid == _followed)
                viewer->SetGuidValue(PLAYER_FARSIGHT, ObjectGuid::Empty);
            Vanish(viewer, guid);
            previous.Objects.erase(old);
        }

        UpdateData updates;
        uint32 count = 0;
        for (auto const& [guid, object] : _world.Objects)
        {
            auto const old = previous.Objects.find(guid);
            if (old == previous.Objects.end())
            {
                AddCreateBlock(updates, guid, object);
                if (guid == _followed)
                    _cameraPending = true;
            }
            else
            {
                FieldValues changed;
                std::vector<uint32> const& before = old->second.Fields;
                for (std::size_t i = 0; i < object.Fields.size() && i < before.size(); ++i)
                    if (object.Fields[i] != before[i])
                        changed.emplace_back(static_cast<uint16>(i), object.Fields[i]);
                if (changed.empty())
                    continue;
                AddValuesBlock(updates, guid, object, changed);
            }
            if (++count % OBJECTS_PER_PACKET == 0)
                Flush(viewer, updates);
        }
        Flush(viewer, updates);

        for (auto const& [guid, object] : _world.Objects)
        {
            if (!object.IsUnit())
                continue;

            auto const old = previous.Objects.find(guid);
            if (old == previous.Objects.end())
            {
                SendAllAuras(viewer, guid, object);
                continue;
            }

            // Everybody is simply there at once. Creatures obey only splines, so theirs takes a single millisecond.
            if (object.TypeId == TYPEID_PLAYER)
                SendMotion(viewer, MSG_MOVE_TELEPORT, guid, object.Pos, _paused);
            else
                SendSlide(viewer, guid, old->second.Pos, object.Pos, 1, 0, true);

            if (object.Speeds[MOVE_RUN] != old->second.Speeds[MOVE_RUN])
                SendRunSpeed(viewer, guid, object.Speeds[MOVE_RUN]);

            bool const sameAuras = object.Auras.size() == old->second.Auras.size()
                && std::equal(object.Auras.begin(), object.Auras.end(), old->second.Auras.begin(),
                    [](auto const& a, auto const& b)
                    {
                        return a.first == b.first && a.second.SpellId == b.second.SpellId
                            && a.second.Stack == b.second.Stack;
                    });
            // Even the same ones go out again, because the remaining time has changed.
            if (!sameAuras || !object.Auras.empty())
                SendAllAuras(viewer, guid, object);
        }
    }

    void Playback::FreezePoses(Player* viewer, bool withDead)
    {
        for (auto const& [guid, object] : _world.Objects)
            if (object.IsUnit() && (withDead || !IsDead(object)))
                SendFreeze(viewer, guid, object, true);
    }

    void Playback::FreezeEveryone(Player* viewer)
    {
        // First the pose, then the feet: a unit that has stopped goes back to standing.
        FreezePoses(viewer, true);

        // The client moves units by itself, so each of them has to be told to stand still.
        for (auto const& [guid, object] : _world.Objects)
        {
            if (object.TypeId == TYPEID_PLAYER)
                SendMotion(viewer, MSG_MOVE_STOP, guid, object.Pos, true);
            else if (object.IsUnit())
            {
                WorldPacket data(SMSG_MONSTER_MOVE, 32);
                AppendPacked(data, _guids.Map(guid));
                data << uint8(0);
                data << object.Pos.X << object.Pos.Y << object.Pos.Z;
                data << uint32(++_splineId);
                data << uint8(1);                           // stop
                viewer->SendDirectMessage(&data);
            }
        }
    }

    void Playback::ReleaseEveryone(Player* viewer)
    {
        _drifts.clear();
        for (auto& [guid, object] : _world.Objects)
        {
            object.Drifting = object.IsUnit();
            if (object.IsUnit())
                SendFreeze(viewer, guid, object, false);
            bool const moving = object.Pos.Flags & (MOVEMENTFLAG_MASK_MOVING | MOVEMENTFLAG_FALLING);
            if (object.TypeId == TYPEID_PLAYER && moving)
                SendMotion(viewer, MSG_MOVE_HEARTBEAT, guid, object.Pos, false);
        }
    }

    void Playback::SetPaused(Player* viewer, bool paused)
    {
        if (_paused == paused)
            return;

        _paused = paused;
        _lastTick = getMSTime();
        if (_paused)
            FreezeEveryone(viewer);
        else
            ReleaseEveryone(viewer);
    }

    void Playback::SetRate(Player* viewer, float rate)
    {
        if (_rate == rate)
            return;

        _rate = rate;
        for (auto const& [guid, object] : _world.Objects)
            if (object.IsUnit())
                SendRunSpeed(viewer, guid, object.Speeds[MOVE_RUN]);
    }

    int32 Playback::HealthPercent(uint64 guid) const
    {
        auto const itr = _world.Objects.find(guid);
        if (itr == _world.Objects.end())
            return -1;

        uint32 const health = itr->second.Fields[UNIT_FIELD_HEALTH];
        uint32 const maximum = itr->second.Fields[UNIT_FIELD_MAXHEALTH];
        if (!health || !maximum)
            return 0;
        return static_cast<int32>(std::clamp<uint64>(uint64(health) * 100 / maximum, 1, 100));
    }

    float Playback::LowestPlayer() const
    {
        float lowest = Info().Z;
        for (auto const& [guid, object] : _world.Objects)
            if (object.TypeId == TYPEID_PLAYER)
                lowest = std::min(lowest, object.Pos.Z);
        return lowest;
    }

    Motion Playback::MeetingPoint() const
    {
        Motion place;
        place.X = Info().X;
        place.Y = Info().Y;
        place.Z = Info().Z;
        place.O = Info().O;
        for (auto const& [guid, object] : _world.Objects)
        {
            if (object.TypeId != TYPEID_PLAYER || HealthPercent(guid) <= 0
                || object.Pos.Flags & (MOVEMENTFLAG_FALLING | MOVEMENTFLAG_FLYING))
                continue;
            place = object.Pos;
            if (guid == _followed)
                break;
        }
        return place;
    }

    std::vector<CastInfo> Playback::TakeCasts(bool& reset)
    {
        reset = _castsReset;
        _castsReset = false;
        return std::exchange(_casts, {});
    }

    uint32 Playback::FollowedIndex() const
    {
        if (!_followed)
            return 0;
        for (std::size_t i = 0; i < Roster().size(); ++i)
            if (Roster()[i].first == _followed)
                return static_cast<uint32>(i + 1);
        return 0;
    }

    std::string Playback::Follow(Player* viewer, std::string const& name)
    {
        viewer->SetGuidValue(PLAYER_FARSIGHT, ObjectGuid::Empty);
        _followed = 0;
        _cameraPending = false;

        if (name.empty())
            return "";

        std::wstring wanted;
        if (!Utf8toWStr(name, wanted))
            return "";
        wstrToLower(wanted);

        std::string found;
        for (auto const& [guid, info] : Roster())
        {
            std::wstring candidate;
            if (!Utf8toWStr(info.Name, candidate))
                continue;
            wstrToLower(candidate);
            bool const exact = candidate == wanted;
            if (!exact && (!found.empty() || candidate.compare(0, wanted.size(), wanted) != 0))
                continue;
            _followed = guid;
            _cameraPending = true;
            found = info.Name;
            if (exact)
                break;
        }
        return found;
    }

    void Playback::Update(Player* viewer)
    {
        uint32 const now = getMSTime();
        uint32 const elapsed = getMSTimeDiff(_lastTick, now);
        _lastTick = now;

        // One update late on purpose: the client must know the object before the camera can move to it.
        if (_cameraPending && _world.Objects.count(_followed))
        {
            viewer->SetGuidValue(PLAYER_FARSIGHT, ObjectGuid(_guids.Map(_followed)));
            _cameraPending = false;
        }

        if (_paused || IsAtEnd())
            return;

        float const step = static_cast<float>(elapsed) * _rate + _leftover;
        _leftover = step - std::floor(step);
        _position = std::min(_position + static_cast<uint32>(step), _recording->Info.Duration);

        UpdateData updates;
        Event event;
        while (_recording->PeekTime(_offset) <= _position && _recording->Next(_offset, event))
            Play(viewer, event, updates);
        Flush(viewer, updates);
    }

    void Playback::Play(Player* viewer, Event& event, UpdateData& updates)
    {
        auto const itr = _world.Objects.find(event.Guid);
        bool const known = itr != _world.Objects.end();
        Motion const before = known ? itr->second.Pos : Motion();
        _world.Apply(event);

        switch (event.Type)
        {
            case EventType::Name:
                SendName(viewer, event.Guid, event.Name);
                return;
            case EventType::Create:
                AddCreateBlock(updates, event.Guid, event.Created);
                if (event.Guid == _followed)
                    _cameraPending = true;
                return;
            case EventType::Packet:
                if (event.Guid && !known)
                    return;
                if (event.Packet.Opcode == SMSG_MONSTER_MOVE)
                    itr->second.Drifting = false;
                Flush(viewer, updates);
                ScaleDurations(event.Packet, _rate);
                if (CastInfo const cast = ReadCast(event.Packet); IsButtonPress(cast))
                    _casts.push_back(cast);
                SendPacket(viewer, event.Packet);
                return;
            default:
                break;
        }

        if (!known)
            return;

        switch (event.Type)
        {
            case EventType::Values:
                AddValuesBlock(updates, event.Guid, itr->second, event.Values);
                break;
            case EventType::Remove:
                Flush(viewer, updates);
                Vanish(viewer, event.Guid);
                _drifts.erase(event.Guid);
                break;
            case EventType::Move:
                Flush(viewer, updates);
                if (event.Kind != MoveKind::Silent)
                    SendMove(viewer, event.Guid, before, event);
                else if (itr->second.Drifting)
                    SendDrift(viewer, event.Guid, before, event.Pos);
                break;
            case EventType::Speed:
                Flush(viewer, updates);
                SendRunSpeed(viewer, event.Guid, event.RunSpeed);
                break;
            case EventType::Auras:
                Flush(viewer, updates);
                SendAuras(viewer, event.Guid, event.FullAuras, event.Auras);
                break;
            default:
                break;
        }
    }

    void Playback::Flush(Player* viewer, UpdateData& updates)
    {
        if (!updates.HasData())
            return;

        WorldPacket packet;
        updates.BuildPacket(packet);
        viewer->SendDirectMessage(&packet);
        updates.Clear();
    }

    void Playback::ShowWorld(Player* viewer)
    {
        for (auto const& [guid, name] : _world.Names)
            SendName(viewer, guid, name);

        UpdateData updates;
        uint32 count = 0;
        for (auto const& [guid, object] : _world.Objects)
        {
            AddCreateBlock(updates, guid, object);
            if (++count % OBJECTS_PER_PACKET == 0)
                Flush(viewer, updates);
        }
        Flush(viewer, updates);

        for (auto const& [guid, object] : _world.Objects)
            if (!object.Auras.empty())
                SendAllAuras(viewer, guid, object);
    }

    void Playback::SendAllAuras(Player* viewer, uint64 guid, ObjectState const& object)
    {
        std::vector<std::pair<uint8, AuraInfo>> auras;
        for (auto const& [slot, stored] : object.Auras)
        {
            AuraInfo aura = stored;
            uint32 const passed = _position - std::min(_position, stored.AppliedAt);
            aura.Duration -= std::min(aura.Duration, passed);
            auras.emplace_back(slot, aura);
        }
        SendAuras(viewer, guid, true, auras);
    }

    void Playback::SendFreeze(Player* viewer, uint64 guid, ObjectState const& object, bool frozen)
    {
        uint8 slot = FREEZE_SLOT;
        while (object.Auras.count(slot) && slot < 250)
            ++slot;

        AuraInfo aura;
        aura.SpellId = frozen ? SPELL_FREEZE_ANIMATION : 0;
        aura.Flags = AFLAG_EFF_INDEX_0 | AFLAG_CASTER | AFLAG_POSITIVE;
        aura.Level = 80;
        aura.Stack = 1;
        aura.Caster = guid;
        SendAuras(viewer, guid, false, { { slot, aura } });
    }

    void Playback::ShowGuest(Player* viewer, uint64 guid, NameInfo const& name, ObjectState guest)
    {
        // Whom they target or lead belongs to another world.
        for (uint16 i = 0; i + 1u < guest.Fields.size(); ++i)
            if (IsGuidField(guest.TypeId, i))
                guest.Fields[i] = guest.Fields[i + 1] = 0;
        guest.Fields[OBJECT_FIELD_GUID] = static_cast<uint32>(guid);

        // Other viewers live in real time, whatever the speed of the replay is.
        for (float& speed : guest.Speeds)
            speed /= _rate;
        SendName(viewer, guid, name);
        UpdateData updates;
        AddCreateBlock(updates, guid, guest);
        Flush(viewer, updates);
        _guests[guid] = { guest.Pos, getMSTime() };
    }

    void Playback::MoveGuest(Player* viewer, uint64 guid, Motion const& to)
    {
        auto const itr = _guests.find(guid);
        if (itr == _guests.end() || itr->second.Pos == to)
            return;

        uint32 const now = getMSTime();
        Guest& guest = itr->second;
        bool const stops = !(to.Flags & MOVEMENTFLAG_MASK_MOVING) && (guest.Pos.Flags & MOVEMENTFLAG_MASK_MOVING);
        if (!stops && getMSTimeDiff(guest.SentAt, now) < GUEST_MOVE_INTERVAL)
            return;
        SendMotion(viewer, MoveOpcode(guest.Pos, to), guid, to, false);
        guest = { to, now };
    }

    void Playback::HideGuest(Player* viewer, uint64 guid)
    {
        if (!_guests.erase(guid))
            return;
        Vanish(viewer, guid);
    }

    /// Objects that are merely out of range stay in the memory of the client and come back as they were.
    void Playback::Vanish(Player* viewer, uint64 guid)
    {
        WorldPacket data(SMSG_DESTROY_OBJECT, 8 + 1);
        data << ObjectGuid(_guids.Map(guid));
        data << uint8(0);                                   // no death animation
        viewer->SendDirectMessage(&data);
    }

    void Playback::ShowMark(Player* viewer, uint64 guid, uint32 entry, uint32 displayId, float scale, Motion const& place)
    {
        ObjectState mark;
        mark.TypeId = TYPEID_GAMEOBJECT;
        mark.GoType = GAMEOBJECT_TYPE_GENERIC;
        mark.Pos = place;
        mark.Fields.assign(GAMEOBJECT_END, 0);
        mark.Fields[OBJECT_FIELD_GUID] = static_cast<uint32>(guid);
        mark.Fields[OBJECT_FIELD_GUID + 1] = static_cast<uint32>(guid >> 32);
        mark.Fields[OBJECT_FIELD_TYPE] = TYPEMASK_OBJECT | TYPEMASK_GAMEOBJECT;
        mark.Fields[OBJECT_FIELD_ENTRY] = entry;
        std::memcpy(&mark.Fields[OBJECT_FIELD_SCALE_X], &scale, sizeof(scale));
        mark.Fields[GAMEOBJECT_DISPLAYID] = displayId;
        mark.Fields[GAMEOBJECT_BYTES_1] = uint32(GO_STATE_READY) | (uint32(GAMEOBJECT_TYPE_GENERIC) << 8)
            | (uint32(0xFF) << 24);

        UpdateData updates;
        AddCreateBlock(updates, guid, mark);
        Flush(viewer, updates);
        _guests[guid] = { place, 0 };
    }

    void Playback::SendRunSpeed(Player* viewer, uint64 guid, float speed)
    {
        WorldPacket data(SMSG_SPLINE_SET_RUN_SPEED, 9 + 4);
        AppendPacked(data, _guids.Map(guid));
        data << float(speed * _rate);
        viewer->SendDirectMessage(&data);
    }

    void Playback::SendMotion(Player* viewer, uint16 opcode, uint64 guid, Motion const& motion, bool frozen)
    {
        WorldPacket data(opcode, 64);
        AppendPacked(data, _guids.Map(guid));
        WriteMotion(data, motion, frozen);
        viewer->SendDirectMessage(&data);
    }

    void Playback::SendSlide(Player* viewer, uint64 guid, Motion const& from, Motion const& to, uint32 duration,
        uint32 flags, bool turn)
    {
        WorldPacket data(SMSG_MONSTER_MOVE, 64);
        AppendPacked(data, _guids.Map(guid));
        data << uint8(0);
        data << from.X << from.Y << from.Z;
        data << uint32(++_splineId);
        data << uint8(turn ? 4 : 0);                        // look a certain way at the end, or nothing special
        if (turn)
            data << float(to.O);
        data << uint32(flags);
        data << uint32(std::max<uint32>(duration, 1));
        data << uint32(1);
        data << to.X << to.Y << to.Z;
        viewer->SendDirectMessage(&data);
    }

    void Playback::HideWorld(Player* viewer)
    {
        for (auto const& [guid, object] : _world.Objects)
            Vanish(viewer, guid);
        for (auto const& [guid, guest] : _guests)
            Vanish(viewer, guid);
        _guests.clear();
    }

    void Playback::SendName(Player* viewer, uint64 guid, NameInfo const& name)
    {
        WorldPacket data(SMSG_NAME_QUERY_RESPONSE, 40);
        AppendPacked(data, _guids.Map(guid));
        data << uint8(0);                                   // name is known
        data << name.Name;
        data << uint8(0);                                   // realm name, empty for the own realm
        data << uint8(name.Race);
        data << uint8(name.Gender);
        data << uint8(name.Class);
        data << uint8(0);                                   // no declined names
        viewer->SendDirectMessage(&data);
    }

    void Playback::WriteMotion(ByteBuffer& out, Motion const& motion, bool frozen) const
    {
        uint32 const flags = frozen ? motion.Flags & ~(MOVEMENTFLAG_MASK_MOVING | MOVEMENTFLAG_FALLING) : motion.Flags;

        out << uint32(flags);
        out << uint16(motion.Flags2);
        out << uint32(GameTime::GetGameTimeMS().count());
        out << motion.X << motion.Y << motion.Z << motion.O;
        if ((flags & (MOVEMENTFLAG_SWIMMING | MOVEMENTFLAG_FLYING))
            || (motion.Flags2 & MOVEMENTFLAG2_ALWAYS_ALLOW_PITCHING))
            out << float(motion.Pitch);
        out << uint32(motion.FallTime);
        if (flags & MOVEMENTFLAG_FALLING)
            for (float value : motion.Jump)
                out << float(value);
    }

    uint32 Playback::FieldForClient(uint8 typeId, std::vector<uint32> const& fields, uint16 index)
    {
        bool const low = IsGuidField(typeId, index);
        bool const high = !low && index && IsGuidField(typeId, index - 1);
        if (!low && !high)
            return fields[index];

        uint16 const first = low ? index : index - 1;
        uint64 const guid = uint64(fields[first]) | (uint64(fields[first + 1]) << 32);
        uint64 const mapped = _guids.Map(guid);
        return low ? uint32(mapped) : uint32(mapped >> 32);
    }

    void Playback::AddCreateBlock(UpdateData& updates, uint64 guid, ObjectState const& object)
    {
        uint64 const mapped = _guids.Map(guid);
        ByteBuffer block(500);
        block << uint8(object.TypeId == TYPEID_PLAYER || object.TypeId == TYPEID_DYNAMICOBJECT
            ? UPDATETYPE_CREATE_OBJECT2 : UPDATETYPE_CREATE_OBJECT);
        AppendPacked(block, mapped);
        block << uint8(object.TypeId);

        if (object.IsUnit())
        {
            block << uint16(UPDATEFLAG_LIVING | UPDATEFLAG_STATIONARY_POSITION);
            WriteMotion(block, object.Pos, _paused);
            for (float speed : object.Speeds)
                block << float(speed * _rate);
        }
        else
        {
            bool const isGameObject = object.TypeId == TYPEID_GAMEOBJECT;
            block << uint16(UPDATEFLAG_LOWGUID | UPDATEFLAG_STATIONARY_POSITION | UPDATEFLAG_POSITION
                | (isGameObject ? UPDATEFLAG_ROTATION : 0));
            block << uint8(0);                              // not on a transport
            block << object.Pos.X << object.Pos.Y << object.Pos.Z;
            block << object.Pos.X << object.Pos.Y << object.Pos.Z;
            block << object.Pos.O;
            block << float(0);
            block << uint32(ObjectGuid(mapped).GetCounter());
            if (isGameObject)
                block << int64(object.Rotation);
        }

        UpdateMask mask;
        mask.SetCount(object.Fields.size());
        ByteBuffer values;
        for (uint16 i = 0; i < object.Fields.size(); ++i)
        {
            uint32 value = FieldForClient(object.TypeId, object.Fields, i);
            if (object.TypeId == TYPEID_DYNAMICOBJECT && i == DYNAMICOBJECT_CASTTIME)
                value = getMSTime();
            if (!value)
                continue;
            mask.SetBit(i);
            values << uint32(value);
        }

        block << uint8(mask.GetBlockCount());
        mask.AppendToPacket(&block);
        block.append(values);
        updates.AddUpdateBlock(block);
    }

    void Playback::AddValuesBlock(UpdateData& updates, uint64 guid, ObjectState const& object,
        FieldValues const& values)
    {
        UpdateMask mask;
        mask.SetCount(object.Fields.size());
        for (auto const& [index, value] : values)
        {
            if (index >= object.Fields.size())
                continue;
            mask.SetBit(index);
            // Guids are replaced as a whole, so both halves must go out even if only one has changed.
            if (IsGuidField(object.TypeId, index))
                mask.SetBit(index + 1);
            else if (index && IsGuidField(object.TypeId, index - 1))
                mask.SetBit(index - 1);
        }

        ByteBuffer block(100);
        block << uint8(UPDATETYPE_VALUES);
        AppendPacked(block, _guids.Map(guid));
        block << uint8(mask.GetBlockCount());
        mask.AppendToPacket(&block);
        for (uint16 i = 0; i < object.Fields.size(); ++i)
            if (mask.GetBit(i))
                block << uint32(FieldForClient(object.TypeId, object.Fields, i));
        updates.AddUpdateBlock(block);
    }

    void Playback::SendAuras(Player* viewer, uint64 guid, bool full,
        std::vector<std::pair<uint8, AuraInfo>> const& auras)
    {
        WorldPacket data(full ? SMSG_AURA_UPDATE_ALL : SMSG_AURA_UPDATE, 9 + auras.size() * 20);
        AppendPacked(data, _guids.Map(guid));
        for (auto const& [slot, aura] : auras)
            WriteAuraSlot(data, slot, aura, _guids.Map(aura.Caster));
        viewer->SendDirectMessage(&data);
    }

    void Playback::SendMove(Player* viewer, uint64 guid, Motion const& before, Event const& event)
    {
        uint16 const opcode = event.Kind == MoveKind::Teleport ? uint16(MSG_MOVE_TELEPORT)
            : MoveOpcode(before, event.Pos);
        SendMotion(viewer, opcode, guid, event.Pos, false);
    }

    void Playback::SendDrift(Player* viewer, uint64 guid, Motion const& before, Motion const& after)
    {
        // After a jump in time the client has no spline for this unit yet, so lead it along the samples.
        auto [itr, added] = _drifts.try_emplace(guid);
        Drift& drift = itr->second;
        if (added)
            drift.Pos = before;
        else if (_position - drift.SentAt < DRIFT_INTERVAL)
            return;

        SendSlide(viewer, guid, drift.Pos, after, uint32(float(DRIFT_INTERVAL) / _rate), 0, false);

        drift.Pos = after;
        drift.SentAt = _position;
    }

    void Playback::SendPacket(Player* viewer, PacketTemplate const& packet)
    {
        WorldPacket data(packet.Opcode, 100);
        for (PacketPart const& part : packet.Parts)
        {
            switch (part.Type)
            {
                case PacketPart::Bytes:
                    if (!part.Data.empty())
                        data.append(part.Data.data(), part.Data.size());
                    break;
                case PacketPart::PackedGuid:
                    AppendPacked(data, _guids.Map(part.Guid));
                    break;
                case PacketPart::RawGuid:
                    data << uint64(_guids.Map(part.Guid));
                    break;
                case PacketPart::ServerTime:
                    data << uint32(GameTime::GetGameTimeMS().count());
                    break;
                case PacketPart::SplineId:
                    data << uint32(++_splineId);
                    break;
            }
        }
        viewer->SendDirectMessage(&data);
    }
}
