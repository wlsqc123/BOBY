// 실제 서버(TCPServer.exe)에 봇 4개로 접속해 게임을 진행하며 맵 로직을 확인하는 스모크 테스트
//
//   서버를 새로 실행한 뒤:  ServerSmokeTest --map Common/Map/boby_map.json [--ip 127.0.0.1] [--port 9000]
//
// 확인하는 것 (서버가 Common/Map/boby_map.json 을 그대로 쓰는지와 새 이동/충돌 로직):
//  1. 4명이 접속해서 로비 -> Ready -> 게임 시작, 방 안 번호 0~3 배정
//  2. 시작 위치, 오브젝트 14개 위치, 쓰지 않는 몬스터(17번)가 맵 데이터와 같은지
//  3. 동쪽으로 걸으면 닫힌 문(6번) 앞에서 정확히 멈춤
//  4. E 로 문을 열면 통과
//  5. 북쪽 바깥 벽에 막힌 뒤 비스듬히 밀면 벽을 따라 미끄러짐
//  6. 이동 후 높이가 지형 + playerHeightOffset (중력, 오르막)
//  7. 이동이 시간 기반인지: 입력을 30Hz 로 보내든 60Hz 로 보내든 1초에 같은 거리(초당 속도)를 감
//  8. 동시 부하: 봇 4개가 60Hz 로 동시에 이동, 사격하고 몬스터가 쫓아와 공격하는 동안
//     모든 입력에 응답이 오고, HP 0 인데 살아 있는 몬스터가 어떤 스냅샷에도 없음
//     (워커 스레드와 AI 스레드가 같은 방을 동시에 고치던 경합의 증상)
//  9. 입력 검증: 잘못된 무기 번호, 잘못된 아이템 요청, 크기가 틀린 패킷, 긴 방향 벡터,
//     사격 연타, --cheats 없이 누른 치트 키를 서버가 막고 계속 동작함
// 출력의 "SMOKE:" 줄은 CI 가 annotation 으로 남긴다.

#include "GameSession.h"

#include "../../Common/Map/World.h"
#include "../../Common/GameBalance.h"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

using namespace std::chrono_literals;

namespace
{
std::string g_ip = "127.0.0.1";
int g_port = 9000;
std::string g_mapPath = "Common/Map/boby_map.json";
mapdata::World g_world;
std::vector<GameSession *> g_all;
int g_failures = 0;

void Report(bool ok, const std::string &what)
{
    std::printf("SMOKE: %s %s\n", ok ? "PASS" : "FAIL", what.c_str());
    std::fflush(stdout);
    if (!ok)
        ++g_failures;
}

template <typename Pred>
bool PollUntil(Pred done, std::chrono::milliseconds timeout)
{
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline)
    {
        for (auto *s : g_all)
            s->Poll();
        if (done())
            return true;
        std::this_thread::sleep_for(2ms);
    }
    return false;
}

Vector3 Normalize(float x, float z)
{
    const float len = std::sqrt(x * x + z * z);
    return Vector3{x / len, 0.f, z / len};
}

// 입력 n 번을 보내고, 입력마다 서버가 그것을 반영한 뒤의 스냅샷을 받을 때까지 기다린다.
// 서버는 입력에 응답하지 않고 30Hz 로 스냅샷을 보내므로, 보낸 뒤 스냅샷 2개가 오면 반영된 상태다.
bool Send(GameSession &me, const KeyInput &in, const Vector3 &look, int n, std::chrono::milliseconds gap = 0ms)
{
    for (int i = 0; i < n; ++i)
    {
        const long long before = me.SnapshotsIn();
        me.SendInput(in, look, look, false);
        if (!PollUntil([&] { return me.SnapshotsIn() >= before + 2; }, 5000ms))
            return false;
        if (gap.count() > 0)
            std::this_thread::sleep_for(gap);
    }
    return true;
}

// seconds 동안 interval 간격으로 W 입력을 보낸다 (실제 클라이언트처럼). 서버 이동은 시간 기반이다.
void Walk(GameSession &me, const Vector3 &look, double seconds, std::chrono::milliseconds interval)
{
    KeyInput forward;
    forward.Key_W = true;
    const auto start = std::chrono::steady_clock::now();
    const auto end = start + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                                 std::chrono::duration<double>(seconds));
    auto next = start;
    while (std::chrono::steady_clock::now() < end)
    {
        me.SendInput(forward, look, look, false);
        next += interval;
        PollUntil([&] { return std::chrono::steady_clock::now() >= next; }, interval + 50ms);
    }
    // 마지막 입력까지 반영된 스냅샷을 받는다
    const long long before = me.SnapshotsIn();
    PollUntil([&] { return me.SnapshotsIn() >= before + 2; }, 5000ms);
}

// 살아 있을 때까지 (죽었으면 서버가 2초 뒤 시작 위치에서 되살린다) 빈 입력을 보내며 기다린다
bool WaitAlive(GameSession &me)
{
    const auto deadline = std::chrono::steady_clock::now() + 8s;
    while (std::chrono::steady_clock::now() < deadline)
    {
        Send(me, KeyInput{}, Vector3{1, 0, 0}, 1);
        const auto &p = me.Snapshot().players[me.MyIndex()];
        if (p.state != Dead && p.status.healthPoints > 0)
            return true;
        std::this_thread::sleep_for(50ms);
    }
    return false;
}

// 아무 키도 누르지 않은 입력을 시간 간격을 두고 보내서 중력이 자리 잡게 한다
bool Settle(GameSession &me)
{
    return Send(me, KeyInput{}, Vector3{1, 0, 0}, 20, 50ms);
}

const player_packet &Me(GameSession &me)
{
    return me.Snapshot().players[me.MyIndex()];
}

bool OnGround(GameSession &me, std::string *detail)
{
    const player_packet &p = Me(me);
    const float expected = g_world.GroundY(p.position.x, p.position.z, g_world.data.physics.playerHeightOffset);
    char buf[160];
    std::snprintf(buf, sizeof(buf), "y=%.2f expected ground+offset=%.2f", p.position.y, expected);
    *detail = buf;
    return std::fabs(p.position.y - expected) < 0.5f;
}

bool ParseArgs(int argc, char **argv)
{
    for (int i = 1; i < argc; ++i)
    {
        const std::string a = argv[i];
        if (a == "--ip" && i + 1 < argc)
            g_ip = argv[++i];
        else if (a == "--port" && i + 1 < argc)
            g_port = std::atoi(argv[++i]);
        else if (a == "--map" && i + 1 < argc)
            g_mapPath = argv[++i];
        else
        {
            std::printf("usage: ServerSmokeTest [--map Common/Map/boby_map.json] [--ip 127.0.0.1] [--port 9000]\n");
            return false;
        }
    }
    return true;
}
} // namespace

int main(int argc, char **argv)
{
    if (!ParseArgs(argc, argv))
        return 2;
    std::string error;
    if (!g_world.Load(g_mapPath, error))
    {
        std::printf("SMOKE: FAIL map load: %s\n", error.c_str());
        return 1;
    }
    if (!net::Startup())
        return 1;

    GameSession s0("p0"), s1("p1"), s2("p2"), s3("p3");
    g_all = {&s0, &s1, &s2, &s3};
    const char *names[] = {"smoke0", "smoke1", "smoke2", "smoke3"};

    // 1. 접속 -> 로비 -> Ready -> 게임 시작 (서버가 아직 뜨는 중일 수 있어 접속은 재시도)
    for (int i = 0; i < 4; ++i)
    {
        bool connected = false;
        for (int attempt = 0; attempt < 30 && !connected; ++attempt)
        {
            connected = g_all[i]->Connect(g_ip.c_str(), g_port, names[i], WeaponRifle);
            if (!connected)
                std::this_thread::sleep_for(500ms);
        }
        if (!connected)
        {
            Report(false, "connect to server");
            return 1;
        }
        // 로비 순서(= 방 안 번호)를 고정하려고 한 명씩 로비에 들어간 뒤 다음 사람이 접속
        PollUntil([&] { return g_all[i]->State() == SessionState::Lobby; }, 5000ms);
    }
    // 마지막 봇은 없는 무기 번호(7)로 Ready: 서버가 소총으로 바꿔야 한다 (예전에는 탄약 0, 공격력 0)
    for (int i = 0; i < 3; ++i)
        g_all[i]->SetReady(true, WeaponRifle);
    g_all[3]->SetReady(true, static_cast<WEAPON_TYPE>(7));
    const bool started = PollUntil([] {
        for (auto *s : g_all)
            if (s->State() != SessionState::InGame || s->MyIndex() < 0)
                return false;
        return true;
    }, 15000ms);
    Report(started, "4 players entered the game");
    if (!started)
        return 1;

    GameSession *me_ptr = nullptr;
    for (auto *s : g_all)
        if (s->MyIndex() == 0)
            me_ptr = s;
    Report(me_ptr != nullptr, "player index 0 assigned");
    if (!me_ptr)
        return 1;
    GameSession &me = *me_ptr;
    const mapdata::MapData &map = g_world.data;
    std::string detail;

    // 2. 첫 스냅샷: 시작 위치, 오브젝트, 비활성 몬스터
    Report(Send(me, KeyInput{}, Vector3{1, 0, 0}, 1), "first snapshot");
    {
        bool ok = true;
        for (int i = 0; i < MAX_NUM_PLAYER; ++i)
        {
            const auto &p = me.Snapshot().players[i];
            const mapdata::Vec2 sp = map.playerSpawns[i];
            ok = ok && std::fabs(p.position.x - sp.x) < 0.01f && std::fabs(p.position.z - sp.z) < 0.01f &&
                 std::fabs(p.position.y - g_world.GroundY(sp.x, sp.z, map.physics.playerHeightOffset)) < 0.5f;
        }
        Report(ok, "4 players at the map's spawn points, standing on the ground");

        int matched = 0;
        for (const auto &def : map.objects)
        {
            const mapdata::Vec3 c = g_world.ObjectCenter(def);
            const auto &o = me.Snapshot().interactions[def.slot];
            if (std::fabs(o.position.x - c.x) < 0.01f && std::fabs(o.position.y - c.y) < 0.01f &&
                std::fabs(o.position.z - c.z) < 0.01f)
                ++matched;
        }
        Report(matched == static_cast<int>(map.objects.size()),
               "objects placed from the map file (" + std::to_string(matched) + "/14)");

        // 없는 무기 번호(7)로 Ready 한 봇은 소총(탄약 30, 공격 간격 0.15초)으로 시작해야 한다
        const auto &bw = me.Snapshot().players[g_all[3]->MyIndex()];
        Report(bw.ammoCount == 30 && std::fabs(bw.status.attackSpeed - 0.15f) < 1e-4f,
               "unknown weapon id in the lobby falls back to the rifle (ammo " + std::to_string(bw.ammoCount) + ")");

        const auto &npc17 = me.Snapshot().npcs[17];
        Report(npc17.healthPoints == 0 && npc17.position.x == -1000.f, "inactive monster 17 is dead and off the map");
    }

    // 3. 동쪽으로 걸으면 닫힌 시작방 문(6번) 앞에서 멈춤
    const mapdata::MapObject &door = map.objects[6];
    const mapdata::Aabb door_box = g_world.ObjectBox(door);
    const float half_x = map.physics.playerHalfExtents.x;
    Walk(me, Vector3{1, 0, 0}, 900.0 / balance::kPlayerSpeed, 16ms); // 문까지 약 610, 900 만큼 걷는다
    Settle(me);
    {
        const auto &p = Me(me).position;
        const float expected_x = door_box.min.x - half_x;
        char buf[160];
        std::snprintf(buf, sizeof(buf), "x=%.2f (expected %.2f), z=%.2f", p.x, expected_x, p.z);
        Report(std::fabs(p.x - expected_x) < 0.1f && std::fabs(p.z - map.playerSpawns[0].z) < 0.01f,
               std::string("walking east stops at the closed door: ") + buf);
        {
            const bool grounded = OnGround(me, &detail); // detail 을 채운 뒤 메시지를 만든다
            Report(grounded, "on the ground after walking: " + detail);
        }
    }

    // 4. E 로 문을 열고 통과
    KeyInput use;
    use.Key_E = true;
    Send(me, use, Vector3{1, 0, 0}, 1);
    Report(me.Snapshot().interactions[6].isInteracting, "E opens the start room door");
    Walk(me, Vector3{1, 0, 0}, 2.0, 16ms);
    Settle(me);
    {
        const float x = Me(me).position.x;
        Report(x > door_box.max.x + half_x + 100.f, "walked through the open door: x=" + std::to_string(x));
        {
            const bool grounded = OnGround(me, &detail); // detail 을 채운 뒤 메시지를 만든다
            Report(grounded, "on the ground past the door: " + detail);
        }
    }

    // 7. 시간 기반 이동: 같은 1초 동안 30Hz 와 60Hz 로 입력을 보내도 이동 거리가 같아야 한다
    //    (예전처럼 "입력 1번당 5" 였다면 30Hz 의 이동 거리가 60Hz 의 절반)
    {
        const float speed = balance::kPlayerSpeed; // player_status::speed 기본값 (초당)
        float distances[2];
        const std::chrono::milliseconds intervals[2] = {33ms, 16ms};
        for (int k = 0; k < 2; ++k)
        {
            Settle(me);
            const auto before = Me(me).position;
            Walk(me, Vector3{1, 0, 0}, 1.0, intervals[k]);
            const auto after = Me(me).position;
            distances[k] = std::sqrt((after.x - before.x) * (after.x - before.x) +
                                     (after.z - before.z) * (after.z - before.z));
        }
        char buf[200];
        std::snprintf(buf, sizeof(buf), "1s walk: %.1f at 30Hz, %.1f at 60Hz (expected about %.0f)", distances[0],
                      distances[1], speed);
        const bool ok = std::fabs(distances[0] - speed) < speed * 0.15f && std::fabs(distances[1] - speed) < speed * 0.15f;
        Report(ok, std::string("movement is time-based: ") + buf);
    }

    // 5. 북쪽 바깥 벽에 막힌 뒤 비스듬히 밀면 벽을 따라 미끄러짐
    Walk(me, Vector3{0, 0, 1}, 2.0, 16ms);
    Settle(me);
    float wall_z = 0.f;
    for (const auto &w : map.walls)
        if (w.name == "north outer wall")
            wall_z = w.line - map.tiles.thickness * 0.5f - map.physics.playerHalfExtents.z;
    {
        const auto &p = Me(me).position;
        Report(std::fabs(p.z - wall_z) < 0.1f,
               "walking north stops at the outer wall: z=" + std::to_string(p.z) + " expected " + std::to_string(wall_z));
    }
    {
        const float x_before = Me(me).position.x;
        Walk(me, Normalize(1, 1), 450.0 / balance::kPlayerSpeed, 16ms); // x 쪽으로 약 450 * 0.707 = 318
        Settle(me);
        const auto &p = Me(me).position;
        Report(p.z <= wall_z + 0.1f && p.x - x_before > 250.f,
               "pushing diagonally slides along the wall: dx=" + std::to_string(p.x - x_before) +
                   " z=" + std::to_string(p.z));
        {
            const bool grounded = OnGround(me, &detail); // detail 을 채운 뒤 메시지를 만든다
            Report(grounded, "on the ground after sliding: " + detail);
        }
    }

    // 8. 동시 부하
    {
        const auto start = std::chrono::steady_clock::now();
        const auto duration = 8s;
        long long sent[4] = {0, 0, 0, 0};
        long long base[4];
        for (int i = 0; i < 4; ++i)
            base[i] = g_all[i]->SnapshotsIn();
        const long long bytes_before = me.BytesIn();
        long long snapshots_checked = 0, zombies = 0;
        int tick = 0;
        auto next = start;
        while (std::chrono::steady_clock::now() - start < duration)
        {
            for (int i = 0; i < 4; ++i)
            {
                GameSession &s = *g_all[i];
                if (!s.HasSnapshot())
                    continue;
                const auto &snap = s.Snapshot();
                const auto &pos = snap.players[s.MyIndex()].position;
                // 가장 가까운 살아 있는 몬스터를 조준해서 쏜다
                int target = -1;
                float best = 1e30f;
                for (int n = 0; n < MAX_NUM_OBJECT; ++n)
                {
                    const auto &npc = snap.npcs[n];
                    if (npc.healthPoints <= 0)
                        continue;
                    const float dx = npc.position.x - pos.x, dz = npc.position.z - pos.z;
                    if (dx * dx + dz * dz < best)
                    {
                        best = dx * dx + dz * dz;
                        target = n;
                    }
                }
                Vector3 aim{1, 0, 0};
                if (target >= 0)
                {
                    const auto &t = snap.npcs[target].position;
                    float ax = t.x - pos.x, ay = t.y - (pos.y + 20.f), az = t.z - pos.z;
                    const float len = std::sqrt(ax * ax + ay * ay + az * az);
                    if (len > 1e-3f)
                        aim = Vector3{ax / len, ay / len, az / len};
                }
                KeyInput in;
                // 방 번호 0 은 동쪽으로 걸어가 시작방 앞 몬스터(0번 구역)에게 다가간다. 나머지는 제자리에서 사격.
                in.Key_W = s.MyIndex() == 0;
                s.SendInput(in, Vector3{1, 0, 0}, aim, tick % 3 == 0);
                ++sent[i];
            }
            ++tick;
            next += 16ms;
            while (std::chrono::steady_clock::now() < next)
            {
                for (auto *s : g_all)
                    s->Poll();
                std::this_thread::sleep_for(1ms);
            }
            // 받은 스냅샷마다 검사: HP 0 인 몬스터는 반드시 Dead 상태여야 한다
            for (auto *s : g_all)
            {
                if (!s->HasSnapshot())
                    continue;
                ++snapshots_checked;
                for (const auto &npc : s->Snapshot().npcs)
                    if (npc.healthPoints <= 0 && npc.state != Dead)
                        ++zombies;
            }
        }
        // 서버는 입력과 관계없이 30Hz 로 방 전체에 스냅샷을 보낸다: 8초면 봇마다 약 240개
        const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        long long fewest = 1LL << 40;
        for (int i = 0; i < 4; ++i)
            fewest = (std::min)(fewest, g_all[i]->SnapshotsIn() - base[i]);
        const double per_second = fewest / seconds;
        const double kb_per_second = (me.BytesIn() - bytes_before) / seconds / 1024.0;
        long long total_sent = sent[0] + sent[1] + sent[2] + sent[3];
        int killed = 0;
        for (const auto &npc : me.Snapshot().npcs)
            killed += npc.healthPoints <= 0 ? 1 : 0;
        char load[220];
        std::snprintf(load, sizeof(load),
                      "concurrent load: %lld inputs from 4 bots in %.1fs; each bot got >= %.1f snapshots/s, "
                      "last snapshot %d bytes, %.1f KB/s per client (old: 2840 bytes per input)",
                      total_sent, seconds, per_second, me.LastSnapshotBytes(), kb_per_second);
        Report(per_second > 24.0 && per_second < 36.0 && me.LastSnapshotBytes() < 1000, load);
        Report(zombies == 0, "no monster with hp 0 outside the Dead state (" + std::to_string(snapshots_checked) +
                                 " snapshots checked, " + std::to_string(killed) + " monsters dead at the end)");
    }

    // 9. 입력 검증
    {
        // 앞의 부하 구간에서 몬스터에게 죽었을 수 있으니 부활(2초)까지 기다린다
        WaitAlive(me);

        // 잘못된 아이템 요청: 문 슬롯, 범위 밖, 음수 아이템, 닫힌 상자. 예전 서버는 첫 요청에서 종료됐다.
        const int cases[][2] = {{6, 0}, {999, 0}, {-1, 0}, {0, -5}, {0, 0}};
        for (const auto &c : cases)
        {
            cs_ingame_packet p{};
            p.size = sizeof(p);
            p.type = CS_INGAME_PACKET;
            p.playerId = me.MyIndex();
            p.lookDirection = Vector3{1, 0, 0};
            p.cameraLook = Vector3{1, 0, 0};
            p.item.doSend = true;
            p.item.chestId = c[0];
            p.item.itemId = c[1];
            me.SendRaw(&p, sizeof(p));
        }
        const long long before = me.SnapshotsIn();
        Report(PollUntil([&] { return me.SnapshotsIn() >= before + 5; }, 5000ms) &&
                   Send(me, KeyInput{}, Vector3{1, 0, 0}, 1),
               "bad item requests (door slot, out of range, negative, closed chest) are ignored, server keeps running");

        // 크기가 틀린 패킷(8바이트)은 버려지고, 연결은 유지되며 다음 정상 입력은 처리된다
        const int short_packet[2] = {8, CS_INGAME_PACKET};
        me.SendRaw(short_packet, sizeof(short_packet));
        const auto before_short = Me(me).position;
        KeyInput step;
        step.Key_W = true;
        const bool answered_normal = Send(me, step, Vector3{1, 0, 0}, 3, 20ms);
        const auto after_short = Me(me).position;
        Report(answered_normal && me.Connected() &&
                   (after_short.x != before_short.x || after_short.z != before_short.z || Me(me).state == Dead),
               "a packet with the wrong size is dropped and the next input still works");

        // 입력을 보내지 않는 클라이언트도 상태를 받는다 (예전에는 입력에 대한 응답으로만 받았다)
        {
            GameSession &idle = *g_all[3];
            const long long idle_before = idle.SnapshotsIn();
            PollUntil([] { return false; }, 1000ms);
            const long long got = idle.SnapshotsIn() - idle_before;
            Report(got >= 20, "a client that sends no input still gets snapshots: " + std::to_string(got) + " in 1s");
        }

        // 길이 10 방향 벡터로 1초 걸어도 정상 속도 (예전에는 10배).
        // 걷는 도중 몬스터에게 죽으면 거리를 잴 수 없으니 살아서 끝난 시도만 쓴다 (최대 3번)
        float walked = 0.f;
        for (int attempt = 0; attempt < 3; ++attempt)
        {
            WaitAlive(me);
            Settle(me);
            const auto p0 = Me(me).position;
            Walk(me, Vector3{-10, 0, 0}, 1.0, 16ms);
            const auto &after = Me(me);
            const auto p1 = after.position;
            walked = std::sqrt((p1.x - p0.x) * (p1.x - p0.x) + (p1.z - p0.z) * (p1.z - p0.z));
            if (after.state != Dead && after.status.healthPoints > 0 && walked > 0.f)
                break;
            std::printf("[smoke] walk attempt %d interrupted (died or blocked), retrying\n", attempt + 1);
        }
        Report(walked > 200.f && walked < 400.f,
               "a length-10 look vector moves at normal speed: " + std::to_string(walked) + " in 1s");

        // 사격 연타: 재장전 후 1초 동안 60Hz 로 매번 사격 -> 소총(0.15초 간격)이면 10발 이하
        WaitAlive(me);
        KeyInput reload;
        reload.Key_R = true;
        Send(me, reload, Vector3{1, 0, 0}, 1);
        Send(me, KeyInput{}, Vector3{1, 0, 0}, 50, 50ms); // 재장전 2.2초
        const int ammo_before = Me(me).ammoCount;
        const auto spam_start = std::chrono::steady_clock::now();
        auto next = spam_start;
        while (std::chrono::steady_clock::now() - spam_start < 1s)
        {
            const long long b = me.SnapshotsIn();
            me.SendInput(KeyInput{}, Vector3{1, 0, 0}, Vector3{1, 0, 0}, true);
            PollUntil([&] { return me.SnapshotsIn() > b; }, 5000ms);
            next += 16ms;
            std::this_thread::sleep_until(next);
        }
        const int fired = ammo_before - Me(me).ammoCount;
        Report(ammo_before >= 20 && fired >= 3 && fired <= 10,
               "fire rate is limited: " + std::to_string(fired) + " shots from ~60 shoot packets in 1s (ammo was " +
                   std::to_string(ammo_before) + ")");

        // 치트 키 B: 서버를 --cheats 없이 띄웠으므로 순간이동하지 않음
        WaitAlive(me);
        Settle(me);
        const auto c0 = Me(me).position;
        const int zone0 = Me(me).zoneNumber;
        KeyInput cheat;
        cheat.Key_B = true;
        Send(me, cheat, Vector3{1, 0, 0}, 1);
        const auto c1 = Me(me).position;
        Report(std::fabs(c1.x - c0.x) < 1.f && std::fabs(c1.z - c0.z) < 1.f && Me(me).zoneNumber == zone0,
               "cheat key B does nothing without --cheats");
    }

    for (auto *s : g_all)
        s->Close("done");
    net::Cleanup();
    std::printf("SMOKE: %s (%d failure(s))\n", g_failures == 0 ? "ALL PASSED" : "FAILED", g_failures);
    return g_failures == 0 ? 0 : 1;
}
