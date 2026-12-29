/*
 * mod-raid-replay: knowledge about the packets that make a fight visible.
 * Released under GNU GPL v2, same as AzerothCore.
 */

#include "Opcodes.h"
#include "ReplayData.h"
#include "UpdateFields.h"
#include <algorithm>

namespace RaidReplay
{
    namespace
    {
        // Same values as SpellCastTargetFlags, AuraFlags and ChatMsg in the core.
        constexpr uint32_t TARGETS_OBJECT = 0x2 | 0x200 | 0x800 | 0x8000 | 0x10000;
        constexpr uint32_t TARGETS_ITEM = 0x10 | 0x1000;
        constexpr uint32_t TARGETS_SOURCE = 0x20;
        constexpr uint32_t TARGETS_DEST = 0x40;
        constexpr uint8_t SPELL_MISS_REFLECT_ID = 11;
        constexpr uint8_t AURA_FLAG_CASTER = 0x08;
        constexpr uint8_t AURA_FLAG_DURATION = 0x20;
        constexpr uint8_t MOVE_FACING_TARGET = 3;

        /// Walks a packet and collects its parts.
        class Splitter
        {
        public:
            Splitter(uint8_t const* data, std::size_t size, PacketTemplate& out) : _in(data, size), _out(out) { }

            void Copy(std::size_t size)
            {
                uint8_t const* bytes = _in.Take(size);
                if (_out.Parts.empty() || _out.Parts.back().Type != PacketPart::Bytes)
                    _out.Parts.emplace_back();
                std::vector<uint8_t>& data = _out.Parts.back().Data;
                data.insert(data.end(), bytes, bytes + size);
            }

            template <class T>
            T Value()
            {
                T value;
                std::size_t const size = sizeof(T);
                Copy(size);
                std::vector<uint8_t> const& data = _out.Parts.back().Data;
                std::memcpy(&value, data.data() + data.size() - size, size);
                return value;
            }

            uint64_t Packed() { return Add(PacketPart::PackedGuid, _in.GetPackedGuid()); }
            uint64_t Raw() { return Add(PacketPart::RawGuid, _in.Get<uint64_t>()); }

            void Replace(PacketPart::Kind kind)
            {
                _in.Take(4);
                Add(kind, 0);
            }

            /// The item a spell was cast from does not exist during a replay, so the caster stands in for it.
            void PackedCasters()
            {
                _in.GetPackedGuid();
                uint64_t const caster = _in.GetPackedGuid();
                Add(PacketPart::PackedGuid, caster);
                Add(PacketPart::PackedGuid, caster);
            }

            void SpellTargets()
            {
                uint32_t const mask = Value<uint32_t>();
                if (mask & TARGETS_OBJECT)
                    Packed();
                if (mask & TARGETS_ITEM)
                    Packed();
                if (mask & TARGETS_SOURCE)
                {
                    Packed();
                    Copy(12);
                }
                if (mask & TARGETS_DEST)
                {
                    Packed();
                    Copy(12);
                }
            }

            void Rest()
            {
                if (_in.Left())
                    Copy(_in.Left());
            }

        private:
            uint64_t Add(PacketPart::Kind kind, uint64_t guid)
            {
                PacketPart part;
                part.Type = kind;
                part.Guid = guid;
                _out.Parts.push_back(std::move(part));
                return guid;
            }

            Reader _in;
            PacketTemplate& _out;
        };

        bool Split(uint16_t opcode, Splitter& in)
        {
            switch (opcode)
            {
                case SMSG_SPELL_START:
                    in.PackedCasters();
                    in.Copy(1 + 4 + 4 + 4);                 // cast count, spell, flags, cast time
                    in.SpellTargets();
                    break;
                case SMSG_SPELL_GO:
                {
                    in.PackedCasters();
                    in.Copy(1 + 4 + 4);                     // cast count, spell, flags
                    in.Replace(PacketPart::ServerTime);
                    for (uint8_t hits = in.Value<uint8_t>(); hits; --hits)
                        in.Raw();
                    for (uint8_t misses = in.Value<uint8_t>(); misses; --misses)
                    {
                        in.Raw();
                        if (in.Value<uint8_t>() == SPELL_MISS_REFLECT_ID)
                            in.Copy(1);
                    }
                    in.SpellTargets();
                    break;
                }
                case SMSG_MONSTER_MOVE:
                    in.Packed();
                    in.Copy(1 + 12);                        // unknown, start point
                    in.Replace(PacketPart::SplineId);
                    if (in.Value<uint8_t>() == MOVE_FACING_TARGET)
                        in.Raw();
                    break;
                case SMSG_ATTACKSTART:
                    in.Raw();
                    in.Raw();
                    break;
                case SMSG_ATTACKSTOP:
                case SMSG_SPELLNONMELEEDAMAGELOG:
                case SMSG_PERIODICAURALOG:
                case SMSG_SPELLHEALLOG:
                case SMSG_SPELLENERGIZELOG:
                    in.Packed();
                    in.Packed();
                    break;
                case SMSG_ATTACKERSTATEUPDATE:
                    in.Copy(4);
                    in.Packed();
                    in.Packed();
                    break;
                case SMSG_SPELLLOGMISS:
                    in.Copy(4);
                    in.Raw();
                    in.Copy(1 + 4);
                    in.Raw();
                    break;
                case SMSG_SPELL_FAILURE:
                case SMSG_SPELL_FAILED_OTHER:
                case SMSG_SPELL_DELAYED:
                case MSG_CHANNEL_START:
                case MSG_CHANNEL_UPDATE:
                    in.Packed();
                    break;
                case SMSG_PLAY_SPELL_VISUAL:
                case SMSG_PLAY_SPELL_IMPACT:
                case SMSG_GAMEOBJECT_CUSTOM_ANIM:
                case SMSG_GAMEOBJECT_DESPAWN_ANIM:
                    in.Raw();
                    break;
                case SMSG_EMOTE:
                case SMSG_PLAY_OBJECT_SOUND:
                    in.Copy(4);
                    in.Raw();
                    break;
                case SMSG_PLAY_SOUND:
                    in.Copy(4);
                    break;
                case SMSG_MESSAGECHAT:
                {
                    // Only what creatures say. Player chat is never recorded.
                    uint8_t const type = in.Value<uint8_t>();
                    if (type != 0x0C && type != 0x0E && type != 0x10 && type != 0x29)
                        return false;
                    in.Copy(4);
                    in.Raw();
                    in.Copy(4);
                    in.Copy(in.Value<uint32_t>());
                    in.Raw();
                    break;
                }
                default:
                    return false;
            }

            in.Rest();
            return true;
        }
    }

    bool ParsePacket(uint16_t opcode, uint8_t const* data, std::size_t size, PacketTemplate& out)
    {
        out.Opcode = opcode;
        out.Parts.clear();

        try
        {
            Splitter splitter(data, size, out);
            return Split(opcode, splitter);
        }
        catch (std::out_of_range const&)
        {
            return false;
        }
    }

    void ScaleDurations(PacketTemplate& packet, float rate)
    {
        if (rate == 1.0f)
            return;

        std::size_t part = 0;
        std::size_t at = 0;
        switch (packet.Opcode)
        {
            case SMSG_SPELL_START:                          // two guids, cast count, spell, flags, cast time
                part = 2;
                at = 1 + 4 + 4;
                break;
            case MSG_CHANNEL_START:                         // guid, spell, duration
                part = 1;
                at = 4;
                break;
            case SMSG_MONSTER_MOVE:                         // guid, start, spline id, facing, flags, duration
            {
                part = 3;
                if (packet.Parts.size() <= part || packet.Parts[part].Data.empty())
                    return;
                at = 1;
                switch (packet.Parts[part].Data[0])
                {
                    case 1:                                 // stop, nothing follows
                        return;
                    case 2:                                 // facing a point
                        at += 12;
                        break;
                    case MOVE_FACING_TARGET:                // the guid starts a new part
                        part = 5;
                        at = 0;
                        break;
                    case 4:                                 // facing an angle
                        at += 4;
                        break;
                    default:
                        break;
                }

                uint32_t flags = 0;
                if (packet.Parts.size() <= part || packet.Parts[part].Data.size() < at + sizeof(flags))
                    return;
                std::memcpy(&flags, packet.Parts[part].Data.data() + at, sizeof(flags));
                at += sizeof(flags);
                if (flags & 0x00200000)                     // animation: id and start time
                    at += 1 + 4;
                break;
            }
            default:
                return;
        }

        int32_t duration = 0;
        if (packet.Parts.size() <= part || packet.Parts[part].Data.size() < at + sizeof(duration))
            return;
        uint8_t* place = packet.Parts[part].Data.data() + at;
        std::memcpy(&duration, place, sizeof(duration));
        if (duration <= 0)
            return;
        duration = std::max<int32_t>(1, static_cast<int32_t>(static_cast<float>(duration) / rate));
        std::memcpy(place, &duration, sizeof(duration));
    }

    CastInfo ReadCast(PacketTemplate const& packet)
    {
        constexpr uint32_t TRIGGERED = 0x1;                 // CAST_FLAG_PENDING

        CastInfo cast;
        bool const isSpell = packet.Opcode == SMSG_SPELL_START || packet.Opcode == SMSG_SPELL_GO;
        std::size_t const body = isSpell ? 2 : 1;
        if (packet.Parts.size() <= body || packet.Parts[body].Type != PacketPart::Bytes)
            return cast;

        std::vector<uint8_t> const& data = packet.Parts[body].Data;
        Reader in(data.data(), data.size());
        cast.Caster = packet.Parts[body - 1].Guid;
        try
        {
            switch (packet.Opcode)
            {
                case SMSG_SPELL_START:
                case SMSG_SPELL_GO:
                    in.Get<uint8_t>();
                    cast.SpellId = in.Get<uint32_t>();
                    if (in.Get<uint32_t>() & TRIGGERED)
                        break;
                    if (packet.Opcode == SMSG_SPELL_GO)
                        cast.Type = CastInfo::Done;
                    else if (int32_t const time = in.Get<int32_t>(); time > 0)
                    {
                        cast.Type = CastInfo::Start;
                        cast.Time = static_cast<uint32_t>(time);
                    }
                    break;
                case SMSG_SPELL_FAILURE:
                    in.Get<uint8_t>();
                    cast.SpellId = in.Get<uint32_t>();
                    cast.Type = CastInfo::Failed;
                    break;
                case MSG_CHANNEL_START:
                    cast.SpellId = in.Get<uint32_t>();
                    cast.Time = in.Get<uint32_t>();
                    cast.Type = CastInfo::Channel;
                    break;
                case MSG_CHANNEL_UPDATE:
                    if (!in.Get<uint32_t>())
                        cast.Type = CastInfo::ChannelEnd;
                    break;
                default:
                    break;
            }
        }
        catch (std::out_of_range const&)
        {
            return CastInfo();
        }
        return cast;
    }

    Effect ReadEffect(PacketTemplate const& packet)
    {
        // Same values as AuraType in the core.
        constexpr uint32_t PERIODIC_DAMAGE = 3;
        constexpr uint32_t PERIODIC_HEAL = 8;
        constexpr uint32_t PERIODIC_HEAL_PERCENT = 20;
        constexpr uint32_t PERIODIC_DAMAGE_PERCENT = 89;

        bool const isSwing = packet.Opcode == SMSG_ATTACKERSTATEUPDATE;
        std::size_t const guids = isSwing ? 1 : 0;
        if ((!isSwing && packet.Opcode != SMSG_SPELLNONMELEEDAMAGELOG && packet.Opcode != SMSG_SPELLHEALLOG
            && packet.Opcode != SMSG_PERIODICAURALOG) || packet.Parts.size() < guids + 3
            || packet.Parts[guids + 2].Type != PacketPart::Bytes)
            return Effect();

        Effect effect;
        std::vector<uint8_t> const& data = packet.Parts[guids + 2].Data;
        Reader in(data.data(), data.size());
        try
        {
            if (isSwing)
                effect.Amount = in.Get<uint32_t>();
            else
            {
                effect.SpellId = in.Get<uint32_t>();
                if (packet.Opcode == SMSG_PERIODICAURALOG)
                {
                    in.Get<uint32_t>();                     // count, always one
                    uint32_t const aura = in.Get<uint32_t>();
                    effect.Periodic = true;
                    effect.Heals = aura == PERIODIC_HEAL || aura == PERIODIC_HEAL_PERCENT;
                    if (!effect.Heals && aura != PERIODIC_DAMAGE && aura != PERIODIC_DAMAGE_PERCENT)
                        return Effect();
                }
                else
                    effect.Heals = packet.Opcode == SMSG_SPELLHEALLOG;
                effect.Amount = in.Get<uint32_t>();
                if (effect.Heals)
                    effect.Amount -= std::min(effect.Amount, in.Get<uint32_t>());
            }
        }
        catch (std::out_of_range const&)
        {
            return Effect();
        }

        // A swing names the attacker first, everything else the victim.
        effect.Source = packet.Parts[isSwing ? guids : guids + 1].Guid;
        effect.Target = packet.Parts[isSwing ? guids + 1 : guids].Guid;
        return effect;
    }

    bool ParseAuras(uint8_t const* data, std::size_t size, uint64_t& target,
        std::vector<std::pair<uint8_t, AuraInfo>>& auras)
    {
        try
        {
            Reader in(data, size);
            target = in.GetPackedGuid();
            while (in.Left())
            {
                uint8_t const slot = in.Get<uint8_t>();
                AuraInfo aura;
                aura.SpellId = in.Get<uint32_t>();
                if (aura.SpellId)
                {
                    aura.Flags = in.Get<uint8_t>();
                    aura.Level = in.Get<uint8_t>();
                    aura.Stack = in.Get<uint8_t>();
                    if (!(aura.Flags & AURA_FLAG_CASTER))
                        aura.Caster = in.GetPackedGuid();
                    if (aura.Flags & AURA_FLAG_DURATION)
                    {
                        aura.MaxDuration = in.Get<uint32_t>();
                        aura.Duration = in.Get<uint32_t>();
                    }
                }
                auras.emplace_back(slot, aura);
            }
            return true;
        }
        catch (std::out_of_range const&)
        {
            return false;
        }
    }

    bool IsGuidField(uint8_t typeId, uint16_t index)
    {
        if (index == OBJECT_FIELD_GUID)
            return true;

        switch (typeId)
        {
            case 4:                                         // player
                if (index == PLAYER_DUEL_ARBITER)
                    return true;
                [[fallthrough]];
            case 3:                                         // creature
                switch (index)
                {
                    case UNIT_FIELD_CHARM:
                    case UNIT_FIELD_SUMMON:
                    case UNIT_FIELD_CHARMEDBY:
                    case UNIT_FIELD_SUMMONEDBY:
                    case UNIT_FIELD_CREATEDBY:
                    case UNIT_FIELD_TARGET:
                    case UNIT_FIELD_CHANNEL_OBJECT:
                        return true;
                    default:
                        return false;
                }
            case 5:                                         // game object
                return index == OBJECT_FIELD_CREATED_BY;
            case 6:                                         // dynamic object
                return index == DYNAMICOBJECT_CASTER;
            default:
                return false;
        }
    }
}
