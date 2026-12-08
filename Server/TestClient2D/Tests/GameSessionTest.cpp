// GameSession 통합 테스트 (Linux / macOS, 서버 없이 단독 실행)
//
//   g++ -std=c++17 -pthread -fsanitize=address,undefined -I.. GameSessionTest.cpp -o session_test && ./session_test
//
// 실제 서버(LobbyMgr::process_packet)의 흐름을 흉내 내는 mock 서버를 띄우고,
// 서버가 보내는 패킷을 1~9 바이트 조각으로 쪼개서 보내 TCP 단편화 처리까지 확인한다.

#include "GameSession.h"

#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <memory>
#include <mutex>
#include <random>
#include <set>
#include <thread>
#include <vector>

using namespace std::chrono_literals;

namespace
{
bool RecvAll(int fd, void *buf, int len)
{
    char *p = static_cast<char *>(buf);
    while (len > 0)
    {
        ssize_t n = recv(fd, p, len, 0);
        if (n <= 0)
            return false;
        p += n;
        len -= static_cast<int>(n);
    }
    return true;
}

// 한 패킷을 1~9 바이트 조각으로 나눠 보낸다.
void SendFragmented(int fd, const void *data, int len, std::mt19937 &rng)
{
    const char *p = static_cast<const char *>(data);
    while (len > 0)
    {
        int chunk = 1 + static_cast<int>(rng() % 9);
        if (chunk > len)
            chunk = len;
        ssize_t n = send(fd, p, chunk, MSG_NOSIGNAL);
        if (n <= 0)
            return;
        p += n;
        len -= static_cast<int>(n);
        if (rng() % 64 == 0)
            std::this_thread::sleep_for(1ms);
    }
}

int Listen(int &port)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    int on = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    assert(bind(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0);
    assert(listen(fd, 8) == 0);
    socklen_t len = sizeof(addr);
    getsockname(fd, reinterpret_cast<sockaddr *>(&addr), &len);
    port = ntohs(addr.sin_port);
    return fd;
}

// LobbyMgr 의 흐름을 흉내 내는 mock 서버
class MockServer
{
public:
    explicit MockServer(int players) : players_(players) { listen_fd_ = Listen(port_); }

    ~MockServer()
    {
        if (accept_thread_.joinable())
            accept_thread_.join(); // 이후로는 threads_ 에 추가되지 않음
        for (auto &t : threads_)
            t.join();
        for (auto &c : clients_)
            close(c->fd);
        close(listen_fd_);
    }

    int Port() const { return port_; }

    void Start()
    {
        accept_thread_ = std::thread([this] {
            for (int i = 0; i < players_; ++i)
            {
                int fd = accept(listen_fd_, nullptr, nullptr);
                assert(fd >= 0);
                auto c = std::make_unique<Client>();
                c->fd = fd;
                Client *raw = c.get();
                std::lock_guard<std::mutex> lg(mu_);
                clients_.push_back(std::move(c));
                threads_.emplace_back([this, raw] { Serve(*raw); });
            }
        });
        std::this_thread::sleep_for(10ms);
    }

private:
    struct Client
    {
        int fd = -1;
        int lobby_index = -1;
        bool ready = false;
        bool in_game = false;
        std::mutex send_mu;
        std::mt19937 rng{12345};
    };

    void Send(Client &c, const void *data, int len)
    {
        std::lock_guard<std::mutex> lg(c.send_mu);
        SendFragmented(c.fd, data, len, c.rng);
    }

    sc_lobby_packet MakeLobby()
    {
        sc_lobby_packet p{};
        p.size = sizeof(p);
        p.type = SC_LOBBY_PACKET;
        for (auto &c : clients_)
            if (c->lobby_index >= 0)
            {
                std::snprintf(p.infos[c->lobby_index].name, MAX_NUM_NAME, "%s", names_[c->lobby_index].c_str());
                p.infos[c->lobby_index].isReady = c->ready;
            }
        return p;
    }

    void Serve(Client &c)
    {
        for (;;)
        {
            int size;
            if (!RecvAll(c.fd, &size, sizeof(int)))
                return;
            assert(size >= MIN_PACKET_SIZE && size <= MAX_BUFFER);
            std::vector<unsigned char> buf(size);
            std::memcpy(buf.data(), &size, sizeof(int));
            if (!RecvAll(c.fd, buf.data() + sizeof(int), size - static_cast<int>(sizeof(int))))
                return;

            std::unique_lock<std::mutex> lk(mu_);
            if (c.lobby_index < 0)
            {
                // PLST_CONNECTED: 로그인 -> 로비 등록 후 전체에 로비 패킷
                assert(size == static_cast<int>(sizeof(cs_lobby_packet)));
                auto *p = reinterpret_cast<cs_lobby_packet *>(buf.data());
                c.lobby_index = static_cast<int>(names_.size());
                names_.emplace_back(p->name, strnlen(p->name, MAX_NUM_NAME));
                sc_lobby_packet lobby = MakeLobby();
                std::vector<Client *> targets;
                for (auto &o : clients_)
                    if (o->lobby_index >= 0)
                        targets.push_back(o.get());
                lk.unlock();
                for (Client *t : targets)
                    Send(*t, &lobby, sizeof(lobby));
            }
            else if (!c.in_game)
            {
                // PLST_INLOBBY: Ready 처리, 모두 Ready 면 게임 시작
                assert(size == static_cast<int>(sizeof(cs_lobby_packet)));
                auto *p = reinterpret_cast<cs_lobby_packet *>(buf.data());
                c.ready = p->isReady;
                int ready_count = 0;
                for (auto &o : clients_)
                    ready_count += (o->lobby_index >= 0 && o->ready) ? 1 : 0;
                sc_lobby_packet lobby = MakeLobby();
                if (ready_count == players_ && static_cast<int>(clients_.size()) == players_)
                {
                    lobby.type = SC_LOBBY_TO_GAME_PACKET;
                    std::vector<Client *> targets;
                    for (auto &o : clients_)
                    {
                        o->in_game = true;
                        targets.push_back(o.get());
                    }
                    lk.unlock();
                    for (Client *t : targets)
                    {
                        Send(*t, &lobby, sizeof(lobby));
                        sc_ingame_packet set_id{};
                        set_id.size = sizeof(set_id);
                        set_id.type = SC_SET_ID_PACKET;
                        set_id.playerId = t->lobby_index;
                        Send(*t, &set_id, sizeof(set_id));
                    }
                }
                else
                {
                    lk.unlock();
                    Send(c, &lobby, sizeof(lobby));
                }
            }
            else
            {
                // PLST_INGAME: 입력 1번 -> 스냅샷 1번 (GameMgr::ProcessPacket 의 이동식과 동일)
                assert(size == static_cast<int>(sizeof(cs_ingame_packet)));
                auto *p = reinterpret_cast<cs_ingame_packet *>(buf.data());
                assert(p->playerId == c.lobby_index);
                Vector3 &pos = pos_[c.lobby_index];
                const float speed = 5.f;
                if (p->input.Key_W) { pos.z += p->lookDirection.z * speed; pos.x += p->lookDirection.x * speed; }
                if (p->input.Key_S) { pos.z -= p->lookDirection.z * speed; pos.x -= p->lookDirection.x * speed; }
                if (p->input.Key_A) { pos.z += p->lookDirection.x * speed; pos.x -= p->lookDirection.z * speed; }
                if (p->input.Key_D) { pos.z -= p->lookDirection.x * speed; pos.x += p->lookDirection.z * speed; }
                if (p->type == CS_SHOOT_PACKET)
                    --ammo_[c.lobby_index];
                if (p->input.Key_M)
                    ended_ = true;

                sc_ingame_packet snap{};
                snap.size = sizeof(snap);
                snap.type = ended_ ? SC_GAME_TO_ENDING_PACKET : SC_INGAME_PACKET;
                snap.playTime = ended_ ? 42 : 0;
                for (int i = 0; i < MAX_NUM_PLAYER; ++i)
                {
                    snap.players[i].id = static_cast<unsigned short>(i);
                    snap.players[i].position = pos_[i];
                    snap.players[i].ammoCount = static_cast<short>(ammo_[i]);
                    snap.players[i].status.healthPoints = 100;
                }
                lk.unlock();
                Send(c, &snap, sizeof(snap));
            }
        }
    }

    int players_;
    int listen_fd_ = -1;
    int port_ = 0;
    std::mutex mu_;
    std::vector<std::unique_ptr<Client>> clients_;
    std::vector<std::string> names_;
    Vector3 pos_[MAX_NUM_PLAYER] = {};
    int ammo_[MAX_NUM_PLAYER] = {30, 30, 30, 30};
    bool ended_ = false;
    std::thread accept_thread_;
    std::vector<std::thread> threads_; // accept_thread_ 가 mu_ 를 잡고 추가
};

template <typename Pred>
bool PollUntil(std::vector<GameSession *> sessions, Pred done, std::chrono::milliseconds timeout = 5000ms)
{
    auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline)
    {
        for (auto *s : sessions)
            s->Poll();
        if (done())
            return true;
        std::this_thread::sleep_for(1ms);
    }
    return false;
}

void TestFullFlow()
{
    MockServer server(MAX_NUM_PLAYER);
    server.Start();

    GameSession me("me"), b1("bot1"), b2("bot2"), b3("bot3");
    std::vector<GameSession *> all{&me, &b1, &b2, &b3};

    assert(me.Connect("127.0.0.1", server.Port(), "tester", WeaponRifle));
    assert(PollUntil(all, [&] { return me.State() == SessionState::Lobby; }));

    const char *bot_names[] = {"bot1", "bot2", "bot3"};
    GameSession *bots[] = {&b1, &b2, &b3};
    for (int i = 0; i < 3; ++i)
    {
        assert(bots[i]->Connect("127.0.0.1", server.Port(), bot_names[i], WeaponShotgun));
        bots[i]->SetReady(true, WeaponShotgun);
    }
    assert(PollUntil(all, [&] {
        return b1.State() == SessionState::Lobby && b2.State() == SessionState::Lobby && b3.State() == SessionState::Lobby;
    }));
    assert(me.State() == SessionState::Lobby);

    // 로비 패킷에 4명 이름이 모두 들어 있는지.
    // 봇 3개는 동시에 로그인하므로 슬롯 1~3 의 순서는 정해져 있지 않다. 먼저 들어간 me 만 슬롯 0.
    auto lobby_names = [&] {
        std::set<std::string> names;
        for (const auto &info : me.Lobby().infos)
            names.emplace(info.name, strnlen(info.name, MAX_NUM_NAME));
        return names;
    };
    const std::set<std::string> expected{"tester", "bot1", "bot2", "bot3"};
    assert(PollUntil(all, [&] { return lobby_names() == expected; }));
    assert(std::strncmp(me.Lobby().infos[0].name, "tester", MAX_NUM_NAME) == 0);

    me.SetReady(true, WeaponSniper);
    assert(PollUntil(all, [&] {
        for (auto *s : all)
            if (s->State() != SessionState::InGame || s->MyIndex() < 0)
                return false;
        return true;
    }));

    std::set<int> indices;
    for (auto *s : all)
        indices.insert(s->MyIndex());
    assert(indices == (std::set<int>{0, 1, 2, 3}));
    assert(me.MyIndex() == 0);

    // W 를 20번 보내면 서버 이동식대로 z 가 100 증가해야 한다.
    const Vector3 look{0, 0, 1};
    const Vector3 cam{0, 0, 1};
    KeyInput move;
    move.Key_W = true;
    for (int i = 0; i < 20; ++i)
    {
        me.SendInput(move, look, cam, false);
        b1.SendInput(KeyInput{}, look, cam, false);
    }
    me.SendInput(KeyInput{}, look, cam, true); // 사격 1번
    assert(PollUntil(all, [&] { return me.SnapshotsIn() >= 21 && b1.SnapshotsIn() >= 20; }));
    const auto &snap = me.Snapshot();
    assert(snap.players[0].position.z == 100.f);
    assert(snap.players[0].position.x == 0.f);
    assert(snap.players[0].ammoCount == 29);
    assert(snap.players[1].position.z == 0.f);

    // 게임 종료
    KeyInput end;
    end.Key_M = true;
    me.SendInput(end, look, cam, false);
    assert(PollUntil(all, [&] { return me.State() == SessionState::Ending; }));
    assert(me.PlayTime() == 42);

    for (auto *s : all)
        assert(s->LastError().empty());

    me.Close("done");
    b1.Close("done");
    b2.Close("done");
    b3.Close("done");
    std::printf("TestFullFlow: OK (me: %lld bytes in, %lld packets)\n", me.BytesIn(), me.PacketsIn());
}

// 서버가 잘못된 크기 헤더를 보내면 연결을 끊어야 한다.
void TestInvalidSizeDisconnects()
{
    int port;
    int lfd = Listen(port);
    std::thread t([&] {
        int fd = accept(lfd, nullptr, nullptr);
        cs_lobby_packet login;
        RecvAll(fd, &login, sizeof(login));
        int bad_header[2] = {3, SC_LOBBY_PACKET}; // size 3 < size+type
        send(fd, bad_header, sizeof(bad_header), MSG_NOSIGNAL);
        std::this_thread::sleep_for(200ms);
        close(fd);
    });

    GameSession s("bad");
    assert(s.Connect("127.0.0.1", port, "x", WeaponRifle));
    assert(PollUntil({&s}, [&] { return !s.Connected(); }));
    assert(s.LastError() == "invalid packet size from server");
    assert(s.State() == SessionState::Disconnected);
    t.join();
    close(lfd);
    std::printf("TestInvalidSizeDisconnects: OK\n");
}

// 알 수 없는 타입은 무시하고, 서버가 연결을 끊으면 Disconnected 가 된다.
void TestUnknownTypeAndServerClose()
{
    int port;
    int lfd = Listen(port);
    std::thread t([&] {
        int fd = accept(lfd, nullptr, nullptr);
        cs_lobby_packet login;
        RecvAll(fd, &login, sizeof(login));
        unsigned char unknown[12] = {};
        int sz = 12, type = 99;
        std::memcpy(unknown, &sz, 4);
        std::memcpy(unknown + 4, &type, 4);
        sc_lobby_packet lobby{};
        lobby.size = sizeof(lobby);
        lobby.type = SC_LOBBY_PACKET;
        std::vector<unsigned char> both(unknown, unknown + 12);
        both.insert(both.end(), reinterpret_cast<unsigned char *>(&lobby),
                    reinterpret_cast<unsigned char *>(&lobby) + sizeof(lobby));
        send(fd, both.data(), both.size(), MSG_NOSIGNAL); // 두 패킷을 한 번에 (TCP 뭉침)
        std::this_thread::sleep_for(100ms);
        close(fd);
    });

    GameSession s("close");
    assert(s.Connect("127.0.0.1", port, "x", WeaponRifle));
    assert(PollUntil({&s}, [&] { return s.State() == SessionState::Lobby; }));
    assert(s.PacketsIn() == 2);
    assert(PollUntil({&s}, [&] { return !s.Connected(); }));
    assert(s.LastError().empty());
    assert(s.State() == SessionState::Disconnected);
    t.join();
    close(lfd);
    std::printf("TestUnknownTypeAndServerClose: OK\n");
}
} // namespace

int main()
{
    std::printf("sizeof cs_lobby=%zu sc_lobby=%zu cs_ingame=%zu sc_ingame=%zu\n", sizeof(cs_lobby_packet),
                sizeof(sc_lobby_packet), sizeof(cs_ingame_packet), sizeof(sc_ingame_packet));
    TestFullFlow();
    TestInvalidSizeDisconnects();
    TestUnknownTypeAndServerClose();
    std::printf("ALL TESTS PASSED\n");
    return 0;
}
