#pragma once

// 테스트 클라이언트의 서버 연결 1개 (Windows / Linux 공용)
//
//  - 논블로킹 소켓. 매 프레임 Poll() 을 호출해 수신/송신을 처리한다.
//  - 수신은 서버와 같은 RecvRingBuffer 로 패킷 경계를 나눈다. (TCP 단편화 대응)
//  - 서버(LobbyMgr::process_packet)의 흐름을 따른다.
//      1) 접속 후 첫 cs_lobby_packet            -> 서버: 로비 등록, sc_lobby_packet 브로드캐스트
//      2) cs_lobby_packet(isReady)              -> 서버: sc_lobby_packet 응답
//         4명 모두 Ready                         -> SC_LOBBY_TO_GAME_PACKET, SC_SET_ID_PACKET
//      3) cs_ingame_packet (입력 1번)           -> sc_ingame_packet (스냅샷 1번)
//      4) 게임 종료                              -> SC_GAME_TO_ENDING_PACKET

#include "ProtocolShim.h"
#include "../../Common/RecvRingBuffer.h"

#include <cstddef>
#include <cstdio>
#include <cstring>
#include <deque>
#include <string>
#include <utility>

#ifdef _WIN32
#include <ws2tcpip.h>
using socket_t = SOCKET;
static const socket_t kInvalidSocket = INVALID_SOCKET;
#else
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>
using socket_t = int;
static const socket_t kInvalidSocket = -1;
#endif

namespace net
{
inline bool Startup()
{
#ifdef _WIN32
    WSADATA wsa;
    return WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
#else
    return true;
#endif
}

inline void Cleanup()
{
#ifdef _WIN32
    WSACleanup();
#endif
}

inline void CloseSocket(socket_t s)
{
#ifdef _WIN32
    closesocket(s);
#else
    close(s);
#endif
}

inline bool WouldBlock()
{
#ifdef _WIN32
    return WSAGetLastError() == WSAEWOULDBLOCK;
#else
    return errno == EAGAIN || errno == EWOULDBLOCK;
#endif
}

inline bool SetNonBlocking(socket_t s)
{
#ifdef _WIN32
    u_long on = 1;
    return ioctlsocket(s, FIONBIO, &on) == 0;
#else
    int flags = fcntl(s, F_GETFL, 0);
    return flags >= 0 && fcntl(s, F_SETFL, flags | O_NONBLOCK) == 0;
#endif
}
} // namespace net

enum class SessionState
{
    Disconnected,
    WaitingLobby, // 로그인 패킷을 보냈고 첫 로비 패킷을 기다리는 중
    Lobby,
    InGame,
    Ending,
};

inline const char *ToString(SessionState s)
{
    switch (s)
    {
    case SessionState::Disconnected: return "Disconnected";
    case SessionState::WaitingLobby: return "WaitingLobby";
    case SessionState::Lobby: return "Lobby";
    case SessionState::InGame: return "InGame";
    case SessionState::Ending: return "Ending";
    }
    return "?";
}

class GameSession
{
public:
    explicit GameSession(std::string tag = "client") : tag_(std::move(tag)) {}
    ~GameSession() { Close(""); }

    GameSession(const GameSession &) = delete;
    GameSession &operator=(const GameSession &) = delete;

    // 블로킹 connect 후 논블로킹으로 전환하고 로그인(첫 로비) 패킷을 보낸다.
    bool Connect(const char *ip, int port, const char *name, WEAPON_TYPE weapon)
    {
        Close("");
        ResetState();

        sock_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (sock_ == kInvalidSocket)
            return Fail("socket() failed");

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(static_cast<unsigned short>(port));
        if (inet_pton(AF_INET, ip, &addr.sin_addr) != 1)
            return Fail("invalid server ip");

        if (connect(sock_, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0)
            return Fail("connect() failed - is the server running?");

        int nodelay = 1;
        setsockopt(sock_, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char *>(&nodelay), sizeof(nodelay));
        if (!net::SetNonBlocking(sock_))
            return Fail("failed to set non-blocking mode");

        std::snprintf(name_, sizeof(name_), "%s", name);
        weapon_ = weapon;

        cs_lobby_packet login{};
        login.size = sizeof(login);
        login.type = CS_LOBBY_PACKET; // 서버는 첫 패킷의 type 을 보지 않음 (원래 클라이언트와 동일)
        std::memcpy(login.name, name_, sizeof(login.name));
        login.isReady = false;
        login.weaponType = weapon_;
        Queue(&login, sizeof(login));

        state_ = SessionState::WaitingLobby;
        Log("connected, login sent");
        return true;
    }

    void SetReady(bool ready, WEAPON_TYPE weapon)
    {
        if (state_ != SessionState::WaitingLobby && state_ != SessionState::Lobby)
            return;
        ready_ = ready;
        weapon_ = weapon;

        cs_lobby_packet p{};
        p.size = sizeof(p);
        p.type = CS_READY_PACKET;
        std::memcpy(p.name, name_, sizeof(p.name));
        p.isReady = ready;
        p.weaponType = weapon;
        Queue(&p, sizeof(p));
        Log(ready ? "ready" : "not ready");
    }

    // 게임 중 입력 1번. 서버는 받을 때마다 스냅샷 1개로 응답한다.
    void SendInput(const KeyInput &input, const Vector3 &look, const Vector3 &camera_look, bool shoot)
    {
        if (state_ != SessionState::InGame)
            return;

        cs_ingame_packet p{};
        p.size = sizeof(p);
        p.type = shoot ? CS_SHOOT_PACKET : CS_INGAME_PACKET;
        p.playerId = my_index_;
        p.input = input;
        p.lookDirection = look;
        p.cameraLook = camera_look;
        p.item.doSend = false;
        Queue(&p, sizeof(p));
        ++inputs_sent_;
    }

    // 테스트용: 바이트를 그대로 보낸다 (잘못된 크기나 값의 패킷으로 서버 검증을 확인할 때)
    void SendRaw(const void *data, int len)
    {
        if (sock_ != kInvalidSocket)
            Queue(data, len);
    }

    // 매 프레임 호출: 받을 수 있는 만큼 받고, 쌓인 송신 데이터를 보낸다.
    void Poll()
    {
        if (sock_ == kInvalidSocket)
            return;
        Receive();
        if (sock_ != kInvalidSocket)
            Flush();
    }

    void Close(const char *reason)
    {
        if (sock_ != kInvalidSocket)
        {
            net::CloseSocket(sock_);
            sock_ = kInvalidSocket;
            if (reason && *reason)
                Log(reason);
        }
        if (state_ != SessionState::Ending)
            state_ = SessionState::Disconnected;
    }

    // --- 조회용 ---
    const std::string &Tag() const { return tag_; }
    SessionState State() const { return state_; }
    bool Connected() const { return sock_ != kInvalidSocket; }
    bool Ready() const { return ready_; }
    WEAPON_TYPE Weapon() const { return weapon_; }
    int MyIndex() const { return my_index_; } // sc_ingame_packet::players[] 에서 내 인덱스 (-1: 아직 모름)
    bool HasLobby() const { return has_lobby_; }
    const sc_lobby_packet &Lobby() const { return lobby_; }
    bool HasSnapshot() const { return has_snapshot_; }
    const sc_ingame_packet &Snapshot() const { return snapshot_; }
    int PlayTime() const { return play_time_; }
    const std::string &LastError() const { return last_error_; }
    const std::deque<std::string> &Events() const { return events_; }

    long long BytesIn() const { return bytes_in_; }
    long long BytesOut() const { return bytes_out_; }
    long long PacketsIn() const { return packets_in_; }
    long long SnapshotsIn() const { return snapshots_in_; }
    long long InputsSent() const { return inputs_sent_; }

private:
    void ResetState()
    {
        ring_.Reset();
        out_.clear();
        state_ = SessionState::Disconnected;
        ready_ = false;
        my_index_ = -1;
        has_lobby_ = false;
        has_snapshot_ = false;
        play_time_ = 0;
        last_error_.clear();
        bytes_in_ = bytes_out_ = packets_in_ = snapshots_in_ = inputs_sent_ = 0;
    }

    void Queue(const void *data, int len)
    {
        const char *p = static_cast<const char *>(data);
        out_.append(p, p + len);
    }

    void Flush()
    {
        while (!out_.empty())
        {
#ifdef _WIN32
            const int flags = 0;
#else
            const int flags = MSG_NOSIGNAL; // 끊긴 소켓에 send 해도 SIGPIPE 로 죽지 않게
#endif
            int n = send(sock_, out_.data(), static_cast<int>(out_.size()), flags);
            if (n > 0)
            {
                bytes_out_ += n;
                out_.erase(0, static_cast<size_t>(n));
                continue;
            }
            if (n < 0 && net::WouldBlock())
                return; // 송신 버퍼가 차면 다음 프레임에 이어서 보낸다
            Fail("send() failed");
            return;
        }
    }

    void Receive()
    {
        for (;;)
        {
            char *bufs[2];
            int lens[2];
            if (ring_.GetWritableRegions(bufs, lens) == 0)
            {
                Fail("receive buffer full");
                return;
            }

            int n = recv(sock_, bufs[0], lens[0], 0);
            if (n > 0)
            {
                bytes_in_ += n;
                ring_.CommitWrite(n);

                bool bad = false;
                bool ok = ring_.DispatchPackets(MIN_PACKET_SIZE, MAX_SC_PACKET_SIZE,
                                                [&](unsigned char *packet) {
                                                    if (!bad)
                                                        bad = !Handle(packet);
                                                });
                if (!ok)
                {
                    Fail("invalid packet size from server");
                    return;
                }
                if (bad)
                    return; // Handle 안에서 이미 연결을 닫음
                continue;
            }
            if (n == 0)
            {
                Close("server closed the connection");
                return;
            }
            if (!net::WouldBlock())
                Fail("recv() failed");
            return;
        }
    }

    bool Handle(unsigned char *packet)
    {
        int size, type;
        std::memcpy(&size, packet, sizeof(int));
        std::memcpy(&type, packet + sizeof(int), sizeof(int));
        ++packets_in_;

        switch (type)
        {
        case SC_LOBBY_PACKET:
        case SC_LOBBY_TO_GAME_PACKET:
            if (size != static_cast<int>(sizeof(sc_lobby_packet)))
                return Fail("lobby packet with unexpected size");
            std::memcpy(&lobby_, packet, sizeof(lobby_));
            has_lobby_ = true;
            if (type == SC_LOBBY_TO_GAME_PACKET)
            {
                state_ = SessionState::InGame;
                Log("all players ready -> game start");
            }
            else if (state_ == SessionState::WaitingLobby)
            {
                state_ = SessionState::Lobby;
                Log("entered lobby");
            }
            return true;

        case SC_SET_ID_PACKET:
        case SC_INGAME_PACKET:
        case SC_GAME_TO_ENDING_PACKET:
        {
            if (size != static_cast<int>(sizeof(sc_ingame_packet)))
                return Fail("ingame packet with unexpected size");

            if (type == SC_SET_ID_PACKET)
            {
                // 서버는 playerId 외의 필드를 채우지 않으므로 스냅샷으로 쓰지 않는다.
                int id;
                std::memcpy(&id, packet + offsetof(sc_ingame_packet, playerId), sizeof(int));
                if (id < 0 || id >= MAX_NUM_PLAYER)
                    return Fail("SET_ID with out-of-range player id");
                my_index_ = id;
                state_ = SessionState::InGame;
                char msg[64];
                std::snprintf(msg, sizeof(msg), "assigned player index %d", id);
                Log(msg);
                return true;
            }

            std::memcpy(&snapshot_, packet, sizeof(snapshot_));
            has_snapshot_ = true;
            ++snapshots_in_;
            if (type == SC_GAME_TO_ENDING_PACKET && state_ != SessionState::Ending)
            {
                state_ = SessionState::Ending;
                play_time_ = snapshot_.playTime;
                char msg[64];
                std::snprintf(msg, sizeof(msg), "game ended, play time %d s", play_time_);
                Log(msg);
            }
            return true;
        }

        default:
        {
            char msg[64];
            std::snprintf(msg, sizeof(msg), "ignored unknown packet type %d (%d bytes)", type, size);
            Log(msg);
            return true;
        }
        }
    }

    bool Fail(const char *why)
    {
        last_error_ = why;
        Close(why);
        return false;
    }

    void Log(const char *msg)
    {
        std::string line = "[" + tag_ + "] " + msg;
        std::printf("%s\n", line.c_str());
        std::fflush(stdout);
        events_.push_back(line);
        while (events_.size() > 8)
            events_.pop_front();
    }

    std::string tag_;
    socket_t sock_ = kInvalidSocket;
    RecvRingBuffer<MAX_BUFFER * 4> ring_;
    std::string out_;

    SessionState state_ = SessionState::Disconnected;
    char name_[MAX_NUM_NAME] = {};
    bool ready_ = false;
    WEAPON_TYPE weapon_ = WeaponRifle;
    int my_index_ = -1;

    bool has_lobby_ = false;
    sc_lobby_packet lobby_{};
    bool has_snapshot_ = false;
    sc_ingame_packet snapshot_{};
    int play_time_ = 0;

    std::string last_error_;
    std::deque<std::string> events_;

    long long bytes_in_ = 0;
    long long bytes_out_ = 0;
    long long packets_in_ = 0;
    long long snapshots_in_ = 0;
    long long inputs_sent_ = 0;
};
