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
// 출력의 "SMOKE:" 줄은 CI 가 annotation 으로 남긴다.

#include "GameSession.h"

#include "../../Common/Map/World.h"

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

// 입력 n 번을 보내고 그만큼 스냅샷을 받을 때까지 기다린다 (서버는 입력 1번에 스냅샷 1번)
bool Send(GameSession &me, const KeyInput &in, const Vector3 &look, int n, std::chrono::milliseconds gap = 0ms)
{
    for (int i = 0; i < n; ++i)
    {
        const long long before = me.SnapshotsIn();
        me.SendInput(in, look, look, false);
        if (!PollUntil([&] { return me.SnapshotsIn() > before; }, 5000ms))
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
        Send(me, forward, look, 1);
        next += interval;
        std::this_thread::sleep_until(next);
    }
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
    for (auto *s : g_all)
        s->SetReady(true, WeaponRifle);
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

        const auto &npc17 = me.Snapshot().npcs[17];
        Report(npc17.healthPoints == 0 && npc17.position.x == -1000.f, "inactive monster 17 is dead and off the map");
    }

    // 3. 동쪽으로 걸으면 닫힌 시작방 문(6번) 앞에서 멈춤
    const mapdata::MapObject &door = map.objects[6];
    const mapdata::Aabb door_box = g_world.ObjectBox(door);
    const float half_x = map.physics.playerHalfExtents.x;
    Walk(me, Vector3{1, 0, 0}, 3.0, 16ms); // 문까지 약 610, 초당 300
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
    //    (예전처럼 "입력 1번당 5" 였다면 30Hz 는 150, 60Hz 는 300)
    {
        const float speed = 300.f; // player_status::speed 기본값 (초당)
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
        Walk(me, Normalize(1, 1), 1.5, 16ms); // x 쪽으로 약 300 * 0.707 * 1.5 = 318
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
        const bool answered = PollUntil([&] {
            for (int i = 0; i < 4; ++i)
                if (g_all[i]->SnapshotsIn() - base[i] < sent[i])
                    return false;
            return true;
        }, 5000ms);
        long long total_sent = sent[0] + sent[1] + sent[2] + sent[3];
        int killed = 0;
        for (const auto &npc : me.Snapshot().npcs)
            killed += npc.healthPoints <= 0 ? 1 : 0;
        Report(answered, "concurrent load: " + std::to_string(total_sent) +
                             " inputs from 4 bots in 8s, every input answered with a snapshot");
        Report(zombies == 0, "no monster with hp 0 outside the Dead state (" + std::to_string(snapshots_checked) +
                                 " snapshots checked, " + std::to_string(killed) + " monsters dead at the end)");
    }

    for (auto *s : g_all)
        s->Close("done");
    net::Cleanup();
    std::printf("SMOKE: %s (%d failure(s))\n", g_failures == 0 ? "ALL PASSED" : "FAILED", g_failures);
    return g_failures == 0 ? 0 : 1;
}
