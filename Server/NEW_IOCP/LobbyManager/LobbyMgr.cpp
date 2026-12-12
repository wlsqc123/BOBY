#include "LobbyMgr.h"
#include "iostream"
#include "MSWSock.h"
#include "WS2tcpip.h"
#include <algorithm>
#include <random>

LobbyMgr::LobbyMgr():
    retval(0), addrlen(0), buf{}, wsa(), sock(0), listen_sock(0), client_sock(0), serveraddr(), ip_addr{}, clientaddr(),
    CSpacket()
{
    // 플레이어 / 방 배열은 main 이 접속 상한(--max-users)을 정한 뒤 AllocateRooms 에서 초기화한다.
    // (이 생성자는 전역 객체라 다른 파일의 전역보다 먼저 실행될 수 있어 여기서 건드리지 않는다)
}

LobbyMgr::~LobbyMgr()
{
}

void LobbyMgr::AllocateRooms()
{
    arr_game.reset(new GameMgr[MAX_ROOM]);
    for (int i = 0; i < MAX_USERS; ++i)
    {
        arr_player[i].ready = false;
        arr_player[i].m_state = PLST_FREE;
    }
}

namespace
{
// 다른 스레드(DB 스레드, 틱 스레드)가 워커 스레드에게 넘기는 일. IOCP 큐에 넣어 워커가 OP_DB 로 꺼내 실행한다.
struct DbCompletion : EX_OVER
{
    std::function<void()> fn;
};

void PostToWorker(HANDLE iocp, std::function<void()> fn)
{
    auto *c = new DbCompletion;
    memset(&c->m_over, 0, sizeof(c->m_over));
    c->m_op = OP_DB;
    c->fn = std::move(fn);
    if (!PostQueuedCompletionStatus(iocp, 0, 0, &c->m_over))
        delete c; // 큐에 못 넣으면 버린다 (서버 종료 중)
}
} // namespace

void LobbyMgr::run_on_worker(std::function<void()> fn)
{
    PostToWorker(iocp_, std::move(fn));
}

void LobbyMgr::request_disconnect(int p_id, unsigned int serial, const char *reason, bool connection_lost)
{
    // 예전에는 다른 스레드에서 소켓을 shutdown 하고, 걸려 있던 수신이 실패로 끝나면 워커가 정리하기를 기다렸다.
    // shutdown 만으로는 그 수신이 끝난다는 보장이 없어서 연결이 반쯤 닫힌 채 남을 수 있었다 (CI 에서 로그인 시간 제한이
    // 동작했는데도 클라이언트 쪽 연결이 닫히지 않음). 이제 워커에게 직접 맡긴다: 워커가 disconnect 해서 소켓을 닫는다.
    std::string why = reason;
    run_on_worker([this, p_id, serial, why, connection_lost] {
        if (arr_player[p_id].connSerial != serial)
            return; // 이미 끊기고 다른 접속자가 받은 슬롯
        LOG_WARN("player %d: %s, disconnect", p_id, why.c_str());
        disconnect(p_id, connection_lost);
    });
}

void LobbyMgr::StartDB(std::unique_ptr<db::IDatabase> database, HANDLE iocp)
{
    iocp_ = iocp;
    db.Start(std::move(database), [iocp](std::function<void()> fn) { PostToWorker(iocp, std::move(fn)); });
    if (db.Connected())
        LOG_INFO("[db] %s connected", db.Kind());
    else
        LOG_ERROR("[db] %s NOT connected: %s", db.Kind(), db.LastError().c_str());
}

void LobbyMgr::check_login_timeouts()
{
    // 0번 틱 스레드. 접속만 하고 로그인하지 않는 연결(슬롯만 차지하는 공격 등)을 정리한다.
    // 정리(disconnect)는 워커 스레드가 한다 (request_disconnect 로 넘김).
    static auto last = chrono::steady_clock::now();
    const auto now = chrono::steady_clock::now();
    if (now - last < chrono::seconds(1))
        return;
    last = now;
    const long long now_ms = chrono::duration_cast<chrono::milliseconds>(now.time_since_epoch()).count();
    for (int i = 0; i < MAX_USERS; ++i)
    {
        Player &pl = arr_player[i];
        lock_guard<mutex> gl{pl.m_slock};
        // 재접속을 기다리던 자리: 시간이 지났으면 워커가 게임에서 뺀다
        if (pl.m_state == PLST_AWAY)
        {
            if (now >= pl.awayUntil)
                run_on_worker([this, i] { expire_away(i); });
            continue;
        }
        // 게임 중 아무것도 받지 못함 (케이블이 빠진 것처럼 FIN / RST 없이 사라진 연결): 연결을 잃은 것으로
        if (idleTimeoutSec > 0 && pl.m_state == PLST_INGAME && pl.r_id >= 0 && !arr_game[pl.r_id].isEnding &&
            now_ms - pl.lastRecvMs.load() > idleTimeoutSec * 1000LL)
        {
            pl.lastRecvMs = now_ms; // 한 번만 요청
            ++g_stats.idleDrops;
            char why[64];
            std::snprintf(why, sizeof(why), "nothing received for %d s in game", idleTimeoutSec);
            request_disconnect(i, pl.connSerial, why, true);
            continue;
        }
        if (loginTimeoutSec <= 0)
            continue;
        if (pl.m_state != PLST_CONNECTED || pl.loginTimedOut || now - pl.connectedAt < chrono::seconds(loginTimeoutSec))
            continue;
        pl.loginTimedOut = true;
        ++g_stats.loginTimeouts;
        char why[64];
        std::snprintf(why, sizeof(why), "no login within %d s", loginTimeoutSec);
        request_disconnect(i, pl.connSerial, why);
    }
}

void LobbyMgr::on_player_loaded(int p_id, unsigned int serial, bool ok, const db::PlayerRecord &record)
{
    // 워커 스레드. 그 사이에 접속이 끊겨 슬롯을 다른 접속자가 받았으면 버린다.
    Player &pl = arr_player[p_id];
    if (pl.connSerial != serial || pl.m_state == PLST_FREE || pl.m_state == PLST_CLOSING)
        return;
    if (!ok)
    {
        LOG_WARN("[db] could not load %s: %s", pl.name, db.LastError().c_str());
        return;
    }
    pl.dbLoaded = true;
    pl.dbPlayCount = record.playCount;
    pl.dbClears = record.clears;
    pl.dbBestClear = record.bestClearSeconds;
    if (!quietDisconnects)
        LOG_INFO("[db] %s%s: %d games, %d clears, best %d s", pl.name, record.created ? " (new)" : "",
                 record.playCount, record.clears, record.bestClearSeconds);
    if (pl.m_state == PLST_INLOBBY && pl.r_id >= 0)
        broadcast_lobby(pl.r_id); // 로비 목록에 기록을 채워 다시 보낸다
}

void LobbyMgr::g_worker(HANDLE h_iocp, SOCKET l_socket)
{
    LOG_INFO("IOCP worker thread running");
    using LobbyLock = std::lock_guard<std::recursive_mutex>;

    while (!workerExit_)
    {
        if (draining_)
        {
            LobbyLock lobby(lobbyMutex_);
            CheckDrain();
        }
        if (workerExit_)
            break;
        DWORD num_bytes = 0;
        ULONG_PTR ikey = 0;
        WSAOVERLAPPED *over = nullptr;

        // 종료 중에는 0.1초마다 깨어나 클라이언트가 다 닫았는지 본다
        BOOL ret = GetQueuedCompletionStatus(h_iocp, &num_bytes, &ikey, &over, draining_ ? 100 : INFINITE);
        ++g_stats.completions;
        if (over == nullptr)
        {
            // 완료된 작업 없이 실패 (IOCP 자체 오류, 또는 종료 중 대기 시간 초과)
            if (!draining_)
                display_error("GQCS : ", WSAGetLastError());
            continue;
        }

        // 완료 키가 아니라 작업 종류로 구분한다. 리슨 소켓의 키(SERVERID = 0)와 0번 플레이어 슬롯이
        // 같은 키를 써서, 예전에는 0번 플레이어의 오류와 접속 종료가 무시됐다.
        const int key = static_cast<int>(ikey);
        auto ex_over = reinterpret_cast<EX_OVER *>(over);
        const auto busy_start = chrono::steady_clock::now();
        struct BusyMeter // 이 통지를 처리한 시간 (워커 사용률)
        {
            chrono::steady_clock::time_point start;
            ~BusyMeter()
            {
                g_stats.workerBusyUs +=
                    chrono::duration_cast<chrono::microseconds>(chrono::steady_clock::now() - start).count();
            }
        } busy_meter{busy_start};

        switch (ex_over->m_op)
        {
        case OP_DB:
        {
            // DB 결과 콜백 (로그인 기록 등). 로비 / 플레이어 상태는 워커 스레드에서만 고친다.
            // DB 결과와 다른 스레드가 넘긴 일(run_on_worker)은 로비 / 접속 상태를 고치므로 로비 락 안에서
            auto *done = static_cast<DbCompletion *>(ex_over);
            {
                LobbyLock lobby(lobbyMutex_);
                done->fn();
            }
            delete done;
            break;
        }
        case OP_RECV:
        {
            Player &pl = arr_player[key];
            // 이 수신을 처리하는 동안 m_recvPending 은 true 그대로 둔다: 다른 워커가 이 연결을 끊어도(송신 실패 등)
            // 슬롯은 CLOSING 에 머물고, 처리를 마친 이 워커가 다시 받지 않고 정리를 끝낸다 (do_recv).
            // 그래서 처리 중에 슬롯이 FREE 가 되어 새 접속자에게 넘어가는 일이 없다.
            auto finish_closed = [&](bool connection_lost) {
                LobbyLock lobby(lobbyMutex_);
                {
                    lock_guard<mutex> gl{pl.m_slock};
                    pl.m_recvPending = false;
                }
                disconnect(key, connection_lost);
            };

            // 0 바이트: 상대가 연결을 정상 종료. 실패: 연결 끊김. CLOSING: 닫는 중이던 연결의 마지막 통지
            if (FALSE == ret || 0 == num_bytes || pl.m_state == PLST_CLOSING || pl.m_state == PLST_FREE)
            {
                // 수신 실패(리셋 등)는 연결을 잃은 것, 0 바이트는 상대가 정상 종료한 것
                finish_closed(FALSE == ret);
                break;
            }
            pl.lastRecvMs = chrono::duration_cast<chrono::milliseconds>(chrono::steady_clock::now().time_since_epoch()).count();

            auto &ring = pl.m_recv_ring;
            ring.CommitWrite(num_bytes); // WSARecv 가 링 버퍼에 직접 쓴 만큼 write 위치 이동
            g_stats.bytesIn += num_bytes;

            // 완전한 패킷만 꺼내 처리한다. 불완전한 패킷은 링 버퍼에 그대로 남는다(복사 없음).
            // size 가 [size+type, MAX_BUFFER] 를 벗어나면 비정상 패킷이다.
            // 초당 패킷 제한 (토큰 버킷): 1초에 maxPacketsPerSec 개씩 채워지고, 1초치까지 쌓인다.
            // 다 쓰면 패킷 도배로 보고 끊는다 (정상 클라이언트는 입력 60Hz 정도)
            bool flooded = false;
            const auto now = chrono::steady_clock::now();
            if (maxPacketsPerSec > 0)
            {
                const double elapsed = chrono::duration<double>(now - pl.tokenTime).count();
                pl.packetTokens = (std::min)(static_cast<double>(maxPacketsPerSec),
                                             pl.packetTokens + elapsed * maxPacketsPerSec);
                pl.tokenTime = now;
            }
            bool valid = ring.DispatchPackets(MIN_PACKET_SIZE, MAX_BUFFER,
                                              [&](unsigned char *packet) {
                                                  ++g_stats.packetsIn;
                                                  if (flooded || pl.m_state == PLST_CLOSING || pl.m_state == PLST_FREE)
                                                      return;
                                                  if (maxPacketsPerSec > 0)
                                                  {
                                                      if (pl.packetTokens < 1.0)
                                                      {
                                                          flooded = true;
                                                          return;
                                                      }
                                                      pl.packetTokens -= 1.0;
                                                  }
                                                  process_packet(key, packet);
                                              });
            if (!valid)
            {
                LOG_WARN("player %d: invalid packet size, disconnect", key);
                finish_closed(false);
                break;
            }
            if (flooded)
            {
                ++g_stats.floodKicks;
                LOG_WARN("player %d (%s): more than %d packets/s, disconnect (flood)", key, pl.name,
                         maxPacketsPerSec);
                finish_closed(false);
                break;
            }

            // 다시 받는다. 처리 중에 다른 워커가 끊었으면 do_recv 가 받지 않고 정리를 끝낸다
            do_recv(key);
            break;
        }
        case OP_SEND:
        {
            // 송신 실패 통지는 그 송신의 소켓이 지금 이 슬롯의 소켓일 때만 처리한다.
            // (이미 끊겨서 새 접속자가 받은 슬롯이면 무시)
            --g_stats.sendsPending;
            if (FALSE == ret)
                ++g_stats.sendFailures;
            if (FALSE == ret && arr_player[key].m_socket == ex_over->m_csocket)
            {
                LobbyLock lobby(lobbyMutex_);
                disconnect(key, true);
            }
            ReleaseSendOver(ex_over);
            break;
        }
        case OP_ACCEPT:
        {
            LobbyLock lobby(lobbyMutex_); // 빈 슬롯 찾기, IP 별 접속 수
            if (FALSE == ret)
            {
                display_error("AcceptEx : ", WSAGetLastError());
                closesocket(ex_over->m_csocket);
            }
            else
            {
                ++g_stats.accepts;
                // AcceptEx 로 받은 소켓은 이걸 해 줘야 보통 소켓처럼 shutdown / getpeername 이 된다.
                // (예전에는 빠져 있어서 정상 종료의 shutdown(SD_SEND) 이 WSAENOTCONN 으로 실패했고, FIN 이 가지 않았다)
                setsockopt(ex_over->m_csocket, SOL_SOCKET, SO_UPDATE_ACCEPT_CONTEXT,
                           reinterpret_cast<const char *>(&l_socket), sizeof(l_socket));
                // 접속한 쪽의 IP (AcceptEx 가 버퍼에 주소를 남긴다). IP 하나의 동시 접속 수를 제한한다.
                sockaddr *local = nullptr, *remote = nullptr;
                int local_len = 0, remote_len = 0;
                GetAcceptExSockaddrs(ex_over->m_packetbuf, 0, 32, 32, &local, &local_len, &remote, &remote_len);
                const unsigned long ip =
                    remote && remote->sa_family == AF_INET ? reinterpret_cast<sockaddr_in *>(remote)->sin_addr.s_addr : 0;
                int c_id = -1;
                if (maxConnPerIp > 0 && ipConnections_[ip] >= maxConnPerIp)
                {
                    ++g_stats.ipRejected;
                    char text[INET_ADDRSTRLEN] = "?";
                    if (remote && remote->sa_family == AF_INET)
                        inet_ntop(AF_INET, &reinterpret_cast<sockaddr_in *>(remote)->sin_addr, text, sizeof(text));
                    LOG_WARN("connection from %s refused: already %d connections from this IP", text, maxConnPerIp);
                    closesocket(ex_over->m_csocket);
                }
                else
                    c_id = get_new_player_id(ex_over->m_csocket);
                if (-1 != c_id)
                {
                    ++ipConnections_[ip];
                    arr_player[c_id].peerIp = ip;
                    CreateIoCompletionPort(reinterpret_cast<HANDLE>(arr_player[c_id].m_socket), h_iocp, c_id, 0);
                    arr_player[c_id].skipIocpOnSuccess =
                        skipCompletionOnSuccess &&
                        SetFileCompletionNotificationModes(reinterpret_cast<HANDLE>(arr_player[c_id].m_socket),
                                                           FILE_SKIP_COMPLETION_PORT_ON_SUCCESS |
                                                               FILE_SKIP_SET_EVENT_ON_HANDLE) != FALSE;
                    do_recv(c_id);
                }
                else
                {
                    // 빈 슬롯이 없으면 accept 된 소켓을 바로 닫는다.
                    ++g_stats.rejectedFull;
                    closesocket(ex_over->m_csocket);
                }
            }

            // 다음 접속을 기다린다 (종료 중이면 리슨 소켓이 닫혔으므로 걸지 않는다)
            if (shuttingDown_.load())
                break;
            memset(&ex_over->m_over, 0, sizeof(ex_over->m_over));
            SOCKET c_socket = WSASocket(AF_INET, SOCK_STREAM, 0, nullptr, 0, WSA_FLAG_OVERLAPPED);
            ex_over->m_csocket = c_socket;
            AcceptEx(l_socket, c_socket, ex_over->m_packetbuf, 0, 32, 32, nullptr, &ex_over->m_over);
            break;
        }
        }
    }
}

void LobbyMgr::Initialize()
{
}

void LobbyMgr::acceptClient()
{
}

void LobbyMgr::disconnect(int p_id, bool connection_lost)
{
    // 워커 스레드에서만 부른다.
    //  1) 처음 부르면: 소켓을 닫고 CLOSING. 걸려 있던 수신은 실패로 끝나며 다시 여기로 온다.
    //  2) 걸려 있는 수신이 없으면 (또는 그 마지막 통지가 오면): FREE 로 돌려 새 접속자가 쓸 수 있게 한다.
    //     게임 중에 연결을 잃었으면 FREE 대신 AWAY: 자리와 캐릭터를 지키고 재접속을 기다린다 (expire_away 가 정리).
    Player &pl = arr_player[p_id];
    PL_STATE previous;
    bool now_free = false;
    {
        lock_guard<mutex> gl{pl.m_slock};
        previous = pl.m_state;
        if (previous == PLST_FREE || previous == PLST_AWAY)
            return;
        if (previous != PLST_CLOSING)
        {
            closesocket(pl.m_socket);
            pl.keepForReconnect = connection_lost && previous == PLST_INGAME && reconnectGraceSec > 0 &&
                                  pl.r_id >= 0 && !arr_game[pl.r_id].isEnding;
            if (pl.keepForReconnect)
                pl.awayUntil = chrono::steady_clock::now() + chrono::seconds(reconnectGraceSec);
            pl.m_state = PLST_CLOSING;
        }
        if (!pl.m_recvPending)
        {
            pl.m_state = pl.keepForReconnect ? PLST_AWAY : PLST_FREE;
            now_free = !pl.keepForReconnect;
        }
    }
    if (previous != PLST_CLOSING)
    {
        ++g_stats.disconnects;
        auto it = ipConnections_.find(pl.peerIp);
        if (it != ipConnections_.end() && --it->second <= 0)
            ipConnections_.erase(it);
        if (pl.keepForReconnect)
        {
            ++g_stats.connectionsKept;
            if (!quietDisconnects)
                LOG_INFO("player %d lost the connection in room %d, keeping the slot for %d s", p_id, pl.r_id,
                         reconnectGraceSec);
        }
        else
        {
            if (!quietDisconnects)
                LOG_INFO("player %d disconnected", p_id);
            // 처음 끊길 때 한 번만: 로비 / 게임에서 뺀다
            if (previous == PLST_INLOBBY || previous == PLST_INGAME)
                leave_room(p_id, previous);
        }
    }
    if (now_free)
        forget_session(p_id);
}

void LobbyMgr::forget_session(int p_id)
{
    Player &pl = arr_player[p_id];
    if (pl.sessionToken != 0)
    {
        auto it = sessions_.find(pl.sessionToken);
        if (it != sessions_.end() && it->second == p_id)
            sessions_.erase(it);
        pl.sessionToken = 0;
    }
    pl.keepForReconnect = false;
}

unsigned long long LobbyMgr::NewSessionToken()
{
    // 추측할 수 없게 운영체제 난수로 (MSVC 의 random_device 는 BCryptGenRandom). 0 은 "없음" 이라 쓰지 않는다
    static std::random_device rd;
    for (;;)
    {
        const unsigned long long t = (static_cast<unsigned long long>(rd()) << 32) ^ rd();
        if (t != 0 && sessions_.find(t) == sessions_.end())
            return t;
    }
}

void LobbyMgr::expire_away(int p_id)
{
    // 워커 스레드. 시간 안에 돌아오지 않았다: 이제 게임에서 뺀다 (나간 것과 같은 처리)
    Player &pl = arr_player[p_id];
    {
        lock_guard<mutex> gl{pl.m_slock};
        if (pl.m_state != PLST_AWAY || chrono::steady_clock::now() < pl.awayUntil)
            return;
    }
    ++g_stats.awayExpired;
    if (!quietDisconnects)
        LOG_INFO("player %d did not come back within %d s, leaving the game", p_id, reconnectGraceSec);
    leave_room(p_id, PLST_INGAME);
    {
        lock_guard<mutex> gl{pl.m_slock};
        pl.m_state = PLST_FREE;
    }
    forget_session(p_id);
}

void LobbyMgr::handle_reconnect(int p_id, unsigned long long token)
{
    // 워커 스레드. p_id: 새 연결 (CONNECTED). 토큰의 주인이 AWAY 면 그 자리와 캐릭터를 새 연결로 옮긴다.
    auto reply = [this, p_id](int result, int index) {
        sc_reconnect_result_packet r{};
        r.size = sizeof(r);
        r.type = SC_RECONNECT_RESULT_PACKET;
        r.result = result;
        r.playerIndex = index;
        do_send(p_id, &r);
        if (result == ReconnectOk)
            ++g_stats.reconnects;
        else
            ++g_stats.reconnectFailed;
    };
    auto it = token != 0 ? sessions_.find(token) : sessions_.end();
    if (it == sessions_.end() || it->second == p_id)
        return reply(ReconnectUnknown, -1);
    const int old_id = it->second;
    Player &old = arr_player[old_id];
    const PL_STATE old_state = old.m_state;
    if (old_state == PLST_CLOSING && old.keepForReconnect)
        return reply(ReconnectRetry, -1); // 이전 연결의 마지막 수신 통지를 아직 기다리는 중
    if (old_state != PLST_AWAY)
        return reply(ReconnectUnknown, -1); // 아직 연결되어 있거나 이미 나간 세션
    const int r_id = old.r_id;
    if (r_id < 0 || r_id >= MAX_ROOM || arr_game[r_id].isEnding)
    {
        old.awayUntil = chrono::steady_clock::now();
        expire_away(old_id);
        return reply(ReconnectGameOver, -1);
    }

    Player &pl = arr_player[p_id];
    const int slot = arr_game[r_id].RebindPlayer(old_id, p_id, [&] {
        // 캐릭터 상태를 새 슬롯으로 (연결 단위 값은 새 연결 것을 그대로 둔다)
        std::memcpy(pl.name, old.name, sizeof(pl.name));
        pl.r_id = old.r_id;
        pl.ready = old.ready;
        pl.id = p_id;
        pl.status = old.status;
        pl.pl_items = old.pl_items;
        pl.currentItem = old.currentItem;
        pl.activeItem = old.activeItem;
        pl.wp_type = old.wp_type;
        pl.InitPos = old.InitPos;
        pl.CurPos = old.CurPos;
        pl.PrevPos = old.PrevPos;
        pl.pl_look = old.pl_look;
        pl.cam_look = old.cam_look;
        pl.state = old.state;
        for (int i = 0; i < 5; ++i)
            pl.bullet[i] = old.bullet[i];
        pl.reloadEnable = old.reloadEnable;
        pl.timeDead = old.timeDead;
        pl.timeReload = old.timeReload;
        pl.lastMoveTime = GameClock::now(); // 끊겨 있던 시간만큼 중력 / 용암이 한 번에 적용되지 않게
        pl.fallSpeed = 0.f;
        pl.lavaDamage = old.lavaDamage;
        pl.shotBudget = old.shotBudget;
        pl.lastInputSeq = 0; // 새 연결의 입력 번호는 1부터
        pl.dbLoaded = old.dbLoaded;
        pl.dbPlayCount = old.dbPlayCount;
        pl.dbClears = old.dbClears;
        pl.dbBestClear = old.dbBestClear;
        pl.OOBB = old.OOBB;
    });
    if (slot < 0)
    {
        old.awayUntil = chrono::steady_clock::now();
        expire_away(old_id);
        return reply(ReconnectGameOver, -1);
    }
    for (auto &info : arr_lobby[r_id].pl)
        if (info.id == old_id)
            info.id = p_id;
    {
        lock_guard<mutex> gl{pl.m_slock};
        pl.m_state = PLST_INGAME;
    }
    {
        lock_guard<mutex> gl{old.m_slock};
        old.m_state = PLST_FREE;
        old.r_id = -1;
    }
    old.sessionToken = 0;
    old.keepForReconnect = false;
    pl.sessionToken = token;
    it->second = p_id;
    if (!quietDisconnects)
        LOG_INFO("player %d came back as player %d (room %d, slot %d)", old_id, p_id, r_id, slot);
    reply(ReconnectOk, slot); // SC_GAME_START(지금 상태)는 틱 스레드가 이어서 보낸다 (순서가 바뀌어도 클라이언트가 처리)
}

void LobbyMgr::display_error(const char *msg, int err_no)
{
    // 예전에는 WCHAR 버퍼를 MultiByte 용 FormatMessage 에 넘겨서 오류 문구가 깨져 나왔다 ("WSASend : " 뒤가 비어 있음)
    char *text = nullptr;
    FormatMessageA(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                   nullptr, err_no, MAKELANGID(LANG_ENGLISH, SUBLANG_ENGLISH_US), reinterpret_cast<LPSTR>(&text), 0,
                   nullptr);
    std::string reason = text ? text : "";
    while (!reason.empty() && (reason.back() == '\n' || reason.back() == '\r' || reason.back() == ' '))
        reason.pop_back();
    LOG_WARN("%s error %d: %s", msg, err_no, reason.c_str());
    if (text)
        LocalFree(text);
}

void LobbyMgr::do_recv(int key)
{
    // 수신을 하나 건다. 플레이어 락 안에서 상태를 보고 걸어서, 그사이 다른 워커가 끊었으면(CLOSING) 걸지 않고
    // 정리를 끝낸다 (m_recvPending 을 내리고 disconnect 가 FREE / AWAY 로).
    Player &pl = arr_player[key];
    std::unique_lock<mutex> gl{pl.m_slock};
    auto give_up = [&](bool log_full) {
        pl.m_recvPending = false;
        gl.unlock();
        if (log_full)
            LOG_WARN("player %d: receive buffer full, disconnect", key);
        std::lock_guard<std::recursive_mutex> lobby(lobbyMutex_);
        disconnect(key);
    };
    const PL_STATE st = pl.m_state;
    if (st == PLST_CLOSING || st == PLST_FREE || st == PLST_AWAY)
        return give_up(false);

    // 링 버퍼의 빈 공간을 받는다. write 위치가 버퍼 끝 근처면 [write~끝], [0~read] 두 구간이 된다.
    char *bufs[2];
    int lens[2];
    int buf_count = arr_player[key].m_recv_ring.GetWritableRegions(bufs, lens);
    if (0 == buf_count)
        return give_up(true); // 패킷 최대 크기가 버퍼 크기 이하라서 정상이라면 일어나지 않는다
    for (int i = 0; i < buf_count; ++i)
    {
        arr_player[key].m_recv_over.m_wsabuf[i].buf = bufs[i];
        arr_player[key].m_recv_over.m_wsabuf[i].len = lens[i];
    }

    memset(&arr_player[key].m_recv_over.m_over, 0, sizeof(arr_player[key].m_recv_over.m_over));
    DWORD r_flag = 0;
    arr_player[key].m_recvPending = true;
    int ret = WSARecv(arr_player[key].m_socket, arr_player[key].m_recv_over.m_wsabuf, buf_count,
                      nullptr, &r_flag, &arr_player[key].m_recv_over.m_over, nullptr);
    if (0 == ret && arr_player[key].skipIocpOnSuccess)
    {
        // 바로 받았고 통지가 오지 않는 소켓: 받은 양을 읽어 같은 처리 경로(OP_RECV)로 직접 넣는다.
        // (수신은 송신보다 드물어서 통지를 아끼기보다 처리 경로를 하나로 둔다)
        DWORD bytes = 0, flags = 0;
        WSAGetOverlappedResult(arr_player[key].m_socket, &arr_player[key].m_recv_over.m_over, &bytes, FALSE, &flags);
        PostQueuedCompletionStatus(iocp_, bytes, static_cast<ULONG_PTR>(key), &arr_player[key].m_recv_over.m_over);
        return;
    }
    if (0 != ret)
    {
        int err_no = WSAGetLastError();
        if (WSA_IO_PENDING != err_no)
        {
            // 바로 실패하면 완료 통지가 오지 않는다
            display_error("WSARecv : ", err_no);
            give_up(false);
        }
    }
}

namespace
{
// do_send 안의 WSASend 호출 시간 (틱 스레드가 자기 것만 읽는다. 워커 스레드의 값은 쓰이지 않는다)
thread_local double t_wsaSendMs = 0;
} // namespace

void LobbyMgr::StartSenders()
{
    if (sendThreads <= 0)
        return;
    sendQueues_.reset(new SendQueue[sendThreads]);
    for (int i = 0; i < sendThreads; ++i)
        senders_.emplace_back([this, i] { SendLoop(i); });
}

void LobbyMgr::RequestShutdown(const char *why)
{
    if (shuttingDown_.exchange(true))
        return;
    LOG_INFO("[shutdown] requested (%s): saving games and closing connections", why);
    run_on_worker([this] { BeginShutdown(); });
}

void LobbyMgr::BeginShutdown()
{
    // 워커 스레드. 접속 상태는 여기서만 고치므로 다른 스레드와 겹치지 않는다.
    if (listenSocket_ != INVALID_SOCKET)
    {
        closesocket(listenSocket_); // 새 접속을 받지 않는다 (걸어 둔 AcceptEx 는 실패로 끝남)
        listenSocket_ = INVALID_SOCKET;
    }
    int closed = 0;
    for (int i = 0; i < MAX_USERS; ++i)
    {
        Player &pl = arr_player[i];
        PL_STATE st;
        {
            lock_guard<mutex> gl{pl.m_slock};
            st = pl.m_state;
            if ((st == PLST_CONNECTED || st == PLST_INLOBBY || st == PLST_INGAME) &&
                ::shutdown(pl.m_socket, SD_SEND) == SOCKET_ERROR) // 클라이언트에게 FIN (정상 종료로 보이게)
                LOG_WARN("[shutdown] player %d: shutdown(send) failed, WSA error %d", i, WSAGetLastError());
        }
        if (st == PLST_AWAY)
        {
            // 재접속을 기다리던 자리: 지금 나간 것으로 처리 (결과 저장)
            pl.awayUntil = GameClock::time_point{};
            expire_away(i);
            ++savedOnShutdown;
        }
        else if (st == PLST_CONNECTED || st == PLST_INLOBBY || st == PLST_INGAME)
        {
            // 소켓은 아직 닫지 않는다: 클라이언트가 FIN 을 받고 닫으면 수신이 0 바이트로 끝나고, 그때 평소처럼
            // disconnect -> leave_room 이 게임 결과를 DB 큐에 넣는다. 오래 걸리면 CheckDrain 이 직접 닫는다.
            savedOnShutdown += st == PLST_INGAME ? 1 : 0;
            ++closed;
        }
    }
    LOG_INFO("[shutdown] sent FIN to %d connections (%d in a game), waiting up to 3 s for them to close", closed,
             savedOnShutdown);
    draining_ = true;
    drainDeadline_ = GameClock::now() + chrono::seconds(3);
    CheckDrain();
}

void LobbyMgr::CheckDrain()
{
    // 워커 스레드. 남은 연결이 없거나 시간이 다 되면 남은 것을 닫고 워커를 끝낸다
    const auto now = GameClock::now();
    if (now - lastDrainCheck_ < chrono::milliseconds(100) && now < drainDeadline_)
        return;
    lastDrainCheck_ = now;
    int open = 0;
    for (int i = 0; i < MAX_USERS; ++i)
    {
        const PL_STATE st = arr_player[i].m_state;
        open += (st == PLST_CONNECTED || st == PLST_INLOBBY || st == PLST_INGAME || st == PLST_CLOSING) ? 1 : 0;
    }
    if (open > 0 && now < drainDeadline_)
        return;
    int forced = 0;
    for (int i = 0; i < MAX_USERS; ++i)
    {
        const PL_STATE st = arr_player[i].m_state;
        if (st == PLST_CONNECTED || st == PLST_INLOBBY || st == PLST_INGAME)
        {
            disconnect(i, false); // 게임 중이면 결과를 DB 큐에 넣는다
            ++forced;
        }
    }
    LOG_INFO("[shutdown] connections closed: %d forced after the wait", forced);
    workerExit_ = true;
    for (int i = 0; i < workerThreads; ++i)
        run_on_worker([] {}); // GQCS 에서 기다리는 다른 워커를 깨워 끝나게 한다
}

void LobbyMgr::StopThreads()
{
    stopTicks_ = true;
    stopSenders_ = true;
    for (int i = 0; i < sendThreads; ++i)
    {
        std::lock_guard<std::mutex> lg(sendQueues_[i].m);
        sendQueues_[i].cv.notify_all();
    }
    for (auto &t : senders_)
        if (t.joinable())
            t.join();
}

void LobbyMgr::SendLoop(int index)
{
    SendQueue &q = sendQueues_[index];
    std::vector<SendJob> batch;
    while (true)
    {
        {
            std::unique_lock<std::mutex> lk(q.m);
            q.cv.wait(lk, [this, &q] { return !q.jobs.empty() || stopSenders_.load(); });
            if (q.jobs.empty() && stopSenders_.load())
                return;
            batch.swap(q.jobs);
        }
        const auto start = chrono::steady_clock::now();
        double max_delay = 0;
        for (SendJob &job : batch)
        {
            max_delay = (std::max)(max_delay, chrono::duration<double, std::milli>(start - job.queuedAt).count());
            do_send(job.playerId, job.bytes.data(), job.serial, static_cast<int>(job.bytes.size()));
        }
        g_stats.RecordSendBatch(chrono::duration<double, std::milli>(chrono::steady_clock::now() - start).count(),
                                max_delay, static_cast<int>(batch.size()));
        batch.clear();
    }
}

EX_OVER *LobbyMgr::AcquireSendOver()
{
    if (sendPool)
    {
        std::lock_guard<std::mutex> lg(sendPoolLock_);
        if (!sendPool_.empty())
        {
            EX_OVER *o = sendPool_.back();
            sendPool_.pop_back();
            g_stats.sendPoolFree = static_cast<long long>(sendPool_.size());
            return o;
        }
    }
    return new EX_OVER;
}

void LobbyMgr::ReleaseSendOver(EX_OVER *over)
{
    if (sendPool)
    {
        std::lock_guard<std::mutex> lg(sendPoolLock_);
        if (sendPool_.size() < 65536) // 순간적으로 많이 쌓였던 만큼만 보관 (최대 약 270 MB 가 되지 않게)
        {
            sendPool_.push_back(over);
            g_stats.sendPoolFree = static_cast<long long>(sendPool_.size());
            return;
        }
    }
    delete over;
}

void LobbyMgr::do_send(int p_id, void *p, unsigned int expected_serial, int len)
{
    // 워커 스레드(로비)와 AI 스레드(게임 패킷)가 모두 부른다. 상태 확인과 WSASend 를 플레이어 락 안에서 해서
    // disconnect 가 소켓을 닫는 것과 겹치지 않게 한다 (WSASend 는 겹친 I/O 라 바로 돌아온다).
    lock_guard<mutex> gl{arr_player[p_id].m_slock};
    // 끊긴(또는 끊는 중인) 슬롯에는 보내지 않는다
    const PL_STATE state = arr_player[p_id].m_state;
    if (state == PLST_FREE || state == PLST_CLOSING || state == PLST_AWAY)
        return;
    // 종료 중: 이미 FIN 을 보낸(shutdown(SD_SEND)) 소켓이라 WSASend 는 실패한다. 그 실패를 "연결을 잃음"으로 처리해
    // 클라이언트가 닫기 전에 소켓을 닫으면 RST 가 된다 (CI 에서 4개 중 1개). 종료 중에는 아무것도 보내지 않는다
    if (shuttingDown_.load())
        return;
    if (expected_serial != kAnySerial && arr_player[p_id].connSerial != expected_serial)
        return; // 큐에 있는 동안 끊기고 다른 접속자가 이 슬롯을 받았다

    const int p_size = len >= 0 ? len : reinterpret_cast<int *>(p)[0];
    if (p_size <= 0 || p_size > MAX_BUFFER)
        return;
    EX_OVER *s_over = AcquireSendOver();
    s_over->m_op = OP_SEND;
    s_over->m_csocket = arr_player[p_id].m_socket; // 완료 통지가 올 때 같은 연결인지 확인용
    memset(&s_over->m_over, 0, sizeof(s_over->m_over));
    memcpy(s_over->m_packetbuf, p, p_size);
    s_over->m_wsabuf[0].buf = reinterpret_cast<CHAR *>(s_over->m_packetbuf);
    s_over->m_wsabuf[0].len = p_size;
    ++g_stats.sendsPending; // 완료 통지(OP_SEND)에서 줄인다. 통지가 먼저 와도 음수가 되지 않게 보내기 전에 올린다
    const auto wsa_start = chrono::steady_clock::now();
    int ret = WSASend(arr_player[p_id].m_socket, s_over->m_wsabuf, 1,
                      nullptr, 0, &s_over->m_over, nullptr);
    t_wsaSendMs += chrono::duration<double, std::milli>(chrono::steady_clock::now() - wsa_start).count();
    if (0 == ret || WSA_IO_PENDING == WSAGetLastError())
    {
        ++g_stats.packetsOut; // WSASend 호출 수 (여러 패킷을 붙였으면 한 번)
        g_stats.bytesOut += p_size;
    }
    if (0 == ret && arr_player[p_id].skipIocpOnSuccess)
    {
        // 바로 끝났고 IOCP 통지가 오지 않는다: 완료 처리를 여기서
        --g_stats.sendsPending;
        ++g_stats.sendsInline;
        ReleaseSendOver(s_over);
        return;
    }
    if (0 != ret)
    {
        int err_no = WSAGetLastError();
        if (WSA_IO_PENDING != err_no)
        {
            --g_stats.sendsPending;
            ++g_stats.sendFailures;
            // 바로 실패하면 완료 통지가 오지 않으므로 여기서 지운다.
            // 정리(disconnect)는 워커 스레드에서만 한다 (틱 스레드에서 방 목록을 고치지 않게): 워커에게 넘긴다.
            ReleaseSendOver(s_over);
            display_error("WSASend", err_no);
            request_disconnect(p_id, arr_player[p_id].connSerial, "send failed", true);
        }
    }
}

namespace
{
// 클라이언트가 보낸 이름을 안전하게 복사한다. NUL 이 없어도 버퍼를 넘지 않고,
// 제어 문자는 '?' 로 바꾼다.
void CopyName(char (&dst)[MAX_NUM_NAME], const char *src)
{
    int i = 0;
    for (; i < MAX_NUM_NAME - 1 && src[i] != '\0'; ++i)
        dst[i] = static_cast<unsigned char>(src[i]) < 0x20 ? '?' : src[i];
    dst[i] = '\0';
    if (i == 0)
    {
        const char fallback[] = "player";
        memcpy(dst, fallback, sizeof(fallback));
    }
}

WEAPON_TYPE ValidWeapon(int weapon)
{
    return (weapon >= WeaponRifle && weapon <= WeaponShotgun) ? static_cast<WEAPON_TYPE>(weapon) : WeaponRifle;
}

// 상태별로 받을 수 있는 패킷 크기. 다르면 구조체로 읽지 않고 버린다.
int ExpectedPacketSize(PL_STATE state)
{
    switch (state)
    {
    case PLST_CONNECTED:
    case PLST_INLOBBY: return sizeof(cs_lobby_packet);
    case PLST_INGAME: return sizeof(cs_ingame_packet);
    default: return 0;
    }
}
} // namespace

void LobbyMgr::process_packet(int p_id, unsigned char *p_buf)
{
    if (shuttingDown_.load())
        return; // 종료 중: 새 로그인 / Ready / 재접속을 받지 않는다 (게임 입력도 더는 의미 없음)
    // 게임 중 입력(대부분의 패킷)은 로비 락 없이 방 락만으로. 로비 / 로그인 / 재접속은 로비 락 안에서
    if (arr_player[p_id].m_state == PLST_INGAME)
    {
        process_packet_locked(p_id, p_buf);
        return;
    }
    std::lock_guard<std::recursive_mutex> lobby(lobbyMutex_);
    process_packet_locked(p_id, p_buf);
}

void LobbyMgr::process_packet_locked(int p_id, unsigned char *p_buf)
{
    // 패킷 크기가 지금 상태에서 받을 구조체와 다르면 버린다.
    // (작은 패킷을 큰 구조체로 읽으면 수신 버퍼 밖을 읽게 된다)
    {
        int packet_size;
        memcpy(&packet_size, p_buf, sizeof(int));
        int expected = ExpectedPacketSize(arr_player[p_id].m_state);
        if (arr_player[p_id].m_state == PLST_CONNECTED && packet_size == static_cast<int>(sizeof(cs_reconnect_packet)))
            expected = packet_size; // 새 연결의 첫 패킷은 로그인 또는 재접속
        if (expected != 0 && packet_size != expected)
        {
            LOG_WARN("player %d: ignored packet of %d bytes (expected %d)", p_id, packet_size, expected);
            return;
        }
    }

    switch (arr_player[p_id].m_state)
    {
    case PLST_FREE:
    case PLST_CLOSING: // 끊는 중인 연결의 남은 패킷은 처리하지 않는다
    case PLST_END:
    case PLST_AWAY:
        break;
    case PLST_CONNECTED:
    {
        int first_type;
        memcpy(&first_type, p_buf + sizeof(int), sizeof(int));
        if (first_type == CS_RECONNECT_PACKET)
        {
            const auto *rp = reinterpret_cast<cs_reconnect_packet *>(p_buf);
            handle_reconnect(p_id, rp->token);
            break; // 실패했으면 이 연결은 CONNECTED 그대로: 이어서 평소처럼 로그인할 수 있다
        }
        auto cspacket = reinterpret_cast<cs_lobby_packet *>(p_buf);

        // 플레이어 닉네임을 받아서 저장 (길이 제한, NUL 보장)
        CopyName(arr_player[p_id].name, cspacket->name);

        // 방 배정: 사람이 기다리는 방을 먼저 채우고, 없으면 빈 방 (게임 중인 방은 제외)
        const int r_id = get_new_room_id(p_id);
        if (r_id < 0)
        {
            LOG_WARN("no free room for player %d, disconnect", p_id);
            disconnect(p_id);
            break;
        }

        arr_player[p_id].r_id = r_id;
        arr_player[p_id].id = p_id;
        arr_player[p_id].ready = false;
        // 기록은 DB 스레드가 불러온다 (기다리지 않는다). 오면 on_player_loaded 가 로비에 채워 다시 알린다.
        {
            const unsigned int serial = arr_player[p_id].connSerial;
            if (!db.LoadPlayer(arr_player[p_id].name, [this, p_id, serial](bool ok, const db::PlayerRecord &r) {
                    on_player_loaded(p_id, serial, ok, r);
                }))
                LOG_WARN("[db] queue full, record not loaded for %s", arr_player[p_id].name);
        }

        LOBBY_PLAYER_INFO info;
        CopyName(info.name, arr_player[p_id].name);
        info.ready = false;
        info.id = p_id;
        arr_lobby[r_id].pl.emplace_back(info);
        arr_player[p_id].m_state = PLST_INLOBBY;

        // 재접속 토큰 (게임 중 연결을 잃으면 이것으로 돌아온다)
        if (reconnectGraceSec > 0)
        {
            forget_session(p_id);
            const unsigned long long token = NewSessionToken();
            sessions_[token] = p_id;
            arr_player[p_id].sessionToken = token;
            sc_session_packet session{};
            session.size = sizeof(session);
            session.type = SC_SESSION_PACKET;
            session.graceSeconds = reconnectGraceSec;
            session.token = token;
            do_send(p_id, &session);
        }

        // 방 안 모두에게 새 로비 상태를 알린다
        broadcast_lobby(r_id);
        break;
    }
    case PLST_INLOBBY:
    {
        auto cspacket = reinterpret_cast<cs_lobby_packet *>(p_buf);

        int r_id = arr_player[p_id].r_id;
        // 로비 목록에서 이 플레이어를 id 로 찾는다 (예전에는 pl[p_id] 로 전역 번호를 인덱스로 써서
        // 다섯 번째 접속자부터 목록 밖에 썼다). 목록에 없으면(방이 가득 찼던 경우) 무시한다.
        LOBBY_PLAYER_INFO *entry = nullptr;
        for (auto &info : arr_lobby[r_id].pl)
            if (info.id == p_id)
                entry = &info;
        if (entry == nullptr)
            break;
        const bool ready = cspacket->isReady != 0;
        entry->ready = ready;
        arr_player[p_id].ready = ready;
        arr_player[p_id].wp_type = ValidWeapon(cspacket->weaponType);

        bool all_ready = arr_lobby[r_id].pl.size() == MAX_NUM_PLAYER;
        for (const auto &info : arr_lobby[r_id].pl)
            all_ready = all_ready && info.ready;

        if (!all_ready)
        {
            broadcast_lobby(r_id); // Ready 상태를 방 안 모두에게
            break;
        }

        // 게임 시작: 상태를 먼저 바꾸고 게임을 초기화한 뒤 알린다. (알리는 중에 송신이 실패해
        // 누가 끊겨도, 초기화된 게임에서 정상적으로 빠지게 하려고)
        // 게임 시작 순서: LOBBY_TO_GAME 을 먼저 보내고 게임을 초기화한다. InitGame 이 SC_GAME_START 를
        // 방의 송신 목록에 넣고 방을 켜면, AI 스레드가 그 뒤로 스냅샷을 보낸다. (같은 스레드가 차례로 보내므로
        // 클라이언트는 항상 LOBBY_TO_GAME -> GAME_START -> SNAPSHOT 순서로 받는다)
        LOG_INFO("room %d: all ready, game start", r_id);
        int id[MAX_NUM_PLAYER];
        for (int i = 0; i < MAX_NUM_PLAYER; ++i)
        {
            id[i] = arr_lobby[r_id].pl[i].id;
            arr_player[id[i]].m_state = PLST_INGAME;
        }
        arr_lobby[r_id].inGame = true;

        sc_lobby_packet to_game = get_packet(r_id);
        to_game.type = SC_LOBBY_TO_GAME_PACKET;
        for (int i = 0; i < MAX_NUM_PLAYER; ++i)
            do_send(id[i], &to_game);

        arr_game[r_id].InitGame(id); // 시작 시각(startTime)도 InitGame 이 방 락 안에서 기록
        break;
    }
    case PLST_INGAME:
    {
        // 입력만 반영한다. 상태는 응답으로 보내지 않고, AI 스레드가 30Hz 로 방 전체에 스냅샷을 보낸다.
        // 방 번호는 다른 워커가 바꿀 수 있어(게임에서 나감) 플레이어 락 안에서 읽는다
        int r_id;
        {
            lock_guard<mutex> gl{arr_player[p_id].m_slock};
            r_id = arr_player[p_id].r_id;
        }
        if (r_id >= 0 && r_id < MAX_ROOM)
            arr_game[r_id].ProcessPacket(p_id, p_buf);
        break;
    }
    }
}

int LobbyMgr::get_new_player_id(SOCKET p_socket)
{
    for (int i = 0; i < MAX_USERS; ++i)
    {
        lock_guard<mutex> lg{arr_player[i].m_slock};
        if (PLST_FREE == arr_player[i].m_state)
        {
            // 이전 접속자의 값이 남지 않게 연결 단위 상태를 모두 초기화한다
            Player &pl = arr_player[i];
            pl.m_state = PLST_CONNECTED;
            pl.m_socket = p_socket;
            pl.m_recvPending = false;
            pl.m_recv_over.m_op = OP_RECV;
            pl.m_recv_ring.Reset();
            pl.name[0] = 0;
            ++pl.connSerial;
            pl.connectedAt = pl.tokenTime = chrono::steady_clock::now();
            pl.packetTokens = maxPacketsPerSec;
            pl.loginTimedOut = false;
            pl.dbLoaded = false;
            pl.dbPlayCount = pl.dbClears = pl.dbBestClear = 0;
            pl.r_id = -1;
            pl.ready = false;
            pl.wp_type = WeaponRifle;
            pl.id = i;
            return i;
        }
    }

    return -1;
}

int LobbyMgr::get_new_room_id(int p_id)
{
    // 1) 사람이 기다리는 방 (가장 많이 찬 방부터)  2) 빈 방. 게임 중인 방은 제외.
    int best = -1;
    for (int r = 0; r < MAX_ROOM; ++r)
    {
        const LOBBY_ROOM &room = arr_lobby[r];
        if (room.inGame || room.pl.size() >= MAX_NUM_PLAYER)
            continue;
        if (best < 0 || room.pl.size() > arr_lobby[best].pl.size())
            best = r;
    }
    return best;
}

void LobbyMgr::broadcast_lobby(int r_id)
{
    sc_lobby_packet packet = get_packet(r_id);
    // 보내다가 실패해 누가 목록에서 빠져도 안전하도록 id 를 먼저 복사한다
    std::vector<int> ids;
    for (const auto &info : arr_lobby[r_id].pl)
        ids.push_back(info.id);
    for (int id : ids)
        do_send(id, &packet);
}

void LobbyMgr::leave_room(int p_id, PL_STATE previous)
{
    const int r_id = arr_player[p_id].r_id;
    if (r_id < 0 || r_id >= MAX_ROOM)
        return;
    LOBBY_ROOM &room = arr_lobby[r_id];
    auto &pl = room.pl;
    pl.erase(std::remove_if(pl.begin(), pl.end(), [p_id](const LOBBY_PLAYER_INFO &info) { return info.id == p_id; }),
             pl.end());
    {
        lock_guard<mutex> gl{arr_player[p_id].m_slock};
        arr_player[p_id].r_id = -1;
    }

    if (previous == PLST_INLOBBY)
    {
        // 로비에서 나감: 남은 사람에게 새 로비 상태
        broadcast_lobby(r_id);
    }
    else if (previous == PLST_INGAME)
    {
        // 게임에서 나감: 결과를 DB 에 저장하고 (기다리지 않음), 게임에서 뺀다. 아무도 안 남았으면 방을 비운다
        {
            db::SessionResult result;
            result.name = arr_player[p_id].name;
            arr_game[r_id].SessionInfo(result.playSeconds, result.cleared, result.clearSeconds);
            if (!db.SaveSession(result))
                LOG_WARN("[db] queue full, result not saved for %s", result.name.c_str());
        }
        const int remaining = arr_game[r_id].RemovePlayer(p_id);
        LOG_INFO("room %d: player %d left the game, %d remaining", r_id, p_id, remaining);
        if (remaining == 0)
        {
            arr_game[r_id].EndGame();
            pl.clear();
            room.inGame = false;
            LOG_INFO("room %d: empty, ready for a new game", r_id);
        }
    }
}

sc_lobby_packet LobbyMgr::get_packet(int r_id)
{
    // 로비 순서(슬롯)대로 채운다. 예전에는 infos[전역 플레이어 번호] 에 써서 번호가 4 이상이면
    // 배열 밖을 썼고, Ready 는 슬롯 0 에만 채웠다. 빈 슬롯은 0 으로 둔다.
    sc_lobby_packet packet{};
    packet.size = sizeof(sc_lobby_packet);
    packet.type = SC_LOBBY_PACKET;

    int slot = 0;
    for (auto &au : arr_lobby[r_id].pl)
    {
        if (slot >= MAX_NUM_PLAYER)
            break;
        CopyName(packet.infos[slot].name, au.name);
        packet.infos[slot].isReady = au.ready;
        const Player &pl = arr_player[au.id];
        packet.infos[slot].recordLoaded = pl.dbLoaded;
        packet.infos[slot].playCount = pl.dbPlayCount;
        packet.infos[slot].clears = pl.dbClears;
        packet.infos[slot].bestClearSeconds = pl.dbBestClear;
        ++slot;
    }

    return packet;
}

void LobbyMgr::Update(int thread_index, int thread_count)
{
    // 서버 틱: 60Hz 고정 간격. 틱 스레드가 여러 개면 방을 나눠 맡는다 (방 번호 % thread_count == thread_index).
    // 방마다 락(GameMgr::roomLock_)이 있고 방끼리는 상태를 공유하지 않으므로 서로 다른 스레드가 동시에 돌려도 된다.
    // 맵, 길찾기 격자는 읽기 전용이고 길찾기 버퍼와 난수 생성기는 스레드마다 따로 있다.
    // 스냅샷은 Tick 이 2틱마다(30Hz) 만든다. 패킷은 방 락 밖에서 보낸다 (do_send 는 플레이어 락으로 보호).
    constexpr auto kTick = chrono::microseconds(1000000 / 60);
    auto next = chrono::steady_clock::now();
    std::vector<std::vector<SendJob>> to_send(static_cast<size_t>((std::max)(1, sendThreads)));
    while (!stopTicks_.load())
    {
        const auto tick_start = chrono::steady_clock::now();
        int running = 0;
        TickPhases phases;
        double send_ms = 0;
        t_wsaSendMs = 0;
        for (int r = thread_index; r < MAX_ROOM; r += thread_count)
        {
            GameMgr &game = arr_game[r];
            if (!game.isRunning)
                continue;
            ++running;
            std::vector<GameMgr::Outgoing> packets = game.Tick(&phases);
            const auto send_start = chrono::steady_clock::now();
            if (sendThreads > 0)
            {
                // 송신 스레드에게 넘긴다 (틱이 끝난 뒤 한 번에): 플레이어 번호로 큐를 고른다
                for (auto &packet : packets)
                    to_send[static_cast<size_t>(packet.playerId % sendThreads)].push_back(
                        SendJob{packet.playerId, arr_player[packet.playerId].connSerial.load(),
                                std::move(packet.bytes), send_start});
            }
            else
            {
                for (auto &packet : packets)
                    do_send(packet.playerId, packet.bytes.data(), kAnySerial, static_cast<int>(packet.bytes.size()));
            }
            send_ms += chrono::duration<double, std::milli>(chrono::steady_clock::now() - send_start).count();
        }
        if (sendThreads > 0)
        {
            const auto hand_start = chrono::steady_clock::now();
            for (int i = 0; i < sendThreads; ++i)
            {
                auto &jobs = to_send[static_cast<size_t>(i)];
                if (jobs.empty())
                    continue;
                {
                    std::lock_guard<std::mutex> lg(sendQueues_[i].m);
                    auto &dst = sendQueues_[i].jobs;
                    if (dst.empty())
                        dst.swap(jobs);
                    else
                        dst.insert(dst.end(), std::make_move_iterator(jobs.begin()),
                                   std::make_move_iterator(jobs.end()));
                }
                sendQueues_[i].cv.notify_one();
                jobs.clear();
            }
            send_ms += chrono::duration<double, std::milli>(chrono::steady_clock::now() - hand_start).count();
        }
        phases.wsaSend = t_wsaSendMs;
        phases.sendPrep = (std::max)(0.0, send_ms - t_wsaSendMs);
        // 계측: 이 스레드 몫의 방을 한 번 도는 데 걸린 시간 (게임 로직 + 패킷 생성 + WSASend). 16.7ms 를 넘으면 틱이 밀린다.
        g_stats.RecordTick(thread_index,
                           chrono::duration<double, std::milli>(chrono::steady_clock::now() - tick_start).count(),
                           running, phases);
        if (thread_index == 0)
        {
            check_login_timeouts();
            g_stats.MaybeReport(
                [this] {
                    int users = 0, away = 0;
                    for (int i = 0; i < MAX_USERS; ++i)
                    {
                        Player &pl = arr_player[i];
                        lock_guard<mutex> gl{pl.m_slock};
                        const PL_STATE st = pl.m_state;
                        users += (st != PLST_FREE && st != PLST_CLOSING && st != PLST_AWAY) ? 1 : 0;
                        away += st == PLST_AWAY ? 1 : 0;
                    }
                    g_stats.awayPlayers = away;
                    return users;
                },
                [this] {
                    ServerStats::DbSample d;
                    d.kind = db.Kind();
                    d.queued = db.Queued();
                    d.done = db.Done();
                    d.failed = db.Failed();
                    d.dropped = db.Dropped();
                    std::vector<double> lat = db.TakeLatencies();
                    if (!lat.empty())
                    {
                        std::sort(lat.begin(), lat.end());
                        d.latencyP99 = lat[(std::min)(lat.size() - 1, static_cast<size_t>(lat.size() * 0.99))];
                        d.latencyMax = lat.back();
                    }
                    return d;
                });
        }

        next += kTick;
        const auto now = chrono::steady_clock::now();
        if (next < now - kTick * 5)
            next = now; // 많이 밀렸으면 따라잡으려 하지 말고 지금부터 다시
        this_thread::sleep_until(next);
    }
}


void LobbyMgr::err_quit(char *msg)
{
    LPVOID lpMsgBuf;
    FormatMessage(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM,
        nullptr, WSAGetLastError(),
        MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
        (LPTSTR)&lpMsgBuf, 0, nullptr);
    MessageBox(nullptr, static_cast<LPCTSTR>(lpMsgBuf), msg, MB_ICONERROR);
    LocalFree(lpMsgBuf);
    exit(1);
}

void LobbyMgr::err_display(char *msg)
{
    LPVOID lpMsgBuf;
    FormatMessage(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM,
        nullptr, WSAGetLastError(),
        MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
        (LPTSTR)&lpMsgBuf, 0, nullptr);
    printf("[%s] %s", msg, static_cast<char *>(lpMsgBuf));
    LocalFree(lpMsgBuf);
}
