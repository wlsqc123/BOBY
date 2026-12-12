#include "stdafx.h"
#include "ServerMgr.h"


ServerMgr::ServerMgr() : gameState(game.MutableState())
{
    state = 0;
    memset(&lastLobbySent, 0, sizeof(lastLobbySent));
    memset(&SCpacket_lobby, 0, sizeof(SCpacket_lobby));
}

ServerMgr::~ServerMgr()
{
    if (sock != INVALID_SOCKET)
    {
        shutdown(sock, SD_SEND); // FIN first: the server then treats it as leaving, not as a lost connection
        closesocket(sock);
    }
}

void ServerMgr::err_display(char* msg)
{
    LPVOID lpMsgBuf;
    FormatMessage(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM,
        NULL, WSAGetLastError(),
        MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
        (LPTSTR)&lpMsgBuf, 0, NULL);
    printf("[%s] %s", msg, (char*)lpMsgBuf);
    LocalFree(lpMsgBuf);
}


void ServerMgr::Initialize(HWND& hwnd)
{
    async_handle = hwnd;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0)
        printf("WSAStartup Error\n");

    sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock == INVALID_SOCKET)
    {
        err_display("socket()");
        return;
    }

    // connect() blocks once at start-up, then the socket is switched to non-blocking
    ZeroMemory(&serveraddr, sizeof(serveraddr));
    serveraddr.sin_family = AF_INET;
    serveraddr.sin_addr.s_addr = inet_addr(SERVERIP);
    serveraddr.sin_port = htons(SERVERPORT);
    if (connect(sock, (SOCKADDR*)&serveraddr, sizeof(serveraddr)) == SOCKET_ERROR)
    {
        err_display("connect()");
        return;
    }

    BOOL nodelay = TRUE; // small input packets go out at once
    setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));
    u_long nonblocking = 1;
    ioctlsocket(sock, FIONBIO, &nonblocking);
    connectEnable = true;
}

void ServerMgr::Disconnect(const char* why)
{
    if (sock != INVALID_SOCKET)
    {
        cout << "disconnected: " << why << endl;
        shutdown(sock, SD_SEND); // FIN first (see ~ServerMgr)
        closesocket(sock);
        sock = INVALID_SOCKET;
    }
    connectEnable = false;
}

void ServerMgr::ProcessPacket(unsigned char* packet)
{
    int size, type;
    memcpy(&size, packet, sizeof(int));
    memcpy(&type, packet + sizeof(int), sizeof(int));

    if (type == SC_LOBBY_PACKET || type == SC_LOBBY_TO_GAME_PACKET)
    {
        if (size == sizeof(sc_lobby_packet))
            memcpy(&SCpacket_lobby, packet, sizeof(SCpacket_lobby));
        return;
    }

    if (!gamestate::IsGamePacket(type))
        return; // unknown type: ignore

    if (!game.Apply(packet, size))
    {
        cout << "bad game packet from the server: " << game.Error() << endl;
        Disconnect(game.Error());
        return;
    }
    if (type == SC_GAME_START_PACKET)
    {
        myID = game.MyIndex();
        CSpacket_ingame.playerId = myID;
        state = 1;
        cout << "game start, my player index " << myID << endl;
    }
}

void ServerMgr::RecvPacket()
{
    while (sock != INVALID_SOCKET)
    {
        char* bufs[2];
        int lens[2];
        if (ring.GetWritableRegions(bufs, lens) == 0)
        {
            Disconnect("receive buffer full");
            return;
        }
        const int n = recv(sock, bufs[0], lens[0], 0);
        if (n > 0)
        {
            ring.CommitWrite(n);
            const bool ok = ring.DispatchPackets(MIN_PACKET_SIZE, MAX_SC_PACKET_SIZE,
                                                 [this](unsigned char* packet) { ProcessPacket(packet); });
            if (!ok)
            {
                Disconnect("invalid packet size from the server");
                return;
            }
            continue;
        }
        if (n == 0)
        {
            Disconnect("the server closed the connection");
            return;
        }
        if (WSAGetLastError() != WSAEWOULDBLOCK)
            Disconnect("recv() failed");
        return; // nothing more has arrived yet
    }
}

void ServerMgr::Queue(const void* data, int len)
{
    const char* p = static_cast<const char*>(data);
    out.append(p, p + len);
}

void ServerMgr::Flush()
{
    while (sock != INVALID_SOCKET && !out.empty())
    {
        const int n = send(sock, out.data(), static_cast<int>(out.size()), 0);
        if (n > 0)
        {
            out.erase(0, static_cast<size_t>(n));
            continue;
        }
        if (n == SOCKET_ERROR && WSAGetLastError() == WSAEWOULDBLOCK)
            return; // the send buffer is full: the rest goes next frame
        err_display("send()");
        Disconnect("send() failed");
    }
}

void ServerMgr::SendPacket()
{
    if (sock == INVALID_SOCKET)
        return;

    if (state == 0)
    {
        // lobby: only when something changed (name, weapon, ready). The first one logs in.
        CSpacket_lobby.size = sizeof(cs_lobby_packet);
        if (!lobbySent || memcmp(&CSpacket_lobby, &lastLobbySent, sizeof(cs_lobby_packet)) != 0)
        {
            Queue(&CSpacket_lobby, sizeof(CSpacket_lobby));
            memcpy(&lastLobbySent, &CSpacket_lobby, sizeof(cs_lobby_packet));
            lobbySent = true;
        }
    }
    else
    {
        // in game: this frame's input. The server does not answer; state arrives as snapshots.
        CSpacket_ingame.size = sizeof(cs_ingame_packet);
        Queue(&CSpacket_ingame, sizeof(CSpacket_ingame));
    }
    Flush();
}
