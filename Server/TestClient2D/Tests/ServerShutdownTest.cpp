// 정상 종료 테스트. 서버를 --shutdown-after N 으로 띄우고 (Ctrl+C 와 같은 경로) 게임 중에 서버가 스스로 끝나게 한다.
//
//   ServerShutdownTest --port 9000 [--prefix sd] [--state shutdown-state.txt]          (게임 중 종료)
//   ServerShutdownTest --port 9000 [--prefix sd] [--state shutdown-state.txt] --check  (다시 띄운 서버에서 확인)
//
//  1) 4명이 접속해서 기록(게임 수)을 받고 게임을 시작한다. 게임 수를 --state 파일에 적는다.
//  2) 게임 중 서버가 종료하면: 네 연결 모두 서버가 정상 종료(FIN)로 닫는지
//     (서버의 종료 코드와 "[shutdown] done" 로그는 run-server-test.ps1 -ExpectServerExit 가 확인)
//  --check: 실제 DB 로 서버를 다시 띄운 뒤 같은 이름으로 접속 -> 게임 수가 1 늘었는지 (종료하며 저장했는지)

#include "GameSession.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

namespace
{
int g_port = 9000;
std::string g_prefix = "sd";
std::string g_state = "shutdown-state.txt";
bool g_check = false;
int g_failures = 0;
std::vector<std::unique_ptr<GameSession>> g_sessions;
std::vector<std::string> g_names;

void Report(bool ok, const std::string &what)
{
    std::printf("SMOKE: %s %s\n", ok ? "PASS" : "FAIL", what.c_str());
    std::fflush(stdout);
    if (!ok)
        ++g_failures;
}

template <class Pred> bool PollUntil(Pred done, std::chrono::milliseconds timeout)
{
    static auto last_input = Clock::now();
    const auto end = Clock::now() + timeout;
    while (Clock::now() < end)
    {
        const bool input_due = Clock::now() - last_input > 50ms;
        for (auto &s : g_sessions)
        {
            s->Poll();
            if (input_due && s->State() == SessionState::InGame && s->MyIndex() >= 0)
                s->SendInput(KeyInput{}, Vector3{1, 0, 0}, Vector3{1, 0, 0}, false);
        }
        if (input_due)
            last_input = Clock::now();
        if (done())
            return true;
        std::this_thread::sleep_for(2ms);
    }
    return false;
}

const lobby_info *MyInfo(const GameSession &s, const std::string &name)
{
    if (!s.HasLobby())
        return nullptr;
    for (const auto &info : s.Lobby().infos)
        if (name == std::string(info.name, strnlen(info.name, MAX_NUM_NAME)))
            return &info;
    return nullptr;
}

// 4명이 접속해서 DB 기록까지 받을 때까지. 게임 수를 돌려준다 (실패하면 빈 목록)
std::vector<int> JoinWithRecords()
{
    for (int i = 0; i < MAX_NUM_PLAYER; ++i)
    {
        g_names.push_back(g_prefix + std::to_string(i));
        g_sessions.emplace_back(new GameSession(g_names.back()));
        bool connected = false;
        for (int attempt = 0; attempt < 30 && !connected; ++attempt)
        {
            connected = g_sessions.back()->Connect("127.0.0.1", g_port, g_names.back().c_str(), WeaponRifle);
            if (!connected)
                std::this_thread::sleep_for(500ms);
        }
        if (!connected)
            return {};
    }
    const bool records = PollUntil(
        [] {
            for (int i = 0; i < MAX_NUM_PLAYER; ++i)
            {
                const lobby_info *info = MyInfo(*g_sessions[i], g_names[i]);
                if (!info || !info->recordLoaded)
                    return false;
            }
            return true;
        },
        15000ms);
    if (!records)
        return {};
    std::vector<int> plays;
    for (int i = 0; i < MAX_NUM_PLAYER; ++i)
        plays.push_back(MyInfo(*g_sessions[i], g_names[i])->playCount);
    return plays;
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
        else if (a == "--state" && (v = next()))
            g_state = v;
        else if (a == "--check")
            g_check = true;
        else if (a == "--map" && (v = next()))
            ; // run-server-test.ps1 이 모든 테스트에 넘긴다
        else
        {
            std::printf("usage: ServerShutdownTest [--port 9000] [--prefix sd] [--state file] [--check]\n");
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

    const std::vector<int> plays = JoinWithRecords();
    Report(plays.size() == MAX_NUM_PLAYER, "4 players join and get their records");
    if (plays.size() != MAX_NUM_PLAYER)
        return 1;

    if (g_check)
    {
        // 이전 서버가 종료하며 저장한 게임이 DB 에 남았는지
        std::ifstream f(g_state);
        std::vector<int> before(MAX_NUM_PLAYER, -1);
        for (int i = 0; i < MAX_NUM_PLAYER && f; ++i)
            f >> before[i];
        bool all = true;
        std::string detail;
        for (int i = 0; i < MAX_NUM_PLAYER; ++i)
        {
            all = all && before[i] >= 0 && plays[i] == before[i] + 1;
            detail += (i ? ", " : "") + std::to_string(before[i]) + " -> " + std::to_string(plays[i]);
        }
        Report(all, "the game that was running when the server shut down was saved (games " + detail + ")");
    }
    else
    {
        {
            std::ofstream f(g_state);
            for (int n : plays)
                f << n << "\n";
        }
        for (auto &s : g_sessions)
            s->SetReady(true, WeaponRifle);
        const bool started = PollUntil(
            [] {
                for (auto &s : g_sessions)
                    if (s->State() != SessionState::InGame || s->MyIndex() < 0)
                        return false;
                return true;
            },
            10000ms);
        Report(started, "the game starts");

        // 서버가 스스로 종료할 때까지 게임을 계속한다
        const auto t0 = Clock::now();
        const bool closed = PollUntil(
            [] {
                for (auto &s : g_sessions)
                    if (s->Connected())
                        return false;
                return true;
            },
            30000ms);
        int normal = 0;
        for (auto &s : g_sessions)
            normal += s->LastError().empty() ? 1 : 0; // FIN 이면 Close, 리셋이면 Fail("recv() failed")
        Report(closed, "the server closed all 4 connections while the game was running (after " +
                           std::to_string(static_cast<int>(std::chrono::duration<double>(Clock::now() - t0).count())) +
                           " s)");
        Report(normal == MAX_NUM_PLAYER,
               "every connection was closed normally (FIN), not reset (" + std::to_string(normal) + " of 4)");
    }

    for (auto &s : g_sessions)
        s->Close("");
    std::printf("RESULT shutdown failures=%d\n", g_failures);
    net::Cleanup();
    return g_failures == 0 ? 0 : 1;
}
