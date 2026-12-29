// Standalone tests for the part of the module that does not need a running server.
// See README.md for the build command.

#include "Opcodes.h"
#include "ReplayData.h"
#include "UpdateFields.h"
#include <cstdio>
#include <fstream>
#include <iterator>
#include <cstdlib>
#include <random>

using namespace RaidReplay;

#define CHECK(condition) \
    do { if (!(condition)) { std::printf("FAILED line %d: %s\n", __LINE__, #condition); std::exit(1); } } while (0)

namespace
{
    constexpr uint64_t PLAYER = 0x1D119;
    constexpr uint64_t BOSS = 0xF150008F0400002AULL;        // vehicle, entry 36612

    void PutPacked(Writer& out, uint64_t guid)
    {
        uint8_t mask = 0;
        Writer bytes;
        for (int i = 0; i < 8; ++i)
            if (uint8_t const byte = static_cast<uint8_t>(guid >> (i * 8)))
            {
                mask |= 1 << i;
                bytes.Put(byte);
            }
        out.Put(mask);
        out.PutBytes(bytes.Data().data(), bytes.Data().size());
    }

    std::vector<uint64_t> Guids(PacketTemplate const& packet)
    {
        std::vector<uint64_t> guids;
        for (PacketPart const& part : packet.Parts)
            if (part.Type == PacketPart::PackedGuid || part.Type == PacketPart::RawGuid)
                guids.push_back(part.Guid);
        return guids;
    }

    /// Glues a template back together without changing guids.
    std::vector<uint8_t> Glue(PacketTemplate const& packet)
    {
        Writer out;
        for (PacketPart const& part : packet.Parts)
        {
            if (part.Type == PacketPart::Bytes)
                out.PutBytes(part.Data.data(), part.Data.size());
            else if (part.Type == PacketPart::PackedGuid)
                PutPacked(out, part.Guid);
            else if (part.Type == PacketPart::RawGuid)
                out.Put(part.Guid);
            else
                out.Put(uint32_t(777));
        }
        return out.Data();
    }

    Writer SpellGo()
    {
        Writer out;
        PutPacked(out, BOSS);
        PutPacked(out, BOSS);
        out.Put(uint8_t(0));
        out.Put(uint32_t(69146));
        out.Put(uint32_t(0x100));
        out.Put(uint32_t(777));
        out.Put(uint8_t(2));
        out.Put(PLAYER);
        out.Put(PLAYER + 1);
        out.Put(uint8_t(2));
        out.Put(PLAYER + 2);
        out.Put(uint8_t(11));                               // reflect carries one more byte
        out.Put(uint8_t(4));
        out.Put(PLAYER + 3);
        out.Put(uint8_t(1));
        out.Put(uint32_t(0x2 | 0x40));                      // unit and destination
        PutPacked(out, PLAYER);
        PutPacked(out, 0);
        out.Put(1.f);
        out.Put(2.f);
        out.Put(3.f);
        out.Put(uint32_t(100));                             // power left
        return out;
    }

    void TestPackets()
    {
        PacketTemplate packet;
        Writer const go = SpellGo();
        CHECK(ParsePacket(SMSG_SPELL_GO, go.Data().data(), go.Data().size(), packet));
        CHECK((Guids(packet) == std::vector<uint64_t>{ BOSS, BOSS, PLAYER, PLAYER + 1, PLAYER + 2, PLAYER + 3,
            PLAYER, 0 }));
        CHECK(Glue(packet) == go.Data());

        CastInfo const done = ReadCast(packet);
        CHECK(done.Type == CastInfo::Done && done.SpellId == 69146);
        std::vector<uint8_t> triggered = go.Data();
        triggered[2 * 6 + 1 + 4] |= 1;                       // flags follow two packed guids, a counter and the spell
        CHECK(ParsePacket(SMSG_SPELL_GO, triggered.data(), triggered.size(), packet));
        CHECK(ReadCast(packet).Type == CastInfo::None);

        // Cutting the packet anywhere before its optional tail must be noticed, never read past the end.
        for (std::size_t size = 0; size < go.Data().size() - 4; ++size)
            CHECK(!ParsePacket(SMSG_SPELL_GO, go.Data().data(), size, packet));

        Writer move;
        PutPacked(move, BOSS);
        move.Put(uint8_t(0));
        move.Put(1.f);
        move.Put(2.f);
        move.Put(3.f);
        move.Put(uint32_t(777));
        move.Put(uint8_t(3));                               // facing a target
        move.Put(PLAYER);
        move.Put(uint32_t(0));
        move.Put(uint32_t(1500));
        move.Put(uint32_t(1));
        move.Put(4.f);
        move.Put(5.f);
        move.Put(6.f);
        CHECK(ParsePacket(SMSG_MONSTER_MOVE, move.Data().data(), move.Data().size(), packet));
        CHECK((Guids(packet) == std::vector<uint64_t>{ BOSS, PLAYER }));
        CHECK(Glue(packet) == move.Data());

        // At double speed only the duration may change.
        std::vector<uint8_t> expected = move.Data();
        uint32_t const half = 750;
        std::memcpy(expected.data() + expected.size() - 20, &half, 4);
        ScaleDurations(packet, 2.f);
        CHECK(Glue(packet) == expected);

        Writer cast;
        PutPacked(cast, BOSS);
        PutPacked(cast, BOSS);
        cast.Put(uint8_t(1));
        cast.Put(uint32_t(69076));
        cast.Put(uint32_t(2));
        cast.Put(int32_t(3000));
        cast.Put(uint32_t(0));
        CHECK(ParsePacket(SMSG_SPELL_START, cast.Data().data(), cast.Data().size(), packet));
        CastInfo info = ReadCast(packet);
        CHECK(info.Type == CastInfo::Start && info.Caster == BOSS && info.SpellId == 69076 && info.Time == 3000);
        ScaleDurations(packet, 4.f);
        CHECK(ReadCast(packet).Time == 750);
        expected = cast.Data();
        uint32_t const quarter = 750;
        std::memcpy(expected.data() + expected.size() - 8, &quarter, 4);
        CHECK(Glue(packet) == expected);

        Writer yell;
        yell.Put(uint8_t(0x0E));
        yell.Put(int32_t(0));
        yell.Put(BOSS);
        yell.Put(uint32_t(0));
        yell.Put(uint32_t(5));
        yell.PutBytes(reinterpret_cast<uint8_t const*>("Boss"), 5);
        yell.Put(uint64_t(0));
        yell.Put(uint32_t(3));
        yell.PutBytes(reinterpret_cast<uint8_t const*>("Hi"), 3);
        yell.Put(uint8_t(0));
        CHECK(ParsePacket(SMSG_MESSAGECHAT, yell.Data().data(), yell.Data().size(), packet));
        CHECK(Glue(packet) == yell.Data());

        std::vector<uint8_t> say = yell.Data();
        say[0] = 0x01;                                      // a player talking
        CHECK(!ParsePacket(SMSG_MESSAGECHAT, say.data(), say.size(), packet));
        CHECK(!ParsePacket(SMSG_LOGIN_VERIFY_WORLD, say.data(), say.size(), packet));
    }

    void TestAuras()
    {
        Writer out;
        PutPacked(out, PLAYER);
        out.Put(uint8_t(3));
        out.Put(uint32_t(69146));
        out.Put(uint8_t(0x20 | 0x80));                      // has a caster and a duration
        out.Put(uint8_t(83));
        out.Put(uint8_t(2));
        PutPacked(out, BOSS);
        out.Put(uint32_t(8000));
        out.Put(uint32_t(6000));
        out.Put(uint8_t(4));
        out.Put(uint32_t(0));                               // slot 4 is cleared

        uint64_t target = 0;
        std::vector<std::pair<uint8_t, AuraInfo>> auras;
        CHECK(ParseAuras(out.Data().data(), out.Data().size(), target, auras));
        CHECK(target == PLAYER && auras.size() == 2);
        CHECK(auras[0].second.Caster == BOSS && auras[0].second.Duration == 6000);
        CHECK(auras[1].first == 4 && auras[1].second.SpellId == 0);
        CHECK(!ParseAuras(out.Data().data(), out.Data().size() - 2, target, auras));
    }

    void TestGuids()
    {
        GuidMapper mapper;
        CHECK(mapper.Map(0) == 0);
        CHECK(mapper.Map(PLAYER) != PLAYER && mapper.Map(PLAYER) == mapper.Map(PLAYER));
        CHECK(mapper.Map(PLAYER) >> 48 == 0);
        // The client reads the creature entry out of the guid, so it has to survive.
        CHECK((mapper.Map(BOSS) >> 24) == (BOSS >> 24) && mapper.Map(BOSS) != BOSS);
        CHECK(mapper.Map(PLAYER + 1) != mapper.Map(PLAYER));
    }

    ObjectState MakeObject(uint8_t type, uint16_t fields)
    {
        ObjectState object;
        object.TypeId = type;
        object.Fields.assign(fields, 0);
        object.Fields[UNIT_FIELD_HEALTH] = 1000;
        object.Speeds.fill(7.f);
        return object;
    }

    bool Same(WorldState const& a, WorldState const& b)
    {
        if (a.Objects.size() != b.Objects.size() || a.Names.size() != b.Names.size())
            return false;
        for (auto const& [guid, object] : a.Objects)
        {
            auto const itr = b.Objects.find(guid);
            if (itr == b.Objects.end() || itr->second.Fields != object.Fields || !(itr->second.Pos == object.Pos)
                || itr->second.Auras.size() != object.Auras.size() || itr->second.Speeds != object.Speeds)
                return false;
        }
        return true;
    }

    void TestFight(char const* path)
    {
        // Ten minutes with 25 players and a boss, busier than a real fight.
        std::mt19937 random(7);
        EventLog log;
        Header header;
        header.MapId = 631;
        header.BossName = "Лорд Ребрад";
        header.Duration = 600000;
        header.Leader = 7;
        header.Accounts = { 3, 7, 12 };

        for (uint64_t i = 0; i < 25; ++i)
        {
            log.AddName(0, PLAYER + i, { "Гравець" + std::to_string(i), 1, 0, 1 });
            log.AddCreate(0, PLAYER + i, MakeObject(4, PLAYER_FIELD_PAD_0));
        }
        log.AddCreate(0, BOSS, MakeObject(3, UNIT_END));

        Writer const go = SpellGo();
        PacketTemplate packet;
        CHECK(ParsePacket(SMSG_SPELL_GO, go.Data().data(), go.Data().size(), packet));

        for (uint32_t time = 100; time <= header.Duration; time += 100)
        {
            for (uint64_t i = 0; i < 25; ++i)
            {
                log.AddValues(time, PLAYER + i, { { uint16_t(UNIT_FIELD_HEALTH), uint32_t(random() % 1000) } });
                if (random() % 5 == 0)
                {
                    Motion motion;
                    motion.X = float(random() % 100);
                    log.AddMove(time, PLAYER + i, MoveKind::Normal, motion);
                }
                if (random() % 10 == 0)
                    log.AddPacket(time, packet);
                if (random() % 20 == 0)
                {
                    AuraInfo aura;
                    aura.SpellId = random() % 3;
                    log.AddAuras(time, PLAYER + i, false, { { uint8_t(random() % 8), aura } });
                }
            }
            if (time == 300000)
                log.AddRemove(time, BOSS);
        }

        CHECK(SaveRecording(path, header, log.Data()));
        Recording recording;
        recording.Info.Id = 5;
        CHECK(LoadRecording(path, recording));
        CHECK(recording.Info.Id == 5 && recording.Info.BossName == header.BossName);
        CHECK(recording.Events == log.Data());
        CHECK(recording.Roster.size() == 25);

        // Jumping to a moment must give exactly what playing up to it gives.
        CHECK(recording.Keyframes.size() > 50);
        for (uint32_t target : { 0u, 1u, 99u, 100u, 10000u, 10099u, 10100u, 299999u, 300000u, 599999u, 600000u })
        {
            WorldState played;
            std::size_t offset = 0;
            Event event;
            while (recording.PeekTime(offset) <= target && recording.Next(offset, event))
                played.Apply(event);
            WorldState jumped;
            CHECK(jumped.Rebuild(recording, target) == offset);
            CHECK(Same(played, jumped));
            CHECK((jumped.Objects.count(BOSS) == 1) == (target < 300000));
        }

        Header loaded;
        CHECK(LoadHeader(path, loaded) && loaded.MapId == 631);
        CHECK(loaded.Leader == 7 && loaded.Accounts == header.Accounts && !loaded.IsOldFormat);
        Header shared = loaded;
        shared.Author = 77;
        shared.Guests = { PLAYER + 100, PLAYER + 200 };
        CHECK(RewriteHeader(path, shared) && LoadRecording(path, recording));
        CHECK(recording.Info.Guests == shared.Guests && recording.Info.Accounts == header.Accounts
            && recording.Events == log.Data());
        CHECK(LoadHeader(path, loaded) && loaded.Guests == shared.Guests
            && loaded.Author == 77);
        CHECK(!RewriteHeader(std::string(path) + ".missing", shared));

        // Written over an existing file, and without a single event.
        CHECK(SaveRecording(path, header, {}) && LoadRecording(path, recording) && recording.Events.empty());
        CHECK(SaveRecording(path, header, log.Data()));
        std::ifstream file(path, std::ios::binary | std::ios::ate);
        std::printf("10 minutes, 25 players: %zu KB, %zu KB on disk\n", log.Data().size() / 1024,
            static_cast<std::size_t>(file.tellg()) / 1024);
        file.seekg(0);
        std::vector<char> packed((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
        file.close();
        for (int round = 0; round < 60; ++round)            // damage inside the compressed part
        {
            std::vector<char> bad = packed;
            if (round % 2)
                bad.resize(random() % bad.size());
            else
                bad[100 + random() % (bad.size() - 100)] ^= char(1 + random() % 255);
            std::ofstream(std::string(path) + ".cut", std::ios::binary).write(bad.data(), std::streamsize(bad.size()));
            CHECK(!LoadRecording(std::string(path) + ".cut", recording));
        }

        // Damaged files must be refused, not crash the server.
        std::vector<uint8_t> data = log.Data();
        data.resize(data.size() - 3);
        CHECK(SaveRecording(std::string(path) + ".cut", header, data));
        CHECK(!LoadRecording(std::string(path) + ".cut", recording));
        std::vector<uint8_t> small(log.Data().begin(), log.Data().begin() + 20000);
        for (int round = 0; round < 3000; ++round)
        {
            Recording broken;
            broken.Events = small;
            for (int i = 0; i < 5; ++i)
                broken.Events[random() % broken.Events.size()] = uint8_t(random());
            try
            {
                WorldState state;
                state.Rebuild(broken, 0xFFFFFFFE);
            }
            catch (std::out_of_range const&) { }
        }
        std::remove(path);
        std::remove((std::string(path) + ".cut").c_str());
    }
}

/// Recordings made before version 2 must still open, and give the same after being written again.
void TestOldFile(char const* path)
{
    Recording old;
    CHECK(LoadRecording(path, old) && !old.Events.empty());
    CHECK(SaveRecording("replay_test_new.rpl", old.Info, old.Events));
    Recording fresh;
    CHECK(LoadRecording("replay_test_new.rpl", fresh) && !fresh.Info.IsOldFormat && fresh.Events == old.Events);
    CHECK(fresh.Info.BossName == old.Info.BossName && fresh.Roster == old.Roster);
    std::remove("replay_test_new.rpl");
}

int main(int count, char** arguments)
{
    for (int i = 1; i < count; ++i)
        TestOldFile(arguments[i]);
    TestPackets();
    TestAuras();
    TestGuids();
    TestFight("replay_test.rpl");
    std::printf("All tests passed\n");
}
