// DB 통합 테스트: 실제 서버(TCPServer.exe --db ...)에 봇 4개로 접속해서 기록 저장 / 불러오기를 확인한다
//
//   ServerDbTest --port 9000 [--prefix dbt] [--slow-db-ms 300] [--expect-existing]
//
//  1) 접속 -> 로비. 로비 패킷이 먼저 오고(기록 없음), DB 스레드가 기록을 불러오면 로비 패킷이 다시 온다.
//     --slow-db-ms 를 주면(서버를 --db-latency-ms 로 띄운 경우) 로비 입장은 DB 를 기다리지 않고,
//     기록은 그만큼 늦게 오는지 확인한다.
//  2) 4명 Ready -> 게임 2초 -> 모두 나감 -> 서버가 결과를 저장
//  3) 같은 이름으로 다시 접속 -> 게임 수가 1 늘었는지 확인
//  --expect-existing: 이전 실행(서버를 다시 띄우기 전)의 기록이 남아 있어야 한다 (실제 DB 로 영속성 확인)

#include "GameSession.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

namespace
{
int g_port = 9000;
std::string g_prefix = "dbt";
int g_slowDbMs = 0;
bool g_expectExisting = false;
int g_failures = 0;
std::vector<GameSession *> g_all;

void Report(bool ok, const std::string &what)
{
    std::printf("SMOKE: %s %s\n", ok ? "PASS" : "FAIL", what.c_str());
    std::fflush(stdout);
    if (!ok)
        ++g_failures;
}

template <class Pred> bool PollUntil(Pred done, std::chrono::milliseconds timeout)
{
    const auto end = Clock::now() + timeout;
    while (Clock::now() < end)
    {
        for (auto *s : g_all)
            s->Poll();
        if (done())
            return true;
        std::this_thread::sleep_for(2ms);
    }
    return false;
}

// 로비 패킷에서 이 세션 이름의 줄
const lobby_info *MyInfo(GameSession &s, const std::string &name)
{
    if (!s.HasLobby())
        return nullptr;
    for (const auto &info : s.Lobby().infos)
        if (name == std::string(info.name, strnlen(info.name, MAX_NUM_NAME)))
            return &info;
    return nullptr;
}

struct Round
{
    std::vector<std::unique_ptr<GameSession>> sessions;
    std::vector<std::string> names;
    std::vector<int> plays, clears;
    double lobbyMs = 0, recordMs = 0;
};

bool Join(Round &r)
{
    g_all.clear();
    const auto t0 = Clock::now();
    for (int i = 0; i < MAX_NUM_PLAYER; ++i)
    {
        r.names.push_back(g_prefix + std::to_string(i));
        r.sessions.emplace_back(new GameSession(r.names.back()));
        g_all.push_back(r.sessions.back().get());
        if (!r.sessions.back()->Connect("127.0.0.1", g_port, r.names.back().c_str(), WeaponRifle))
            return false;
    }
    const bool lobby = PollUntil(
        [&] {
            for (auto *s : g_all)
                if (s->State() != SessionState::Lobby)
                    return false;
            return true;
        },
        5000ms);
    r.lobbyMs = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
    if (!lobby)
        return false;
    const bool records = PollUntil(
        [&] {
            for (int i = 0; i < MAX_NUM_PLAYER; ++i)
            {
                const lobby_info *info = MyInfo(*r.sessions[i], r.names[i]);
                if (!info || !info->recordLoaded)
                    return false;
            }
            return true;
        },
        10000ms);
    r.recordMs = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
    if (!records)
        return false;
    for (int i = 0; i < MAX_NUM_PLAYER; ++i)
    {
        const lobby_info *info = MyInfo(*r.sessions[i], r.names[i]);
        r.plays.push_back(info->playCount);
        r.clears.push_back(info->clears);
    }
    return true;
}

void LeaveAll(Round &r)
{
    for (auto &s : r.sessions)
        s->Close("");
    g_all.clear();
    std::this_thread::sleep_for(500ms); // 서버가 접속 종료와 저장(DB 스레드)을 처리할 시간
}

bool ParseArgs(int argc, char **argv)
{
    for (int i = 1; i < argc; ++i)
    {
        const std::string a = argv[i];
        auto next = [&]() -> const char * { return i + 1 < argc ? argv[++i] : nullptr; };
        const char *v = nullptr;
        if (a == "--port" && (v = next()))
            g_port = std::atoi(v);
        else if (a == "--prefix" && (v = next()))
            g_prefix = v;
        else if (a == "--slow-db-ms" && (v = next()))
            g_slowDbMs = std::atoi(v);
        else if (a == "--expect-existing")
            g_expectExisting = true;
        else if (a == "--map" && (v = next()))
            ; // run-server-test.ps1 이 넘기는 인자
        else
        {
            std::printf("usage: ServerDbTest [--port 9000] [--prefix dbt] [--slow-db-ms N] [--expect-existing]\n");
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

    // 1) 접속 -> 로비 -> 기록
    Round first;
    const bool joined = Join(first);
    char buf[256];
    std::snprintf(buf, sizeof(buf), "4 players join the lobby (%.0f ms) and their records arrive (%.0f ms)",
                  first.lobbyMs, first.recordMs);
    Report(joined, buf);
    if (!joined)
        return 1;
    if (g_slowDbMs > 0)
    {
        // 로그인은 DB 를 기다리지 않는다: 로비 입장은 빠르고, 기록은 DB 지연만큼 늦게 온다
        std::snprintf(buf, sizeof(buf),
                      "login does not wait for a slow DB (%d ms per query): lobby in %.0f ms, records %.0f ms later",
                      g_slowDbMs, first.lobbyMs, first.recordMs - first.lobbyMs);
        Report(first.lobbyMs < g_slowDbMs && first.recordMs - first.lobbyMs >= g_slowDbMs * 0.8, buf);
    }
    if (g_expectExisting)
    {
        bool all = true;
        for (int p : first.plays)
            all = all && p >= 1;
        std::snprintf(buf, sizeof(buf), "records from before the server restart are still there (games: %d %d %d %d)",
                      first.plays[0], first.plays[1], first.plays[2], first.plays[3]);
        Report(all, buf);
    }

    // 2) 게임 한 판 (2초) 하고 모두 나감 -> 서버가 결과를 DB 에 저장
    for (auto &s : first.sessions)
        s->SetReady(true, WeaponRifle);
    const bool started = PollUntil(
        [&] {
            for (auto *s : g_all)
                if (s->State() != SessionState::InGame || !s->HasSnapshot())
                    return false;
            return true;
        },
        5000ms);
    Report(started, "the game starts");
    const auto play_end = Clock::now() + 2s;
    while (Clock::now() < play_end)
    {
        for (auto *s : g_all)
            s->SendInput(KeyInput{}, Vector3{1, 0, 0}, Vector3{1, 0, 0}, false);
        PollUntil([] { return false; }, 50ms);
    }
    LeaveAll(first);

    // 3) 다시 접속: 게임 수가 1 늘었다
    Round second;
    const bool rejoined = Join(second);
    Report(rejoined, "the same 4 players join again");
    if (rejoined)
    {
        bool counted = true;
        for (int i = 0; i < MAX_NUM_PLAYER; ++i)
            counted = counted && second.plays[i] == first.plays[i] + 1 && second.clears[i] == first.clears[i];
        std::snprintf(buf, sizeof(buf), "the game was saved: games %d -> %d (player 0), each player +1",
                      first.plays[0], second.plays[0]);
        Report(counted, buf);
    }
    LeaveAll(second);
    std::printf("SMOKE: %s\n", g_failures == 0 ? "ALL PASSED" : "FAILED");
    net::Cleanup();
    return g_failures == 0 ? 0 : 1;
}
