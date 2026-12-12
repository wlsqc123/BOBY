#pragma once
#include "../GameManager/GameMgr.h"
#include "../DB/DBWorker.h"
#include <condition_variable>
#include <mutex>
#include <thread>
#include <unordered_map>

#define SERVERIP	"127.0.0.1"
#define SERVERPORT	9000

#define BUFSIZE		512

#define SERVERID 0

using namespace std;

class LobbyMgr
{
    //Server
private:
    int retval;
    int addrlen;
    char buf[BUFSIZE + 1];

    WSADATA wsa;
    SOCKET sock;
    SOCKET listen_sock;
    SOCKET client_sock;
    SOCKADDR_IN serveraddr;

    vector<int> g_list;

public:
    // DB: 전용 스레드 하나가 처리하고 결과는 IOCP 큐(OP_DB)로 워커 스레드에 돌려준다 (DB/DBWorker.h)
    db::DBWorker db;
    void StartDB(std::unique_ptr<db::IDatabase> database, HANDLE iocp);
    HANDLE iocp_ = nullptr; // StartDB 에서 받는다 (워커 스레드에 일을 넘길 때 씀)

    LobbyMgr();
    ~LobbyMgr();

    void err_quit(char *msg);
    void err_display(char *msg);

    char ip_addr[40];
    SOCKADDR_IN clientaddr;

    cs_ingame_packet CSpacket;

    mutex rm_l;


    GameClock::time_point deltaTime;
    GameClock::time_point currentTime;


    void Initialize();
    void acceptClient();
    // connection_lost: 연결을 잃음 (수신 실패 / 리셋, 송신 실패, 입력 없음). 게임 중이면 자리를 지키고 재접속을 기다린다.
    // false: 정상 종료(FIN)나 서버가 끊음 (도배, 로그인 시간 초과): 바로 나간 것으로 처리
    void disconnect(int p_id, bool connection_lost = false);
    void display_error(const char *msg, int err_no);

    void g_worker(HANDLE h_iocp, SOCKET l_socket);

    void do_recv(int key);
    // expected_serial: 그 접속이 아직 같을 때만 보낸다 (송신 큐에 있는 동안 슬롯이 새 접속자에게 넘어갈 수 있어서)
    static constexpr unsigned int kAnySerial = 0xffffffffu;
    // len: 보낼 바이트 수 (-1 이면 패킷 헤더의 size). 여러 패킷을 붙인 버퍼도 보낼 수 있다
    void do_send(int p_id, void *p, unsigned int expected_serial = kAnySerial, int len = -1);

    // 송신 최적화 (--legacy-send 로 모두 끔, CI 에서 같은 커밋으로 비교)
    //  - 틱마다 플레이어별로 패킷을 붙여 WSASend 한 번 (GameMgr::mergePackets)
    //  - 송신 버퍼(EX_OVER, 4 KB) 를 new/delete 대신 풀에서 재사용
    //  - FILE_SKIP_COMPLETION_PORT_ON_SUCCESS: 바로 끝난 송신은 IOCP 완료 통지를 만들지 않는다
    //    (대부분의 WSASend 는 바로 끝나므로 워커 스레드가 처리할 통지가 크게 준다)
    bool sendPool = true;
    bool skipCompletionOnSuccess = true;

    // 송신 스레드: 틱 스레드가 만든 게임 패킷을 큐로 넘겨받아 WSASend 를 대신 부른다.
    // 계측(서버 틱 구간별 시간)에서 WSASend 가 틱의 70% 이상이라, 이걸 틱 밖으로 빼서 틱은 게임 로직만 하게 한다.
    // 플레이어마다 같은 큐(번호 % sendThreads)로 가므로 한 플레이어의 패킷 순서는 유지된다. 0 이면 틱 스레드가 직접 보낸다.
    int sendThreads = 2;
    void StartSenders(); // main 에서 틱 스레드보다 먼저

    // IOCP 워커 스레드 수 (--workers). 완료 통지(수신, 송신 완료, 접속)를 여러 스레드가 나눠 처리한다.
    //  - 자주 일어나는 일: 게임 중 입력(방 락), 수신 패킷 조립(플레이어마다 수신이 하나씩만 걸려 있어 저절로 순서대로),
    //    송신 완료 -> 락 없이 / 방 락만으로 여러 워커가 동시에
    //  - 드문 일: 접속, 로비 패킷, 끊기, 재접속, DB 결과, 만료 -> lobbyMutex_ 하나로 한 번에 하나씩
    //    (예전에 "워커 스레드만 고친다" 였던 상태: 로비 / 방 배정, 세션 토큰, IP 별 접속 수, 접속 상태 바꾸기)
    //  - 락 순서: lobbyMutex_ -> 플레이어 락(m_slock) -> 방 락. 플레이어 락이나 방 락을 잡은 채 lobbyMutex_ 를 잡지 않는다
    int workerThreads = 1;
    void SetListenSocket(SOCKET s) { listenSocket_ = s; } // main 에서 워커를 만들기 전에

    // 정상 종료 (Ctrl+C, 콘솔 닫기, --shutdown-after). 어느 스레드에서나 부를 수 있다.
    //  1) 워커: 새 접속을 막고, 게임 중 / 재접속 대기 플레이어의 결과를 DB 큐에 넣고, 모든 연결을 FIN 으로 닫고 루프를 끝낸다
    //  2) main: 틱 스레드, 송신 스레드를 멈추고(StopThreads), DB 큐를 다 처리한 뒤 끝난다
    void RequestShutdown(const char *why);
    void StopThreads(); // main: 워커가 끝난 뒤
    bool ShuttingDown() const { return shuttingDown_.load(); }
    int savedOnShutdown = 0; // 종료하며 저장한 게임 수 (워커가 셈, 로그용)
    void process_packet(int p_id, unsigned char *p_buf);
    void process_packet_locked(int p_id, unsigned char *p_buf); // 로비 상태면 lobbyMutex_ 를 잡은 채로
    int get_new_player_id(SOCKET p_socket);
    int get_new_room_id(int p_id);
    sc_lobby_packet get_packet(int r_id);
    void broadcast_lobby(int r_id);                  // 방의 로비 상태를 방 안 모두에게 보낸다
    void leave_room(int p_id, PL_STATE previous);    // 접속이 끊긴 플레이어를 로비 / 게임에서 뺀다
    void on_player_loaded(int p_id, unsigned int serial, bool ok, const db::PlayerRecord &record); // 워커 스레드

    void Update(int thread_index = 0, int thread_count = 1); // 틱 스레드 하나 (방을 thread_count 개로 나눠 맡음)

    std::unique_ptr<GameMgr[]> arr_game; // MAX_ROOM 개 (AllocateRooms)
    void AllocateRooms(); // SetCapacity 뒤, 스레드를 만들기 전에
    bool quietDisconnects = false; // 부하 테스트: 접속 종료마다 한 줄씩 찍지 않는다 (--quiet)

    // 남용 방지 (main 에서 스레드를 만들기 전에 설정, 0 이면 끔)
    int maxPacketsPerSec = 240; // 접속 하나의 초당 패킷 (토큰 버킷, 1초치까지 몰아 보낼 수 있음). 정상 클라이언트는 60 정도
    int loginTimeoutSec = 10;   // 접속 후 로그인(첫 로비 패킷)까지
    int maxConnPerIp = 32;      // IP 하나의 동시 접속
    void check_login_timeouts(); // 0번 틱 스레드가 1초마다
    // 아무 스레드에서나: 워커 스레드에게 이 접속을 끊으라고 맡긴다 (IOCP 큐로). 그사이 슬롯이 새 접속자에게
    // 넘어갔으면(serial 이 다르면) 아무것도 하지 않는다.
    void request_disconnect(int p_id, unsigned int serial, const char *reason, bool connection_lost = false);

    // 재접속 (main 에서 스레드를 만들기 전에 설정)
    int reconnectGraceSec = 30; // 게임 중 연결을 잃은 뒤 자리를 지키는 시간 (0 이면 재접속 없음)
    int idleTimeoutSec = 0;     // 게임 중 이만큼 아무것도 받지 못하면 연결을 잃은 것으로 본다 (0 이면 끔)
    void run_on_worker(std::function<void()> fn);

private:
    struct SendJob
    {
        int playerId;
        unsigned int serial;
        std::vector<unsigned char> bytes;
        std::chrono::steady_clock::time_point queuedAt;
    };
    struct SendQueue
    {
        std::mutex m;
        std::condition_variable cv;
        std::vector<SendJob> jobs;
    };
    std::unique_ptr<SendQueue[]> sendQueues_;
    std::atomic<bool> shuttingDown_{false}, stopTicks_{false}, stopSenders_{false};
    std::atomic<bool> workerExit_{false};
    std::recursive_mutex lobbyMutex_; // 위 "드문 일" 전부 (disconnect 는 이 락을 잡고 부른다)
    SOCKET listenSocket_ = INVALID_SOCKET;
    void BeginShutdown();         // 워커 스레드
    // 종료 중: FIN 을 보낸 뒤 클라이언트가 닫을 때까지 기다린다 (바로 closesocket 하면 받지 않은 입력이 남아 RST 가 된다)
    std::atomic<bool> draining_{false};
    GameClock::time_point drainDeadline_{}, lastDrainCheck_{};
    void CheckDrain();            // 워커 스레드
    std::mutex sendPoolLock_;
    std::vector<EX_OVER *> sendPool_;
    EX_OVER *AcquireSendOver();
    void ReleaseSendOver(EX_OVER *over);
    std::vector<std::thread> senders_;
    void SendLoop(int index);

    std::unordered_map<unsigned long, int> ipConnections_;
    std::unordered_map<unsigned long long, int> sessions_; // 재접속 토큰 -> 플레이어 슬롯 (워커 스레드만)
    unsigned long long NewSessionToken();
    void handle_reconnect(int p_id, unsigned long long token);
    void expire_away(int p_id);
    void forget_session(int p_id); // IP 별 접속 수 (워커 스레드만 고친다)

public:

public:
};
