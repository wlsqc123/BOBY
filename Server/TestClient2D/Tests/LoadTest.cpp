// 동접 부하 테스트: 봇 N 개가 실제 서버에 접속해서 로비 -> Ready -> 게임을 진행한다 (Windows / Linux)
//
//   LoadTest --port 9000 --clients 400 --ramp 100 --duration 60 --threads 4 --input-hz 20 [--csv load.csv]
//
//  - 봇은 초당 --ramp 개씩 접속한다. 서버는 4명씩 방을 채우고, 4명이 모두 Ready 면 게임이 시작된다.
//  - 게임 중에는 --input-hz 로 입력을 보낸다: 무작위 방향으로 걷고, 4번에 1번 사격.
//  - 봇은 --threads 개의 스레드에 나눠 담고, 스레드마다 5ms 간격으로 모든 봇의 소켓을 읽는다.
//
// 측정 (게임이 시작된 뒤부터):
//  - 클라이언트마다 초당 스냅샷 수 (서버는 30Hz 로 보낸다)
//  - 스냅샷 도착 간격 (서버 틱이 밀리면 커진다)
//  - 입력 지연: 입력을 보낸 뒤 서버가 그 입력을 반영한 스냅샷을 받기까지 (입력 번호 inputSeq / lastInputSeq)
//  - 접속 실패, 예상치 못한 끊김, 받은 바이트
// 서버 쪽 계측(틱 시간, 송신 대기)은 서버의 "[stats]" 줄과 --stats CSV 를 본다.
//
// 결과는 "SMOKE: PASS ..." / "SMOKE: FAIL ..." 줄로도 출력한다 (CI 스크립트가 annotation 으로 남김).
// 같은 머신에서 서버와 봇이 CPU 를 나눠 쓰므로 절대 성능이 아니라 개선 전후 비교용이다.

#include "GameSession.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

namespace
{
struct Config
{
    std::string ip = "127.0.0.1";
    int port = 9000;
    int clients = 400;
    int ramp = 100;        // 초당 접속 수
    int duration = 60;     // 모두 게임에 들어간 뒤 측정할 시간 (초)
    int threads = 4;
    int inputHz = 20;
    std::string csv;       // 초마다 한 줄
    // 통과 기준
    double minSnapshotRate = 25.0; // 클라이언트별 초당 스냅샷 (서버는 30)
    double maxGapP99 = 100.0;      // 스냅샷 간격 p99 (ms)
    double maxLatencyP99 = 150.0;  // 입력 지연 p99 (ms)
};
Config g_cfg;

struct Bot
{
    std::unique_ptr<GameSession> session;
    Clock::time_point connectAt;      // 이 시각에 접속
    Clock::time_point nextInput;
    Clock::time_point inGameSince;
    bool connected = false, readySent = false, inGame = false, failed = false, droppedUnexpectedly = false;
    bool measureStarted = false;      // 측정 구간: 이 봇이 받은 스냅샷 수와 시각
    long long snapsFrom = 0, snapsTo = 0;
    Clock::time_point measureFrom, measureTo;
    double secondsToGame = -1;
    std::mt19937 rng;
    Vector3 heading{1, 0, 0};
    int tick = 0;
};

// 스레드마다 모으고 끝에 합친다
struct Samples
{
    std::vector<double> latency, gaps, timeToGame;
};

std::atomic<int> g_connected{0}, g_inGame{0}, g_failedConnect{0}, g_dropped{0};
std::atomic<long long> g_bytesIn{0}, g_snapshots{0}, g_inputs{0};
std::atomic<bool> g_measuring{false}, g_stop{false};

double Percentile(std::vector<double> v, double p)
{
    if (v.empty())
        return 0.0;
    std::sort(v.begin(), v.end());
    const size_t i = (std::min)(v.size() - 1, static_cast<size_t>(p * (v.size() - 1) + 0.5));
    return v[i];
}

void Report(bool ok, const std::string &what)
{
    std::printf("SMOKE: %s %s\n", ok ? "PASS" : "FAIL", what.c_str());
    std::fflush(stdout);
}

void SendInput(Bot &b)
{
    KeyInput in;
    // 1초 정도마다 방향을 바꾸며 걷는다
    if (b.tick % 20 == 0)
    {
        std::uniform_real_distribution<float> angle(0.f, 6.2831853f);
        const float a = angle(b.rng);
        b.heading = Vector3{std::cos(a), 0.f, std::sin(a)};
    }
    in.Key_W = true;
    const bool shoot = b.tick % 4 == 0;
    b.session->SendInput(in, b.heading, b.heading, shoot);
    ++b.tick;
    g_inputs.fetch_add(1);
}

void RunThread(std::vector<Bot> &bots, Samples &out)
{
    const auto input_interval = std::chrono::microseconds(1000000 / (std::max)(1, g_cfg.inputHz));
    std::vector<long long> last_bytes_per_bot(bots.size(), 0), last_snaps(bots.size(), 0);
    while (!g_stop.load())
    {
        const auto now = Clock::now();
        for (size_t i = 0; i < bots.size(); ++i)
        {
            Bot &b = bots[i];
            if (b.failed)
                continue;
            if (!b.connected)
            {
                if (now < b.connectAt)
                    continue;
                if (!b.session->Connect(g_cfg.ip.c_str(), g_cfg.port, b.session->Tag().c_str(), WeaponRifle))
                {
                    b.failed = true;
                    g_failedConnect.fetch_add(1);
                    continue;
                }
                b.connected = true;
                g_connected.fetch_add(1);
            }

            GameSession &s = *b.session;
            s.Poll();
            if (!s.Connected())
            {
                if (!b.droppedUnexpectedly)
                {
                    b.droppedUnexpectedly = true;
                    g_dropped.fetch_add(1);
                    g_connected.fetch_sub(1);
                    if (b.inGame)
                        g_inGame.fetch_sub(1);
                }
                b.failed = true;
                continue;
            }

            if (s.State() == SessionState::Lobby && !b.readySent)
            {
                s.SetReady(true, WeaponRifle);
                b.readySent = true;
            }
            if (s.State() == SessionState::InGame && s.MyIndex() >= 0 && !b.inGame)
            {
                b.inGame = true;
                b.inGameSince = now;
                b.nextInput = now;
                b.secondsToGame = std::chrono::duration<double>(now - b.connectAt).count();
                out.timeToGame.push_back(b.secondsToGame);
                g_inGame.fetch_add(1);
            }
            if (b.inGame && now >= b.nextInput)
            {
                SendInput(b);
                b.nextInput += input_interval;
                if (b.nextInput < now)
                    b.nextInput = now + input_interval; // 밀렸으면 따라잡지 않는다
            }

            // 측정 구간이면 샘플을 모은다
            s.measure = g_measuring.load() && b.inGame;
            if (s.measure)
            {
                if (!b.measureStarted)
                {
                    b.measureStarted = true;
                    b.snapsFrom = s.SnapshotsIn();
                    b.measureFrom = now;
                }
                b.snapsTo = s.SnapshotsIn();
                b.measureTo = now;
                auto &lat = s.LatencySamples();
                out.latency.insert(out.latency.end(), lat.begin(), lat.end());
                auto &gaps = s.SnapshotGaps();
                out.gaps.insert(out.gaps.end(), gaps.begin(), gaps.end());
            }
            s.LatencySamples().clear();
            s.SnapshotGaps().clear();

            const long long bytes = s.BytesIn();
            g_bytesIn.fetch_add(bytes - last_bytes_per_bot[i]);
            last_bytes_per_bot[i] = bytes;
            const long long snaps = s.SnapshotsIn();
            g_snapshots.fetch_add(snaps - last_snaps[i]);
            last_snaps[i] = snaps;
        }
        std::this_thread::sleep_for(5ms);
    }
}

bool ParseArgs(int argc, char **argv)
{
    for (int i = 1; i < argc; ++i)
    {
        const std::string a = argv[i];
        auto next = [&]() -> const char * { return i + 1 < argc ? argv[++i] : nullptr; };
        const char *v = nullptr;
        if (a == "--ip" && (v = next()))
            g_cfg.ip = v;
        else if (a == "--port" && (v = next()))
            g_cfg.port = std::atoi(v);
        else if (a == "--clients" && (v = next()))
            g_cfg.clients = (std::max)(4, std::atoi(v) / 4 * 4); // 방이 4명씩이므로 4의 배수
        else if (a == "--ramp" && (v = next()))
            g_cfg.ramp = (std::max)(1, std::atoi(v));
        else if (a == "--duration" && (v = next()))
            g_cfg.duration = (std::max)(1, std::atoi(v));
        else if (a == "--threads" && (v = next()))
            g_cfg.threads = (std::max)(1, std::atoi(v));
        else if (a == "--input-hz" && (v = next()))
            g_cfg.inputHz = (std::max)(1, std::atoi(v));
        else if (a == "--csv" && (v = next()))
            g_cfg.csv = v;
        else if (a == "--map" && (v = next()))
            ; // run-server-test.ps1 이 모든 테스트에 넘기는 인자 (여기서는 쓰지 않음)
        else
        {
            std::printf("usage: LoadTest [--ip 127.0.0.1] [--port 9000] [--clients 400] [--ramp 100] "
                        "[--duration 60] [--threads 4] [--input-hz 20] [--csv load.csv]\n");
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
    if (!net::Startup())
        return 2;

    std::printf("load test: %d clients, %d/s ramp, %d s measured, %d threads, %d inputs/s each, server %s:%d\n",
                g_cfg.clients, g_cfg.ramp, g_cfg.duration, g_cfg.threads, g_cfg.inputHz, g_cfg.ip.c_str(),
                g_cfg.port);

    // 봇을 스레드에 나눠 담는다. 접속 시각은 ramp 에 맞춰 차례로.
    const auto start = Clock::now() + 200ms;
    std::vector<std::vector<Bot>> groups(static_cast<size_t>(g_cfg.threads));
    for (int i = 0; i < g_cfg.clients; ++i)
    {
        Bot b;
        char name[MAX_NUM_NAME];
        std::snprintf(name, sizeof(name), "lt%04d", i);
        b.session.reset(new GameSession(name));
        b.session->quiet = true; // 봇마다 상태 변화 로그를 찍지 않는다
        b.connectAt = start + std::chrono::microseconds(static_cast<long long>(i) * 1000000 / g_cfg.ramp);
        b.rng.seed(static_cast<unsigned>(i) * 7919u + 1u);
        groups[static_cast<size_t>(i % g_cfg.threads)].push_back(std::move(b));
    }
    std::vector<Samples> samples(groups.size());
    std::vector<std::thread> threads;
    for (size_t t = 0; t < groups.size(); ++t)
        threads.emplace_back(RunThread, std::ref(groups[t]), std::ref(samples[t]));

    FILE *csv = nullptr;
    if (!g_cfg.csv.empty())
    {
#ifdef _MSC_VER
        if (fopen_s(&csv, g_cfg.csv.c_str(), "w") != 0)
            csv = nullptr;
#else
        csv = std::fopen(g_cfg.csv.c_str(), "w");
#endif
        if (csv)
            std::fprintf(csv, "time_s,connected,in_game,snapshots_s,kb_in_s,inputs_s,dropped\n");
    }

    // 1) 모두 게임에 들어갈 때까지 (접속 시간 + 여유 20초)
    const auto ramp_deadline = start + std::chrono::seconds(g_cfg.clients / g_cfg.ramp + 20);
    long long prev_bytes = 0, prev_snaps = 0, prev_inputs = 0;
    auto print_second = [&](double t, const char *phase) {
        const long long bytes = g_bytesIn.load(), snaps = g_snapshots.load(), inputs = g_inputs.load();
        std::printf("[load] %s t=%3.0fs connected %d in game %d | %lld snapshots/s, %.1f KB/s in, %lld inputs/s | "
                    "dropped %d, failed %d\n",
                    phase, t, g_connected.load(), g_inGame.load(), snaps - prev_snaps, (bytes - prev_bytes) / 1024.0,
                    inputs - prev_inputs, g_dropped.load(), g_failedConnect.load());
        if (csv)
            std::fprintf(csv, "%.0f,%d,%d,%lld,%.1f,%lld,%d\n", t, g_connected.load(), g_inGame.load(),
                         snaps - prev_snaps, (bytes - prev_bytes) / 1024.0, inputs - prev_inputs, g_dropped.load());
        prev_bytes = bytes;
        prev_snaps = snaps;
        prev_inputs = inputs;
        std::fflush(stdout);
        if (csv)
            std::fflush(csv);
    };
    double t = 0;
    while (g_inGame.load() + g_failedConnect.load() + g_dropped.load() < g_cfg.clients && Clock::now() < ramp_deadline)
    {
        std::this_thread::sleep_for(1s);
        print_second(++t, "ramp");
    }
    const int reached = g_inGame.load();

    // 2) 측정
    g_measuring = true;
    const auto measure_start = Clock::now();
    for (int s = 0; s < g_cfg.duration; ++s)
    {
        std::this_thread::sleep_for(1s);
        print_second(++t, "load");
    }
    g_measuring = false;
    const double measured = std::chrono::duration<double>(Clock::now() - measure_start).count();
    g_stop = true;
    for (auto &th : threads)
        th.join();
    if (csv)
        std::fclose(csv);

    // 결과
    Samples all;
    for (auto &s : samples)
    {
        all.latency.insert(all.latency.end(), s.latency.begin(), s.latency.end());
        all.gaps.insert(all.gaps.end(), s.gaps.begin(), s.gaps.end());
        all.timeToGame.insert(all.timeToGame.end(), s.timeToGame.begin(), s.timeToGame.end());
    }
    // 클라이언트별 초당 스냅샷 (측정 구간에 받은 수 / 그 구간 길이). 스레드가 끝난 뒤라 안전하게 읽는다
    double min_rate = 1e9, sum_rate = 0;
    int counted = 0;
    for (auto &g : groups)
        for (auto &b : g)
        {
            const double secs = std::chrono::duration<double>(b.measureTo - b.measureFrom).count();
            if (!b.measureStarted || b.failed || secs < 1.0)
                continue;
            const double rate = (b.snapsTo - b.snapsFrom) / secs;
            min_rate = (std::min)(min_rate, rate);
            sum_rate += rate;
            ++counted;
        }
    if (counted == 0)
        min_rate = 0;
    const double total_rate = counted ? sum_rate / counted : 0.0;

    const double lat50 = Percentile(all.latency, 0.50), lat99 = Percentile(all.latency, 0.99),
                 latmax = Percentile(all.latency, 1.0);
    const double gap50 = Percentile(all.gaps, 0.50), gap99 = Percentile(all.gaps, 0.99),
                 gapmax = Percentile(all.gaps, 1.0);
    const double ttg99 = Percentile(all.timeToGame, 0.99);

    char buf[400];
    std::snprintf(buf, sizeof(buf), "%d of %d clients reached the game (p99 %.1fs from connect), %d failed to "
                                    "connect, %d dropped",
                  reached, g_cfg.clients, ttg99, g_failedConnect.load(), g_dropped.load());
    Report(reached == g_cfg.clients && g_failedConnect.load() == 0, buf);
    std::snprintf(buf, sizeof(buf), "no unexpected disconnects during %.0fs of load (%d dropped)", measured,
                  g_dropped.load());
    Report(g_dropped.load() == 0, buf);
    std::snprintf(buf, sizeof(buf), "snapshot rate per client: average %.1f/s, slowest client %.1f/s over %d clients "
                                    "(server sends 30/s; limit >= %.0f)",
                  total_rate, min_rate, counted, g_cfg.minSnapshotRate);
    Report(min_rate >= g_cfg.minSnapshotRate, buf);
    std::snprintf(buf, sizeof(buf), "snapshot gap p50 %.1f ms, p99 %.1f ms, max %.1f ms (%zu samples; limit p99 <= "
                                    "%.0f ms)",
                  gap50, gap99, gapmax, all.gaps.size(), g_cfg.maxGapP99);
    Report(!all.gaps.empty() && gap99 <= g_cfg.maxGapP99, buf);
    std::snprintf(buf, sizeof(buf), "input delay p50 %.1f ms, p99 %.1f ms, max %.1f ms (%zu samples; limit p99 <= "
                                    "%.0f ms)",
                  lat50, lat99, latmax, all.latency.size(), g_cfg.maxLatencyP99);
    Report(!all.latency.empty() && lat99 <= g_cfg.maxLatencyP99, buf);
    std::printf("RESULT clients=%d reached=%d dropped=%d snap_rate=%.1f gap_p99=%.1f lat_p50=%.1f lat_p99=%.1f\n",
                g_cfg.clients, reached, g_dropped.load(), total_rate, gap99, lat50, lat99);

    net::Cleanup();
    const bool ok = reached == g_cfg.clients && g_dropped.load() == 0 && min_rate >= g_cfg.minSnapshotRate &&
                    gap99 <= g_cfg.maxGapP99 && lat99 <= g_cfg.maxLatencyP99;
    return ok ? 0 : 1;
}
