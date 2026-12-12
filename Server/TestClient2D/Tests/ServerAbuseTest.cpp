// 남용 방지 테스트: 실제 서버(TCPServer.exe)를 짧은 제한으로 띄우고 확인한다
//
//   TCPServer 47920 --max-packets-per-sec 100 --login-timeout 2 --max-conn-per-ip 6
//   ServerAbuseTest --port 47920 --login-timeout 2 --max-conn-per-ip 6
//
//  1) 로그인하지 않고 접속만 한 연결은 시간 제한 뒤 끊긴다 (슬롯만 차지하는 공격)
//  2) 패킷을 몰아 보내는(도배) 연결은 끊긴다. 같은 서버의 정상 클라이언트는 그대로
//  3) 한 IP 에서 제한보다 많이 접속하면 넘친 연결은 바로 끊긴다
//  4) 정상 속도(초당 30개)로 계속 보내는 클라이언트는 끊기지 않는다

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
int g_port = 9000, g_loginTimeout = 2, g_maxPerIp = 6;
int g_failures = 0;
// 세션은 끝날 때까지 지우지 않는다 (PollUntil 이 모든 세션을 돌기 때문에, 중간에 지우면 해제된 객체를 건드린다)
std::vector<std::unique_ptr<GameSession>> g_owned;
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
        std::this_thread::sleep_for(5ms);
    }
    return false;
}

GameSession *Open(const std::string &name, bool login = true)
{
    g_owned.emplace_back(new GameSession(name));
    GameSession *s = g_owned.back().get();
    s->quiet = true;
    s->Connect("127.0.0.1", g_port, name.c_str(), WeaponRifle, login);
    g_all.push_back(s);
    return s;
}

bool InLobby(GameSession &s) { return s.Connected() && s.State() == SessionState::Lobby; }
} // namespace

int main(int argc, char **argv)
{
    for (int i = 1; i < argc; ++i)
    {
        const std::string a = argv[i];
        const char *v = i + 1 < argc ? argv[i + 1] : nullptr;
        if (a == "--port" && v)
            g_port = std::atoi(argv[++i]);
        else if (a == "--login-timeout" && v)
            g_loginTimeout = std::atoi(argv[++i]);
        else if (a == "--max-conn-per-ip" && v)
            g_maxPerIp = std::atoi(argv[++i]);
        else if (a == "--map" && v)
            ++i;
    }
    if (!net::Startup())
        return 2;
    char buf[200];

    auto normal = Open("normal");
    Report(PollUntil([&] { return InLobby(*normal); }, 3000ms), "a normal client logs in");

    // 1) 로그인하지 않는 연결
    {
        auto idle = Open("idle", false);
        const auto t0 = Clock::now();
        const bool closed = PollUntil([&] { return !idle->Connected(); }, std::chrono::seconds(g_loginTimeout + 3));
        const double s = std::chrono::duration<double>(Clock::now() - t0).count();
        std::snprintf(buf, sizeof(buf), "a connection that never logs in is closed after %.1f s (limit %d s)", s,
                      g_loginTimeout);
        Report(closed && s >= g_loginTimeout - 0.5, buf);
        Report(InLobby(*normal), "the logged-in client is not affected by the login timeout");
    }

    // 2) 도배: 로비 패킷 1000개를 한 번에
    {
        auto flood = Open("flood");
        PollUntil([&] { return InLobby(*flood); }, 3000ms);
        cs_lobby_packet p{};
        p.size = sizeof(p);
        p.type = CS_LOBBY_PACKET;
        std::snprintf(p.name, sizeof(p.name), "flood");
        for (int i = 0; i < 1000; ++i)
            flood->SendRaw(&p, sizeof(p));
        const bool kicked = PollUntil([&] { return !flood->Connected(); }, 3000ms);
        Report(kicked, "a client that sends 1000 packets at once is disconnected (flood)");
        Report(InLobby(*normal), "the normal client stays connected while another one floods");
    }

    // 3) 한 IP 에서 너무 많은 접속: normal 1개 + (제한 - 1)개는 받고, 그다음은 끊긴다
    {
        std::vector<GameSession *> extra;
        for (int i = 0; i < g_maxPerIp - 1; ++i)
            extra.push_back(Open("ip" + std::to_string(i)));
        const bool all_in = PollUntil(
            [&] {
                for (auto *s : extra)
                    if (!InLobby(*s))
                        return false;
                return true;
            },
            3000ms);
        std::snprintf(buf, sizeof(buf), "%d connections from one IP are accepted (limit %d)", g_maxPerIp, g_maxPerIp);
        Report(all_in, buf);
        auto over = Open("over");
        const bool refused = PollUntil([&] { return !over->Connected(); }, 2000ms);
        std::snprintf(buf, sizeof(buf), "connection number %d from the same IP is closed by the server", g_maxPerIp + 1);
        Report(refused && over->State() != SessionState::Lobby, buf);
        // 하나가 나가면 다시 받는다
        extra.back()->Close("");
        PollUntil([] { return false; }, 300ms);
        auto again = Open("again");
        Report(PollUntil([&] { return InLobby(*again); }, 3000ms), "after one leaves, a new connection from that IP is accepted");
    }

    // 4) 정상 속도: 2초 동안 초당 30개
    {
        const auto end = Clock::now() + 2s;
        int sent = 0;
        while (Clock::now() < end)
        {
            normal->SetReady(sent % 2 == 0, WeaponRifle);
            ++sent;
            PollUntil([] { return false; }, 33ms);
        }
        std::snprintf(buf, sizeof(buf), "a client sending %d packets in 2 s (normal pace) stays connected", sent);
        Report(normal->Connected(), buf);
    }

    std::printf("SMOKE: %s\n", g_failures == 0 ? "ALL PASSED" : "FAILED");
    net::Cleanup();
    return g_failures == 0 ? 0 : 1;
}
