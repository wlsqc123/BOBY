#pragma once

// 테스트 클라이언트의 서버 연결 1개 (Windows / Linux 공용)
//
//  - 논블로킹 소켓. 매 프레임 Poll() 을 호출해 수신/송신을 처리한다.
//  - 수신은 서버와 같은 RecvRingBuffer 로 패킷 경계를 나눈다. (TCP 단편화 대응)
//  - 서버(LobbyMgr::process_packet)의 흐름을 따른다.
//      1) 접속 후 첫 cs_lobby_packet            -> 서버: 로비 등록, sc_lobby_packet 브로드캐스트
//      2) cs_lobby_packet(isReady)              -> 서버: sc_lobby_packet 응답
//         4명 모두 Ready                         -> SC_LOBBY_TO_GAME_PACKET, SC_GAME_START_PACKET
//      3) cs_ingame_packet (입력)                -> 응답 없음. 서버가 30Hz 로 SC_SNAPSHOT 을 보내고,
//                                                  바뀔 때만 SC_OBJECT / SC_SHOT / SC_ITEM 을 보낸다
//      4) 게임 종료                              -> SC_GAME_END_PACKET
//  - 게임 패킷은 Common/GameState.h 의 GameStateBuilder 가 전체 상태(GameState)로 합친다.

#include "ProtocolShim.h"
#include "../../Common/RecvRingBuffer.h"

#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <string>
#include <utility>
#include <vector>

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

// 정상 종료: 먼저 FIN 을 보낸다. 읽지 않은 데이터가 남은 채 바로 닫으면 운영체제가 RST 를 보내서,
// 서버는 "연결을 잃음"(재접속 대기)으로 본다. shutdown 으로 FIN 이 먼저 가면 서버는 "나감" 으로 처리한다
inline void ShutdownSend(socket_t s)
{
#ifdef _WIN32
    shutdown(s, SD_SEND);
#else
    shutdown(s, SHUT_WR);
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
    Reconnecting, // CS_RECONNECT 를 보냈고 결과(SC_RECONNECT_RESULT)와 SC_GAME_START 를 기다리는 중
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
    case SessionState::Reconnecting: return "Reconnecting";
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
    // send_login = false: 접속만 하고 로그인 패킷을 보내지 않는다 (서버의 로그인 시간 제한 테스트용)
    bool Connect(const char *ip, int port, const char *name, WEAPON_TYPE weapon, bool send_login = true)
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

        if (!send_login)
        {
            state_ = SessionState::WaitingLobby;
            Log("connected (no login)");
            return true;
        }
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

    // --- 재접속 ---
    // 로그인 때 서버가 준 토큰이 있으면 새 연결로 같은 자리에 돌아간다. 결과는 ReconnectResult() 로
    // (ReconnectOk 면 이어서 SC_GAME_START 가 와서 InGame 이 된다). 실패하면 SendLogin() 으로 평소처럼 로그인한다.
    bool Reconnect(const char *ip, int port)
    {
        if (session_token_ == 0)
            return false;
        const std::string name = name_;
        if (!Connect(ip, port, name.c_str(), weapon_, false))
            return false;
        cs_reconnect_packet p{};
        p.size = sizeof(p);
        p.type = CS_RECONNECT_PACKET;
        p.token = session_token_;
        Queue(&p, sizeof(p));
        reconnect_result_ = -1;
        state_ = SessionState::Reconnecting;
        Log("reconnecting with the session token");
        return true;
    }

    // 재접속이 실패한 연결에서 평소처럼 로그인 (로비부터)
    void SendLogin()
    {
        if (sock_ == kInvalidSocket)
            return;
        cs_lobby_packet login{};
        login.size = sizeof(login);
        login.type = CS_LOBBY_PACKET;
        std::memcpy(login.name, name_, sizeof(login.name));
        login.isReady = false;
        login.weaponType = weapon_;
        Queue(&login, sizeof(login));
        state_ = SessionState::WaitingLobby;
        Log("login sent");
    }

    // 테스트용: 정상 종료(FIN) 대신 연결을 끊어 버린다 (RST). 서버는 연결을 "잃은" 것으로 보고 자리를 지킨다
    void Abort()
    {
        if (sock_ != kInvalidSocket)
        {
            linger lg{};
            lg.l_onoff = 1;
            lg.l_linger = 0;
            setsockopt(sock_, SOL_SOCKET, SO_LINGER, reinterpret_cast<const char *>(&lg), sizeof(lg));
        }
        aborting_ = true;
        Close("connection aborted");
        aborting_ = false;
    }

    unsigned long long SessionToken() const { return session_token_; }
    int ReconnectGraceSeconds() const { return grace_seconds_; }
    int ReconnectResult() const { return reconnect_result_; } // -1: 아직 없음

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

    // 게임 중 입력 1번. 서버는 응답하지 않고, 상태는 서버 틱마다 스냅샷으로 온다.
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
        p.inputSeq = ++input_seq_;
        sent_at_[input_seq_ % kSeqWindow] = Clock::now();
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
            if (!aborting_)
                net::ShutdownSend(sock_); // FIN 먼저 (정상 종료로 보이게)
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
    int MyIndex() const { return my_index_; } // GameState::players[] 에서 내 인덱스 (-1: 아직 모름)
    bool HasLobby() const { return has_lobby_; }
    const sc_lobby_packet &Lobby() const { return lobby_; }
    bool HasSnapshot() const { return game_.HasSnapshot(); }
    const GameState &Snapshot() const { return game_.State(); }
    gamestate::GameStateBuilder &Game() { return game_; }
    int LastSnapshotBytes() const { return game_.LastSnapshotBytes(); }
    unsigned int ServerTick() const { return game_.State().tick; } // 마지막으로 받은 스냅샷의 서버 틱

    // 측정 (부하 테스트, HUD)
    //  - 입력 지연: 입력을 보낸 뒤 그 입력이 반영된 스냅샷(lastInputSeq)을 받기까지 (ms)
    //  - 스냅샷 간격: 스냅샷이 도착한 시각의 차이 (ms). 서버 틱이 밀리면 커진다
    // 꺼낸 쪽이 비운다 (쌓이기만 하지 않게 measure 를 켠 경우에만 모은다)
    bool measure = false;
    bool quiet = false; // 켜면 상태 변화 로그를 콘솔에 찍지 않는다 (부하 테스트: 봇 수백 개)
    std::vector<double> &LatencySamples() { return latency_samples_; }
    std::vector<double> &SnapshotGaps() { return snapshot_gaps_; }
    double LastLatencyMs() const { return last_latency_ms_; }
    long long PacketsOfType(int type) const { return type >= 0 && type < kTypeSlots ? by_type_[type] : 0; }

    // 패킷 테스터용: 보내거나 받은 패킷마다 불린다 (outgoing, 바이트, 길이)
    std::function<void(bool, const unsigned char *, int)> onPacket;
    int PlayTime() const { return play_time_; }
    const std::string &LastError() const { return last_error_; }
    const std::deque<std::string> &Events() const { return events_; }

    long long BytesIn() const { return bytes_in_; }
    long long BytesOut() const { return bytes_out_; }
    long long PacketsIn() const { return packets_in_; }
    long long SnapshotsIn() const { return game_.Snapshots(); }
    long long InputsSent() const { return inputs_sent_; }

private:
    void ResetState()
    {
        ring_.Reset();
        out_.clear();
        input_seq_ = acked_seq_ = 0;
        last_latency_ms_ = -1.0;
        has_last_snapshot_ = false;
        latency_samples_.clear();
        snapshot_gaps_.clear();
        state_ = SessionState::Disconnected;
        ready_ = false;
        my_index_ = -1;
        has_lobby_ = false;
        game_.Reset();
        play_time_ = 0;
        last_error_.clear();
        bytes_in_ = bytes_out_ = packets_in_ = inputs_sent_ = 0;
        for (auto &n : by_type_)
            n = 0;
    }

    void Queue(const void *data, int len)
    {
        if (onPacket)
            onPacket(true, static_cast<const unsigned char *>(data), len);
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
        if (type >= 0 && type < kTypeSlots)
            ++by_type_[type];
        if (onPacket)
            onPacket(false, packet, size);

        if (type == SC_LOBBY_PACKET || type == SC_LOBBY_TO_GAME_PACKET)
        {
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
        }

        if (type == SC_SESSION_PACKET)
        {
            if (size != static_cast<int>(sizeof(sc_session_packet)))
                return Fail("session packet with unexpected size");
            sc_session_packet p;
            std::memcpy(&p, packet, sizeof(p));
            session_token_ = p.token;
            grace_seconds_ = p.graceSeconds;
            return true;
        }
        if (type == SC_RECONNECT_RESULT_PACKET)
        {
            if (size != static_cast<int>(sizeof(sc_reconnect_result_packet)))
                return Fail("reconnect result with unexpected size");
            sc_reconnect_result_packet p;
            std::memcpy(&p, packet, sizeof(p));
            reconnect_result_ = p.result;
            char msg[80];
            if (p.result == ReconnectOk)
            {
                my_index_ = p.playerIndex;
                std::snprintf(msg, sizeof(msg), "reconnected, back in slot %d", p.playerIndex);
            }
            else
                std::snprintf(msg, sizeof(msg), "reconnect refused (%d)", p.result);
            Log(msg);
            return true;
        }

        if (gamestate::IsGamePacket(type))
        {
            if (!game_.Apply(packet, size))
                return Fail(game_.Error());
            if (type == SC_SNAPSHOT_PACKET)
                MeasureSnapshot();
            if (type == SC_GAME_START_PACKET)
            {
                my_index_ = game_.MyIndex();
                state_ = SessionState::InGame;
                char msg[64];
                std::snprintf(msg, sizeof(msg), "game start, my player index %d", my_index_);
                Log(msg);
            }
            else if (type == SC_GAME_END_PACKET && state_ != SessionState::Ending)
            {
                state_ = SessionState::Ending;
                play_time_ = game_.State().playTime;
                char msg[64];
                std::snprintf(msg, sizeof(msg), "game ended, play time %d s", play_time_);
                Log(msg);
            }
            return true;
        }

        char msg[64];
        std::snprintf(msg, sizeof(msg), "ignored unknown packet type %d (%d bytes)", type, size);
        Log(msg);
        return true;
    }

    using Clock = std::chrono::steady_clock;
    static constexpr unsigned int kSeqWindow = 256;

    void MeasureSnapshot()
    {
        const auto now = Clock::now();
        if (measure && has_last_snapshot_)
            snapshot_gaps_.push_back(std::chrono::duration<double, std::milli>(now - last_snapshot_at_).count());
        last_snapshot_at_ = now;
        has_last_snapshot_ = true;

        if (my_index_ < 0)
            return;
        const unsigned int seq = game_.State().lastInputSeq[my_index_];
        if (seq > acked_seq_ && seq <= input_seq_ && input_seq_ - seq < kSeqWindow)
        {
            last_latency_ms_ = std::chrono::duration<double, std::milli>(now - sent_at_[seq % kSeqWindow]).count();
            if (measure)
                latency_samples_.push_back(last_latency_ms_);
            acked_seq_ = seq;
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
        if (!quiet)
        {
            std::printf("%s\n", line.c_str());
            std::fflush(stdout);
        }
        events_.push_back(line);
        while (events_.size() > 8)
            events_.pop_front();
    }

    std::string tag_;
    unsigned long long session_token_ = 0; // ResetState 로 지우지 않는다 (다음 연결에서 재접속에 씀)
    int grace_seconds_ = 0;
    int reconnect_result_ = -1;
    bool aborting_ = false;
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
    gamestate::GameStateBuilder game_;
    unsigned int input_seq_ = 0, acked_seq_ = 0;
    Clock::time_point sent_at_[kSeqWindow];
    Clock::time_point last_snapshot_at_;
    bool has_last_snapshot_ = false;
    double last_latency_ms_ = -1.0;
    std::vector<double> latency_samples_, snapshot_gaps_;
    int play_time_ = 0;
    static constexpr int kTypeSlots = 32;
    long long by_type_[kTypeSlots] = {};

    std::string last_error_;
    std::deque<std::string> events_;

    long long bytes_in_ = 0;
    long long bytes_out_ = 0;
    long long packets_in_ = 0;
    long long inputs_sent_ = 0;
};
