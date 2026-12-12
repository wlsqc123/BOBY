// 재접속 테스트. 새로 띄운 서버(TCPServer.exe --reconnect-grace 4 --idle-timeout 3)에 봇으로 접속해 확인한다.
//
//   ServerReconnectTest --map Common/Map/boby_map.json [--ip 127.0.0.1] [--port 9000] [--grace 4] [--idle 3]
//
//  1. 로그인하면 서로 다른 재접속 토큰을 받는다
//  2. 게임 중 연결이 끊기면(RST) 그 캐릭터는 다른 사람 화면에 살아서 그 자리에 남는다
//  3. 토큰으로 다시 접속하면 같은 자리(번호), 같은 위치로 돌아오고 입력이 다시 반영된다
//  4. 이미 연결 중인 세션의 토큰, 모르는 토큰은 거절되고, 거절된 연결은 평소처럼 로그인할 수 있다
//  5. 정상 종료(FIN)는 나간 것: 바로 죽은 상태가 되고 재접속도 거절된다
//  6. 유예 시간이 지나면 자리가 정리되고(죽은 상태) 재접속은 거절된다
//  7. 입력 없이 소켓만 열어 둔 연결은 --idle-timeout 뒤 연결을 잃은 것으로 처리되고, 다시 돌아올 수 있다
// "SMOKE:" 줄은 CI 가 annotation 으로 남긴다.

#include "GameSession.h"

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
int g_grace = 4;
int g_idle = 3;
std::vector<std::unique_ptr<GameSession>> g_sessions;
std::set<GameSession *> g_silent; // 입력을 보내지 않는 봇 (입력 없음 판정 확인용)
int g_failures = 0;

void Report(bool ok, const std::string &what)
{
    std::printf("SMOKE: %s %s\n", ok ? "PASS" : "FAIL", what.c_str());
    std::fflush(stdout);
    if (!ok)
        ++g_failures;
}

// 모든 봇을 읽고, 게임 중인 봇은 50ms 마다 제자리 입력을 보낸다 (서버의 입력 없음 판정에 걸리지 않게)
template <typename Pred>
bool PollUntil(Pred done, std::chrono::milliseconds timeout)
{
    static auto last_input = std::chrono::steady_clock::now();
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline)
    {
        const bool input_due = std::chrono::steady_clock::now() - last_input > 50ms;
        for (auto &s : g_sessions)
        {
            s->Poll();
            if (input_due && s->State() == SessionState::InGame && s->MyIndex() >= 0 && !g_silent.count(s.get()))
                s->SendInput(KeyInput{}, Vector3{1, 0, 0}, Vector3{1, 0, 0}, false);
        }
        if (input_due)
            last_input = std::chrono::steady_clock::now();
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
        PollUntil([&] { return s->State() == SessionState::Lobby && s->SessionToken() != 0; }, 5000ms);
    return s;
}

const player_packet &PlayerIn(const GameSession *viewer, int slot) { return viewer->Snapshot().players[slot]; }

float Distance(const Vector3 &a, const Vector3 &b)
{
    const float dx = a.x - b.x, dz = a.z - b.z;
    return std::sqrt(dx * dx + dz * dz);
}

// 재접속을 시도하고 결과가 올 때까지 (ReconnectRetry 면 잠시 뒤 다시)
int TryReconnect(GameSession *s)
{
    for (int attempt = 0; attempt < 10; ++attempt)
    {
        if (!s->Reconnect(g_ip.c_str(), g_port))
            return -2;
        if (!PollUntil([&] { return s->ReconnectResult() >= 0 || !s->Connected(); }, 3000ms))
            return -3;
        if (s->ReconnectResult() != ReconnectRetry)
            return s->ReconnectResult();
        Pause(300ms);
    }
    return ReconnectRetry;
}

// 새 연결에서 토큰을 직접 보내 본다 (GameSession 이 가진 토큰이 아닌 값으로)
int RawReconnect(GameSession *fresh, unsigned long long token)
{
    if (!fresh->Connect(g_ip.c_str(), g_port, fresh->Tag().c_str(), WeaponRifle, false))
        return -2;
    cs_reconnect_packet p{};
    p.size = sizeof(p);
    p.type = CS_RECONNECT_PACKET;
    p.token = token;
    fresh->SendRaw(&p, sizeof(p));
    PollUntil([&] { return fresh->ReconnectResult() >= 0 || !fresh->Connected(); }, 3000ms);
    return fresh->ReconnectResult();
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
        else if (a == "--grace" && i + 1 < argc)
            g_grace = std::atoi(argv[++i]);
        else if (a == "--idle" && i + 1 < argc)
            g_idle = std::atoi(argv[++i]);
        else if (a == "--map" && i + 1 < argc)
            ++i; // run-server-test.ps1 이 모든 테스트에 넘긴다 (여기서는 쓰지 않음)
        else
        {
            std::printf("usage: ServerReconnectTest [--ip 127.0.0.1] [--port 9000] [--grace 4] [--idle 3]\n");
            return false;
        }
    }
    return true;
}
} // namespace

int main(int argc, char **argv)
{
    if (!ParseArgs(argc, argv) || !net::Startup())
        return 2;

    // 1. 4명이 로그인하면 서로 다른 토큰
    std::vector<GameSession *> p;
    for (int i = 0; i < 4; ++i)
        p.push_back(Join("r" + std::to_string(i)));
    {
        std::set<unsigned long long> tokens;
        bool all = true;
        for (auto *s : p)
        {
            all = all && s->State() == SessionState::Lobby && s->SessionToken() != 0;
            tokens.insert(s->SessionToken());
        }
        Report(all && tokens.size() == 4 && p[0]->ReconnectGraceSeconds() == g_grace,
               "each login gets its own session token (SC_SESSION, grace " + std::to_string(p[0]->ReconnectGraceSeconds()) +
                   " s)");
    }
    for (auto *s : p)
        s->SetReady(true, WeaponRifle);
    const bool started = PollUntil([&] {
        for (auto *s : p)
            if (s->State() != SessionState::InGame || s->MyIndex() < 0 || !s->HasSnapshot())
                return false;
        return true;
    }, 10000ms);
    Report(started, "4 players start a game");
    if (!started)
        return 1;

    GameSession *a = p[0], *b = p[1];
    const int slot_a = a->MyIndex();

    // A 가 조금 걷는다 (위치가 시작점과 달라지게)
    {
        KeyInput w{};
        w.Key_W = true;
        for (int i = 0; i < 20; ++i)
        {
            a->SendInput(w, Vector3{1, 0, 0}, Vector3{1, 0, 0}, false);
            Pause(30ms);
        }
        Pause(300ms);
    }
    const Vector3 pos_before = PlayerIn(b, slot_a).position;

    // 2. A 의 연결이 끊긴다 (RST): B 의 화면에서 A 는 살아서 그 자리에
    a->Abort();
    Pause(800ms);
    {
        const player_packet &seen = PlayerIn(b, slot_a);
        Report(seen.status.healthPoints > 0 && seen.state != Dead && Distance(seen.position, pos_before) < 30.f,
               "a player whose connection was lost stays in the game, alive, at the same place (hp " +
                   std::to_string(seen.status.healthPoints) + ")");
    }

    // 3. 토큰으로 돌아온다: 같은 자리, 같은 위치, 입력이 다시 반영된다
    {
        const int result = TryReconnect(a);
        const bool back = PollUntil([&] { return a->State() == SessionState::InGame && a->HasSnapshot(); }, 3000ms);
        Report(result == ReconnectOk && back && a->MyIndex() == slot_a,
               "reconnecting with the token returns to the same slot (result " + std::to_string(result) + ", slot " +
                   std::to_string(a->MyIndex()) + " / " + std::to_string(slot_a) + ")");
        const Vector3 pos_after = a->Snapshot().players[slot_a].position;
        Report(back && Distance(pos_after, pos_before) < 30.f,
               "the character keeps its position (" + std::to_string(static_cast<int>(Distance(pos_after, pos_before))) +
                   " units from before)");
        a->measure = true;
        const bool acked = PollUntil([&] { return a->LastLatencyMs() > 0; }, 3000ms);
        Report(acked, "inputs after reconnecting are applied again (input delay " +
                          std::to_string(static_cast<int>(a->LastLatencyMs())) + " ms)");
        a->measure = false;
        a->LatencySamples().clear();
        a->SnapshotGaps().clear();
    }

    // 4. 연결 중인 세션의 토큰 / 모르는 토큰은 거절, 거절된 연결은 로그인할 수 있다
    {
        g_sessions.push_back(std::make_unique<GameSession>("thief"));
        GameSession *thief = g_sessions.back().get();
        const int stolen = RawReconnect(thief, a->SessionToken());
        Report(stolen == ReconnectUnknown, "the token of a connected session is refused (result " +
                                               std::to_string(stolen) + ")");
        thief->Close("");

        g_sessions.push_back(std::make_unique<GameSession>("guess"));
        GameSession *guess = g_sessions.back().get();
        const int unknown = RawReconnect(guess, 0x1234567890abcdefULL);
        guess->SendLogin();
        const bool lobby = PollUntil([&] { return guess->State() == SessionState::Lobby; }, 3000ms);
        Report(unknown == ReconnectUnknown && lobby,
               "an unknown token is refused and the same connection can still log in (result " +
                   std::to_string(unknown) + ")");
        guess->Close("");
    }

    // 5. 정상 종료(FIN)는 나간 것: 바로 죽은 상태, 재접속 거절
    {
        const int slot_b = b->MyIndex();
        GameSession *viewer = p[2];
        b->Close("leave");
        const bool gone = PollUntil([&] { return PlayerIn(viewer, slot_b).state == Dead; }, 3000ms);
        Report(gone, "a player who closes normally leaves at once (shown dead)");
        const int result = TryReconnect(b);
        Report(result == ReconnectUnknown, "and cannot reconnect (result " + std::to_string(result) + ")");
        b->Close("");
    }

    // 6. 유예 시간이 지나면 정리된다
    {
        GameSession *viewer = p[2];
        a->Abort();
        Pause(std::chrono::milliseconds(g_grace * 1000 / 2));
        const bool still = PlayerIn(viewer, slot_a).state != Dead;
        const bool expired =
            PollUntil([&] { return PlayerIn(viewer, slot_a).state == Dead; }, std::chrono::milliseconds(g_grace * 1000 + 3000));
        Report(still && expired, "after the grace time (" + std::to_string(g_grace) +
                                     " s) the slot is released and shown dead");
        const int result = TryReconnect(a);
        Report(result == ReconnectUnknown, "reconnecting after the grace time is refused (result " +
                                               std::to_string(result) + ")");
        a->Close("");
    }

    // 7. 입력 없이 소켓만 열어 둔 연결: 입력 없음 판정 뒤 연결을 잃은 것으로, 다시 돌아올 수 있다
    {
        GameSession *quiet = p[3];
        const int slot_q = quiet->MyIndex();
        g_silent.insert(quiet);
        const bool dropped = PollUntil([&] { return !quiet->Connected(); }, std::chrono::milliseconds(g_idle * 1000 + 3000));
        Report(dropped, "a connection that sends nothing in game is dropped after " + std::to_string(g_idle) + " s");
        g_silent.erase(quiet);
        const int result = TryReconnect(quiet);
        const bool back = PollUntil([&] { return quiet->State() == SessionState::InGame && quiet->HasSnapshot(); }, 3000ms);
        Report(result == ReconnectOk && back && quiet->MyIndex() == slot_q,
               "and comes back to the same slot with its token (result " + std::to_string(result) + ")");
    }

    for (auto &s : g_sessions)
        s->Close("");
    std::printf("RESULT reconnect failures=%d\n", g_failures);
    net::Cleanup();
    return g_failures == 0 ? 0 : 1;
}
