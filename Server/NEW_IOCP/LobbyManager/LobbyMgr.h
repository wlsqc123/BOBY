#pragma once
#include "../GameManager/GameMgr.h"
#include <sqlext.h>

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

    //DB
private:
    char user_id[MAX_NUM_NAME];
    char db_buf[100];
    int user_time;

    // Connect to DB
    SQLHENV henv;
    SQLHDBC hdbc;
    SQLHSTMT hstmt = nullptr;
    SQLRETURN retcode;

    SQLWCHAR szUser_Name[MAX_NUM_NAME];
    SQLINTEGER dUser_time, dUser_level;

    SQLLEN cbID = 0;

    SQLCHAR *OutConnStr = static_cast<SQLCHAR *>(malloc(255));
    SQLSMALLINT *OutConnStrLen = static_cast<SQLSMALLINT *>(malloc(255));

public:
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

    void Update(int thread_index = 0, int thread_count = 1); // 틱 스레드 하나 (방을 thread_count 개로 나눠 맡음)

    array<GameMgr, MAX_ROOM> arr_game;
    bool quietDisconnects = false; // 부하 테스트: 접속 종료마다 한 줄씩 찍지 않는다 (--quiet)

public:
    void DB_connect();
    void DB_update(char name[MAX_NUM_NAME], int time);
    int DB_get_time(char name[MAX_NUM_NAME]);
};
