// 동접 부하 / 스트레스 테스트: 봇이 실제 서버에 접속해서 로비 -> Ready -> 게임을 진행한다 (Windows / Linux)
//
// 고정 부하:   LoadTest --port 9000 --clients 400 --duration 60
// 스트레스:    LoadTest --port 9000 --step 200 --max 2000 --step-seconds 15 [--server-stats server.csv]
//                       [--report stress.md] [--keep-going]
//
//  - 봇은 초당 --ramp 개씩 접속한다. 서버는 4명씩 방을 채우고, 4명이 모두 Ready 면 게임이 시작된다.
//  - 게임 중에는 --input-hz 로 입력을 보낸다: 방향을 바꿔 가며 걷고, 4번에 1번 사격.
//  - 봇은 --threads 개의 스레드에 나눠 담고, 스레드마다 5ms 간격으로 모든 봇의 소켓을 읽는다.
//  - 스트레스: --step 명씩 늘려 가며 단계마다 --step-seconds 동안 잰다. 기준을 처음 넘는 단계에서 멈춘다
//    (--keep-going 이면 --max 까지 계속).
//
// 단계마다 재는 것:
//  - 클라이언트별 초당 스냅샷 (서버는 30Hz), 스냅샷 도착 간격, 입력 지연 (입력 번호 inputSeq / lastInputSeq)
//  - 접속 실패, 예상치 못한 끊김
//  - 봇 루프 시간: 한 스레드가 맡은 봇을 한 바퀴 도는 데 걸린 시간. 5ms 를 넘으면 봇 쪽이 밀려서
//    그 단계의 지연 / 간격 값이 실제보다 크게 나온다 (같은 머신에서 서버와 CPU 를 나눠 쓰므로)
//  - --server-stats 로 서버의 CSV(TCPServer --stats)를 주면 같은 구간의 서버 틱 시간과 송신량을 붙인다
//
// 결과는 "SMOKE: PASS/FAIL ..." 줄, "RESULT ..." 줄, 단계별 표(--report 면 마크다운 파일)로 출력한다.

#include "GameSession.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <mutex>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <vector>
#ifdef _WIN32
#include <share.h>
#include <timeapi.h>
#pragma comment(lib, "winmm.lib")
#endif

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

namespace
{
struct Config
{
    std::string ip = "127.0.0.1";
    int port = 9000;
    int clients = 400;      // 고정 부하: 봇 수
    int duration = 60;      // 고정 부하: 측정 시간 (초)
    int step = 0;           // 스트레스: 단계마다 늘릴 봇 수 (0 이면 고정 부하)
    int max = 2000;         // 스트레스: 최대 봇 수
    int stepSeconds = 15;   // 스트레스: 단계마다 측정 시간
    bool keepGoing = false; // 스트레스: 기준을 넘어도 max 까지 계속
    int ramp = 200;         // 초당 접속 수
    int threads = 4;
    int inputHz = 20;
    std::string csv;         // 초마다 한 줄
    std::string serverStats; // 서버 CSV (TCPServer --stats)
    std::string report;      // 단계별 표 (마크다운)
    // 기준
    double minSnapshotRate = 25.0; // 가장 느린 클라이언트의 초당 스냅샷 (서버는 30)
    double maxGapP99 = 100.0;      // 스냅샷 간격 p99 (ms)
    double maxLatencyP99 = 150.0;  // 입력 지연 p99 (ms)
    double maxOverrunPercent = 1.0; // 16.7ms 를 넘긴 서버 틱의 비율 (%, 서버 CSV 가 있을 때만).
                                    // 1초마다의 p99 최댓값으로 판정하면 한 번의 순간 지연(다른 프로세스 등)에 흔들려서
                                    // 단계 전체에서 예산을 넘긴 틱의 비율로 판정한다
};
Config g_cfg;

struct Bot
{
    std::unique_ptr<GameSession> session;
    int wave = 0, indexInWave = 0;
    bool scheduled = false;
    Clock::time_point connectAt, nextInput;
    bool connected = false, readySent = false, inGame = false, failed = false, dropped = false;
    // 단계 측정: 이 봇이 그 단계에서 받은 스냅샷 수와 구간
    int curStep = -1;
    long long snapsFrom = 0, snapsTo = 0;
    Clock::time_point from, to;
    std::mt19937 rng;
    Vector3 heading{1, 0, 0};
    int tick = 0;
};

// 스레드마다 모으고 단계가 끝나면 메인이 읽는다 (mutex 로 보호)
struct StepSamples
{
    std::vector<double> latency, gaps, rates, loopMs, timeToGame;
};
struct ThreadData
{
    std::vector<Bot> bots;
    std::mutex m;
    std::vector<StepSamples> steps;
    std::atomic<long long> iterations{0};
};

std::vector<std::unique_ptr<ThreadData>> g_threads;
std::atomic<int> g_wavesActive{0};
std::atomic<long long> g_waveStartNs[256];
std::atomic<int> g_step{-1}; // 측정 중인 단계 (-1: 측정 안 함)
std::atomic<int> g_connected{0}, g_inGame{0}, g_failedConnect{0}, g_dropped{0};
std::atomic<long long> g_bytesIn{0}, g_snapshots{0}, g_inputs{0};
std::atomic<bool> g_stop{false};

long long NowNs() { return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count(); }
long long UnixMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
        .count();
}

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

FILE *OpenWrite(const std::string &path)
{
#ifdef _MSC_VER
    return _fsopen(path.c_str(), "w", _SH_DENYWR); // 기록 중에도 다른 프로그램이 읽을 수 있게
#else
    return std::fopen(path.c_str(), "w");
#endif
}

void SendInput(Bot &b)
{
    if (b.tick % 20 == 0) // 1초 정도마다 방향을 바꾼다
    {
        std::uniform_real_distribution<float> angle(0.f, 6.2831853f);
        const float a = angle(b.rng);
        b.heading = Vector3{std::cos(a), 0.f, std::sin(a)};
    }
    KeyInput in;
    in.Key_W = true;
    b.session->SendInput(in, b.heading, b.heading, b.tick % 4 == 0);
    ++b.tick;
    g_inputs.fetch_add(1);
}

void FinishStep(Bot &b, ThreadData &td)
{
    const double secs = std::chrono::duration<double>(b.to - b.from).count();
    if (b.curStep >= 0 && secs >= 1.0)
    {
        std::lock_guard<std::mutex> lg(td.m);
        td.steps[static_cast<size_t>(b.curStep)].rates.push_back((b.snapsTo - b.snapsFrom) / secs);
    }
}

void RunThread(ThreadData &td)
{
    const auto input_interval = std::chrono::microseconds(1000000 / (std::max)(1, g_cfg.inputHz));
    std::vector<long long> last_bytes(td.bots.size(), 0), last_snaps(td.bots.size(), 0);
    std::vector<double> lat, gaps;
    while (!g_stop.load())
    {
        const auto loop_start = Clock::now();
        const int waves = g_wavesActive.load();
        const int step = g_step.load();
        for (size_t i = 0; i < td.bots.size(); ++i)
        {
            Bot &b = td.bots[i];
            if (b.failed || b.wave >= waves)
                continue;
            const auto now = Clock::now();
            if (!b.scheduled)
            {
                // 이 봇의 단계가 시작됐다: ramp 에 맞춰 접속 시각을 정한다
                const auto wave_start = Clock::time_point(std::chrono::nanoseconds(g_waveStartNs[b.wave].load()));
                b.connectAt = wave_start + std::chrono::microseconds(static_cast<long long>(b.indexInWave) * 1000000 /
                                                                     g_cfg.ramp);
                b.scheduled = true;
            }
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
                b.failed = b.dropped = true;
                g_dropped.fetch_add(1);
                g_connected.fetch_sub(1);
                if (b.inGame)
                    g_inGame.fetch_sub(1);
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
                b.nextInput = now;
                g_inGame.fetch_add(1);
                std::lock_guard<std::mutex> lg(td.m); // 접속부터 게임 시작까지 (그 봇이 들어온 단계에 기록)
                td.steps[static_cast<size_t>(b.wave)].timeToGame.push_back(
                    std::chrono::duration<double>(now - b.connectAt).count());
            }
            if (b.inGame && now >= b.nextInput)
            {
                SendInput(b);
                b.nextInput += input_interval;
                if (b.nextInput < now)
                    b.nextInput = now + input_interval; // 밀렸으면 따라잡지 않는다
            }

            // 단계 측정
            if (b.inGame && step != b.curStep)
            {
                FinishStep(b, td);
                b.curStep = step;
                if (step >= 0)
                {
                    b.snapsFrom = s.SnapshotsIn();
                    b.from = now;
                }
            }
            if (b.inGame && step >= 0)
            {
                b.snapsTo = s.SnapshotsIn();
                b.to = now;
            }
            s.measure = b.inGame && step >= 0;
            if (s.measure)
            {
                lat.insert(lat.end(), s.LatencySamples().begin(), s.LatencySamples().end());
                gaps.insert(gaps.end(), s.SnapshotGaps().begin(), s.SnapshotGaps().end());
            }
            s.LatencySamples().clear();
            s.SnapshotGaps().clear();

            const long long bytes = s.BytesIn();
            g_bytesIn.fetch_add(bytes - last_bytes[i]);
            last_bytes[i] = bytes;
            const long long snaps = s.SnapshotsIn();
            g_snapshots.fetch_add(snaps - last_snaps[i]);
            last_snaps[i] = snaps;
        }
        const double loop_ms = std::chrono::duration<double, std::milli>(Clock::now() - loop_start).count();
        if (step >= 0)
        {
            std::lock_guard<std::mutex> lg(td.m);
            StepSamples &ss = td.steps[static_cast<size_t>(step)];
            ss.latency.insert(ss.latency.end(), lat.begin(), lat.end());
            ss.gaps.insert(ss.gaps.end(), gaps.begin(), gaps.end());
            ss.loopMs.push_back(loop_ms);
        }
        lat.clear();
        gaps.clear();
        td.iterations.fetch_add(1);
        std::this_thread::sleep_for(5ms);
    }
    for (auto &b : td.bots) // 마지막 단계 마무리
        if (b.inGame && !b.failed)
            FinishStep(b, td);
}

// 모든 스레드가 지금부터 두 바퀴 이상 돌 때까지 (단계가 바뀐 것을 모든 봇이 보게)
void WaitForThreads()
{
    std::vector<long long> base;
    for (auto &t : g_threads)
        base.push_back(t->iterations.load());
    for (int i = 0; i < 400; ++i)
    {
        bool done = true;
        for (size_t t = 0; t < g_threads.size(); ++t)
            done = done && g_threads[t]->iterations.load() >= base[t] + 2;
        if (done)
            return;
        std::this_thread::sleep_for(5ms);
    }
}

// ---------------------------------------------------------------- 서버 CSV (TCPServer --stats)

struct ServerRow
{
    long long unixMs = 0;
    int users = 0;
    double tickAvg = 0, tickP99 = 0, tickMax = 0, overruns = 0, kbOut = 0, pending = 0, ticks = 0;
};

std::vector<ServerRow> ReadServerStats(const std::string &path)
{
    std::vector<ServerRow> rows;
    std::ifstream f(path);
    std::string line;
    std::getline(f, line); // 머리줄
    while (std::getline(f, line))
    {
        std::vector<std::string> c;
        std::stringstream ss(line);
        std::string cell;
        while (std::getline(ss, cell, ','))
            c.push_back(cell);
        if (c.size() < 13)
            continue;
        ServerRow r;
        r.unixMs = std::atoll(c[0].c_str());
        r.users = std::atoi(c[2].c_str());
        r.tickAvg = std::atof(c[4].c_str());
        r.tickP99 = std::atof(c[5].c_str());
        r.tickMax = std::atof(c[6].c_str());
        r.overruns = std::atof(c[7].c_str());
        r.kbOut = std::atof(c[11].c_str());
        r.pending = std::atof(c[12].c_str());
        if (c.size() > 21)
            r.ticks = std::atof(c[21].c_str());
        rows.push_back(r);
    }
    return rows;
}

// ---------------------------------------------------------------- 단계 결과

struct StepResult
{
    int target = 0, reached = 0, dropped = 0, failed = 0;
    double seconds = 0;
    long long fromUnixMs = 0, toUnixMs = 0;
    double rateAvg = 0, rateMin = 0, gap50 = 0, gap99 = 0, gapMax = 0, lat50 = 0, lat99 = 0, latMax = 0;
    double loop99 = 0, ttg99 = 0;
    size_t latSamples = 0, gapSamples = 0;
    bool hasServer = false;
    double tickAvg = 0, tickP99 = 0, tickMax = 0, overruns = 0, kbOut = 0, pending = 0, ticks = 0;
    double overrunPercent = 0;
    std::string broken; // 넘은 기준 (비어 있으면 통과)
};

StepResult Collect(int step)
{
    StepResult r;
    StepSamples all;
    for (auto &t : g_threads)
    {
        std::lock_guard<std::mutex> lg(t->m);
        const StepSamples &s = t->steps[static_cast<size_t>(step)];
        all.latency.insert(all.latency.end(), s.latency.begin(), s.latency.end());
        all.gaps.insert(all.gaps.end(), s.gaps.begin(), s.gaps.end());
        all.rates.insert(all.rates.end(), s.rates.begin(), s.rates.end());
        all.loopMs.insert(all.loopMs.end(), s.loopMs.begin(), s.loopMs.end());
        all.timeToGame.insert(all.timeToGame.end(), s.timeToGame.begin(), s.timeToGame.end());
    }
    double sum = 0;
    r.rateMin = all.rates.empty() ? 0 : 1e9;
    for (double v : all.rates)
    {
        sum += v;
        r.rateMin = (std::min)(r.rateMin, v);
    }
    r.rateAvg = all.rates.empty() ? 0 : sum / all.rates.size();
    r.gap50 = Percentile(all.gaps, 0.5);
    r.gap99 = Percentile(all.gaps, 0.99);
    r.gapMax = Percentile(all.gaps, 1.0);
    r.lat50 = Percentile(all.latency, 0.5);
    r.lat99 = Percentile(all.latency, 0.99);
    r.latMax = Percentile(all.latency, 1.0);
    r.loop99 = Percentile(all.loopMs, 0.99);
    r.ttg99 = Percentile(all.timeToGame, 0.99);
    r.latSamples = all.latency.size();
    r.gapSamples = all.gaps.size();
    return r;
}

void AttachServer(StepResult &r, const std::vector<ServerRow> &rows)
{
    int n = 0;
    for (const auto &row : rows)
    {
        if (row.unixMs < r.fromUnixMs || row.unixMs > r.toUnixMs + 500)
            continue;
        ++n;
        r.tickAvg += row.tickAvg;
        r.tickP99 = (std::max)(r.tickP99, row.tickP99);
        r.tickMax = (std::max)(r.tickMax, row.tickMax);
        r.overruns += row.overruns;
        r.ticks += row.ticks;
        r.kbOut += row.kbOut;
        r.pending = (std::max)(r.pending, row.pending);
    }
    if (n == 0)
        return;
    r.hasServer = true;
    r.overrunPercent = r.ticks > 0 ? 100.0 * r.overruns / r.ticks : 0.0;
    r.tickAvg /= n;
    r.kbOut /= n;
}

void Judge(StepResult &r)
{
    std::string b;
    auto add = [&b](const std::string &s) { b += (b.empty() ? "" : ", ") + s; };
    char buf[96];
    if (r.reached < r.target)
    {
        std::snprintf(buf, sizeof(buf), "%d of %d reached the game", r.reached, r.target);
        add(buf);
    }
    if (r.dropped > 0)
        add(std::to_string(r.dropped) + " dropped");
    if (r.rateMin < g_cfg.minSnapshotRate)
    {
        std::snprintf(buf, sizeof(buf), "slowest client %.1f snapshots/s", r.rateMin);
        add(buf);
    }
    if (r.gap99 > g_cfg.maxGapP99)
    {
        std::snprintf(buf, sizeof(buf), "snapshot gap p99 %.0f ms", r.gap99);
        add(buf);
    }
    if (r.lat99 > g_cfg.maxLatencyP99)
    {
        std::snprintf(buf, sizeof(buf), "input delay p99 %.0f ms", r.lat99);
        add(buf);
    }
    if (r.hasServer && r.overrunPercent > g_cfg.maxOverrunPercent)
    {
        std::snprintf(buf, sizeof(buf), "%.1f%% of server ticks over 16.7 ms", r.overrunPercent);
        add(buf);
    }
    r.broken = b;
}

std::string TableRow(const StepResult &r)
{
    char buf[512];
    char server[160] = "-";
    if (r.hasServer)
        std::snprintf(server, sizeof(server), "%.2f / %.2f / %.2f | %.0f (%.2f%%) | %.0f", r.tickAvg, r.tickP99,
                      r.tickMax, r.overruns, r.overrunPercent, r.kbOut);
    else
        std::snprintf(server, sizeof(server), "- | - | -");
    std::snprintf(buf, sizeof(buf), "| %d | %d | %d | %.1f (%.1f) | %.0f | %.0f / %.0f | %s | %.1f%s | %s |",
                  r.target, r.reached, r.dropped, r.rateAvg, r.rateMin, r.gap99, r.lat50, r.lat99, server, r.loop99,
                  r.loop99 > 5.0 ? " (bots lagging)" : "", r.broken.empty() ? "ok" : r.broken.c_str());
    return buf;
}

const char *kTableHead =
    "| clients | in game | dropped | snapshots/s avg (slowest) | gap p99 ms | input delay p50 / p99 ms | "
    "server tick avg / p99 / max ms | ticks > 16.7 ms | server out KB/s | bot loop p99 ms | verdict |\n"
    "|---|---|---|---|---|---|---|---|---|---|---|";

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
        else if (a == "--duration" && (v = next()))
            g_cfg.duration = (std::max)(1, std::atoi(v));
        else if (a == "--step" && (v = next()))
            g_cfg.step = (std::max)(4, std::atoi(v) / 4 * 4);
        else if (a == "--max" && (v = next()))
            g_cfg.max = (std::max)(4, std::atoi(v) / 4 * 4);
        else if (a == "--step-seconds" && (v = next()))
            g_cfg.stepSeconds = (std::max)(2, std::atoi(v));
        else if (a == "--keep-going")
            g_cfg.keepGoing = true;
        else if (a == "--ramp" && (v = next()))
            g_cfg.ramp = (std::max)(1, std::atoi(v));
        else if (a == "--threads" && (v = next()))
            g_cfg.threads = (std::max)(1, std::atoi(v));
        else if (a == "--input-hz" && (v = next()))
            g_cfg.inputHz = (std::max)(1, std::atoi(v));
        else if (a == "--csv" && (v = next()))
            g_cfg.csv = v;
        else if (a == "--server-stats" && (v = next()))
            g_cfg.serverStats = v;
        else if (a == "--report" && (v = next()))
            g_cfg.report = v;
        else if (a == "--map" && (v = next()))
            ; // run-server-test.ps1 이 모든 테스트에 넘기는 인자 (여기서는 쓰지 않음)
        else
        {
            std::printf("usage: LoadTest [--ip 127.0.0.1] [--port 9000] [--ramp 200] [--threads 4] [--input-hz 20]\n"
                        "                 fixed:  [--clients 400] [--duration 60]\n"
                        "                 stress: --step 200 [--max 2000] [--step-seconds 15] [--keep-going]\n"
                        "                 output: [--csv per-second.csv] [--server-stats server.csv] [--report table.md]\n");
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
#ifdef _WIN32
    // Windows 기본 타이머 해상도는 15.6ms 라 sleep_for(5ms) 가 실제로는 15.6ms 쉰다.
    // 그러면 봇이 소켓을 늦게 읽어서 지연과 간격이 실제보다 크게 나온다. 1ms 로 올린다.
    timeBeginPeriod(1);
#endif

    const bool stress = g_cfg.step > 0;
    const int wave_size = stress ? g_cfg.step : g_cfg.clients;
    const int total = stress ? (std::max)(g_cfg.step, g_cfg.max / g_cfg.step * g_cfg.step) : g_cfg.clients;
    const int waves = total / wave_size;
    const int measure_seconds = stress ? g_cfg.stepSeconds : g_cfg.duration;
    if (waves > 256)
    {
        std::printf("too many steps (max 256)\n");
        return 2;
    }
    if (stress)
        std::printf("stress test: +%d clients per step up to %d, %d s per step, %d/s ramp, %d threads, %d inputs/s\n",
                    wave_size, total, measure_seconds, g_cfg.ramp, g_cfg.threads, g_cfg.inputHz);
    else
        std::printf("load test: %d clients, %d s measured, %d/s ramp, %d threads, %d inputs/s\n", total,
                    measure_seconds, g_cfg.ramp, g_cfg.threads, g_cfg.inputHz);
    std::fflush(stdout);

    // 봇을 미리 모두 만들어 스레드에 나눠 담는다. 단계가 시작되면 그 단계의 봇이 접속한다.
    for (int t = 0; t < g_cfg.threads; ++t)
    {
        g_threads.emplace_back(new ThreadData);
        g_threads.back()->steps.resize(static_cast<size_t>(waves));
    }
    for (int i = 0; i < total; ++i)
    {
        Bot b;
        char name[MAX_NUM_NAME];
        std::snprintf(name, sizeof(name), "lt%04d", i);
        b.session.reset(new GameSession(name));
        b.session->quiet = true;
        b.wave = i / wave_size;
        b.indexInWave = i % wave_size;
        b.rng.seed(static_cast<unsigned>(i) * 7919u + 1u);
        g_threads[static_cast<size_t>(i % g_cfg.threads)]->bots.push_back(std::move(b));
    }
    std::vector<std::thread> threads;
    for (auto &t : g_threads)
        threads.emplace_back(RunThread, std::ref(*t));

    FILE *csv = g_cfg.csv.empty() ? nullptr : OpenWrite(g_cfg.csv);
    if (csv)
        std::fprintf(csv, "time_s,step,connected,in_game,snapshots_s,kb_in_s,inputs_s,dropped\n");
    long long prev_bytes = 0, prev_snaps = 0, prev_inputs = 0;
    double t = 0;
    auto second = [&](const char *phase, int step) {
        std::this_thread::sleep_for(1s);
        ++t;
        const long long bytes = g_bytesIn.load(), snaps = g_snapshots.load(), inputs = g_inputs.load();
        std::printf("[load] %s t=%3.0fs connected %d in game %d | %lld snapshots/s, %.1f KB/s in, %lld inputs/s | "
                    "dropped %d, failed %d\n",
                    phase, t, g_connected.load(), g_inGame.load(), snaps - prev_snaps, (bytes - prev_bytes) / 1024.0,
                    inputs - prev_inputs, g_dropped.load(), g_failedConnect.load());
        if (csv)
        {
            std::fprintf(csv, "%.0f,%d,%d,%d,%lld,%.1f,%lld,%d\n", t, step, g_connected.load(), g_inGame.load(),
                         snaps - prev_snaps, (bytes - prev_bytes) / 1024.0, inputs - prev_inputs, g_dropped.load());
            std::fflush(csv);
        }
        std::fflush(stdout);
        prev_bytes = bytes;
        prev_snaps = snaps;
        prev_inputs = inputs;
    };

    std::vector<StepResult> results;
    int last_ok = 0;
    std::string first_break;
    for (int w = 0; w < waves; ++w)
    {
        const int target = (w + 1) * wave_size;
        // 1) 이번 단계의 봇을 접속시키고 모두 게임에 들어갈 때까지
        g_waveStartNs[w] = NowNs() + 100000000LL;
        g_wavesActive = w + 1;
        const auto deadline = Clock::now() + std::chrono::seconds(wave_size / g_cfg.ramp + 20);
        while (g_inGame.load() + g_failedConnect.load() + g_dropped.load() < target && Clock::now() < deadline)
            second("ramp", -1);

        // 2) 측정
        StepResult r;
        r.target = target;
        r.reached = g_inGame.load();
        r.fromUnixMs = UnixMs();
        g_step = w;
        for (int s = 0; s < measure_seconds; ++s)
            second(stress ? "step" : "load", w);
        g_step = -1;
        r.toUnixMs = UnixMs();
        WaitForThreads();
        StepResult collected = Collect(w);
        collected.target = r.target;
        collected.reached = (std::min)(r.reached, target);
        collected.dropped = g_dropped.load(); // 시작부터 지금까지 끊긴 수
        collected.failed = g_failedConnect.load();
        collected.fromUnixMs = r.fromUnixMs;
        collected.toUnixMs = r.toUnixMs;
        if (!g_cfg.serverStats.empty())
            AttachServer(collected, ReadServerStats(g_cfg.serverStats));
        Judge(collected);
        results.push_back(collected);
        std::printf("[step] %s\n", TableRow(collected).c_str());
        std::fflush(stdout);
        if (collected.broken.empty())
            last_ok = target;
        else if (first_break.empty())
            first_break = std::to_string(target) + " clients: " + collected.broken;
        if (!collected.broken.empty() && stress && !g_cfg.keepGoing)
            break;
        if (g_dropped.load() > target / 2)
            break; // 절반 넘게 끊기면 더 늘려도 의미가 없다
    }
    g_stop = true;
    for (auto &th : threads)
        th.join();
    if (csv)
        std::fclose(csv);

    // 표
    std::printf("\n%s\n", kTableHead);
    for (const auto &r : results)
        std::printf("%s\n", TableRow(r).c_str());
    if (!g_cfg.report.empty())
    {
        if (FILE *f = OpenWrite(g_cfg.report))
        {
            std::fprintf(f, "### %s\n\n", stress ? "Stress test (clients added step by step)" : "Load test");
            std::fprintf(f, "%s\n", kTableHead);
            for (const auto &r : results)
                std::fprintf(f, "%s\n", TableRow(r).c_str());
            std::fprintf(f, "\nLimits: slowest client >= %.0f snapshots/s, gap p99 <= %.0f ms, input delay p99 <= %.0f "
                            "ms, server ticks over 16.7 ms <= %.1f%% of the step's ticks. Server tick p99 / max are the worst "
                            "one-second values. Bot loop p99 above 5 ms means the bots, not the server, were short of "
                            "CPU at that step.\n",
                         g_cfg.minSnapshotRate, g_cfg.maxGapP99, g_cfg.maxLatencyP99, g_cfg.maxOverrunPercent);
            std::fclose(f);
        }
    }

    const StepResult &last = results.back();
    char buf[400];
    bool ok;
    if (stress)
    {
        // 스트레스는 한계를 찾는 것이 목적이라 실패로 치지 않는다
        std::snprintf(buf, sizeof(buf), "stress: held %d clients within the limits%s%s", last_ok,
                      first_break.empty() ? " (no limit reached up to the maximum)" : "; first over the limits at ",
                      first_break.c_str());
        Report(true, buf);
        ok = true;
    }
    else
    {
        std::snprintf(buf, sizeof(buf), "%d of %d clients reached the game (p99 %.1fs from connect), %d failed, %d dropped",
                      last.reached, last.target, last.ttg99, last.failed, last.dropped);
        Report(last.reached == last.target && last.failed == 0, buf);
        std::snprintf(buf, sizeof(buf), "snapshot rate per client: average %.1f/s, slowest %.1f/s (limit >= %.0f)",
                      last.rateAvg, last.rateMin, g_cfg.minSnapshotRate);
        Report(last.rateMin >= g_cfg.minSnapshotRate, buf);
        std::snprintf(buf, sizeof(buf), "snapshot gap p50 %.1f ms, p99 %.1f ms, max %.1f ms (limit p99 <= %.0f)",
                      last.gap50, last.gap99, last.gapMax, g_cfg.maxGapP99);
        Report(last.gapSamples > 0 && last.gap99 <= g_cfg.maxGapP99, buf);
        std::snprintf(buf, sizeof(buf), "input delay p50 %.1f ms, p99 %.1f ms, max %.1f ms (limit p99 <= %.0f)",
                      last.lat50, last.lat99, last.latMax, g_cfg.maxLatencyP99);
        Report(last.latSamples > 0 && last.lat99 <= g_cfg.maxLatencyP99, buf);
        std::snprintf(buf, sizeof(buf), "no unexpected disconnects (%d dropped)", last.dropped);
        Report(last.dropped == 0, buf);
        ok = last.broken.empty();
    }
    std::printf("RESULT %s clients=%d held=%d snap_rate=%.1f slowest=%.1f gap_p99=%.1f lat_p50=%.1f lat_p99=%.1f "
                "tick_p99=%.2f bot_loop_p99=%.1f\n",
                stress ? "stress" : "load", last.target, stress ? last_ok : (ok ? last.target : 0), last.rateAvg,
                last.rateMin, last.gap99, last.lat50, last.lat99, last.tickP99, last.loop99);
    std::fflush(stdout);
    net::Cleanup();
    return ok ? 0 : 1;
}
