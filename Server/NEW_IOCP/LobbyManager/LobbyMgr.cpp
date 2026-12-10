#include "LobbyMgr.h"
#include "iostream"
#include "MSWSock.h"
#include "WS2tcpip.h"
#include <algorithm>

LobbyMgr::LobbyMgr():
    retval(0), addrlen(0), buf{}, wsa(), sock(0), listen_sock(0), client_sock(0), serveraddr(), ip_addr{}, clientaddr(),
    CSpacket()
{
    for (int i = 0; i < MAX_USERS; ++i)
    {
        arr_player[i].ready = false;
        arr_player[i].m_state = PLST_FREE;
    }

    for (int r_id = 0; r_id < MAX_ROOM; ++r_id)
    {
        for (int p_id = 0; p_id < MAX_NUM_PLAYER; ++p_id)
            //strcpy(arr_lobby[r_id].pl[p_id].name);
            ;
    }
}

LobbyMgr::~LobbyMgr()
{
}

namespace
{
// DB 스레드가 넘긴 결과 콜백. IOCP 큐에 넣어 워커 스레드가 OP_DB 로 꺼내 실행한다.
struct DbCompletion : EX_OVER
{
    std::function<void()> fn;
};
} // namespace

void LobbyMgr::StartDB(std::unique_ptr<db::IDatabase> database, HANDLE iocp)
{
    db.Start(std::move(database), [iocp](std::function<void()> fn) {
        auto *c = new DbCompletion;
        memset(&c->m_over, 0, sizeof(c->m_over));
        c->m_op = OP_DB;
        c->fn = std::move(fn);
        if (!PostQueuedCompletionStatus(iocp, 0, 0, &c->m_over))
            delete c; // 큐에 못 넣으면 결과를 버린다 (서버 종료 중)
    });
    cout << "[db] " << db.Kind() << (db.Connected() ? " connected" : " NOT connected: " + db.LastError()) << endl;
}

void LobbyMgr::on_player_loaded(int p_id, unsigned int serial, bool ok, const db::PlayerRecord &record)
{
    // 워커 스레드. 그 사이에 접속이 끊겨 슬롯을 다른 접속자가 받았으면 버린다.
    Player &pl = arr_player[p_id];
    if (pl.connSerial != serial || pl.m_state == PLST_FREE || pl.m_state == PLST_CLOSING)
        return;
    if (!ok)
    {
        cout << "[db] could not load " << pl.name << ": " << db.LastError() << endl;
        return;
    }
    pl.dbLoaded = true;
    pl.dbPlayCount = record.playCount;
    pl.dbClears = record.clears;
    pl.dbBestClear = record.bestClearSeconds;
    if (!quietDisconnects)
        cout << "[db] " << pl.name << (record.created ? " (new)" : "") << ": " << record.playCount << " games, "
             << record.clears << " clears, best " << record.bestClearSeconds << " s" << endl;
    if (pl.m_state == PLST_INLOBBY && pl.r_id >= 0)
        broadcast_lobby(pl.r_id); // 로비 목록에 기록을 채워 다시 보낸다
}

void LobbyMgr::g_worker(HANDLE h_iocp, SOCKET l_socket)
{
    cout << "Running Worker Thread" << endl;

    while (true)
    {
        DWORD num_bytes = 0;
        ULONG_PTR ikey = 0;
        WSAOVERLAPPED *over = nullptr;

        BOOL ret = GetQueuedCompletionStatus(h_iocp, &num_bytes, &ikey, &over, INFINITE);
        if (over == nullptr)
        {
            // 완료된 작업 없이 실패 (IOCP 자체 오류)
            display_error("GQCS : ", WSAGetLastError());
            continue;
        }

        // 완료 키가 아니라 작업 종류로 구분한다. 리슨 소켓의 키(SERVERID = 0)와 0번 플레이어 슬롯이
        // 같은 키를 써서, 예전에는 0번 플레이어의 오류와 접속 종료가 무시됐다.
        const int key = static_cast<int>(ikey);
        auto ex_over = reinterpret_cast<EX_OVER *>(over);

        switch (ex_over->m_op)
        {
        case OP_DB:
        {
            // DB 결과 콜백 (로그인 기록 등). 로비 / 플레이어 상태는 워커 스레드에서만 고친다.
            auto *done = static_cast<DbCompletion *>(ex_over);
            done->fn();
            delete done;
            break;
        }
        case OP_RECV:
        {
            Player &pl = arr_player[key];
            pl.m_recvPending = false;

            // 0 바이트: 상대가 연결을 정상 종료. 실패: 연결 끊김. CLOSING: 닫는 중이던 연결의 마지막 통지
            if (FALSE == ret || 0 == num_bytes || pl.m_state == PLST_CLOSING || pl.m_state == PLST_FREE)
            {
                disconnect(key);
                break;
            }

            auto &ring = pl.m_recv_ring;
            ring.CommitWrite(num_bytes); // WSARecv 가 링 버퍼에 직접 쓴 만큼 write 위치 이동
            g_stats.bytesIn += num_bytes;

            // 완전한 패킷만 꺼내 처리한다. 불완전한 패킷은 링 버퍼에 그대로 남는다(복사 없음).
            // size 가 [size+type, MAX_BUFFER] 를 벗어나면 비정상 패킷이다.
            bool valid = ring.DispatchPackets(MIN_PACKET_SIZE, MAX_BUFFER,
                                              [&](unsigned char *packet) {
                                                  ++g_stats.packetsIn;
                                                  if (pl.m_state != PLST_CLOSING && pl.m_state != PLST_FREE)
                                                      process_packet(key, packet);
                                              });
            if (!valid)
            {
                cout << "invalid packet size from player " << key << ", disconnect" << endl;
                disconnect(key);
                break;
            }

            // 처리 중에 끊겼으면 (송신 실패 등) 다시 받지 않는다
            if (pl.m_state != PLST_CLOSING && pl.m_state != PLST_FREE)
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
                disconnect(key);
            delete ex_over;
            break;
        }
        case OP_ACCEPT:
        {
            if (FALSE == ret)
            {
                display_error("AcceptEx : ", WSAGetLastError());
                closesocket(ex_over->m_csocket);
            }
            else
            {
                ++g_stats.accepts;
                int c_id = get_new_player_id(ex_over->m_csocket);
                if (-1 != c_id)
                {
                    CreateIoCompletionPort(reinterpret_cast<HANDLE>(arr_player[c_id].m_socket), h_iocp, c_id, 0);
                    do_recv(c_id);
                }
                else
                {
                    // 빈 슬롯이 없으면 accept 된 소켓을 바로 닫는다.
                    ++g_stats.rejectedFull;
                    closesocket(ex_over->m_csocket);
                }
            }

            // 다음 접속을 기다린다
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

void LobbyMgr::disconnect(int p_id)
{
    // 워커 스레드에서만 부른다.
    //  1) 처음 부르면: 소켓을 닫고 CLOSING. 걸려 있던 수신은 실패로 끝나며 다시 여기로 온다.
    //  2) 걸려 있는 수신이 없으면 (또는 그 마지막 통지가 오면): FREE 로 돌려 새 접속자가 쓸 수 있게 한다.
    Player &pl = arr_player[p_id];
    PL_STATE previous;
    {
        lock_guard<mutex> gl{pl.m_slock};
        previous = pl.m_state;
        if (previous == PLST_FREE)
            return;
        if (previous != PLST_CLOSING)
        {
            closesocket(pl.m_socket);
            pl.m_state = PLST_CLOSING;
        }
        if (!pl.m_recvPending)
            pl.m_state = PLST_FREE;
    }
    if (previous != PLST_CLOSING)
    {
        ++g_stats.disconnects;
        if (!quietDisconnects)
            cout << "player " << p_id << " disconnected" << endl;
        // 처음 끊길 때 한 번만: 로비 / 게임에서 뺀다
        if (previous == PLST_INLOBBY || previous == PLST_INGAME)
            leave_room(p_id, previous);
    }
}

void LobbyMgr::display_error(const char *msg, int err_no)
{
    WCHAR *lpMsgBuf;
    FormatMessage(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM,
                  nullptr, err_no, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
                  (LPTSTR)&lpMsgBuf, 0, nullptr);
    cout << msg;
    wcout << lpMsgBuf << endl;
    LocalFree(lpMsgBuf);
}

void LobbyMgr::do_recv(int key)
{
    // 링 버퍼의 빈 공간을 받는다. write 위치가 버퍼 끝 근처면 [write~끝], [0~read] 두 구간이 된다.
    char *bufs[2];
    int lens[2];
    int buf_count = arr_player[key].m_recv_ring.GetWritableRegions(bufs, lens);
    if (0 == buf_count)
    {
        // 패킷 최대 크기가 버퍼 크기 이하라서 정상이라면 일어나지 않는다.
        cout << "recv buffer full for player " << key << ", disconnect" << endl;
        disconnect(key);
        return;
    }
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
    if (0 != ret)
    {
        int err_no = WSAGetLastError();
        if (WSA_IO_PENDING != err_no)
        {
            // 바로 실패하면 완료 통지가 오지 않는다
            arr_player[key].m_recvPending = false;
            display_error("WSARecv : ", err_no);
            disconnect(key);
        }
    }
}

void LobbyMgr::do_send(int p_id, void *p)
{
    // 워커 스레드(로비)와 AI 스레드(게임 패킷)가 모두 부른다. 상태 확인과 WSASend 를 플레이어 락 안에서 해서
    // disconnect 가 소켓을 닫는 것과 겹치지 않게 한다 (WSASend 는 겹친 I/O 라 바로 돌아온다).
    lock_guard<mutex> gl{arr_player[p_id].m_slock};
    // 끊긴(또는 끊는 중인) 슬롯에는 보내지 않는다
    const PL_STATE state = arr_player[p_id].m_state;
    if (state == PLST_FREE || state == PLST_CLOSING)
        return;

    int p_size = reinterpret_cast<int *>(p)[0];
    auto s_over = new EX_OVER;
    s_over->m_op = OP_SEND;
    s_over->m_csocket = arr_player[p_id].m_socket; // 완료 통지가 올 때 같은 연결인지 확인용
    memset(&s_over->m_over, 0, sizeof(s_over->m_over));
    memcpy(s_over->m_packetbuf, p, p_size);
    s_over->m_wsabuf[0].buf = reinterpret_cast<CHAR *>(s_over->m_packetbuf);
    s_over->m_wsabuf[0].len = p_size;
    ++g_stats.sendsPending; // 완료 통지(OP_SEND)에서 줄인다. 통지가 먼저 와도 음수가 되지 않게 보내기 전에 올린다
    int ret = WSASend(arr_player[p_id].m_socket, s_over->m_wsabuf, 1,
                      nullptr, 0, &s_over->m_over, nullptr);
    if (0 == ret || WSA_IO_PENDING == WSAGetLastError())
    {
        ++g_stats.packetsOut;
        g_stats.bytesOut += p_size;
    }
    if (0 != ret)
    {
        int err_no = WSAGetLastError();
        if (WSA_IO_PENDING != err_no)
        {
            --g_stats.sendsPending;
            ++g_stats.sendFailures;
            // 바로 실패하면 완료 통지가 오지 않으므로 여기서 지운다.
            // 정리(disconnect)는 워커 스레드에서만 한다: 소켓을 shutdown 하면 걸려 있는 수신이 실패로 끝나고,
            // 워커가 그 통지를 받아 disconnect 한다. (AI 스레드에서 방 목록을 고치지 않게)
            delete s_over;
            display_error("WSASend : ", err_no);
            shutdown(arr_player[p_id].m_socket, SD_BOTH);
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
    // 패킷 크기가 지금 상태에서 받을 구조체와 다르면 버린다.
    // (작은 패킷을 큰 구조체로 읽으면 수신 버퍼 밖을 읽게 된다)
    {
        int packet_size;
        memcpy(&packet_size, p_buf, sizeof(int));
        const int expected = ExpectedPacketSize(arr_player[p_id].m_state);
        if (expected != 0 && packet_size != expected)
        {
            cout << "player " << p_id << ": ignored packet of " << packet_size << " bytes (expected " << expected
                 << ")" << endl;
            return;
        }
    }

    switch (arr_player[p_id].m_state)
    {
    case PLST_FREE:
    case PLST_CLOSING: // 끊는 중인 연결의 남은 패킷은 처리하지 않는다
    case PLST_END:
        break;
    case PLST_CONNECTED:
    {
        auto cspacket = reinterpret_cast<cs_lobby_packet *>(p_buf);

        // 플레이어 닉네임을 받아서 저장 (길이 제한, NUL 보장)
        CopyName(arr_player[p_id].name, cspacket->name);

        // 방 배정: 사람이 기다리는 방을 먼저 채우고, 없으면 빈 방 (게임 중인 방은 제외)
        const int r_id = get_new_room_id(p_id);
        if (r_id < 0)
        {
            cout << "no free room for player " << p_id << ", disconnect" << endl;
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
                cout << "[db] queue full, record not loaded for " << arr_player[p_id].name << endl;
        }

        LOBBY_PLAYER_INFO info;
        CopyName(info.name, arr_player[p_id].name);
        info.ready = false;
        info.id = p_id;
        arr_lobby[r_id].pl.emplace_back(info);
        arr_player[p_id].m_state = PLST_INLOBBY;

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
        cout << "room " << r_id << ": all ready, game start" << endl;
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
        const int r_id = arr_player[p_id].r_id;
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
    arr_player[p_id].r_id = -1;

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
                cout << "[db] queue full, result not saved for " << result.name << endl;
        }
        const int remaining = arr_game[r_id].RemovePlayer(p_id);
        cout << "room " << r_id << ": player " << p_id << " left the game, " << remaining << " remaining" << endl;
        if (remaining == 0)
        {
            arr_game[r_id].EndGame();
            pl.clear();
            room.inGame = false;
            cout << "room " << r_id << ": empty, ready for a new game" << endl;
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
    while (true)
    {
        const auto tick_start = chrono::steady_clock::now();
        int running = 0;
        for (int r = thread_index; r < MAX_ROOM; r += thread_count)
        {
            GameMgr &game = arr_game[r];
            if (!game.isRunning)
                continue;
            ++running;
            for (auto &packet : game.Tick())
                do_send(packet.playerId, packet.bytes.data());
        }
        // 계측: 이 스레드 몫의 방을 한 번 도는 데 걸린 시간 (게임 로직 + 패킷 생성 + WSASend). 16.7ms 를 넘으면 틱이 밀린다.
        g_stats.RecordTick(thread_index,
                           chrono::duration<double, std::milli>(chrono::steady_clock::now() - tick_start).count(),
                           running);
        if (thread_index == 0)
        {
            g_stats.MaybeReport(
                [this] {
                    int users = 0;
                    for (auto &pl : arr_player)
                    {
                        lock_guard<mutex> gl{pl.m_slock};
                        users += (pl.m_state != PLST_FREE && pl.m_state != PLST_CLOSING) ? 1 : 0;
                    }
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
