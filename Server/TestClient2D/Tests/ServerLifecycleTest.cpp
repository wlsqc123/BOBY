// 접속 / 로비 / 방 수명 주기 테스트. 새로 띄운 서버(TCPServer.exe)에 봇으로 접속해 확인한다.
//
//   ServerLifecycleTest --map Common/Map/boby_map.json [--ip 127.0.0.1] [--port 9000]
//
//  1. 로비에 들어왔다 나간 사람은 목록에서 빠지고, 남은 4명으로 게임이 시작된다
//  2. 첫 방이 게임 중일 때 들어온 4명은 다른 방에서 게임을 시작한다 (예전에는 첫 4명만 가능)
//  3. 게임 중 한 명이 나가면 남은 사람의 게임에서 그 자리는 죽은 상태로 남고,
//     새 접속자가 그 슬롯을 받아도 남은 게임에 영향이 없다
//  4. 접속했다 바로 끊기를 반복해도 서버가 계속 동작한다
//  5. 모두 나간 방은 다시 쓰이고, 새 게임은 처음 상태(문 닫힘, 몬스터 HP 가득)로 시작한다
// "SMOKE:" 줄은 CI 가 annotation 으로 남긴다.

#include "GameSession.h"

#include "../../Common/Map/World.h"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <set>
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
std::vector<std::unique_ptr<GameSession>> g_sessions; // 접속해 있는 봇 (모두 Poll)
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
        for (auto &s : g_sessions)
            s->Poll();
        if (done())
            return true;
        std::this_thread::sleep_for(2ms);
    }
    return false;
}

void Pause(std::chrono::milliseconds d)
{
    PollUntil([] { return false; }, d);
}

// 접속해서 로비에 들어갈 때까지 기다린다
GameSession *Join(const std::string &name)
{
    g_sessions.push_back(std::make_unique<GameSession>(name));
    GameSession *s = g_sessions.back().get();
    bool connected = false;
    for (int attempt = 0; attempt < 30 && !connected; ++attempt)
    {
        connected = s->Connect(g_ip.c_str(), g_port, name.c_str(), WeaponRifle);
        if (!connected)
            std::this_thread::sleep_for(500ms);
    }
    if (connected)
        PollUntil([&] { return s->State() == SessionState::Lobby; }, 5000ms);
    return s;
}

void Leave(GameSession *s)
{
    for (auto it = g_sessions.begin(); it != g_sessions.end(); ++it)
        if (it->get() == s)
        {
            (*it)->Close("leave");
            g_sessions.erase(it);
            break;
        }
    Pause(300ms); // 서버가 접속 종료를 처리할 시간
}

std::set<std::string> LobbyNames(const GameSession &s)
{
    std::set<std::string> names;
    for (const auto &info : s.Lobby().infos)
    {
        std::string n(info.name, strnlen(info.name, MAX_NUM_NAME));
        if (!n.empty())
            names.insert(n);
    }
    return names;
}

// 모두 Ready 하고 게임이 시작될 때까지 기다린다
bool StartGame(const std::vector<GameSession *> &group)
{
    for (auto *s : group)
        s->SetReady(true, WeaponRifle);
    return PollUntil([&] {
        for (auto *s : group)
            if (s->State() != SessionState::InGame || s->MyIndex() < 0)
                return false;
        return true;
    }, 10000ms);
}

// 입력 1번을 보내고, 서버가 그것을 반영한 뒤의 스냅샷을 받을 때까지 기다린다
// (서버는 입력에 응답하지 않고 30Hz 로 보내므로 보낸 뒤 스냅샷 2개)
// 소켓에 쌓여 있던 예전 스냅샷을 먼저 읽고, 그때의 서버 틱보다 2 이상 뒤의 스냅샷을 기다린다.
bool Step(GameSession *s, const KeyInput &in = KeyInput{}, const Vector3 &look = Vector3{1, 0, 0})
{
    s->Poll();
    const unsigned int base = s->ServerTick();
    s->SendInput(in, look, look, false);
    return PollUntil([&] { return s->ServerTick() >= base + 2; }, 5000ms);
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
            std::printf("usage: ServerLifecycleTest [--map Common/Map/boby_map.json] [--ip 127.0.0.1] [--port 9000]\n");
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

    // 1. 로비 이탈: 한 명이 들어왔다 나간 뒤 4명이 들어오면 그 4명만 목록에 있고 게임이 시작된다
    GameSession *leaver = Join("leaver");
    Report(leaver->State() == SessionState::Lobby, "a player enters the lobby");
    Leave(leaver);

    std::vector<GameSession *> a;
    for (int i = 0; i < 4; ++i)
        a.push_back(Join("a" + std::to_string(i)));
    {
        PollUntil([&] { return LobbyNames(*a[0]) == std::set<std::string>{"a0", "a1", "a2", "a3"}; }, 3000ms);
        const auto names = LobbyNames(*a[0]);
        Report(names == std::set<std::string>({"a0", "a1", "a2", "a3"}),
               "a player who left the lobby is removed from it (" + std::to_string(names.size()) + " names listed)");
    }
    {
        // 슬롯마다 Ready 가 보이는지: 한 명이 Ready 하면 다른 사람의 로비 패킷에 반영
        a[2]->SetReady(true, WeaponRifle);
        const bool seen = PollUntil([&] {
            for (const auto &info : a[0]->Lobby().infos)
                if (std::string(info.name, strnlen(info.name, MAX_NUM_NAME)) == "a2" && info.isReady)
                    return true;
            return false;
        }, 3000ms);
        Report(seen, "another player's Ready is broadcast to the room");
    }
    Report(StartGame(a), "room A: 4 players start a game");

    // 2. 첫 방이 게임 중일 때 들어온 4명은 다른 방에서 게임을 시작한다
    std::vector<GameSession *> b;
    for (int i = 0; i < 4; ++i)
        b.push_back(Join("b" + std::to_string(i)));
    {
        bool in_lobby = true;
        for (auto *s : b)
            in_lobby = in_lobby && s->State() == SessionState::Lobby;
        Report(in_lobby && LobbyNames(*b[0]) == std::set<std::string>({"b0", "b1", "b2", "b3"}),
               "4 more players join a separate lobby while room A is in game");
    }
    Report(StartGame(b), "room B: a second game starts alongside room A");
    Report(Step(a[0]) && Step(b[0]), "both rooms send snapshots");
    {
        bool spawns = true;
        for (int i = 0; i < 4; ++i)
        {
            const auto &p = b[0]->Snapshot().players[i];
            spawns = spawns && std::fabs(p.position.x - g_world.data.playerSpawns[i].x) < 0.01f &&
                     p.status.healthPoints == 100;
        }
        Report(spawns, "room B starts at the spawn points with full hp");
    }

    // 3. 게임 중 이탈: B 의 한 명이 나가면 남은 사람의 게임에서 그 자리는 죽은 상태로 남는다
    const int b3_index = b[3]->MyIndex();
    Leave(b[3]);
    b.pop_back();
    Step(b[0]);
    const auto gone_pos = b[0]->Snapshot().players[b3_index].position;
    {
        const auto &gone = b[0]->Snapshot().players[b3_index];
        Report(gone.state == Dead && gone.status.healthPoints == 0, "a player who left mid-game shows as dead");
    }
    // 새 접속자가 그 슬롯을 받아도 (가장 낮은 빈 슬롯을 받는다) 남은 게임에는 영향이 없다
    GameSession *d = Join("d0");
    Report(d->State() == SessionState::Lobby, "a new connection after a mid-game leave goes to a lobby");
    {
        // 새 접속자가 그 슬롯의 값을 바꾸도록 잠시 대기 (로비 패킷, Ready)
        d->SetReady(true, WeaponSniper);
        Pause(300ms);
        bool unaffected = true;
        for (int i = 0; i < 20; ++i)
        {
            Step(b[0]);
            const auto &gone = b[0]->Snapshot().players[b3_index];
            unaffected = unaffected && gone.state == Dead && gone.position.x == gone_pos.x &&
                         gone.position.z == gone_pos.z;
        }
        // 남은 3명 각자가 받은 스냅샷으로 본다 (서버가 방 전체에 보내므로 입력을 보내지 않은 봇도 받는다)
        int alive = 0;
        for (auto *s : b)
        {
            const auto &p = s->Snapshot().players[s->MyIndex()];
            alive += (s->HasSnapshot() && p.status.healthPoints > 0 && p.state != Dead) ? 1 : 0;
        }
        Report(unaffected && alive == 3,
               "the departed slot stays dead in place while reused; the other 3 players are unaffected");
    }

    // 4. 접속했다 바로 끊기 반복
    for (int round = 0; round < 3; ++round)
    {
        std::vector<GameSession *> churn;
        for (int i = 0; i < 4; ++i)
            churn.push_back(Join("c" + std::to_string(round) + std::to_string(i)));
        for (auto *s : churn)
            Leave(s);
    }
    Report(Step(a[0]) && Step(b[0]), "12 quick connect / disconnect cycles: both games keep running");

    // 5. 방 재사용: A 가 문을 연 뒤 모두 나가면, 새 4명은 처음 상태의 게임을 받는다
    {
        KeyInput forward;
        forward.Key_W = true;
        const auto start = std::chrono::steady_clock::now();
        while (std::chrono::steady_clock::now() - start < 2500ms)
        {
            Step(a[0], forward);
            std::this_thread::sleep_for(16ms);
        }
        KeyInput use;
        use.Key_E = true;
        Step(a[0], use);
        Step(a[0]);
        Report(a[0]->Snapshot().interactions[6].isInteracting, "room A opens the start room door");
    }
    for (auto *s : a)
        Leave(s);
    Leave(d); // 대기 방을 비워서 새 4명이 비워진 방으로 가게 한다
    std::vector<GameSession *> c;
    for (int i = 0; i < 4; ++i)
        c.push_back(Join("e" + std::to_string(i)));
    Report(StartGame(c), "after a room empties, 4 new players start a game");
    Step(c[0]);
    {
        const auto &snap = c[0]->Snapshot();
        bool fresh = !snap.interactions[6].isInteracting && snap.npcs[0].healthPoints == 200;
        for (int i = 0; i < 4; ++i)
            fresh = fresh && snap.players[i].status.healthPoints == 100 && snap.players[i].state != Dead;
        Report(fresh, "the new game starts fresh: door closed, monsters at full hp, 4 live players");
    }
    Report(Step(b[0]), "room B is still running");

    for (auto &s : g_sessions)
        s->Close("done");
    g_sessions.clear();
    net::Cleanup();
    std::printf("SMOKE: %s (%d failure(s))\n", g_failures == 0 ? "ALL PASSED" : "FAILED", g_failures);
    return g_failures == 0 ? 0 : 1;
}
