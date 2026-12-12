#pragma once

// 서버 계측 (동접 / 부하 테스트용)
//
//  - 카운터: IOCP 워커와 AI 스레드가 함께 올리므로 atomic.
//  - 틱 시간: AI 스레드만 기록하고, AI 스레드가 주기적으로 요약을 출력한다 (콘솔 한 줄 + CSV 한 줄).
//
// 콘솔 줄은 "[stats] ..." 로 시작한다. CI 스크립트가 이 줄을 모아 결과에 남긴다.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <mutex>
#include <string>
#include <vector>
#ifdef _MSC_VER
#include <share.h>
#endif
#ifdef _WIN32
#include <winsock2.h>
#include <windows.h>
#include <psapi.h>
#pragma comment(lib, "psapi.lib")
#endif

// 틱 한 번을 구간별로 나눈 시간 (ms). 서로 겹치지 않고, 합하면 틱 시간과 거의 같다.
// 프로파일러 없이도 인원이 늘 때 어느 구간이 커지는지 1초마다 CSV 와 대시보드에서 볼 수 있게 한다.
struct TickPhases
{
    double lockWait = 0;    // 방 락을 잡기까지 기다린 시간 (워커 스레드가 패킷을 처리하는 중이면 기다린다)
    double monsters = 0;    // 몬스터 AI (감지, 추적, 길찾기, 공격) + 중력
    double projectiles = 0; // 원거리 공격, 낙석, 그 밖의 방 상태
    double snapshot = 0;    // 바뀐 오브젝트 확인 + 스냅샷 만들기
    double fanout = 0;      // 보낼 패킷을 받을 사람마다 나누기
    double sendPrep = 0;    // do_send 에서 WSASend 를 뺀 나머지 (플레이어 락, 송신 버퍼 할당, 복사)
    double wsaSend = 0;     // WSASend 호출 자체 (커널)

    static constexpr int kCount = 7;
    double &operator[](int i) { return (&lockWait)[i]; }
    double operator[](int i) const { return (&lockWait)[i]; }
    TickPhases &operator+=(const TickPhases &o)
    {
        for (int i = 0; i < kCount; ++i)
            (*this)[i] += o[i];
        return *this;
    }
};

class ServerStats
{
public:
    // ---- 워커 / AI 스레드가 올리는 카운터
    std::atomic<long long> packetsIn{0}, bytesIn{0};
    std::atomic<long long> packetsOut{0}, bytesOut{0};
    std::atomic<long long> sendFailures{0};
    std::atomic<long long> sendsPending{0}; // WSASend 를 걸고 아직 완료 통지가 오지 않은 수 (= 살아 있는 송신 버퍼)
    std::atomic<long long> accepts{0}, disconnects{0}, rejectedFull{0};
    std::atomic<long long> floodKicks{0}, loginTimeouts{0}, ipRejected{0}; // 남용 방지로 끊은 수
    std::atomic<long long> sendsInline{0};  // 바로 끝나서 IOCP 통지 없이 처리한 WSASend
    std::atomic<long long> completions{0};  // 워커 스레드가 꺼낸 IOCP 통지 수
    std::atomic<long long> *gamePackets = nullptr; // 합치기 전 게임 패킷 수 (main 이 GameMgr::packetsQueued 를 연결)
    std::atomic<long long> sendPoolFree{0};
    // 재접속
    std::atomic<long long> connectionsKept{0}; // 게임 중 연결을 잃어 자리를 지킨 수
    std::atomic<long long> reconnects{0}, reconnectFailed{0}, awayExpired{0}, idleDrops{0};
    std::atomic<long long> awayPlayers{0}; // 지금 재접속을 기다리는 자리 (0번 틱 스레드가 셈)
    std::atomic<long long> workerBusyUs{0}; // IOCP 워커들이 통지를 처리하는 데 쓴 시간 (마이크로초, 모든 워커 합)
    int workerThreads = 1; // 송신 버퍼 풀에 쉬고 있는 버퍼 수 (장기 실행에서 늘기만 하는지 본다)

    // ---- 설정 (main 에서 스레드를 만들기 전에)
    int reportSeconds = 5;   // 콘솔 출력 간격
    std::string csvPath;     // 비어 있지 않으면 1초마다 한 줄씩

    // 틱 스레드: 자기 몫의 방을 한 번 도는 데 걸린 시간. 틱 스레드가 여러 개면 모두 여기에 모인다
    // (예산은 스레드마다 16.7ms 이므로 p99 / 최대가 곧 가장 바쁜 스레드의 값이다)
    void RecordTick(int thread_index, double ms, int running_rooms, const TickPhases &phases = TickPhases())
    {
        std::lock_guard<std::mutex> lg(tickLock_);
        tickMs_.push_back(ms);
        phaseSum_ += phases;
        if (thread_index >= 0 && thread_index < kMaxTickThreads)
            roomsByThread_[thread_index] = running_rooms;
    }

    int tickThreads = 1; // 리포트에 함께 적는다
    int sendThreads = 0;

    // 송신 스레드: 한 묶음을 보내는 데 걸린 시간과, 그 묶음에서 가장 오래 큐에 있던 시간
    void RecordSendBatch(double busy_ms, double max_delay_ms, int count)
    {
        std::lock_guard<std::mutex> lg(sendLock_);
        sendBusyMs_ += busy_ms;
        sendDelayMax_ = (std::max)(sendDelayMax_, max_delay_ms);
        sendJobs_ += count;
    }

    // DB 계측 (0번 틱 스레드가 리포트 직전에 채운다)
    struct DbSample
    {
        const char *kind = "none";
        long long queued = 0, done = 0, failed = 0, dropped = 0;
        double latencyP99 = 0, latencyMax = 0;
    };

    // 0번 틱 스레드가 1초마다 부른다. users 는 접속 중인 플레이어 수 (부른 쪽이 센다)
    template <class CountUsers> void MaybeReport(CountUsers count_users)
    {
        MaybeReport(count_users, [] { return DbSample(); });
    }

    template <class CountUsers, class SampleDb> void MaybeReport(CountUsers count_users, SampleDb sample_db)
    {
        const auto now = std::chrono::steady_clock::now();
        if (!started_)
        {
            started_ = true;
            start_ = lastSecond_ = now;
            OpenCsv();
            return;
        }
        if (now - lastSecond_ < std::chrono::seconds(1))
            return;
        const double secs = std::chrono::duration<double>(now - lastSecond_).count();
        lastSecond_ = now;

        Snapshot s;
        s.time = std::chrono::duration<double>(now - start_).count();
        s.users = count_users();
        {
            std::lock_guard<std::mutex> lg(tickLock_);
            s.rooms = 0;
            for (int r : roomsByThread_)
                s.rooms += r;
            Summarize(tickMs_, s);
            tickMs_.clear();
            for (int i = 0; i < TickPhases::kCount; ++i)
                s.phases[i] = s.ticks > 0 ? phaseSum_[i] / s.ticks : 0.0; // 틱 한 번 평균
            phaseSum_ = TickPhases();
        }
        {
            std::lock_guard<std::mutex> lg(sendLock_);
            s.sendBusyPct = sendThreads > 0 ? 100.0 * sendBusyMs_ / (secs * 1000.0 * sendThreads) : 0.0;
            s.sendDelayMax = sendDelayMax_;
            sendBusyMs_ = sendDelayMax_ = 0;
            sendJobs_ = 0;
        }
        s.packetsIn = Rate(packetsIn, prevPacketsIn_, secs);
        s.kbIn = Rate(bytesIn, prevBytesIn_, secs) / 1024.0;
        s.packetsOut = Rate(packetsOut, prevPacketsOut_, secs);
        s.kbOut = Rate(bytesOut, prevBytesOut_, secs) / 1024.0;
        s.pending = sendsPending.load();
        s.wsaSendsPerSec = s.packetsOut;
        s.inlinePerSec = Rate(sendsInline, prevInline_, secs);
        s.completionsPerSec = Rate(completions, prevCompletions_, secs);
        s.gamePacketsPerSec = gamePackets ? Rate(*gamePackets, prevGamePackets_, secs) : 0.0;
        SampleProcess(s);
        {
            const long long busy = workerBusyUs.load();
            s.workerBusyPct = 100.0 * (busy - prevWorkerBusy_) / (secs * 1e6 * (workerThreads > 0 ? workerThreads : 1));
            prevWorkerBusy_ = busy;
        }
        s.db = sample_db();
        s.dbDonePerSec = (s.db.done - prevDbDone_) / secs;
        prevDbDone_ = s.db.done;
        WriteCsv(s);

        // 콘솔: reportSeconds 마다, 그 사이의 최댓값을 함께
        worst_.tickMax = (std::max)(worst_.tickMax, s.tickMax);
        worst_.tickP99 = (std::max)(worst_.tickP99, s.tickP99);
        worst_.overruns += s.overruns;
        worst_.sendBusyPct = (std::max)(worst_.sendBusyPct, s.sendBusyPct);
        worst_.sendDelayMax = (std::max)(worst_.sendDelayMax, s.sendDelayMax);
        reportPhases_ += s.phases;
        if (++secondsSinceReport_ >= reportSeconds)
        {
            std::printf("[stats] t=%.0fs users %d rooms %d (%d tick threads) | tick avg %.2f ms, p99 %.2f, max %.2f (worst p99 %.2f, "
                        "max %.2f, over 16.7ms: %lld) | in %.0f pkt/s %.1f KB/s | out %.0f pkt/s %.1f KB/s | "
                        "send pending %lld, failed %lld | accepted %lld, disconnected %lld, full %lld | db %s queue %lld, "
                        "%.0f jobs/s, p99 %.1f ms, max %.1f ms, failed %lld, dropped %lld | kicked: flood %lld, login timeout %lld, "
                        "ip limit %lld\n",
                        s.time, s.users, s.rooms, tickThreads, s.tickAvg, s.tickP99, s.tickMax, worst_.tickP99, worst_.tickMax,
                        worst_.overruns, s.packetsIn, s.kbIn, s.packetsOut, s.kbOut, s.pending, sendFailures.load(),
                        accepts.load(), disconnects.load(), rejectedFull.load(), s.db.kind, s.db.queued, s.dbDonePerSec,
                        s.db.latencyP99, s.db.latencyMax, s.db.failed, s.db.dropped, floodKicks.load(),
                        loginTimeouts.load(), ipRejected.load());
            const double n = secondsSinceReport_ > 0 ? secondsSinceReport_ : 1;
            std::printf("[stats] tick parts avg ms: lock %.3f, monsters %.3f, projectiles %.3f, snapshot %.3f, fanout %.3f, "
                        "send %.3f + WSASend %.3f | send threads %d: busy max %.0f%%, queue delay max %.2f ms\n",
                        reportPhases_.lockWait / n, reportPhases_.monsters / n, reportPhases_.projectiles / n,
                        reportPhases_.snapshot / n, reportPhases_.fanout / n, reportPhases_.sendPrep / n,
                        reportPhases_.wsaSend / n, sendThreads, worst_.sendBusyPct, worst_.sendDelayMax);
            reportPhases_ = TickPhases();
            std::printf("[stats] send: game packets %.0f/s, WSASend %.0f/s (%.2f packets per call), done at once %.0f/s, "
                        "IOCP completions %.0f/s\n",
                        s.gamePacketsPerSec, s.wsaSendsPerSec,
                        s.wsaSendsPerSec > 0 ? s.gamePacketsPerSec / s.wsaSendsPerSec : 0.0, s.inlinePerSec,
                        s.completionsPerSec);
            std::printf("[stats] reconnect: waiting %lld, kept %lld, came back %lld, failed %lld, expired %lld, idle drops %lld\n",
                        awayPlayers.load(), connectionsKept.load(), reconnects.load(), reconnectFailed.load(),
                        awayExpired.load(), idleDrops.load());
            std::printf("[stats] IOCP workers %d: busy %.0f%% (average over the threads)\n", workerThreads, s.workerBusyPct);
            std::printf("[stats] process: working set %.1f MB, private %.1f MB, handles %lld, send buffers pooled %lld\n",
                        s.workingSetMb, s.privateMb, s.handles, sendPoolFree.load());
            std::fflush(stdout);
            secondsSinceReport_ = 0;
            worst_ = Snapshot();
        }
    }

    static constexpr double kTickBudgetMs = 1000.0 / 60.0;

private:
    struct Snapshot
    {
        double time = 0;
        int users = 0, rooms = 0;
        double tickAvg = 0, tickP99 = 0, tickMax = 0;
        long long overruns = 0;
        long long ticks = 0; // 이 1초 동안의 틱 수 (모든 틱 스레드 합)
        double packetsIn = 0, kbIn = 0, packetsOut = 0, kbOut = 0;
        long long pending = 0;
        DbSample db;
        double dbDonePerSec = 0;
        TickPhases phases; // 틱 한 번 평균
        double sendBusyPct = 0, sendDelayMax = 0; // 송신 스레드 사용률 (평균), 큐 대기 최대
        double wsaSendsPerSec = 0, inlinePerSec = 0, completionsPerSec = 0, gamePacketsPerSec = 0;
        double workingSetMb = 0, privateMb = 0; // 프로세스 메모리 (장기 실행 테스트: 새는지)
        double workerBusyPct = 0; // IOCP 워커 사용률 (평균)
        long long handles = 0;
    };

    static void Summarize(std::vector<double> &ticks, Snapshot &s)
    {
        s.ticks = static_cast<long long>(ticks.size());
        if (ticks.empty())
            return;
        double sum = 0;
        for (double t : ticks)
        {
            sum += t;
            s.tickMax = (std::max)(s.tickMax, t);
            s.overruns += t > kTickBudgetMs ? 1 : 0;
        }
        s.tickAvg = sum / ticks.size();
        std::sort(ticks.begin(), ticks.end());
        s.tickP99 = ticks[(std::min)(ticks.size() - 1, static_cast<size_t>(ticks.size() * 0.99))];
    }

    static void SampleProcess(Snapshot &s)
    {
#ifdef _WIN32
        PROCESS_MEMORY_COUNTERS_EX pmc{};
        pmc.cb = sizeof(pmc);
        if (GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS *>(&pmc), sizeof(pmc)))
        {
            s.workingSetMb = pmc.WorkingSetSize / (1024.0 * 1024.0);
            s.privateMb = pmc.PrivateUsage / (1024.0 * 1024.0);
        }
        DWORD handles = 0;
        if (GetProcessHandleCount(GetCurrentProcess(), &handles))
            s.handles = handles;
#else
        (void)s;
#endif
    }

    static double Rate(const std::atomic<long long> &now, long long &prev, double secs)
    {
        const long long v = now.load();
        const double r = (v - prev) / secs;
        prev = v;
        return r;
    }

    void OpenCsv()
    {
        if (csvPath.empty())
            return;
#ifdef _MSC_VER
        // fopen_s 는 파일을 독점으로 열어서 서버가 도는 동안 다른 프로그램(LoadTest)이 읽지 못한다.
        // _fsopen + _SH_DENYWR: 쓰기만 막고 읽기는 허용
        csv_ = _fsopen(csvPath.c_str(), "w", _SH_DENYWR);
#else
        csv_ = std::fopen(csvPath.c_str(), "w");
#endif
        if (!csv_)
        {
            std::printf("[stats] cannot write %s\n", csvPath.c_str());
            return;
        }
        std::fprintf(csv_, "unix_ms,time_s,users,rooms,tick_avg_ms,tick_p99_ms,tick_max_ms,tick_overruns,packets_in_s,kb_in_s,"
                           "packets_out_s,kb_out_s,sends_pending,send_failures,accepts,disconnects,db_queue,db_jobs_s,db_p99_ms,"
                           "db_failed,db_dropped,ticks,ph_lock_ms,ph_monsters_ms,ph_projectiles_ms,ph_snapshot_ms,ph_fanout_ms,"
                           "ph_send_ms,ph_wsasend_ms,send_busy_pct,send_delay_max_ms,game_packets_s,wsasend_s,send_inline_s,"
                           "iocp_completions_s,mem_working_set_mb,mem_private_mb,handles,send_pool_free,away,connections_kept,reconnects,"
                           "reconnect_failed,away_expired,idle_drops,worker_busy_pct\n");
        std::fflush(csv_);
    }

    void WriteCsv(const Snapshot &s)
    {
        if (!csv_)
            return;
        // unix_ms: 다른 프로그램(LoadTest)이 자기 측정 구간과 맞춰 볼 수 있게 벽시계 시각도 적는다
        const long long unix_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                      std::chrono::system_clock::now().time_since_epoch())
                                      .count();
        std::fprintf(csv_, "%lld,%.1f,%d,%d,%.3f,%.3f,%.3f,%lld,%.0f,%.1f,%.0f,%.1f,%lld,%lld,%lld,%lld,%lld,%.0f,%.1f,%lld,%lld,%lld,"
                     "%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.1f,%.2f,%.0f,%.0f,%.0f,%.0f,%.2f,%.2f,%lld,%lld,"
                     "%lld,%lld,%lld,%lld,%lld,%lld,%.1f\n",
                     unix_ms, s.time,
                     s.users,
                     s.rooms, s.tickAvg, s.tickP99, s.tickMax, s.overruns, s.packetsIn, s.kbIn, s.packetsOut, s.kbOut,
                     s.pending, sendFailures.load(), accepts.load(), disconnects.load(), s.db.queued, s.dbDonePerSec,
                     s.db.latencyP99, s.db.failed, s.db.dropped, s.ticks, s.phases.lockWait, s.phases.monsters,
                     s.phases.projectiles, s.phases.snapshot, s.phases.fanout, s.phases.sendPrep, s.phases.wsaSend, s.sendBusyPct, s.sendDelayMax, s.gamePacketsPerSec,
                     s.wsaSendsPerSec, s.inlinePerSec, s.completionsPerSec, s.workingSetMb, s.privateMb, s.handles,
                     sendPoolFree.load(), awayPlayers.load(), connectionsKept.load(), reconnects.load(),
                     reconnectFailed.load(), awayExpired.load(), idleDrops.load(), s.workerBusyPct);
        std::fflush(csv_);
    }

    static constexpr int kMaxTickThreads = 64;
    std::mutex tickLock_;
    std::vector<double> tickMs_;
    TickPhases phaseSum_, reportPhases_;
    std::mutex sendLock_;
    double sendBusyMs_ = 0, sendDelayMax_ = 0;
    long long sendJobs_ = 0;
    long long prevWorkerBusy_ = 0;
    long long prevInline_ = 0, prevCompletions_ = 0, prevGamePackets_ = 0;
    int roomsByThread_[kMaxTickThreads] = {};
    bool started_ = false;
    std::chrono::steady_clock::time_point start_, lastSecond_;
    long long prevDbDone_ = 0;
    long long prevPacketsIn_ = 0, prevBytesIn_ = 0, prevPacketsOut_ = 0, prevBytesOut_ = 0;
    int secondsSinceReport_ = 0;
    Snapshot worst_;
    FILE *csv_ = nullptr;
};

extern ServerStats g_stats;
