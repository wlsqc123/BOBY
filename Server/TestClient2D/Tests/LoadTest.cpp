// 동접 부하 / 스트레스 테스트: 봇이 실제 서버에 접속해서 로비 -> Ready -> 게임을 진행한다 (Windows / Linux)
//
// 고정 부하:   LoadTest --port 9000 --clients 400 --duration 60
// 스트레스:    LoadTest --port 9000 --step 200 [--max 0] [--step-seconds 15] [--server-stats server.csv]
//                       [--keep-going] [--dashboard 8080] [--html stress-report.html] [--report stress.md]
//
//  - 봇은 초당 --ramp 개씩 접속한다. 서버는 4명씩 방을 채우고, 4명이 모두 Ready 면 게임이 시작된다.
//  - 게임 중에는 --input-hz 로 입력을 보낸다: 방향을 바꿔 가며 걷고, 4번에 1번 사격.
//  - 봇은 --threads 개의 스레드에 나눠 담고, 스레드마다 5ms 간격으로 모든 봇의 소켓을 읽는다.
//  - 스트레스: --step 명씩 늘려 가며 단계마다 --step-seconds 동안 잰다.
//      * --max 0 (기본) 이면 상한 없이 계속 늘린다.
//      * 기준을 처음 넘는 단계에서 멈춘다. --keep-going 이면 기준을 넘어도 계속 늘리고,
//        "더 늘려도 의미가 없는" 상태(끊김 / 접속 거부 / 지연 폭증 / 봇 CPU 부족)가 되면 멈춘다.
//      * Ctrl+C 로 멈춰도 그때까지의 결과를 정리해서 남긴다.
//  - --dashboard PORT: http://localhost:PORT 에 실시간 그래프 (기본 8080, 0 이면 끄기, Windows 는 브라우저를 연다)
//  - --html: 끝나면 같은 그래프를 데이터와 함께 HTML 파일로 남긴다 (스트레스 기본 stress-report.html)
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
#include "StressDashboard.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <csignal>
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
    int max = 0;            // 스트레스: 최대 봇 수 (0 이면 상한 없음)
    int stepSeconds = 15;   // 스트레스: 단계마다 측정 시간
    bool keepGoing = false; // 스트레스: 기준을 넘어도 계속 (의미가 없어질 때까지)
    int ramp = 200;         // 초당 접속 수
    int threads = 0;        // 0 이면 CPU 수에 맞춰
    int inputHz = 20;
    // 장기 실행(soak): --clients 명이 soakMinutes 분 동안 게임 -> 나가기 -> 다시 접속을 반복한다
    int soakMinutes = 0;
    int churnMin = 30, churnMax = 90; // 게임에 머무는 시간 (초, 봇마다 무작위)
    double maxMemGrowthMb = 20.0;     // 준비 시간 뒤 서버 private 메모리 증가 허용치 (MB)
    double maxHandleGrowth = 100.0;   // 같은 구간의 핸들 수 증가 허용치
    int reconnectPct = 0;             // soak: 나갈 때 이 비율(%)은 연결을 끊어 버리고(RST) 토큰으로 같은 게임에 돌아온다
    int dashboard = -1;      // -1: 스트레스면 8080, 고정 부하면 끔
    bool openBrowser = true; // Windows: 대시보드를 브라우저로 연다
    bool htmlSet = false;
    std::string html;        // 끝난 뒤 남길 HTML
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
    // --keep-going 에서도 멈추는 선: 이걸 넘으면 더 늘려도 측정이 의미가 없다
    double hopelessLatencyP99 = 2000.0; // 입력 지연 p99 (ms)
    double hopelessBotLoopP99 = 50.0;   // 봇 루프 p99 (ms): 봇 PC 가 먼저 한계
};
Config g_cfg;

struct Bot
{
    std::unique_ptr<GameSession> session;
    int wave = 0;
    Clock::time_point connectAt, nextInput;
    bool connected = false, readySent = false, inGame = false, failed = false, dropped = false;
    bool stuck = false;            // soak: 접속하고 60초가 지나도 게임에 못 들어감
    bool resuming = false;         // soak: 연결을 끊었고 토큰으로 같은 자리에 돌아가는 중
    Clock::time_point leaveAt;     // soak: 이때 스스로 나간다
    // 단계 측정: 이 봇이 그 단계에서 받은 스냅샷 수와 구간
    int curStep = -1;
    long long snapsFrom = 0, snapsTo = 0;
    Clock::time_point from, to;
    long long lastBytes = 0, lastSnaps = 0;
    std::mt19937 rng;
    Vector3 heading{1, 0, 0};
    int tick = 0;
};

struct Samples
{
    std::vector<double> latency, gaps, rates, loopMs, timeToGame;
    void Append(const Samples &o)
    {
        latency.insert(latency.end(), o.latency.begin(), o.latency.end());
        gaps.insert(gaps.end(), o.gaps.begin(), o.gaps.end());
        rates.insert(rates.end(), o.rates.begin(), o.rates.end());
        loopMs.insert(loopMs.end(), o.loopMs.begin(), o.loopMs.end());
        timeToGame.insert(timeToGame.end(), o.timeToGame.begin(), o.timeToGame.end());
    }
};

// 스레드마다 모으고 메인이 읽는다 (mutex 로 보호)
struct ThreadData
{
    std::mutex m;
    std::vector<Bot> incoming;   // 메인이 만든 새 봇 (스레드가 가져간다)
    std::vector<Samples> steps;  // 단계별 (메인이 단계를 시작하기 전에 늘린다)
    Samples second;              // 최근 1초 (메인이 1초마다 비운다)
    std::atomic<long long> iterations{0};
};

std::vector<std::unique_ptr<ThreadData>> g_threads;
std::atomic<int> g_step{-1}; // 측정 중인 단계 (-1: 측정 안 함)
std::atomic<int> g_connected{0}, g_inGame{0}, g_failedConnect{0}, g_dropped{0};
std::atomic<long long> g_leaves{0}, g_rejoins{0}; // soak: 스스로 나간 수, 다시 들어와 게임까지 간 수
std::atomic<int> g_stuck{0};
std::atomic<long long> g_drops{0}, g_resumed{0}, g_resumeFailed{0}; // soak: 일부러 끊은 수, 같은 자리로 돌아온 수, 거절된 수
std::atomic<long long> g_bytesIn{0}, g_snapshots{0}, g_inputs{0};
std::atomic<bool> g_stop{false};
volatile std::sig_atomic_t g_interrupted = 0;

void OnInterrupt(int) { g_interrupted = 1; }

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
        if (static_cast<size_t>(b.curStep) < td.steps.size())
            td.steps[static_cast<size_t>(b.curStep)].rates.push_back((b.snapsTo - b.snapsFrom) / secs);
    }
}

void RunThread(ThreadData &td)
{
    const auto input_interval = std::chrono::microseconds(1000000 / (std::max)(1, g_cfg.inputHz));
    std::vector<Bot> bots;
    std::vector<double> lat, gaps, ttg;
    std::vector<std::pair<int, double>> ttg_wave;
    while (!g_stop.load())
    {
        {
            std::lock_guard<std::mutex> lg(td.m);
            if (!td.incoming.empty())
            {
                for (auto &b : td.incoming)
                    bots.push_back(std::move(b));
                td.incoming.clear();
            }
        }
        const auto loop_start = Clock::now();
        const int step = g_step.load();
        for (Bot &b : bots)
        {
            if (b.failed)
                continue;
            const auto now = Clock::now();
            if (!b.connected)
            {
                if (now < b.connectAt)
                    continue;
                if (b.resuming && b.session->SessionToken() == 0)
                    b.resuming = false; // 서버가 토큰을 주지 않았다 (--reconnect-grace 0): 평소처럼 접속
                const bool ok = b.resuming ? b.session->Reconnect(g_cfg.ip.c_str(), g_cfg.port)
                                           : b.session->Connect(g_cfg.ip.c_str(), g_cfg.port, b.session->Tag().c_str(),
                                                                WeaponRifle);
                b.lastBytes = b.lastSnaps = 0; // 새 연결이라 세션의 카운터가 0 부터
                if (!ok)
                {
                    b.failed = true;
                    g_failedConnect.fetch_add(1);
                    continue;
                }
                b.connected = true;
                g_connected.fetch_add(1);
            }

            if (g_cfg.soakMinutes > 0)
            {
                if (b.inGame && now >= b.leaveAt && g_cfg.reconnectPct > 0 &&
                    std::uniform_int_distribution<int>(0, 99)(b.rng) < g_cfg.reconnectPct)
                {
                    // 연결을 끊어 버리고(RST) 잠시 뒤 토큰으로 같은 게임, 같은 자리에 돌아간다 (세션 객체는 토큰째 유지)
                    b.session->Abort();
                    g_inGame.fetch_sub(1);
                    g_connected.fetch_sub(1);
                    g_drops.fetch_add(1);
                    b.connected = b.inGame = b.stuck = false;
                    b.resuming = true;
                    b.curStep = -1;
                    std::uniform_int_distribution<int> back(500, 3000);
                    b.connectAt = now + std::chrono::milliseconds(back(b.rng));
                    continue;
                }
                if (b.inGame && now >= b.leaveAt)
                {
                    // 스스로 나가고 잠시 뒤 새 세션으로 다시 접속한다 (끊김으로 세지 않음)
                    const std::string tag = b.session->Tag();
                    b.session->Close(nullptr);
                    b.session.reset(new GameSession(tag.c_str()));
                    b.session->quiet = true;
                    g_inGame.fetch_sub(1);
                    g_connected.fetch_sub(1);
                    g_leaves.fetch_add(1);
                    b.connected = b.readySent = b.inGame = b.stuck = false;
                    b.lastBytes = b.lastSnaps = 0;
                    b.curStep = -1;
                    std::uniform_int_distribution<int> back(500, 3000);
                    b.connectAt = now + std::chrono::milliseconds(back(b.rng));
                    continue;
                }
                if (!b.inGame && !b.stuck && now - b.connectAt > std::chrono::seconds(60))
                {
                    b.stuck = true;
                    g_stuck.fetch_add(1);
                }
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
            if (b.resuming && s.State() == SessionState::Reconnecting && s.ReconnectResult() >= 0 &&
                s.ReconnectResult() != ReconnectOk)
            {
                if (s.ReconnectResult() == ReconnectRetry)
                {
                    b.connected = false; // 서버가 이전 연결을 아직 정리 중: 잠시 뒤 다시
                    g_connected.fetch_sub(1);
                    s.Close(nullptr);
                    b.connectAt = now + std::chrono::milliseconds(300);
                    continue;
                }
                g_resumeFailed.fetch_add(1); // 거절됨: 평소처럼 로그인해서 로비부터
                b.resuming = false;
                b.readySent = false;
                s.SendLogin();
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
                if (g_cfg.soakMinutes > 0)
                {
                    std::uniform_int_distribution<int> stay(g_cfg.churnMin * 1000, (std::max)(g_cfg.churnMin, g_cfg.churnMax) * 1000);
                    b.leaveAt = now + std::chrono::milliseconds(stay(b.rng));
                    if (b.resuming)
                    {
                        g_resumed.fetch_add(1);
                        b.resuming = false;
                    }
                    else if (b.tick > 0)
                        g_rejoins.fetch_add(1);
                    if (b.stuck)
                    {
                        b.stuck = false;
                        g_stuck.fetch_sub(1); // 늦게라도 들어갔으면 지금 막혀 있는 수에서 뺀다
                    }
                }
                // 접속부터 게임 시작까지 (그 봇이 들어온 단계에 기록)
                ttg_wave.emplace_back(b.wave, std::chrono::duration<double>(now - b.connectAt).count());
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
            s.measure = b.inGame; // 대시보드가 1초마다 보여 주므로 게임 중이면 항상 모은다
            lat.insert(lat.end(), s.LatencySamples().begin(), s.LatencySamples().end());
            gaps.insert(gaps.end(), s.SnapshotGaps().begin(), s.SnapshotGaps().end());
            s.LatencySamples().clear();
            s.SnapshotGaps().clear();

            const long long bytes = s.BytesIn();
            g_bytesIn.fetch_add(bytes - b.lastBytes);
            b.lastBytes = bytes;
            const long long snaps = s.SnapshotsIn();
            g_snapshots.fetch_add(snaps - b.lastSnaps);
            b.lastSnaps = snaps;
        }
        const double loop_ms = std::chrono::duration<double, std::milli>(Clock::now() - loop_start).count();
        {
            std::lock_guard<std::mutex> lg(td.m);
            if (step >= 0 && static_cast<size_t>(step) < td.steps.size())
            {
                Samples &ss = td.steps[static_cast<size_t>(step)];
                ss.latency.insert(ss.latency.end(), lat.begin(), lat.end());
                ss.gaps.insert(ss.gaps.end(), gaps.begin(), gaps.end());
                ss.loopMs.push_back(loop_ms);
            }
            for (const auto &w : ttg_wave)
                if (static_cast<size_t>(w.first) < td.steps.size())
                    td.steps[static_cast<size_t>(w.first)].timeToGame.push_back(w.second);
            td.second.latency.insert(td.second.latency.end(), lat.begin(), lat.end());
            td.second.gaps.insert(td.second.gaps.end(), gaps.begin(), gaps.end());
            td.second.loopMs.push_back(loop_ms);
        }
        lat.clear();
        gaps.clear();
        ttg_wave.clear();
        td.iterations.fetch_add(1);
        std::this_thread::sleep_for(5ms);
    }
    for (auto &b : bots) // 마지막 단계 마무리
        if (b.inGame && !b.failed)
            FinishStep(b, td);
    for (auto &b : bots)
        b.session->Close(nullptr);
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
    bool hasPhases = false;
    double phases[dash::kPhases] = {}; // 틱 한 번의 구간별 평균 ms (서버 CSV 의 ph_* 열)
    double sendBusyPct = -1, sendDelayMax = 0; // 송신 스레드 (서버 CSV 에 있을 때)
    double gamePackets = -1, wsaSends = 0, completions = 0; // 초당 게임 패킷, WSASend 호출, IOCP 통지
    double workingSetMb = -1, privateMb = -1;
    long long handles = -1, sendPool = -1;
    double workerBusyPct = -1; // IOCP 워커 사용률 (서버 CSV 에 있을 때)
};

// 서버가 계속 쓰고 있는 CSV 의 새 줄만 읽는다 (1초마다 불러도 파일 전체를 다시 읽지 않게)
class ServerTail
{
public:
    std::vector<ServerRow> rows;

    void Poll(const std::string &path)
    {
        std::ifstream f(path, std::ios::binary);
        if (!f)
            return;
        f.seekg(0, std::ios::end);
        const std::streamoff size = f.tellg();
        if (size < pos_) // 서버가 새로 시작해서 파일이 다시 써졌다
        {
            pos_ = 0;
            rows.clear();
        }
        if (size == pos_)
            return;
        f.seekg(pos_);
        std::string chunk(static_cast<size_t>(size - pos_), '\0');
        f.read(&chunk[0], static_cast<std::streamsize>(chunk.size()));
        const size_t end = chunk.rfind('\n');
        if (end == std::string::npos)
            return; // 아직 한 줄이 다 써지지 않았다
        pos_ += static_cast<std::streamoff>(end + 1);
        std::stringstream lines(chunk.substr(0, end));
        std::string line;
        while (std::getline(lines, line))
        {
            std::vector<std::string> c;
            std::stringstream ss(line);
            std::string cell;
            while (std::getline(ss, cell, ','))
                c.push_back(cell);
            if (c.size() < 13 || c[0].empty() || c[0][0] < '0' || c[0][0] > '9')
                continue; // 머리줄 등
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
            if (c.size() >= 22 + static_cast<size_t>(dash::kPhases))
            {
                r.hasPhases = true;
                for (int i = 0; i < dash::kPhases; ++i)
                    r.phases[i] = std::atof(c[22 + static_cast<size_t>(i)].c_str());
            }
            if (c.size() >= 31)
            {
                r.sendBusyPct = std::atof(c[29].c_str());
                r.sendDelayMax = std::atof(c[30].c_str());
            }
            if (c.size() >= 35)
            {
                r.gamePackets = std::atof(c[31].c_str());
                r.wsaSends = std::atof(c[32].c_str());
                r.completions = std::atof(c[34].c_str());
            }
            if (c.size() >= 46)
                r.workerBusyPct = std::atof(c[45].c_str());
            if (c.size() >= 39)
            {
                r.workingSetMb = std::atof(c[35].c_str());
                r.privateMb = std::atof(c[36].c_str());
                r.handles = std::atoll(c[37].c_str());
                r.sendPool = std::atoll(c[38].c_str());
            }
            rows.push_back(r);
        }
    }

private:
    std::streamoff pos_ = 0;
};

// ---------------------------------------------------------------- 단계 결과

struct StepResult
{
    int target = 0, reached = 0, dropped = 0, failed = 0;
    long long fromUnixMs = 0, toUnixMs = 0;
    double rateAvg = 0, rateMin = 0, gap50 = 0, gap99 = 0, gapMax = 0, lat50 = 0, lat99 = 0, latMax = 0;
    double loop99 = 0, ttg99 = 0;
    size_t latSamples = 0, gapSamples = 0;
    bool hasServer = false;
    double tickAvg = 0, tickP99 = 0, tickMax = 0, overruns = 0, kbOut = 0, pending = 0, ticks = 0;
    double overrunPercent = 0;
    bool hasPhases = false;
    double phases[dash::kPhases] = {};
    double sendBusyPct = -1, sendDelayMax = 0; // 송신 스레드 사용률 (단계 최대), 큐 대기 최대
    double gamePackets = -1, wsaSends = 0, completions = 0; // 초당 (단계 평균)
    double workerBusyPct = -1; // IOCP 워커 사용률 (단계 최대)
    std::string broken; // 넘은 기준 (비어 있으면 통과)
};

StepResult Collect(int step)
{
    StepResult r;
    Samples all;
    for (auto &t : g_threads)
    {
        std::lock_guard<std::mutex> lg(t->m);
        all.Append(t->steps[static_cast<size_t>(step)]);
        t->steps[static_cast<size_t>(step)] = Samples(); // 끝난 단계의 표본은 버린다 (오래 돌아도 메모리가 늘지 않게)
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
    double phase_ticks = 0;
    for (const auto &row : rows)
    {
        if (row.unixMs < r.fromUnixMs || row.unixMs > r.toUnixMs + 500)
            continue;
        ++n;
        if (row.hasPhases)
        {
            r.hasPhases = true;
            for (int i = 0; i < dash::kPhases; ++i)
                r.phases[i] += row.phases[i] * row.ticks; // 틱 수로 가중 평균
            phase_ticks += row.ticks;
        }
        if (row.workerBusyPct >= 0)
            r.workerBusyPct = (std::max)(r.workerBusyPct, row.workerBusyPct);
        if (row.gamePackets >= 0)
        {
            r.gamePackets = (r.gamePackets < 0 ? 0 : r.gamePackets) + row.gamePackets;
            r.wsaSends += row.wsaSends;
            r.completions += row.completions;
        }
        if (row.sendBusyPct >= 0)
        {
            r.sendBusyPct = (std::max)(r.sendBusyPct, row.sendBusyPct);
            r.sendDelayMax = (std::max)(r.sendDelayMax, row.sendDelayMax);
        }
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
    if (r.gamePackets >= 0)
    {
        r.gamePackets /= n;
        r.wsaSends /= n;
        r.completions /= n;
    }
    for (int i = 0; i < dash::kPhases && phase_ticks > 0; ++i)
        r.phases[i] /= phase_ticks;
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

// --keep-going 에서도 멈출 이유 (비어 있으면 계속). 더 늘려도 측정이 의미가 없는 상태
std::string Hopeless(const StepResult &r, int wave_size)
{
    char buf[160];
    if (r.dropped > r.target / 2)
    {
        std::snprintf(buf, sizeof(buf), "more than half of the clients dropped (%d of %d)", r.dropped, r.target);
        return buf;
    }
    if (r.failed >= (std::max)(1, wave_size / 2))
    {
        std::snprintf(buf, sizeof(buf),
                      "%d connections refused (server full: TCPServer --max-users, or out of local ports)", r.failed);
        return buf;
    }
    if (r.reached < r.target / 2)
    {
        std::snprintf(buf, sizeof(buf), "only %d of %d clients got into a game", r.reached, r.target);
        return buf;
    }
    if (r.lat99 > g_cfg.hopelessLatencyP99)
    {
        std::snprintf(buf, sizeof(buf), "input delay p99 %.0f ms (over %.0f ms)", r.lat99, g_cfg.hopelessLatencyP99);
        return buf;
    }
    if (r.loop99 > g_cfg.hopelessBotLoopP99)
    {
        std::snprintf(buf, sizeof(buf),
                      "bot loop p99 %.0f ms: this PC cannot drive more bots (run LoadTest on another PC or add --threads)",
                      r.loop99);
        return buf;
    }
    return std::string();
}

std::string TableRow(const StepResult &r)
{
    char buf[640];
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

dash::Step ToDash(const StepResult &r)
{
    dash::Step s;
    s.target = r.target;
    s.reached = r.reached;
    s.dropped = r.dropped;
    s.rateAvg = r.rateAvg;
    s.rateMin = r.rateMin;
    s.gap99 = r.gap99;
    s.lat50 = r.lat50;
    s.lat99 = r.lat99;
    s.loop99 = r.loop99;
    s.hasServer = r.hasServer;
    s.tickAvg = r.tickAvg;
    s.tickP99 = r.tickP99;
    s.tickMax = r.tickMax;
    s.overrunPct = r.overrunPercent;
    s.kbOut = r.kbOut;
    s.hasPhases = r.hasPhases;
    for (int i = 0; i < dash::kPhases; ++i)
        s.phases[i] = r.phases[i];
    s.verdict = r.broken;
    return s;
}

void PrintUsage()
{
    std::printf(
        "usage: LoadTest [--ip 127.0.0.1] [--port 9000] [--ramp 200] [--threads N] [--input-hz 20]\n"
        "  fixed load:  [--clients 400] [--duration 60]\n"
        "  stress:      --step 200 [--max 0 (= no limit)] [--step-seconds 15] [--keep-going]\n"
        "  soak:        --soak <minutes> --clients 1000 [--churn 30-90] [--max-mem-growth 20] [--reconnect-pct 0]\n"
        "               (clients leave after 30-90 s in a game and connect again; checks server memory / handles)\n"
        "  output:      [--server-stats <server.csv>] [--dashboard 8080 | 0] [--no-open] [--html <file.html>]\n"
        "               [--csv <per-second.csv>] [--report <table.md>]\n"
        "\n"
        "example (two windows):\n"
        "  TCPServer.exe 9000 --stats server.csv --quiet --max-conn-per-ip 0 --max-users 20000\n"
        "  LoadTest.exe --step 200 --server-stats ..\\server\\server.csv\n");
}

bool ParseArgs(int argc, char **argv)
{
    for (int i = 1; i < argc; ++i)
    {
        const std::string a = argv[i];
        auto next = [&]() -> const char * { return i + 1 < argc ? argv[++i] : nullptr; };
        static const char *kNeedsValue[] = {"--ip",      "--port",  "--clients",      "--duration", "--step",
                                            "--max",     "--ramp",  "--step-seconds", "--threads",  "--input-hz",
                                            "--csv",     "--html",  "--server-stats", "--report",   "--map",
                                            "--dashboard", "--soak", "--churn", "--max-mem-growth",
                                            "--reconnect-pct"};
        const char *v = nullptr;
        if (a == "--keep-going")
            g_cfg.keepGoing = true;
        else if (a == "--no-open")
            g_cfg.openBrowser = false;
        else if (std::find_if(std::begin(kNeedsValue), std::end(kNeedsValue),
                              [&a](const char *k) { return a == k; }) != std::end(kNeedsValue))
        {
            if (!(v = next()))
            {
                std::printf("%s needs a value (for example: %s %s)\n\n", a.c_str(), a.c_str(),
                            a == "--server-stats" ? "..\\server\\server.csv" : "...");
                PrintUsage();
                return false;
            }
            if (a == "--ip")
                g_cfg.ip = v;
            else if (a == "--port")
                g_cfg.port = std::atoi(v);
            else if (a == "--clients")
                g_cfg.clients = (std::max)(4, std::atoi(v) / 4 * 4); // 방이 4명씩이므로 4의 배수
            else if (a == "--duration")
                g_cfg.duration = (std::max)(1, std::atoi(v));
            else if (a == "--step")
                g_cfg.step = (std::max)(4, std::atoi(v) / 4 * 4);
            else if (a == "--max")
                g_cfg.max = std::atoi(v) <= 0 ? 0 : (std::max)(4, std::atoi(v) / 4 * 4);
            else if (a == "--step-seconds")
                g_cfg.stepSeconds = (std::max)(2, std::atoi(v));
            else if (a == "--ramp")
                g_cfg.ramp = (std::max)(1, std::atoi(v));
            else if (a == "--threads")
                g_cfg.threads = (std::max)(1, std::atoi(v));
            else if (a == "--input-hz")
                g_cfg.inputHz = (std::max)(1, std::atoi(v));
            else if (a == "--csv")
                g_cfg.csv = v;
            else if (a == "--html")
            {
                g_cfg.html = v;
                g_cfg.htmlSet = true;
            }
            else if (a == "--server-stats")
                g_cfg.serverStats = v;
            else if (a == "--report")
                g_cfg.report = v;
            else if (a == "--dashboard")
                g_cfg.dashboard = (std::max)(0, std::atoi(v));
            else if (a == "--soak")
                g_cfg.soakMinutes = (std::max)(1, std::atoi(v));
            else if (a == "--churn") // 예: 30-90 (게임에 머무는 초)
            {
                int lo = 0, hi = 0;
                if (std::sscanf(v, "%d-%d", &lo, &hi) == 2 && lo > 0 && hi >= lo)
                {
                    g_cfg.churnMin = lo;
                    g_cfg.churnMax = hi;
                }
            }
            else if (a == "--max-mem-growth")
                g_cfg.maxMemGrowthMb = std::atof(v);
            else if (a == "--reconnect-pct")
                g_cfg.reconnectPct = (std::max)(0, (std::min)(100, std::atoi(v)));
            // --map: run-server-test.ps1 이 모든 테스트에 넘기는 인자 (여기서는 쓰지 않음)
        }
        else
        {
            std::printf("unknown option: %s\n\n", a.c_str());
            PrintUsage();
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
    std::signal(SIGINT, OnInterrupt);

    const bool soak = g_cfg.soakMinutes > 0;
    if (soak)
        g_cfg.step = 0;
    const bool stress = g_cfg.step > 0;
    const int wave_size = stress ? g_cfg.step : g_cfg.clients;
    const int max_waves = !stress ? 1 : (g_cfg.max > 0 ? (std::max)(1, g_cfg.max / g_cfg.step) : 1 << 30);
    const int measure_seconds = soak ? g_cfg.soakMinutes * 60 : stress ? g_cfg.stepSeconds : g_cfg.duration;
    double soak_start_t = -1;
    if (g_cfg.threads <= 0)
        g_cfg.threads = (std::max)(4, static_cast<int>(std::thread::hardware_concurrency()) / 2);
    if (g_cfg.dashboard < 0)
        g_cfg.dashboard = stress || soak ? 8080 : 0;
    if (!g_cfg.htmlSet && (stress || soak))
        g_cfg.html = soak ? "soak-report.html" : "stress-report.html";

    char limit[32] = "no limit";
    if (stress && g_cfg.max > 0)
        std::snprintf(limit, sizeof(limit), "up to %d", max_waves * wave_size);
    if (soak)
        std::printf("soak test: %d clients for %d min, each leaves after %d-%d s in a game and connects again, %d/s ramp, "
                    "%d threads\n",
                    wave_size, g_cfg.soakMinutes, g_cfg.churnMin, g_cfg.churnMax, g_cfg.ramp, g_cfg.threads);
    else if (stress)
        std::printf("stress test: +%d clients per step, %s, %d s per step, %d/s ramp, %d threads, %d inputs/s%s\n",
                    wave_size, limit, measure_seconds, g_cfg.ramp, g_cfg.threads, g_cfg.inputHz,
                    g_cfg.keepGoing ? ", keep going past the limits" : ", stop at the first step over the limits");
    else
        std::printf("load test: %d clients, %d s measured, %d/s ramp, %d threads, %d inputs/s\n", wave_size,
                    measure_seconds, g_cfg.ramp, g_cfg.threads, g_cfg.inputHz);
    if ((stress || soak) && g_cfg.serverStats.empty())
        std::printf("note: no --server-stats, so server tick times are not shown (TCPServer ... --stats server.csv, "
                    "then LoadTest ... --server-stats <path to server.csv>)\n");
    std::fflush(stdout);

    dash::Dashboard board;
    board.title = soak     ? "BOBY 장기 실행 테스트 (" + std::to_string(wave_size) + "명, " +
                                 std::to_string(g_cfg.soakMinutes) + "분)"
                  : stress ? "BOBY 스트레스 테스트 (+" + std::to_string(wave_size) + "명씩)"
                           : "BOBY 부하 테스트";
    bool board_on = false;
    if (g_cfg.dashboard > 0)
    {
        int port = g_cfg.dashboard;
        for (; port < g_cfg.dashboard + 10 && !board_on; ++port)
            board_on = board.Start(port);
        --port;
        if (board_on)
        {
            char url[64];
            std::snprintf(url, sizeof(url), "http://localhost:%d/", port);
            std::printf("dashboard: %s (Ctrl+C stops the test and keeps the results)\n", url);
#ifdef _WIN32
            if (g_cfg.openBrowser)
                std::system((std::string("start \"\" ") + url).c_str());
#endif
        }
        else
            std::printf("dashboard: could not listen on ports %d-%d, continuing without it\n", g_cfg.dashboard,
                        g_cfg.dashboard + 9);
        std::fflush(stdout);
    }

    for (int t = 0; t < g_cfg.threads; ++t)
        g_threads.emplace_back(new ThreadData);
    std::vector<std::thread> threads;
    for (auto &t : g_threads)
        threads.emplace_back(RunThread, std::ref(*t));

    FILE *csv = g_cfg.csv.empty() ? nullptr : OpenWrite(g_cfg.csv);
    if (csv)
        std::fprintf(csv, "time_s,step,target,connected,in_game,snapshots_s,kb_in_s,inputs_s,dropped,lat_p50_ms,"
                          "lat_p99_ms,gap_p99_ms,bot_loop_p99_ms\n");
    ServerTail server;
    std::vector<dash::Point> history; // 1초마다 (장기 실행 판정에 쓴다)
    long long prev_bytes = 0, prev_snaps = 0, prev_inputs = 0;
    double t = 0;
    int target = 0;
    auto second = [&](const char *phase, int step) {
        std::this_thread::sleep_for(1s);
        ++t;
        const long long bytes = g_bytesIn.load(), snaps = g_snapshots.load(), inputs = g_inputs.load();
        Samples sec;
        for (auto &th : g_threads)
        {
            std::lock_guard<std::mutex> lg(th->m);
            sec.Append(th->second);
            th->second = Samples();
        }
        dash::Point p;
        p.t = t;
        p.step = step;
        p.target = target;
        p.connected = g_connected.load();
        p.inGame = g_inGame.load();
        p.dropped = g_dropped.load();
        p.snapRate = p.inGame > 0 ? static_cast<double>(snaps - prev_snaps) / p.inGame : 0.0;
        p.kbIn = (bytes - prev_bytes) / 1024.0;
        if (!sec.latency.empty())
        {
            p.lat50 = Percentile(sec.latency, 0.5);
            p.lat99 = Percentile(sec.latency, 0.99);
        }
        if (!sec.gaps.empty())
            p.gap99 = Percentile(sec.gaps, 0.99);
        p.botLoop99 = Percentile(sec.loopMs, 0.99);
        if (!g_cfg.serverStats.empty())
        {
            server.Poll(g_cfg.serverStats);
            if (!server.rows.empty() && UnixMs() - server.rows.back().unixMs < 3000)
            {
                const ServerRow &r = server.rows.back();
                p.hasServer = true;
                p.tickAvg = r.tickAvg;
                p.tickP99 = r.tickP99;
                p.tickMax = r.tickMax;
                p.overrunPct = r.ticks > 0 ? 100.0 * r.overruns / r.ticks : 0.0;
                p.kbOut = r.kbOut;
                p.serverUsers = r.users;
                p.hasPhases = r.hasPhases;
                for (int i = 0; i < dash::kPhases; ++i)
                    p.phases[i] = r.phases[i];
                p.privateMb = r.privateMb;
                p.workingSetMb = r.workingSetMb;
                p.handles = r.handles;
            }
        }
        p.leaves = g_leaves.load();
        p.stuck = g_stuck.load();
        board.AddPoint(p);
        history.push_back(p);
        std::printf("[load] %s t=%3.0fs target %d connected %d in game %d | %lld snapshots/s, %.1f KB/s in, "
                    "%lld inputs/s | delay p99 %.0f ms | bot loop p99 %.1f ms | dropped %d, failed %d\n",
                    phase, t, target, p.connected, p.inGame, snaps - prev_snaps, p.kbIn, inputs - prev_inputs,
                    p.lat99, p.botLoop99, p.dropped, g_failedConnect.load());
        if (csv)
        {
            std::fprintf(csv, "%.0f,%d,%d,%d,%d,%lld,%.1f,%lld,%d,%.1f,%.1f,%.1f,%.2f\n", t, step, target,
                         p.connected, p.inGame, snaps - prev_snaps, p.kbIn, inputs - prev_inputs, p.dropped, p.lat50,
                         p.lat99, p.gap99, p.botLoop99);
            std::fflush(csv);
        }
        std::fflush(stdout);
        prev_bytes = bytes;
        prev_snaps = snaps;
        prev_inputs = inputs;
    };

    std::vector<StepResult> results;
    int last_ok = 0;
    std::string first_break, stop_reason;
    int next_bot = 0;
    for (int w = 0; w < max_waves && !g_interrupted; ++w)
    {
        target = (w + 1) * wave_size;
        // 0) 이번 단계의 봇을 만들어 스레드에 나눠 준다. 접속 시각은 ramp 에 맞춰 펼친다
        for (auto &th : g_threads)
        {
            std::lock_guard<std::mutex> lg(th->m);
            th->steps.resize(static_cast<size_t>(w + 1));
        }
        const auto wave_start = Clock::now() + 100ms;
        std::vector<std::vector<Bot>> per_thread(g_threads.size());
        for (int i = 0; i < wave_size; ++i, ++next_bot)
        {
            Bot b;
            char name[MAX_NUM_NAME];
            std::snprintf(name, sizeof(name), "lt%05d", next_bot % 100000);
            b.session.reset(new GameSession(name));
            b.session->quiet = true;
            b.wave = w;
            b.connectAt = wave_start + std::chrono::microseconds(static_cast<long long>(i) * 1000000 / g_cfg.ramp);
            b.rng.seed(static_cast<unsigned>(next_bot) * 7919u + 1u);
            per_thread[static_cast<size_t>(next_bot) % g_threads.size()].push_back(std::move(b));
        }
        for (size_t i = 0; i < g_threads.size(); ++i)
        {
            std::lock_guard<std::mutex> lg(g_threads[i]->m);
            for (auto &b : per_thread[i])
                g_threads[i]->incoming.push_back(std::move(b));
        }

        // 1) 이번 단계의 봇이 모두 게임에 들어갈 때까지
        board.SetPhase(std::to_string(target) + "명으로 늘리는 중 (초당 " + std::to_string(g_cfg.ramp) + "명 접속)");
        board.SetHeld(last_ok, target);
        const auto deadline = Clock::now() + std::chrono::seconds(wave_size / g_cfg.ramp + 20);
        while (g_inGame.load() + g_failedConnect.load() + g_dropped.load() < target && Clock::now() < deadline &&
               !g_interrupted)
            second("ramp", -1);
        if (g_interrupted)
            break;

        if (soak)
        {
            // 장기 실행: 단계 표본은 모으지 않고(수 시간이면 너무 커진다) 1초마다의 값으로 판정한다
            soak_start_t = t;
            for (int s = 0; s < measure_seconds && !g_interrupted; ++s)
            {
                if (s % 10 == 0)
                {
                    char ph[160];
                    std::snprintf(ph, sizeof(ph), "장기 실행 %d / %d 분 (%d명, %d~%d초마다 나갔다 다시 접속)", s / 60,
                                  g_cfg.soakMinutes, target, g_cfg.churnMin, g_cfg.churnMax);
                    board.SetPhase(ph);
                }
                second("soak", -1);
            }
            break;
        }

        // 2) 측정
        board.SetPhase(std::to_string(target) + "명 측정 중 (" + std::to_string(measure_seconds) + "초)");
        const int reached = g_inGame.load();
        const long long from_ms = UnixMs();
        g_step = w;
        for (int s = 0; s < measure_seconds && !g_interrupted; ++s)
            second(stress ? "step" : "load", w);
        g_step = -1;
        const long long to_ms = UnixMs();
        WaitForThreads();
        StepResult r = Collect(w);
        r.target = target;
        r.reached = (std::min)(reached, target);
        r.dropped = g_dropped.load(); // 시작부터 지금까지 끊긴 수
        r.failed = g_failedConnect.load();
        r.fromUnixMs = from_ms;
        r.toUnixMs = to_ms;
        if (!g_cfg.serverStats.empty())
        {
            server.Poll(g_cfg.serverStats);
            AttachServer(r, server.rows);
        }
        Judge(r);
        results.push_back(r);
        board.AddStep(ToDash(r));
        std::printf("[step] %s\n", TableRow(r).c_str());
        std::fflush(stdout);
        if (r.broken.empty())
            last_ok = target;
        else if (first_break.empty())
            first_break = std::to_string(target) + " clients: " + r.broken;
        board.SetHeld(last_ok, target);
        if (g_interrupted)
            break;
        if (!stress)
            break;
        if (!r.broken.empty() && !g_cfg.keepGoing)
        {
            stop_reason = "over the limits at " + std::to_string(target) + " clients";
            break;
        }
        const std::string hopeless = Hopeless(r, wave_size);
        if (!hopeless.empty())
        {
            stop_reason = hopeless;
            break;
        }
    }
    if (g_interrupted)
        stop_reason = "stopped with Ctrl+C";
    else if (stop_reason.empty() && stress)
        stop_reason = "reached --max";
    g_stop = true;
    for (auto &th : threads)
        th.join();
    if (csv)
        std::fclose(csv);

    if (soak)
    {
        // ---- 장기 실행 판정: 준비 시간(처음 접속 + 메모리 풀이 자라는 시간)을 뺀 구간에서
        //      서버 메모리 / 핸들이 시간에 따라 늘어나는지 (직선 맞춤의 기울기 x 구간 길이)
        const double soak_secs = g_cfg.soakMinutes * 60.0;
        const double warm_t = soak_start_t + (std::max)(60.0, soak_secs * 0.2);
        std::vector<const dash::Point *> win;
        for (const auto &p : history)
            if (soak_start_t >= 0 && p.t >= warm_t && p.privateMb >= 0)
                win.push_back(&p);
        auto fit = [&win](auto value) {
            // 최소제곱 직선의 기울기 (초당)
            double n = 0, sx = 0, sy = 0, sxx = 0, sxy = 0;
            for (const dash::Point *p : win)
            {
                const double x = p->t, y = value(*p);
                n += 1;
                sx += x;
                sy += y;
                sxx += x * x;
                sxy += x * y;
            }
            const double d = n * sxx - sx * sx;
            return n >= 2 && d != 0 ? (n * sxy - sx * sy) / d : 0.0;
        };
        const double span = win.size() >= 2 ? win.back()->t - win.front()->t : 0.0;
        const double mem_growth = fit([](const dash::Point &p) { return p.privateMb; }) * span;
        const double ws_growth = fit([](const dash::Point &p) { return p.workingSetMb; }) * span;
        const double handle_growth = fit([](const dash::Point &p) { return static_cast<double>(p.handles); }) * span;
        int over_lat = 0, low_snap = 0, soak_seconds = 0, stuck_max = 0;
        for (const auto &p : history)
        {
            if (soak_start_t < 0 || p.t <= soak_start_t)
                continue;
            ++soak_seconds;
            over_lat += p.lat99 > g_cfg.maxLatencyP99 ? 1 : 0;
            low_snap += p.inGame > 0 && p.snapRate < g_cfg.minSnapshotRate ? 1 : 0;
            stuck_max = (std::max)(stuck_max, p.stuck);
        }
        double overruns = 0, ticks = 0;
        const long long soak_from_ms = UnixMs() - static_cast<long long>((t - soak_start_t) * 1000.0);
        for (const auto &row : server.rows)
            if (row.unixMs >= soak_from_ms)
            {
                overruns += row.overruns;
                ticks += row.ticks;
            }
        const double minutes_run = soak_start_t >= 0 ? (t - soak_start_t) / 60.0 : 0.0;
        const bool have_mem = win.size() >= 30;
        char buf[400];
        bool ok = true;
        auto check = [&](bool pass, const char *text) {
            Report(pass, text);
            ok = ok && pass;
        };
        std::snprintf(buf, sizeof(buf), "soak ran %.1f of %d min with %d clients: %lld leaves, %lld rejoined a game",
                      minutes_run, g_cfg.soakMinutes, wave_size, g_leaves.load(), g_rejoins.load());
        check(minutes_run >= g_cfg.soakMinutes * 0.95 && g_rejoins.load() > 0, buf);
        if (g_cfg.reconnectPct > 0)
        {
            std::snprintf(buf, sizeof(buf),
                          "%lld connections cut on purpose (RST): %lld came back to the same game with the token, %lld refused",
                          g_drops.load(), g_resumed.load(), g_resumeFailed.load());
            check(g_resumed.load() > 0 && g_resumeFailed.load() == 0, buf);
        }
        std::snprintf(buf, sizeof(buf), "no unexpected disconnects or refused connections (%d dropped, %d failed)",
                      g_dropped.load(), g_failedConnect.load());
        check(g_dropped.load() == 0 && g_failedConnect.load() == 0, buf);
        std::snprintf(buf, sizeof(buf), "every client got back into a game within 60 s (at most %d waiting longer at once, %d now)",
                      stuck_max, g_stuck.load());
        check(stuck_max == 0, buf);
        if (have_mem)
        {
            std::snprintf(buf, sizeof(buf),
                          "server memory flat after warm-up: private %+.1f MB, working set %+.1f MB over %.1f min "
                          "(%.1f -> %.1f MB, limit %+.0f MB)",
                          mem_growth, ws_growth, span / 60.0, win.front()->privateMb, win.back()->privateMb,
                          g_cfg.maxMemGrowthMb);
            check(mem_growth <= g_cfg.maxMemGrowthMb, buf);
            std::snprintf(buf, sizeof(buf), "server handles flat after warm-up: %+.0f (%lld -> %lld, limit %+.0f)",
                          handle_growth, win.front()->handles, win.back()->handles, g_cfg.maxHandleGrowth);
            check(handle_growth <= g_cfg.maxHandleGrowth, buf);
        }
        else
            Report(false, "server memory: no data (run TCPServer with --stats and pass --server-stats; needs a few minutes)");
        std::snprintf(buf, sizeof(buf),
                      "input delay p99 over %.0f ms in %d of %d seconds, snapshots under %.0f/s in %d seconds, "
                      "server ticks over 16.7 ms %.2f%%",
                      g_cfg.maxLatencyP99, over_lat, soak_seconds, g_cfg.minSnapshotRate, low_snap,
                      ticks > 0 ? 100.0 * overruns / ticks : 0.0);
        check(soak_seconds > 0 && over_lat <= soak_seconds / 100 && low_snap <= soak_seconds / 100, buf);
        std::printf("RESULT soak clients=%d minutes=%.1f leaves=%lld rejoins=%lld dropped=%d failed=%d stuck_max=%d "
                    "mem_growth_mb=%.1f handle_growth=%.0f drops=%lld resumed=%lld resume_refused=%lld\n",
                    wave_size, minutes_run, g_leaves.load(), g_rejoins.load(), g_dropped.load(),
                    g_failedConnect.load(), stuck_max, mem_growth, handle_growth, g_drops.load(), g_resumed.load(),
                    g_resumeFailed.load());

        // 분마다 표 (--report)
        if (!g_cfg.report.empty())
            if (FILE *f = OpenWrite(g_cfg.report))
            {
                std::fprintf(f, "### Soak test: %d clients, %d min, each leaves after %d-%d s in a game and connects "
                                "again\n\n",
                             wave_size, g_cfg.soakMinutes, g_cfg.churnMin, g_cfg.churnMax);
                std::fprintf(f, "| minute | in game | leaves (total) | waiting > 60 s | server private MB | working set MB | "
                                "handles | tick avg ms | input delay p99 max ms |\n|---|---|---|---|---|---|---|---|---|\n");
                for (int m = 0; soak_start_t >= 0; ++m)
                {
                    const dash::Point *last = nullptr;
                    double lat_max = 0, tick_sum = 0;
                    int n = 0;
                    for (const auto &p : history)
                        if (p.t > soak_start_t + m * 60 && p.t <= soak_start_t + (m + 1) * 60)
                        {
                            last = &p;
                            lat_max = (std::max)(lat_max, p.lat99);
                            tick_sum += p.tickAvg;
                            ++n;
                        }
                    if (!last)
                        break;
                    std::fprintf(f, "| %d | %d | %lld | %d | %.1f | %.1f | %lld | %.2f | %.0f |\n", m + 1, last->inGame,
                                 last->leaves, last->stuck, last->privateMb, last->workingSetMb, last->handles,
                                 n ? tick_sum / n : 0.0, lat_max);
                }
                std::fprintf(f, "\nAfter a warm-up of %.0f s: private memory %+.1f MB, working set %+.1f MB, handles %+.0f "
                                "(least-squares slope x %.1f min). Limits %+.0f MB and %+.0f handles.\n",
                             warm_t - soak_start_t, mem_growth, ws_growth, handle_growth, span / 60.0,
                             g_cfg.maxMemGrowthMb, g_cfg.maxHandleGrowth);
                std::fclose(f);
            }

        char verdict[200];
        std::snprintf(verdict, sizeof(verdict), "%s: 메모리 %+.1f MB, 핸들 %+.0f, 재접속 %lld번, 끊김 %d",
                      ok ? "통과" : "실패", mem_growth, handle_growth, g_leaves.load(), g_dropped.load());
        board.SetPhase(g_interrupted ? "끝남: Ctrl+C" : "끝남", verdict, !ok);
        if (!g_cfg.html.empty())
            if (FILE *f = OpenWrite(g_cfg.html))
            {
                const std::string page = board.StaticHtml();
                std::fwrite(page.data(), 1, page.size(), f);
                std::fclose(f);
                std::printf("report: %s (open it in a browser)\n", g_cfg.html.c_str());
            }
        if (board_on)
        {
            std::this_thread::sleep_for(2s);
            board.Stop();
        }
        std::fflush(stdout);
        net::Cleanup();
        return ok ? 0 : 1;
    }

    // 표
    std::printf("\n%s\n", kTableHead);
    for (const auto &r : results)
        std::printf("%s\n", TableRow(r).c_str());
    if (stress)
        std::printf("stopped: %s\n", stop_reason.c_str());
    for (const auto &r : results) // 서버 틱 구간별 (CI 로그에서도 보이게)
    {
        if (!r.hasPhases)
            continue;
        std::printf("[phases] %d clients:", r.target);
        for (int i = 0; i < dash::kPhases; ++i)
            std::printf(" %s %.3f%s", dash::kPhaseNames[i], r.phases[i], i + 1 < dash::kPhases ? "," : "");
        std::printf(" | tick avg %.3f ms", r.tickAvg);
        if (r.sendBusyPct >= 0)
            std::printf(" | send threads busy max %.0f%%, queue delay max %.2f ms", r.sendBusyPct, r.sendDelayMax);
        if (r.gamePackets >= 0)
            std::printf(" | game packets %.0f/s, WSASend %.0f/s, IOCP completions %.0f/s", r.gamePackets, r.wsaSends,
                        r.completions);
        if (r.workerBusyPct >= 0)
            std::printf(" | IOCP workers busy max %.0f%%", r.workerBusyPct);
        std::printf("\n");
    }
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
            if (stress)
                std::fprintf(f, "\nStopped: %s.\n", stop_reason.c_str());
            if (std::any_of(results.begin(), results.end(), [](const StepResult &r) { return r.hasPhases; }))
            {
                std::fprintf(f, "\n#### Server tick by part (average ms per tick per tick thread)\n\n| clients |");
                for (int i = 0; i < dash::kPhases; ++i)
                    std::fprintf(f, " %s |", dash::kPhaseNames[i]);
                std::fprintf(f, " sum | tick avg | send threads busy (max) | send queue delay max ms | game packets/s | "
                                "WSASend/s | IOCP completions/s |\n|---|");
                for (int i = 0; i < dash::kPhases + 7; ++i)
                    std::fprintf(f, "---|");
                std::fprintf(f, "\n");
                for (const auto &r : results)
                {
                    if (!r.hasPhases)
                        continue;
                    double sum = 0;
                    std::fprintf(f, "| %d |", r.target);
                    for (int i = 0; i < dash::kPhases; ++i)
                    {
                        sum += r.phases[i];
                        std::fprintf(f, " %.3f |", r.phases[i]);
                    }
                    std::fprintf(f, " %.3f | %.3f |", sum, r.tickAvg);
                    if (r.sendBusyPct >= 0)
                        std::fprintf(f, " %.0f%% | %.2f |", r.sendBusyPct, r.sendDelayMax);
                    else
                        std::fprintf(f, " - | - |");
                    if (r.gamePackets >= 0)
                        std::fprintf(f, " %.0f | %.0f | %.0f |\n", r.gamePackets, r.wsaSends, r.completions);
                    else
                        std::fprintf(f, " - | - | - |\n");
                }
            }
            std::fclose(f);
        }
    }

    // 대시보드 마지막 상태 + HTML 파일
    {
        std::string verdict = last_ok > 0 ? "기준 안에서 " + std::to_string(last_ok) + "명" : "기준 안에서 버틴 단계 없음";
        if (!first_break.empty())
            verdict += " / 처음 넘은 단계: " + first_break;
        board.SetPhase("끝남: " + stop_reason, verdict, !first_break.empty());
        board.SetHeld(last_ok, target);
        if (!g_cfg.html.empty())
        {
            if (FILE *f = OpenWrite(g_cfg.html))
            {
                const std::string page = board.StaticHtml();
                std::fwrite(page.data(), 1, page.size(), f);
                std::fclose(f);
                std::printf("report: %s (open it in a browser)\n", g_cfg.html.c_str());
            }
        }
        if (board_on)
        {
            std::this_thread::sleep_for(2s); // 열려 있는 화면이 마지막 상태를 한 번 더 읽게
            board.Stop();
        }
    }

    if (results.empty())
    {
        Report(false, "no step finished (" + (stop_reason.empty() ? std::string("stopped") : stop_reason) + ")");
        net::Cleanup();
        return 1;
    }
    const StepResult &last = results.back();
    char buf[512];
    bool ok;
    if (stress)
    {
        // 스트레스는 한계를 찾는 것이 목적이라 실패로 치지 않는다
        std::snprintf(buf, sizeof(buf), "stress: held %d clients within the limits%s%s (stopped: %s)", last_ok,
                      first_break.empty() ? " (no limit reached)" : "; first over the limits at ",
                      first_break.c_str(), stop_reason.c_str());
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
