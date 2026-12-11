#pragma once
#include "../GameManager/GameMgr.h"
#include "../DB/DBWorker.h"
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


    chrono::system_clock::time_point deltaTime;
    chrono::system_clock::time_point currentTime;


    void Initialize();
    void acceptClient();
    void disconnect(int p_id);
    void display_error(const char *msg, int err_no);

    void g_worker(HANDLE h_iocp, SOCKET l_socket);

    void do_recv(int key);
    void do_send(int p_id, void *p);
    void process_packet(int p_id, unsigned char *p_buf);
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
    void request_disconnect(int p_id, unsigned int serial, const char *reason);
    void run_on_worker(std::function<void()> fn);

private:
    std::unordered_map<unsigned long, int> ipConnections_; // IP 별 접속 수 (워커 스레드만 고친다)

public:

public:
};
