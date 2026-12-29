/*
 * mod-raid-replay: records what happens around a raid.
 * Released under GNU GPL v2, same as AzerothCore.
 */

#include "ReplayRecorder.h"
#include "CharacterCache.h"
#include "Creature.h"
#include "DynamicObject.h"
#include "GameObject.h"
#include "GameTime.h"
#include "Group.h"
#include "Map.h"
#include "MoveSpline.h"
#include "Opcodes.h"
#include "Player.h"
#include "RaidReplay.h"
#include "SpellAuras.h"
#include "Timer.h"
#include "TypeContainerVisitor.h"
#include "UpdateFieldFlags.h"
#include "WorldPacket.h"
#include "WorldSession.h"
#include <algorithm>
#include <cmath>
#include <string_view>

namespace RaidReplay
{
    namespace
    {
        constexpr uint32 SILENT_MOVE_INTERVAL = 200;
        /// Creatures shuffle on the spot all the time. Nobody would notice that much after a jump in time.
        constexpr float SHUFFLE_DISTANCE = 0.3f;
        constexpr float SHUFFLE_TURN = 0.3f;
        constexpr float TELEPORT_DISTANCE = 40.0f;
        constexpr float RANGE_HYSTERESIS = 20.0f;
        /// The client keeps no more than this for other players. Anything past it would corrupt its memory.
        constexpr uint16 OTHER_PLAYER_FIELDS = PLAYER_FIELD_PAD_0;

        constexpr uint32 UNSUPPORTED_MOVEMENT = MOVEMENTFLAG_ONTRANSPORT | MOVEMENTFLAG_SPLINE_ENABLED
            | MOVEMENTFLAG_SPLINE_ELEVATION;

        std::vector<uint16> BuildFieldList(uint32 const* flags, uint16 count, uint16 extra)
        {
            std::vector<uint16> list;
            for (uint16 i = 0; i < count; ++i)
                if ((flags[i] & UF_FLAG_PUBLIC) || i == extra)
                    list.push_back(i);
            return list;
        }

        std::vector<uint16> const& FieldList(uint8 typeId)
        {
            static std::vector<uint16> const creature =
                BuildFieldList(UnitUpdateFieldFlags, UNIT_END, UNIT_DYNAMIC_FLAGS);
            static std::vector<uint16> const player =
                BuildFieldList(UnitUpdateFieldFlags, OTHER_PLAYER_FIELDS, UNIT_DYNAMIC_FLAGS);
            static std::vector<uint16> const go =
                BuildFieldList(GameObjectUpdateFieldFlags, GAMEOBJECT_END, GAMEOBJECT_DYNAMIC);
            static std::vector<uint16> const dynamic =
                BuildFieldList(DynamicObjectUpdateFieldFlags, DYNAMICOBJECT_END, 0);

            switch (typeId)
            {
                case TYPEID_PLAYER:     return player;
                case TYPEID_GAMEOBJECT: return go;
                case TYPEID_DYNAMICOBJECT: return dynamic;
                default:                return creature;
            }
        }

        uint16 FieldCount(uint8 typeId)
        {
            switch (typeId)
            {
                case TYPEID_PLAYER:     return OTHER_PLAYER_FIELDS;
                case TYPEID_GAMEOBJECT: return GAMEOBJECT_END;
                case TYPEID_DYNAMICOBJECT: return DYNAMICOBJECT_END;
                default:                return UNIT_END;
            }
        }

        std::vector<uint32> ReadFields(Object const* object)
        {
            uint8 const typeId = object->GetTypeId();
            std::vector<uint32> fields(FieldCount(typeId), 0);
            for (uint16 index : FieldList(typeId))
                fields[index] = object->GetUInt32Value(index);

            if (typeId == TYPEID_UNIT || typeId == TYPEID_PLAYER)
                fields[UNIT_DYNAMIC_FLAGS] &= UNIT_DYNFLAG_DEAD | UNIT_DYNFLAG_TAPPED;

            // Helper creatures have a debug model that only game masters are meant to see.
            if (Creature const* creature = object->ToCreature())
                if (creature->GetCreatureTemplate()->HasFlagsExtra(CREATURE_FLAG_EXTRA_TRIGGER))
                    fields[UNIT_FIELD_DISPLAYID] =
                        creature->GetCreatureTemplate()->GetFirstInvisibleModel()->CreatureDisplayID;

            return fields;
        }

        Motion ReadMotion(Unit const* unit)
        {
            Motion motion;
            motion.X = unit->GetPositionX();
            motion.Y = unit->GetPositionY();
            motion.Z = unit->GetPositionZ();
            motion.O = unit->GetOrientation();
            motion.Flags = unit->GetUnitMovementFlags() & ~UNSUPPORTED_MOVEMENT;
            // Creatures move by splines; a leftover "forward" flag would make them run away on the spot.
            if (!unit->IsPlayer() || !unit->movespline->Finalized())
                motion.Flags &= ~MOVEMENTFLAG_MASK_MOVING;
            motion.Flags2 = unit->GetExtraUnitMovementFlags() & ~MOVEMENTFLAG2_INTERPOLATED_MOVEMENT;
            motion.Pitch = unit->m_movementInfo.pitch;
            motion.FallTime = unit->m_movementInfo.fallTime;
            if (motion.Flags & MOVEMENTFLAG_FALLING)
                motion.Jump = { unit->m_movementInfo.jump.zspeed, unit->m_movementInfo.jump.sinAngle,
                    unit->m_movementInfo.jump.cosAngle, unit->m_movementInfo.jump.xyspeed };
            return motion;
        }

        float Distance(Motion const& a, Motion const& b)
        {
            return std::sqrt((a.X - b.X) * (a.X - b.X) + (a.Y - b.Y) * (a.Y - b.Y) + (a.Z - b.Z) * (a.Z - b.Z));
        }

        bool IsShuffle(Motion const& a, Motion const& b)
        {
            return a.Flags == b.Flags && Distance(a, b) < SHUFFLE_DISTANCE
                && std::cos(a.O - b.O) > std::cos(SHUFFLE_TURN);
        }

        std::vector<std::pair<uint8, AuraInfo>> ReadAuras(Unit* unit)
        {
            ByteBuffer data;
            data << unit->GetPackGUID();
            for (auto const& [slot, application] : *unit->GetVisibleAuras())
                application->BuildUpdatePacket(data, false);

            uint64 target = 0;
            std::vector<std::pair<uint8, AuraInfo>> auras;
            ParseAuras(data.contents(), data.size(), target, auras);
            return auras;
        }
    }

    Motion CaptureMotion(Player const* player)
    {
        return ReadMotion(player);
    }

    ObjectState CaptureGuest(Player const* player)
    {
        ObjectState guest;
        guest.TypeId = TYPEID_PLAYER;
        guest.Pos = ReadMotion(player);
        for (uint8 i = 0; i < guest.Speeds.size(); ++i)
            guest.Speeds[i] = player->GetSpeed(UnitMoveType(i));
        guest.Fields = ReadFields(player);
        guest.Fields[UNIT_FIELD_DISPLAYID] = guest.Fields[UNIT_FIELD_NATIVEDISPLAYID];
        guest.Fields[UNIT_FIELD_MOUNTDISPLAYID] = 0;
        guest.Fields[UNIT_FIELD_BYTES_1] = uint32(UNIT_STAND_FLAGS_CREEP) << 16;
        guest.Fields[UNIT_FIELD_FLAGS] |= UNIT_FLAG_NON_ATTACKABLE | UNIT_FLAG_NOT_SELECTABLE;
        guest.Fields[PLAYER_FLAGS] = 0;
        return guest;
    }

    struct SampleVisitor
    {
        Recorder& Target;

        void Visit(std::unordered_map<ObjectGuid, Creature*>& objects)
        {
            for (auto const& [guid, creature] : objects)
                Target.SampleUnit(creature);
        }

        void Visit(std::unordered_map<ObjectGuid, GameObject*>& objects)
        {
            for (auto const& [guid, go] : objects)
                Target.SampleGameObject(go);
        }

        void Visit(std::unordered_map<ObjectGuid, DynamicObject*>& objects)
        {
            for (auto const& [guid, object] : objects)
                Target.SampleDynamicObject(object);
        }

        template <class T>
        void Visit(std::unordered_map<ObjectGuid, T*>&) { }
    };

    Recorder::Recorder(Map* map, uint32 bossId, bool manual) :
        _manual(manual), _startedAt(getMSTime())
    {
        _header.MapId = map->GetId();
        _header.Difficulty = map->GetSpawnMode();
        _header.BossId = bossId;
        _header.StartedAt = static_cast<uint64>(GameTime::GetGameTime().count());
        _header.Result = manual ? RESULT_MANUAL : RESULT_UNKNOWN;
    }

    uint32 Recorder::Elapsed() const
    {
        return getMSTimeDiff(_startedAt, getMSTime());
    }

    void Recorder::OnPacket(WorldSession const* session, WorldPacket const& packet)
    {
        Pending pending;
        uint16 const opcode = packet.GetOpcode();
        uint8 const* data = packet.empty() ? nullptr : packet.contents();

        if (opcode == SMSG_AURA_UPDATE || opcode == SMSG_AURA_UPDATE_ALL)
        {
            pending.IsAura = true;
            pending.FullAuras = opcode == SMSG_AURA_UPDATE_ALL;
            if (!ParseAuras(data, packet.size(), pending.Target, pending.Auras))
                return;
        }
        else if (!ParsePacket(opcode, data, packet.size(), pending.Packet))
            return;

        // The server sends one copy to every player nearby, one after another. Keep the first.
        std::size_t hash = std::hash<std::string_view>()(
            std::string_view(reinterpret_cast<char const*>(data), packet.size()));
        hash ^= static_cast<std::size_t>(opcode) * 0x9E3779B1u;

        std::lock_guard<std::mutex> guard(_pendingLock);

        // Speech is translated for each player, so copies differ. Listen through one of them.
        if (opcode == SMSG_MESSAGECHAT && session->GetPlayer()->GetGUID() != _chatListener)
            return;

        if (!_seenPackets.insert(hash).second)
            return;

        pending.Time = Elapsed();
        _pending.push_back(std::move(pending));
    }

    bool Recorder::IsInRange(WorldObject const* object, bool tracked) const
    {
        float const range = GetSettings().Radius + (tracked ? RANGE_HYSTERESIS : 0.0f);
        return std::any_of(_anchors.begin(), _anchors.end(), [&](Player const* player)
        {
            return player->GetExactDist2dSq(object) <= range * range;
        });
    }

    bool Recorder::Track(uint64 guid, ObjectState&& state)
    {
        auto [itr, added] = _tracked.try_emplace(guid);
        itr->second.SeenAt = _sampleId;
        if (!added)
            return false;

        _log.AddCreate(_createTime, guid, state);
        itr->second.State = std::move(state);
        return true;
    }

    void Recorder::CompareFields(uint64 guid, Tracked& tracked, std::vector<uint32> const& fields)
    {
        FieldValues changed;
        for (std::size_t i = 0; i < fields.size(); ++i)
        {
            if (fields[i] == tracked.State.Fields[i])
                continue;
            tracked.State.Fields[i] = fields[i];
            changed.emplace_back(static_cast<uint16>(i), fields[i]);
        }

        if (!changed.empty())
            _changedValues.emplace_back(guid, std::move(changed));
    }

    void Recorder::NoteBoss(Unit* unit)
    {
        Creature* creature = unit->ToCreature();
        if (!creature || creature->IsPet() || !creature->IsInCombat() || creature->GetOwnerGUID().IsPlayer())
            return;

        bool const real = creature->IsDungeonBoss() || creature->isWorldBoss();
        if (_bossIsReal && !real)
            return;
        if (real == _bossIsReal && creature->GetMaxHealth() <= _bossHealth)
            return;

        _bossIsReal = real;
        _bossHealth = creature->GetMaxHealth();
        _header.BossName = creature->GetNameForLocaleIdx(_anchors.front()->GetSession()->GetSessionDbLocaleIndex());
        _header.X = creature->GetPositionX();
        _header.Y = creature->GetPositionY();
        _header.Z = creature->GetPositionZ();
        _header.O = creature->GetOrientation();
    }

    void Recorder::NoteLeader()
    {
        Player const* first = _anchors.front();
        Group const* group = first->GetGroup();
        ObjectGuid const leader = group ? group->GetLeaderGUID() : first->GetGUID();
        if (leader == _leader)
            return;

        _leader = leader;
        _header.Leader = sCharacterCache->GetCharacterAccountIdByGuid(leader);
    }

    void Recorder::SampleUnit(Unit* unit)
    {
        if (!unit->IsInWorld() || !(unit->GetPhaseMask() & _phaseMask))
            return;

        // Invisible helpers and spirits are not part of what the raid saw.
        if (!unit->IsPlayer() && (unit->m_invisibility.GetFlags()
            || !(unit->m_serverSideVisibility.GetValue(SERVERSIDE_VISIBILITY_GHOST) & GHOST_VISIBILITY_ALIVE)))
            return;

        uint64 const guid = unit->GetGUID().GetRawValue();
        auto itr = _tracked.find(guid);
        if (!IsInRange(unit, itr != _tracked.end()))
            return;

        NoteBoss(unit);

        if (itr == _tracked.end())
        {
            if (Player* player = unit->ToPlayer())
            {
                NameInfo name{ player->GetName(), player->getRace(), player->getGender(), player->getClass() };
                if (_names.try_emplace(guid, name).second)
                    _log.AddName(_createTime, guid, name);
                _players.insert(guid);
                _accounts.insert(player->GetSession()->GetAccountId());
            }

            ObjectState state;
            state.TypeId = unit->GetTypeId();
            state.Pos = ReadMotion(unit);
            for (uint8 i = 0; i < state.Speeds.size(); ++i)
                state.Speeds[i] = unit->GetSpeed(UnitMoveType(i));
            state.Fields = ReadFields(unit);
            Track(guid, std::move(state));
            _log.AddAuras(_createTime, guid, true, ReadAuras(unit));
            return;
        }

        Tracked& tracked = itr->second;
        tracked.SeenAt = _sampleId;
        CompareFields(guid, tracked, ReadFields(unit));

        Motion const motion = ReadMotion(unit);
        if (!(motion == tracked.State.Pos))
        {
            float const distance = Distance(motion, tracked.State.Pos);
            bool const bySpline = !unit->IsPlayer() || !unit->movespline->Finalized();
            MoveKind const kind = distance > TELEPORT_DISTANCE ? MoveKind::Teleport
                : bySpline ? MoveKind::Silent : MoveKind::Normal;

            // Splines are recorded as packets. Their samples only matter when someone jumps in time.
            if (kind != MoveKind::Silent
                || (_now - tracked.MovedAt >= SILENT_MOVE_INTERVAL && !IsShuffle(motion, tracked.State.Pos)))
            {
                tracked.State.Pos = motion;
                tracked.MovedAt = _now;
                _changedMoves.push_back({ guid, kind, motion });
            }
        }

        float const speed = unit->GetSpeed(MOVE_RUN);
        if (speed != tracked.State.Speeds[MOVE_RUN])
        {
            tracked.State.Speeds[MOVE_RUN] = speed;
            _log.AddSpeed(_createTime, guid, speed);
        }
    }

    void Recorder::SampleGameObject(GameObject* go)
    {
        // Ships and lifts follow the client's own clock, so they cannot be replayed.
        if (!go->IsInWorld() || !go->isSpawned() || go->IsTransport() || !(go->GetPhaseMask() & _phaseMask))
            return;

        uint64 const guid = go->GetGUID().GetRawValue();
        auto itr = _tracked.find(guid);
        if (!IsInRange(go, itr != _tracked.end()))
            return;

        if (itr != _tracked.end())
        {
            itr->second.SeenAt = _sampleId;
            CompareFields(guid, itr->second, ReadFields(go));
            return;
        }

        ObjectState state;
        state.TypeId = TYPEID_GAMEOBJECT;
        state.GoType = static_cast<uint8>(go->GetGoType());
        state.Pos.X = go->GetPositionX();
        state.Pos.Y = go->GetPositionY();
        state.Pos.Z = go->GetPositionZ();
        state.Pos.O = go->GetOrientation();
        state.Rotation = go->GetPackedWorldRotation();
        state.Fields = ReadFields(go);
        Track(guid, std::move(state));
    }

    void Recorder::SampleDynamicObject(DynamicObject* object)
    {
        if (!object->IsInWorld() || !(object->GetPhaseMask() & _phaseMask))
            return;

        uint64 const guid = object->GetGUID().GetRawValue();
        auto itr = _tracked.find(guid);
        if (!IsInRange(object, itr != _tracked.end()))
            return;

        if (itr != _tracked.end())
        {
            itr->second.SeenAt = _sampleId;
            CompareFields(guid, itr->second, ReadFields(object));
            return;
        }

        ObjectState state;
        state.TypeId = TYPEID_DYNAMICOBJECT;
        state.Pos.X = object->GetPositionX();
        state.Pos.Y = object->GetPositionY();
        state.Pos.Z = object->GetPositionZ();
        state.Pos.O = object->GetOrientation();
        state.Fields = ReadFields(object);
        Track(guid, std::move(state));
    }

    void Recorder::Sample(Map* map)
    {
        std::vector<Pending> packets;
        {
            std::lock_guard<std::mutex> guard(_pendingLock);
            packets.swap(_pending);
            _seenPackets.clear();
        }

        _anchors.clear();
        _phaseMask = 0;
        for (MapReference const& ref : map->GetPlayers())
        {
            Player* player = ref.GetSource();
            // Invisible game masters and people watching another replay are not part of the raid.
            if (!player || !player->IsInWorld() || !player->isGMVisible() || player->GetPhaseMask() == REPLAY_PHASE)
                continue;
            _anchors.push_back(player);
            if (player->GetPhaseMask() != PHASEMASK_ANYWHERE)
                _phaseMask |= player->GetPhaseMask();
        }
        if (!_phaseMask)
            _phaseMask = PHASEMASK_NORMAL;

        _now = Elapsed();
        _createTime = packets.empty() ? _now : std::min(_now, packets.front().Time);
        ++_sampleId;

        if (_anchors.empty())
        {
            if (!_stopAt)
            {
                _abandoned = true;
                RequestStop(_manual ? RESULT_MANUAL : RESULT_WIPE, 0);
            }
            return;
        }

        {
            std::lock_guard<std::mutex> guard(_pendingLock);
            _chatListener = _anchors.front()->GetGUID();
        }

        NoteLeader();

        if (!_header.Players)
        {
            Player const* first = _anchors.front();
            _header.X = first->GetPositionX();
            _header.Y = first->GetPositionY();
            _header.Z = first->GetPositionZ();
            _header.O = first->GetOrientation();
        }

        // New objects come first, so that packets of this update already have something to refer to.
        _changedValues.clear();
        _changedMoves.clear();
        for (Player* player : _anchors)
            SampleUnit(player);

        SampleVisitor worker{ *this };
        TypeContainerVisitor<SampleVisitor, MapStoredObjectTypesContainer> visitor(worker);
        visitor.Visit(map->GetObjectsStore());
        _header.Players = static_cast<uint16>(_players.size());

        for (Pending const& pending : packets)
        {
            uint64 const guid = pending.IsAura ? pending.Target : pending.Packet.FirstGuid();
            if (guid && !_tracked.count(guid))
                continue;
            uint32 const time = std::min(pending.Time, _now);
            if (pending.IsAura)
                _log.AddAuras(time, guid, pending.FullAuras, pending.Auras);
            else
                _log.AddPacket(time, pending.Packet);
        }

        for (ChangedMove const& move : _changedMoves)
            _log.AddMove(_now, move.Guid, move.Kind, move.Pos);
        for (auto const& [guid, values] : _changedValues)
            _log.AddValues(_now, guid, values);

        for (auto itr = _tracked.begin(); itr != _tracked.end();)
        {
            if (itr->second.SeenAt == _sampleId)
            {
                ++itr;
                continue;
            }
            _log.AddRemove(_now, itr->first);
            itr = _tracked.erase(itr);
        }

        if (!_stopAt && (_log.Data().size() > GetSettings().MaxSize || (_manual && _now > GetSettings().ManualLimit)))
            RequestStop(static_cast<ReplayResult>(_header.Result), 0);
    }

    void Recorder::RequestStop(ReplayResult result, uint32 delay)
    {
        _header.Result = result;
        _stopAt = Elapsed() + delay;
    }

    bool Recorder::IsFinished() const
    {
        return _stopAt && Elapsed() >= *_stopAt;
    }

    Header const& Recorder::Finish()
    {
        _header.Duration = _now;
        _header.Accounts.assign(_accounts.begin(), _accounts.end());
        return _header;
    }
}
