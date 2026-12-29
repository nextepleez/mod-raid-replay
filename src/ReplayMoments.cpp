/*
 * mod-raid-replay: finds the moments of a fight that the time bar points out.
 * Released under GNU GPL v2, same as AzerothCore.
 */

#include "ReplayMoments.h"
#include "CreatureData.h"
#include "ObjectGuid.h"
#include "ObjectMgr.h"
#include "ReplayData.h"
#include "ReplayPlayback.h"
#include "UpdateFields.h"
#include <algorithm>
#include <map>
#include <tuple>
#include <unordered_map>

namespace RaidReplay
{
    namespace
    {
        constexpr uint32 SHORTEST_CAST = 1000;
        constexpr uint32 MAX_CASTS_OF_SPELL = 12;           // more often than that it is a filler, not an event
        constexpr uint32 RANK_BOSS = 3;
        constexpr uint32 RESULT_WINDOW = 4000;              // damage and healing this late still belong to the cast
        constexpr uint32 SAME_BLOW = 500;                   // hits closer than this are parts of one

        ObjectState const* Find(WorldState const& world, uint64 guid)
        {
            auto const itr = world.Objects.find(guid);
            return itr != world.Objects.end() && itr->second.IsUnit()
                && itr->second.Fields.size() > UNIT_FIELD_HEALTH ? &itr->second : nullptr;
        }

        bool IsAlive(WorldState const& world, uint64 guid)
        {
            ObjectState const* unit = Find(world, guid);
            return unit && unit->Fields[UNIT_FIELD_HEALTH];
        }

        bool IsBoss(WorldState const& world, uint64 guid)
        {
            ObjectState const* unit = Find(world, guid);
            if (!unit || unit->TypeId != TYPEID_UNIT)
                return false;
            CreatureTemplate const* creature = sObjectMgr->GetCreatureTemplate(unit->Fields[OBJECT_FIELD_ENTRY]);
            return creature && (creature->rank == RANK_BOSS || (creature->type_flags & CREATURE_TYPE_FLAG_BOSS_MOB));
        }

        /// Writes down what happens to everyone in the roster.
        class LogWriter
        {
        public:
            explicit LogWriter(std::vector<std::pair<uint64, NameInfo>> const& roster) : _logs(roster.size())
            {
                for (std::size_t i = 0; i < roster.size(); ++i)
                    _places[roster[i].first] = i;
            }

            void AddDeath(uint32 time, std::size_t who) { _logs[who].push_back({ time, LogLine::Died, 0, 0, 0 }); }

            void AddPacket(uint32 time, PacketTemplate const& packet, CastInfo const& cast)
            {
                if (cast.Type == CastInfo::Done && IsButtonPress(cast))
                {
                    if (auto const who = _places.find(cast.Caster); who != _places.end())
                    {
                        std::vector<LogLine>& log = _logs[who->second];
                        _last[{ who->second, cast.SpellId, DONE }] = log.size();
                        log.push_back({ time, LogLine::Cast, cast.SpellId, 0, 0 });
                    }
                    return;
                }

                Effect const effect = ReadEffect(packet);
                auto const source = _places.find(effect.Source);
                auto const target = _places.find(effect.Target);
                // Every tick of a spell and every swing of an own weapon would drown the rest.
                if (source != _places.end() && !effect.Periodic && effect.SpellId)
                    Add(time, source->second, effect, effect.Heals ? LogLine::Healing : LogLine::Damage, 0, RESULT_WINDOW);
                if (target == _places.end() || target == source)
                    return;
                if (!effect.Heals)
                    Add(time, target->second, effect, LogLine::Hurt, 0, SAME_BLOW);
                else if (source != _places.end() && !effect.Periodic && effect.Amount)
                    Add(time, target->second, effect, LogLine::Healed, static_cast<uint32>(source->second) + 1, SAME_BLOW);
            }

            std::vector<std::vector<LogLine>> Take() { return std::move(_logs); }

        private:
            static constexpr uint32 DONE = 0;

            void Add(uint32 time, std::size_t who, Effect const& effect, LogLine::Type kind, uint32 other, uint32 window)
            {
                std::vector<LogLine>& log = _logs[who];
                bool const done = kind == LogLine::Damage || kind == LogLine::Healing;
                uint32 const place = done ? DONE : uint32(kind) * 1000 + other;
                auto const [itr, first] = _last.try_emplace({ who, effect.SpellId, place }, log.size());
                if (!first)
                {
                    LogLine& line = log[itr->second];
                    if (time - line.Time <= window && (line.Kind == kind || line.Kind == LogLine::Cast))
                    {
                        line.Kind = kind;
                        line.Amount += effect.Amount;
                        return;
                    }
                    itr->second = log.size();
                }
                log.push_back({ time, kind, effect.SpellId, other, effect.Amount });
            }

            std::unordered_map<uint64, std::size_t> _places;
            std::vector<std::vector<LogLine>> _logs;
            std::map<std::tuple<std::size_t, uint32, uint32>, std::size_t> _last;   // whose, spell, kind: latest line
        };
    }

    void FindMoments(Recording& recording)
    {
        WorldState world;
        std::unordered_map<uint32, uint32> castsOf;
        std::vector<Moment> moments;
        auto const& roster = recording.Roster;
        LogWriter log(roster);

        std::size_t offset = 0;
        Event event;
        while (recording.Next(offset, event))
        {
            bool const mayDie = event.Type == EventType::Values && IsAlive(world, event.Guid);
            world.Apply(event);

            if (mayDie && !IsAlive(world, event.Guid))
            {
                auto const itr = std::find_if(roster.begin(), roster.end(),
                    [&](auto const& entry) { return entry.first == event.Guid; });
                if (itr != roster.end())
                {
                    log.AddDeath(event.Time, itr - roster.begin());
                    moments.push_back({ event.Time, Moment::Death, static_cast<uint32>(itr - roster.begin()) + 1 });
                }
                else if (IsBoss(world, event.Guid))
                    moments.push_back({ event.Time, Moment::BossDeath, 0 });
            }
            else if (event.Type == EventType::Packet)
            {
                CastInfo const cast = ReadCast(event.Packet);
                log.AddPacket(event.Time, event.Packet, cast);
                bool const isBar = cast.Type == CastInfo::Start || cast.Type == CastInfo::Channel;
                if (!isBar || cast.Time < SHORTEST_CAST || !IsBoss(world, cast.Caster))
                    continue;
                moments.push_back({ event.Time, Moment::Cast, cast.SpellId });
                ++castsOf[cast.SpellId];
            }
        }

        std::erase_if(moments, [&](Moment const& moment)
        {
            return moment.Kind == Moment::Cast && castsOf[moment.Value] > MAX_CASTS_OF_SPELL;
        });
        recording.Moments = std::move(moments);
        recording.Logs = log.Take();
    }
}
