#pragma once
#include "LobbyManager/LobbyMgr.h"
#include "DB/OdbcDatabase.h"
#include "CrashDump.h"
#include "iostream"
#include <MSWSock.h>
#include <timeapi.h>
#pragma comment(lib, "winmm.lib")
#include <cstdlib>
#include <string>

using namespace std;
using namespace chrono;


LobbyMgr lobby_mgr;

// Ctrl+C / Ctrl+Break / 콘솔 창 닫기 / 로그오프: 정상 종료를 요청한다 (게임 결과 저장, 연결 정리, DB 큐 비우기)
BOOL WINAPI OnConsoleCtrl(DWORD type)
{
    switch (type)
    {
    case CTRL_C_EVENT:
    case CTRL_BREAK_EVENT:
        lobby_mgr.RequestShutdown("Ctrl+C");
        return TRUE;
    case CTRL_CLOSE_EVENT:
    case CTRL_LOGOFF_EVENT:
    case CTRL_SHUTDOWN_EVENT:
        // 이 함수가 돌아가면 Windows 가 프로세스를 끝내므로, 정리할 시간을 준다 (Windows 는 약 5초까지 기다림)
        lobby_mgr.RequestShutdown("console closed");
        Sleep(4500);
        return TRUE;
    default:
        return FALSE;
    }
}
HANDLE h_iocp;

void AI(int index, int count)
{
    lobby_mgr.Update(index, count);
}

void lobby(HANDLE h_iocp, SOCKET l_socket)
{
    lobby_mgr.g_worker(h_iocp, l_socket);
}


int main(int argc, char *argv[])
{
    // 사용법: TCPServer [port] [--cheats] [--stats file.csv] [--stats-interval N] [--quiet] [--tick-threads N]
    //  port             : 생략하면 SERVERPORT. 테스트에서 다른 포트로 띄울 때 사용
    //  --cheats         : 디버그 치트 키(B/N 순간이동, M 공격력 500)를 켠다. 기본은 꺼짐
    //  --stats file     : 1초마다 계측 값(틱 시간, 접속자, 송수신량)을 CSV 로 기록 (부하 테스트용)
    //  --stats-interval : 콘솔에 "[stats]" 줄을 찍는 간격(초). 기본 5
    //  --quiet          : 접속 종료마다 찍는 줄을 끈다 (부하 테스트용)
    //  --tick-threads N : 방 갱신(게임 로직 + 스냅샷)을 나눠 맡을 스레드 수. 기본: CPU 코어 수 - 1 (1~8)
    //  --db memory      : 기록을 서버 메모리에 둔다 (기본. 서버를 끄면 사라짐)
    //  --db "odbc:<연결 문자열>" : 실제 DB (SQL Server / MySQL). 테이블이 없으면 만든다
    //  --db-latency-ms N: memory DB 가 쿼리마다 N ms 걸리게 한다 (느린 DB 에서도 게임이 멈추지 않는지 확인용)
    //  --log file       : 로그를 파일에도 쓴다 (콘솔에는 항상)
    //  --max-packets-per-sec N : 접속 하나가 초당 보낼 수 있는 패킷 (넘으면 끊음, 0: 제한 없음). 기본 240
    //  --login-timeout N       : 접속 후 N 초 안에 로그인하지 않으면 끊음 (0: 없음). 기본 10
    //  --max-conn-per-ip N     : IP 하나의 동시 접속 수 (0: 제한 없음). 기본 32
    //  --shutdown-after N : N 초 뒤 정상 종료 (Ctrl+C 와 같은 경로, 테스트용)
    //  --crash-test N   : N 초 뒤 일부러 크래시 (크래시 덤프가 남는지 확인용)
    //  --workers N      : IOCP 워커 스레드 수 (수신, 송신 완료, 접속 처리). 기본 1 ([stats] 의 사용률을 보고 늘린다)
    //  --send-threads N : 게임 패킷의 WSASend 를 맡을 스레드 수 (기본 2, 0 이면 틱 스레드가 직접 보냄)
    //  --reconnect-grace N : 게임 중 연결을 잃은 플레이어의 자리를 지키는 시간 (초, 기본 30, 0 이면 재접속 없음)
    //  --idle-timeout N : 게임 중 N 초 동안 아무것도 받지 못하면 연결을 잃은 것으로 본다 (기본 0 = 끔)
    //  --legacy-send    : 송신 최적화(틱마다 플레이어별 패킷 합치기, 송신 버퍼 풀, 바로 끝난 송신의 IOCP 통지 생략)를 끈다 (비교용)
    //  --max-users N    : 동시 접속 상한 (기본 5000, 방은 N / 4 개). 플레이어 하나에 약 9 KB
    int port = SERVERPORT;
    const unsigned cores = thread::hardware_concurrency();
    int tick_threads = (std::max)(1, (std::min)(8, static_cast<int>(cores) - 1));
    std::string db_spec = "memory";
    int db_latency_ms = 0;
    std::string log_path;
    int crash_test_seconds = 0;
    int shutdown_after_seconds = 0;
    int max_users = kDefaultMaxUsers;
    int send_threads = 2;
    // 기본 1: 4코어 CI 에서 재 보니 워커 1개가 4,000명에서도 57% 만 바빴고, 2개로 늘리면 같은 PC 의 다른 스레드와
    // 코어를 나눠 써서 오히려 틱이 느려졌다. [stats] 의 IOCP 워커 사용률이 높아지면 --workers 로 늘린다
    int worker_threads = 1;
    for (int i = 1; i < argc; ++i)
    {
        const std::string arg = argv[i];
        const bool has_value = i + 1 < argc;
        if (arg == "--cheats")
            GameMgr::cheatsEnabled = true;
        else if (arg == "--stats" && has_value)
            g_stats.csvPath = argv[++i];
        else if (arg == "--stats-interval" && has_value)
            g_stats.reportSeconds = (std::max)(1, atoi(argv[++i]));
        else if (arg == "--quiet")
            lobby_mgr.quietDisconnects = true;
        else if (arg == "--db" && has_value)
            db_spec = argv[++i];
        else if (arg == "--db-latency-ms" && has_value)
            db_latency_ms = (std::max)(0, atoi(argv[++i]));
        else if (arg == "--log" && has_value)
            log_path = argv[++i];
        else if (arg == "--max-packets-per-sec" && has_value)
            lobby_mgr.maxPacketsPerSec = (std::max)(0, atoi(argv[++i]));
        else if (arg == "--login-timeout" && has_value)
            lobby_mgr.loginTimeoutSec = (std::max)(0, atoi(argv[++i]));
        else if (arg == "--max-conn-per-ip" && has_value)
            lobby_mgr.maxConnPerIp = (std::max)(0, atoi(argv[++i]));
        else if (arg == "--reconnect-grace" && has_value)
            lobby_mgr.reconnectGraceSec = (std::max)(0, atoi(argv[++i]));
        else if (arg == "--idle-timeout" && has_value)
            lobby_mgr.idleTimeoutSec = (std::max)(0, atoi(argv[++i]));
        else if (arg == "--legacy-send")
        {
            GameMgr::mergePackets = false;
            lobby_mgr.sendPool = false;
            lobby_mgr.skipCompletionOnSuccess = false;
        }
        else if (arg == "--workers" && has_value)
            worker_threads = (std::max)(1, (std::min)(32, atoi(argv[++i])));
        else if (arg == "--send-threads" && has_value)
            send_threads = (std::max)(0, (std::min)(16, atoi(argv[++i])));
        else if (arg == "--max-users" && has_value)
            max_users = (std::max)(4, atoi(argv[++i]));
        else if (arg == "--crash-test" && has_value)
            crash_test_seconds = (std::max)(0, atoi(argv[++i]));
        else if (arg == "--shutdown-after" && has_value)
            shutdown_after_seconds = (std::max)(0, atoi(argv[++i]));
        else if (arg == "--tick-threads" && has_value)
            tick_threads = (std::max)(1, (std::min)(64, atoi(argv[++i])));
        else
            port = atoi(argv[i]);
        if (port <= 0 || port > 65535)
        {
            cout << "usage: TCPServer [port] [--cheats] [--stats file.csv] [--stats-interval N] [--quiet] [--tick-threads N] [--db memory|odbc:...] [--db-latency-ms N] [--log file] [--max-packets-per-sec N] [--login-timeout N] [--max-conn-per-ip N] [--crash-test N] [--max-users N] [--workers N] [--send-threads N] [--legacy-send] [--reconnect-grace N] [--idle-timeout N] [--shutdown-after N]"
                 << "  (default port " << SERVERPORT << ")" << endl;
            return 1;
        }
    }
    // 로그와 크래시 덤프는 가장 먼저 (이후의 오류도 남도록)
    g_log.Start(log_path);
    {
        char exe[MAX_PATH] = {};
        GetModuleFileNameA(nullptr, exe, MAX_PATH);
        std::string dir = exe;
        const size_t slash = dir.find_last_of("\\/");
        crash::Install(slash == std::string::npos ? std::string(".") : dir.substr(0, slash));
    }
    SetCapacity(max_users);
    lobby_mgr.AllocateRooms();
    LOG_INFO("capacity: %d players, %d rooms; %d IOCP worker(s), %d tick thread(s), %d send thread(s) on %u cores",
             MAX_USERS, MAX_ROOM, worker_threads, tick_threads, send_threads, cores);
    LOG_INFO("limits: %d packets/s per connection, login timeout %d s, %d connections per IP (0 = off)",
             lobby_mgr.maxPacketsPerSec, lobby_mgr.loginTimeoutSec, lobby_mgr.maxConnPerIp);
    LOG_INFO("reconnect: keep the slot %d s after a lost connection (0 = off), in-game idle timeout %d s (0 = off)",
             lobby_mgr.reconnectGraceSec, lobby_mgr.idleTimeoutSec);
    g_stats.tickThreads = tick_threads;
    g_stats.sendThreads = send_threads;
    g_stats.workerThreads = worker_threads;
    lobby_mgr.workerThreads = worker_threads;
    g_stats.gamePackets = &GameMgr::packetsQueued;
    LOG_INFO("send: %d send thread(s), merge per player %s, buffer pool %s, skip IOCP on success %s", send_threads,
             GameMgr::mergePackets ? "on" : "off", lobby_mgr.sendPool ? "on" : "off",
             lobby_mgr.skipCompletionOnSuccess ? "on" : "off");
    lobby_mgr.sendThreads = send_threads;
    if (GameMgr::cheatsEnabled)
        LOG_WARN("debug cheats enabled (B/N warp, M damage)");
    if (crash_test_seconds > 0)
    {
        LOG_WARN("crash test: the server will crash on purpose in %d s", crash_test_seconds);
        std::thread([crash_test_seconds] {
            std::this_thread::sleep_for(std::chrono::seconds(crash_test_seconds));
            volatile int *nothing = nullptr;
            *nothing = 1; // 처리되지 않은 예외 -> 크래시 덤프
        }).detach();
    }

    WSADATA WSAData;
    WSAStartup(MAKEWORD(2, 2), &WSAData);
    // Windows 기본 타이머 해상도(15.6ms)로는 AI 스레드의 60Hz 틱(16.7ms 간격) 대기가 15.6ms 단위로 끊겨
    // 틱 간격이 들쭉날쭉해진다. 1ms 로 올린다.
    timeBeginPeriod(1);

    h_iocp = CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 0);
    SOCKET listenSocket = WSASocket(AF_INET, SOCK_STREAM, 0, nullptr, 0, WSA_FLAG_OVERLAPPED);
    CreateIoCompletionPort(reinterpret_cast<HANDLE>(listenSocket), h_iocp, SERVERID, 0);
    SOCKADDR_IN serverAddr;
    memset(&serverAddr, 0, sizeof(SOCKADDR_IN));
    serverAddr.sin_family = AF_INET;
    serverAddr.sin_port = htons(static_cast<u_short>(port));
    serverAddr.sin_addr.S_un.S_addr = htonl(INADDR_ANY);
    // 포트를 이미 다른 프로그램이 쓰고 있으면 bind 가 실패한다. 예전에는 검사하지 않아서
    // 접속을 하나도 받지 못하는 서버가 "Accept Error" 만 찍고 계속 떠 있었다.
    // ::bind / ::listen 으로 Winsock 함수임을 명시한다. using namespace std 상태에서 <functional> 이
    // 보이면 그냥 bind(...) 는 std::bind 로 해석되어 소켓을 바인딩하지 않고 함수 객체만 만든다.
    if (::bind(listenSocket, (struct sockaddr *)&serverAddr, sizeof(SOCKADDR_IN)) == SOCKET_ERROR)
    {
        LOG_ERROR("bind to port %d failed, WSA error %d (10048 = port already in use)", port, WSAGetLastError());
        g_log.Stop();
        return 1;
    }
    if (::listen(listenSocket, SOMAXCONN) == SOCKET_ERROR)
    {
        LOG_ERROR("listen failed, WSA error %d", WSAGetLastError());
        g_log.Stop();
        return 1;
    }
    LOG_INFO("listening on port %d", port);

    // 접속을 미리 여러 개 받아 둔다. 하나만 걸어 두면 접속이 몰릴 때 한 번에 하나씩만 받는다.
    // (워커가 하나를 처리하고 다시 걸 때까지 나머지는 listen 대기열에서 기다림)
    constexpr int kPendingAccepts = 16;
    static EX_OVER accept_overs[kPendingAccepts];
    for (auto &accept_over : accept_overs)
    {
        accept_over.m_op = OP_ACCEPT;
        memset(&accept_over.m_over, 0, sizeof(accept_over.m_over));
        SOCKET c_socket = WSASocket(AF_INET, SOCK_STREAM, 0, nullptr, 0, WSA_FLAG_OVERLAPPED);
        accept_over.m_csocket = c_socket;
        BOOL ret = AcceptEx(listenSocket, c_socket,
                            accept_over.m_packetbuf, 0, 32, 32, nullptr, &accept_over.m_over);
        if (FALSE == ret)
        {
            int err_num = WSAGetLastError();
            if (err_num != WSA_IO_PENDING)
            {
                LOG_ERROR("AcceptEx failed, WSA error %d", err_num);
                g_log.Stop();
                return 1;
            }
        }
    }

    // DB: 전용 스레드 하나. 결과는 IOCP 큐로 워커 스레드에 돌아온다
    if (db_spec.compare(0, 5, "odbc:") == 0)
        lobby_mgr.StartDB(std::unique_ptr<db::IDatabase>(new db::OdbcDatabase(db_spec.substr(5))), h_iocp);
    else
    {
        lobby_mgr.StartDB(std::unique_ptr<db::IDatabase>(new db::MemoryDatabase(db_latency_ms)), h_iocp);
        if (db_latency_ms > 0)
            LOG_INFO("[db] memory DB with %d ms per query", db_latency_ms);
    }

    lobby_mgr.SetListenSocket(listenSocket);
    vector<thread> worker_list;
    for (int i = 0; i < worker_threads; ++i)
        worker_list.emplace_back(lobby, h_iocp, listenSocket);

    lobby_mgr.StartSenders();
    vector<thread> tick_thread_list;
    for (int i = 0; i < tick_threads; ++i)
        tick_thread_list.emplace_back(AI, i, tick_threads);

    SetConsoleCtrlHandler(OnConsoleCtrl, TRUE);
    if (shutdown_after_seconds > 0)
    {
        LOG_INFO("the server will shut down in %d s (--shutdown-after)", shutdown_after_seconds);
        std::thread([shutdown_after_seconds] {
            std::this_thread::sleep_for(std::chrono::seconds(shutdown_after_seconds));
            lobby_mgr.RequestShutdown("--shutdown-after");
        }).detach();
    }

    // 정상 종료: 워커가 게임 결과를 DB 큐에 넣고 연결을 닫으면 끝난다 -> 틱 / 송신 스레드 -> DB 큐 비우기 -> 로그
    for (auto &th : worker_list)
        th.join();
    const auto stop_start = std::chrono::steady_clock::now();
    lobby_mgr.StopThreads();
    for (auto &th : tick_thread_list)
        th.join();
    const long long queued = lobby_mgr.db.Queued();
    lobby_mgr.db.Stop(); // 남은 DB 작업(게임 결과 저장)을 모두 처리한 뒤 멈춘다
    LOG_INFO("[shutdown] done in %lld ms: %d games saved on shutdown, DB jobs left at stop %lld, done %lld, failed %lld, "
             "dropped %lld",
             static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                        std::chrono::steady_clock::now() - stop_start)
                                        .count()),
             lobby_mgr.savedOnShutdown, queued, lobby_mgr.db.Done(), lobby_mgr.db.Failed(), lobby_mgr.db.Dropped());
    g_log.Stop();
    WSACleanup();
    return 0;
}
