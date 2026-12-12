// AI 플레이 테스트: 플레이어 AI(PlayerAI.h) 4명이 실제 서버에서 게임을 끝까지 깨는지 (Windows / Linux)
//
//   AutoPlayTest --port 9000 --map Common/Map/boby_map.json [--escort] [--limit 600]
//
//  - 기본: 4명 모두 Clear 모드. 구역마다 몬스터를 잡고 문 / 레버를 열어 보스까지 잡으면 서버가 SC_GAME_END 를 보낸다.
//  - --escort: 0번은 Clear(사람 대신), 1~3번은 Escort 로 0번을 따라다니며 엄호한다. 클리어에 더해
//    엄호 봇이 리더 가까이 있었는지, 몬스터를 맞혔는지 확인한다.
//  - 5초마다 진행 상황(구역, 구역별 남은 몬스터, 봇마다 HP / 하는 일)을 출력한다.
//
// 서버 전체(접속, 로비, 이동 / 충돌, 사격 판정, 몬스터 AI / 길찾기, 문 / 레버 / 구역 진행, 보스, 게임 종료)를 한 번에 확인하는
// 통합 테스트이기도 하다. 결과는 "SMOKE: PASS/FAIL" 줄.

#include "GameSession.h"
#include "MapView.h"
#include "PlayerAI.h"

#include <chrono>
#include <cmath>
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
int g_failures = 0;
void Report(bool ok, const std::string &what)
{
    std::printf("SMOKE: %s %s\n", ok ? "PASS" : "FAIL", what.c_str());
    std::fflush(stdout);
    if (!ok)
        ++g_failures;
}
} // namespace

int main(int argc, char **argv)
{
    std::string ip = "127.0.0.1", map_path;
    int port = 9000, limit = 600;
    bool escort = false;
    for (int i = 1; i < argc; ++i)
    {
        const std::string a = argv[i];
        const char *v = i + 1 < argc ? argv[i + 1] : nullptr;
        if (a == "--ip" && v)
            ip = argv[++i];
        else if (a == "--port" && v)
            port = std::atoi(argv[++i]);
        else if (a == "--map" && v)
            map_path = argv[++i];
        else if (a == "--limit" && v)
            limit = std::atoi(argv[++i]);
        else if (a == "--escort")
            escort = true;
        else
        {
            std::printf("usage: AutoPlayTest [--ip 127.0.0.1] [--port 9000] [--map boby_map.json] [--escort] "
                        "[--limit 600]\n");
            return 2;
        }
    }
    if (!net::Startup())
        return 2;

    mapdata::World world;
    std::string error;
    const bool loaded = map_path.empty() ? world.LoadFirst(mapdata::World::CandidatePaths(""), error)
                                         : world.Load(map_path, error);
    if (!loaded)
    {
        std::printf("map: %s\n", error.c_str());
        return 2;
    }
    ai::Knowledge knowledge;
    knowledge.Build(world);

    // 접속 -> 로비 -> Ready
    std::vector<std::unique_ptr<GameSession>> sessions;
    std::vector<std::unique_ptr<ai::PlayerAI>> brains;
    for (int i = 0; i < MAX_NUM_PLAYER; ++i)
    {
        sessions.emplace_back(new GameSession("ai" + std::to_string(i)));
        sessions.back()->quiet = true;
        if (!sessions.back()->Connect(ip.c_str(), port, ("ai" + std::to_string(i)).c_str(), WeaponRifle))
        {
            Report(false, "connect to the server");
            return 1;
        }
    }
    auto poll_until = [&](auto done, std::chrono::milliseconds timeout) {
        const auto end = Clock::now() + timeout;
        while (Clock::now() < end)
        {
            for (auto &s : sessions)
                s->Poll();
            if (done())
                return true;
            std::this_thread::sleep_for(5ms);
        }
        return false;
    };
    poll_until([&] {
        for (auto &s : sessions)
            if (s->State() != SessionState::Lobby)
                return false;
        return true;
    }, 5000ms);
    for (auto &s : sessions)
        s->SetReady(true, WeaponRifle);
    const bool started = poll_until([&] {
        for (auto &s : sessions)
            if (s->State() != SessionState::InGame || !s->HasSnapshot())
                return false;
        return true;
    }, 10000ms);
    Report(started, "4 AI players start a game");
    if (!started)
        return 1;
    for (auto &s : sessions)
        brains.emplace_back(new ai::PlayerAI(knowledge, s->MyIndex()));
    const int leader = sessions[0]->MyIndex();
    std::printf("mode: %s\n", escort ? "1 leader (clear) + 3 escorts" : "4 AI clear the game");

    // 플레이: 20Hz 로 입력
    const auto t0 = Clock::now();
    auto next = t0;
    auto next_report = t0;
    long long hits[MAX_NUM_PLAYER] = {};
    double escort_dist_sum = 0;
    long long escort_samples = 0, escort_near = 0;
    int last_zone = -1;
    bool ended = false;
    while (std::chrono::duration<double>(Clock::now() - t0).count() < limit)
    {
        for (auto &s : sessions)
            s->Poll();
        if (sessions[0]->Game().Ended())
        {
            ended = true;
            break;
        }
        const double now = std::chrono::duration<double>(Clock::now() - t0).count();
        // 명중 수 (모두 같은 이벤트를 받으므로 0번 세션에서만 센다)
        GameState &shared = sessions[0]->Game().MutableState();
        for (int i = 0; i < MAX_NUM_PLAYER; ++i)
            for (const auto &b : shared.players[i].bullet)
                if (b.isInUse && b.type == NPCType)
                    ++hits[i];
        sessions[0]->Game().ClearOneShotEvents();

        std::vector<std::string> status(sessions.size());
        for (size_t i = 0; i < sessions.size(); ++i)
        {
            GameSession &s = *sessions[i];
            if (!s.Connected() || !s.HasSnapshot())
                continue;
            const ai::Mode mode = (escort && i > 0) ? ai::Mode::Escort : ai::Mode::Clear;
            const ai::Output o = brains[i]->Think(s.Snapshot(), s.MyIndex(), mode, leader, now);
            s.SendInput(o.keys, o.look, o.aim, o.shoot);
            status[i] = o.status;
            if (mode == ai::Mode::Escort)
            {
                const auto &me = s.Snapshot().players[s.MyIndex()].position;
                const auto &ld = s.Snapshot().players[leader].position;
                const double d = std::hypot(me.x - ld.x, me.z - ld.z);
                escort_dist_sum += d;
                ++escort_samples;
                escort_near += d < 700.0 ? 1 : 0;
            }
        }

        const GameState &st = sessions[0]->Snapshot();
        if (st.zoneNumber != last_zone)
        {
            std::printf("[%5.1fs] === zone %d ===\n", now, st.zoneNumber);
            last_zone = st.zoneNumber;
        }
        if (Clock::now() >= next_report)
        {
            next_report += 5s;
            int alive[8] = {};
            for (int m = 0; m < MAX_NUM_OBJECT; ++m)
                if (knowledge.monsterZone[m] >= 0 && st.npcs[m].healthPoints > 0 && st.npcs[m].state != Dead)
                    ++alive[knowledge.monsterZone[m]];
            std::printf("[%5.1fs] zone %d | monsters left by zone: %d %d %d %d %d | golem hp %d\n", now,
                        st.zoneNumber, alive[0], alive[1], alive[2], alive[3], alive[4], st.npcs[9].healthPoints);
            for (size_t i = 0; i < sessions.size(); ++i)
            {
                const auto &p = st.players[sessions[i]->MyIndex()];
                std::printf("          P%d hp %3d (%5.0f, %5.0f) deaths %d hits %lld | %s\n", sessions[i]->MyIndex(),
                            p.status.healthPoints, p.position.x, p.position.z, brains[i]->Deaths(),
                            hits[sessions[i]->MyIndex()], status[i].c_str());
            }
            std::fflush(stdout);
        }
        next += 50ms;
        std::this_thread::sleep_until(next);
    }

    const double secs = std::chrono::duration<double>(Clock::now() - t0).count();
    int deaths = 0;
    for (auto &b : brains)
        deaths += b->Deaths();
    char buf[200];
    std::snprintf(buf, sizeof(buf), "%s cleared the game in %.0f s (limit %d s, %d deaths in total, play time from the server %d s)",
                  escort ? "a leader with 3 AI escorts" : "4 AI players", secs, limit, deaths,
                  sessions[0]->Snapshot().playTime);
    Report(ended, buf);
    if (escort)
    {
        const double avg = escort_samples ? escort_dist_sum / escort_samples : 0;
        const double near_pct = escort_samples ? 100.0 * escort_near / escort_samples : 0;
        std::snprintf(buf, sizeof(buf), "escorts stayed with the leader: average %.0f units away, within 700 units %.0f%% of the time",
                      avg, near_pct);
        Report(near_pct >= 70.0, buf);
        long long escort_hits = 0;
        for (size_t i = 1; i < sessions.size(); ++i)
            escort_hits += hits[sessions[i]->MyIndex()];
        std::snprintf(buf, sizeof(buf), "escorts covered the leader: %lld hits on monsters (leader %lld)", escort_hits,
                      hits[leader]);
        Report(escort_hits > 0, buf);
    }
    std::printf("SMOKE: %s\n", g_failures == 0 ? "ALL PASSED" : "FAILED");
    for (auto &s : sessions)
        s->Close("");
    net::Cleanup();
    return g_failures == 0 ? 0 : 1;
}
