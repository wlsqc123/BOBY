#pragma once
#include "LobbyManager/LobbyMgr.h"
#include "iostream"
#include <MSWSock.h>
#include <timeapi.h>
#pragma comment(lib, "winmm.lib")
#include <cstdlib>
#include <string>

using namespace std;
using namespace chrono;


LobbyMgr lobby_mgr;
HANDLE h_iocp;

void AI()
{
    lobby_mgr.Update();
}

void lobby(HANDLE h_iocp, SOCKET l_socket)
{
    lobby_mgr.g_worker(h_iocp, l_socket);
}


int main(int argc, char *argv[])
{
    // 사용법: TCPServer [port] [--cheats] [--stats file.csv] [--stats-interval N] [--quiet]
    //  port             : 생략하면 SERVERPORT. 테스트에서 다른 포트로 띄울 때 사용
    //  --cheats         : 디버그 치트 키(B/N 순간이동, M 공격력 500)를 켠다. 기본은 꺼짐
    //  --stats file     : 1초마다 계측 값(틱 시간, 접속자, 송수신량)을 CSV 로 기록 (부하 테스트용)
    //  --stats-interval : 콘솔에 "[stats]" 줄을 찍는 간격(초). 기본 5
    //  --quiet          : 접속 종료마다 찍는 줄을 끈다 (부하 테스트용)
    int port = SERVERPORT;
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
        else
            port = atoi(argv[i]);
        if (port <= 0 || port > 65535)
        {
            cout << "usage: TCPServer [port] [--cheats] [--stats file.csv] [--stats-interval N] [--quiet]"
                 << "  (default port " << SERVERPORT << ")" << endl;
            return 1;
        }
    }
    cout << "capacity: " << MAX_USERS << " players, " << MAX_ROOM << " rooms" << endl;
    if (GameMgr::cheatsEnabled)
        cout << "debug cheats enabled (B/N warp, M damage)" << endl;

    WSADATA WSAData;
    WSAStartup(MAKEWORD(2, 2), &WSAData);
    // Windows 기본 타이머 해상도(15.6ms)로는 AI 스레드의 60Hz 틱(16.7ms 간격) 대기가 15.6ms 단위로 끊겨
    // 틱 간격이 들쭉날쭉해진다. 1ms 로 올린다.
    timeBeginPeriod(1);

    wcout.imbue(locale("korean"));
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
        cout << "bind to port " << port << " failed, WSA error " << WSAGetLastError()
             << " (10048 = port already in use)" << endl;
        return 1;
    }
    if (::listen(listenSocket, SOMAXCONN) == SOCKET_ERROR)
    {
        cout << "listen failed, WSA error " << WSAGetLastError() << endl;
        return 1;
    }
    cout << "listening on port " << port << endl;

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
                cout << "AcceptEx failed, WSA error " << err_num << endl;
                return 1;
            }
        }
    }

    // Connect to DB
    lobby_mgr.DB_connect();

    vector<thread> worker_threads;
    for (int i = 0; i < 1; ++i)
        worker_threads.emplace_back(lobby, h_iocp, listenSocket);

    thread AI_thread{AI};

    for (auto &th : worker_threads)
        th.join();

    AI_thread.join();

    closesocket(listenSocket);
    WSACleanup();
}
