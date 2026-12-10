// 패킷 테스터 핵심(PacketLog.h) 테스트: 패킷 해석, 16진수, 템플릿, 파일 기록
#include "PacketLog.h"

#include <cassert>
#include <cstdio>
#include <fstream>
#include <sstream>

using namespace packettester;

namespace
{
std::vector<unsigned char> Raw(const void *p, size_t n) { return Bytes(p, n); }

Entry Make(bool out, const std::vector<unsigned char> &b)
{
    PacketLog log;
    return log.Add(out, b.data(), static_cast<int>(b.size()), 0);
}

bool Has(const std::string &s, const char *part) { return s.find(part) != std::string::npos; }

void TestHex()
{
    std::vector<unsigned char> v;
    std::string err;
    assert(ParseHex("0C 00 00 00\n0x01,0x02 ab", v, err));
    assert(v.size() == 7 && v[0] == 0x0C && v[4] == 1 && v[5] == 2 && v[6] == 0xAB);
    assert(!ParseHex("0C 0", v, err) && Has(err, "odd"));
    assert(!ParseHex("zz", v, err) && Has(err, "hex digit"));
    assert(!ParseHex("  ", v, err));
    const unsigned char b[] = {1, 2, 255};
    assert(ToHex(b, 3) == "01 02 FF");
    std::vector<unsigned char> round;
    assert(ParseHex(ToHex(b, 3), round, err) && round == std::vector<unsigned char>(b, b + 3));
    std::vector<unsigned char> sized{0, 0, 0, 0, 7, 0, 0, 0, 9};
    FixSizeField(sized);
    int n;
    std::memcpy(&n, sized.data(), 4);
    assert(n == 9);
    assert(Has(HexDump(std::vector<unsigned char>(20, 0x41)), "0010  41 41 41 41"));
    std::printf("hex: ok\n");
}

void TestSummaries()
{
    // 같은 번호 3: 보내면 CS_READY, 받으면 SC_LOBBY
    assert(std::string(TypeName(true, 3)) == "CS_READY" && std::string(TypeName(false, 3)) == "SC_LOBBY");

    const auto login = MakeTemplate(0, "alice", WeaponSniper, -1);
    assert(login.size() == sizeof(cs_lobby_packet));
    assert(Has(Line(Make(true, login)), "CS_LOBBY") && Has(Summary(Make(true, login)), "name \"alice\" ready 0 weapon sniper"));
    assert(Has(Summary(Make(true, MakeTemplate(1, "alice", WeaponRifle, -1))), "ready 1"));
    assert(Has(Summary(Make(true, MakeTemplate(3, "a", WeaponRifle, 2))), "keys W"));
    assert(Has(Line(Make(true, MakeTemplate(4, "a", WeaponRifle, 2))), "CS_SHOOT"));
    assert(Has(Summary(Make(true, MakeTemplate(5, "a", WeaponRifle, 2))), "item request chest 0 item 0"));
    const auto bad = MakeTemplate(6, "a", WeaponRifle, 0);
    assert(bad.size() == 8 && Has(Summary(Make(true, bad)), "expected"));
    assert(Has(Summary(Make(true, MakeTemplate(7, "a", WeaponRifle, 0))), "size field 0 != 8"));

    sc_lobby_packet lobby;
    std::memset(&lobby, 0, sizeof(lobby));
    lobby.size = sizeof(lobby);
    lobby.type = SC_LOBBY_PACKET;
    std::snprintf(lobby.infos[0].name, MAX_NUM_NAME, "bob");
    lobby.infos[0].isReady = true;
    std::snprintf(lobby.infos[1].name, MAX_NUM_NAME, "eve");
    assert(Summary(Make(false, Raw(&lobby, sizeof(lobby)))) == "bob(ready), eve");

    sc_game_start_packet start = gamestate::Zeroed<sc_game_start_packet>();
    start.size = sizeof(start);
    start.type = SC_GAME_START_PACKET;
    start.playerIndex = 2;
    assert(Has(Summary(Make(false, Raw(&start, sizeof(start)))), "my index 2"));

    sc_snapshot_header h = gamestate::Zeroed<sc_snapshot_header>();
    h.tick = 42;
    h.players[1].healthPoints = 77;
    net_npc npc = gamestate::Zeroed<net_npc>();
    npc.id = 5;
    npc.state = Dead;
    const auto snap = gamestate::EncodeSnapshot(h, {npc}, {}, {});
    const Entry se = Make(false, snap);
    assert(Has(Summary(se), "tick 42 zone 0, 1 monsters changed"));
    assert(Has(Detail(se), "player 1  pos") && Has(Detail(se), "hp 77/") && Has(Detail(se), "monster 5") &&
           Has(Detail(se), "dead"));
    std::vector<unsigned char> broken = snap;
    broken.pop_back();
    FixSizeField(broken);
    assert(Has(Detail(Make(false, broken)), "does not match the counts"));

    sc_object_packet obj = gamestate::Zeroed<sc_object_packet>();
    obj.size = sizeof(obj);
    obj.type = SC_OBJECT_PACKET;
    obj.id = 6;
    obj.object.isInteracting = true;
    assert(Summary(Make(false, Raw(&obj, sizeof(obj)))) == "object 6 open, 0 items left");

    sc_shot_packet shot = gamestate::Zeroed<sc_shot_packet>();
    shot.size = sizeof(shot);
    shot.type = SC_SHOT_PACKET;
    shot.playerIndex = 3;
    shot.bullet[0].isInUse = true;
    shot.bullet[0].type = NPCType;
    assert(Has(Summary(Make(false, Raw(&shot, sizeof(shot)))), "player 3 hit: monster(0, 0, 0)"));

    sc_item_packet item{sizeof(sc_item_packet), SC_ITEM_PACKET, 1, ItemMaxHpUp};
    assert(Has(Summary(Make(false, Raw(&item, sizeof(item)))), "player 1 got item"));
    sc_game_end_packet end{sizeof(sc_game_end_packet), SC_GAME_END_PACKET, 321};
    assert(Summary(Make(false, Raw(&end, sizeof(end)))) == "play time 321 s");
    const int unknown[3] = {12, 99, 0};
    assert(Has(Line(Make(false, Raw(unknown, sizeof(unknown)))), "SC_?"));
    std::printf("summaries: ok\n");
}

void TestLogAndFile()
{
    PacketLog log(3);
    log.SetStartTime(1000);
    const auto in = MakeTemplate(2, "a", WeaponRifle, 0);
    sc_snapshot_header h = gamestate::Zeroed<sc_snapshot_header>();
    const auto snap = gamestate::EncodeSnapshot(h, {}, {}, {});
    sc_game_end_packet end{sizeof(sc_game_end_packet), SC_GAME_END_PACKET, 5};

    const std::string path = "packet_log_test.txt";
    assert(log.OpenFile(path));
    log.Add(true, in.data(), static_cast<int>(in.size()), 1500);
    log.Add(false, snap.data(), static_cast<int>(snap.size()), 1510); // 숨김: 파일에 안 씀
    const Entry &last = log.Add(false, reinterpret_cast<unsigned char *>(&end), sizeof(end), 2250);
    assert(last.timeMs == 1250 && last.type == SC_GAME_END_PACKET);
    log.Add(true, in.data(), static_cast<int>(in.size()), 2300);
    assert(log.Entries().size() == 3); // 용량 3
    assert(log.Count(true, CS_INGAME_PACKET) == 2 && log.Count(false, SC_SNAPSHOT_PACKET) == 1);
    assert(log.Bytes(false) == static_cast<long long>(snap.size() + sizeof(end)));
    log.CloseFile();

    std::ifstream f(path);
    std::stringstream ss;
    ss << f.rdbuf();
    const std::string text = ss.str();
    assert(Has(text, "CS_INGAME") && Has(text, "SC_GAME_END") && Has(text, "play time 5 s"));
    assert(!Has(text, "SC_SNAPSHOT"));
    assert(Has(text, "    0.500  ->"));

    log.showSnapshots = true;
    assert(log.SaveVisible("packet_log_saved.txt"));
    std::ifstream f2("packet_log_saved.txt");
    std::stringstream s2;
    s2 << f2.rdbuf();
    assert(Has(s2.str(), "SC_SNAPSHOT") || log.Entries().front().type != SC_SNAPSHOT_PACKET);
    std::remove(path.c_str());
    std::remove("packet_log_saved.txt");
    std::printf("log and file: ok\n");
}
} // namespace

int main()
{
    TestHex();
    TestSummaries();
    TestLogAndFile();
    std::printf("PacketLogTest: OK\n");
    return 0;
}
