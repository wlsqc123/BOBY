// DBWorker / MemoryDatabase 테스트 (Linux, 서버 없이)
//  - 작업을 넣는 쪽은 기다리지 않는다 (느린 DB 에서도)
//  - 결과 콜백은 post 로 넘긴 스레드에서, 넣은 순서대로 돈다
//  - 저장한 결과가 다음 로그인 때 기록에 반영된다
//  - 연결이 끊기면 다시 연결해서 한 번 더 시도한다
//  - 큐가 가득 차면 버리고 센다, Stop 은 남은 작업을 처리한다

#include "../DBWorker.h"

#include <cassert>
#include <chrono>
#include <cstdio>
#include <deque>
#include <string>
#include <thread>
#include <vector>

using namespace db;
using Clock = std::chrono::steady_clock;

namespace
{
// IOCP 워커 스레드 대신: post 된 콜백을 쌓아 두고 이 스레드에서 실행한다
struct ResultQueue
{
    std::mutex m;
    std::deque<std::function<void()>> q;
    std::thread::id runner;
    void Post(std::function<void()> f)
    {
        std::lock_guard<std::mutex> lg(m);
        q.push_back(std::move(f));
    }
    int RunAll()
    {
        std::deque<std::function<void()>> take;
        {
            std::lock_guard<std::mutex> lg(m);
            take.swap(q);
        }
        for (auto &f : take)
            f();
        return static_cast<int>(take.size());
    }
};

template <class Pred> bool Until(ResultQueue &rq, Pred done, int ms = 3000)
{
    const auto end = Clock::now() + std::chrono::milliseconds(ms);
    while (Clock::now() < end)
    {
        rq.RunAll();
        if (done())
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
}

void TestRecordsAndOrder()
{
    ResultQueue rq;
    DBWorker w;
    w.Start(std::unique_ptr<IDatabase>(new MemoryDatabase()), [&rq](std::function<void()> f) { rq.Post(std::move(f)); });
    const auto main_thread = std::this_thread::get_id();

    std::vector<std::string> order;
    PlayerRecord first;
    w.LoadPlayer("alice", [&](bool ok, const PlayerRecord &r) {
        assert(ok && std::this_thread::get_id() == main_thread); // 콜백은 결과 큐를 돌린 스레드에서
        first = r;
        order.push_back("load1");
    });
    w.SaveSession(SessionResult{"alice", 120, true, 300});
    w.SaveSession(SessionResult{"alice", 60, false, 0});
    w.SaveSession(SessionResult{"alice", 90, true, 250});
    PlayerRecord after;
    w.LoadPlayer("alice", [&](bool ok, const PlayerRecord &r) {
        assert(ok);
        after = r;
        order.push_back("load2");
    });
    assert(Until(rq, [&] { return order.size() == 2; }));
    assert(order[0] == "load1" && order[1] == "load2");
    assert(first.created && first.playCount == 0);
    assert(!after.created && after.playCount == 3 && after.clears == 2 && after.bestClearSeconds == 250 &&
           after.totalPlaySeconds == 270);
    w.Stop();
    assert(w.Done() == 5 && w.Failed() == 0 && w.Queued() == 0);
    std::printf("records and order: ok\n");
}

void TestCallerNeverWaits()
{
    // DB 가 작업마다 30ms 걸려도, 넣는 쪽(게임 / IOCP 스레드)은 기다리지 않는다
    ResultQueue rq;
    DBWorker w;
    w.Start(std::unique_ptr<IDatabase>(new MemoryDatabase(30)), [&rq](std::function<void()> f) { rq.Post(std::move(f)); });
    int done = 0;
    const auto t0 = Clock::now();
    for (int i = 0; i < 20; ++i)
        w.LoadPlayer("p" + std::to_string(i), [&](bool, const PlayerRecord &) { ++done; });
    const double enqueue_ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
    assert(enqueue_ms < 20.0); // 동기로 불렀다면 20 x 30ms = 600ms
    assert(Until(rq, [&] { return done == 20; }, 5000));
    const auto lat = w.TakeLatencies();
    assert(lat.size() == 20 && *std::max_element(lat.begin(), lat.end()) >= 500.0); // 마지막 작업은 큐에서 기다림
    w.Stop();
    std::printf("caller never waits: 20 loads queued in %.2f ms against a 30 ms/query DB\n", enqueue_ms);
}

// 첫 쿼리에서 연결이 끊긴 척하는 DB
class FlakyDatabase : public MemoryDatabase
{
public:
    int opens = 0, failuresLeft = 1;
    const char *Kind() const override { return "flaky"; }
    bool Open(std::string &) override
    {
        ++opens;
        return true;
    }
    bool LoadOrCreatePlayer(const std::string &name, PlayerRecord &out, std::string &error) override
    {
        if (failuresLeft > 0)
        {
            --failuresLeft;
            error = "connection lost";
            return false;
        }
        return MemoryDatabase::LoadOrCreatePlayer(name, out, error);
    }
};

void TestReconnect()
{
    ResultQueue rq;
    DBWorker w;
    auto *flaky = new FlakyDatabase();
    w.Start(std::unique_ptr<IDatabase>(flaky), [&rq](std::function<void()> f) { rq.Post(std::move(f)); });
    bool got = false, ok = false;
    w.LoadPlayer("bob", [&](bool k, const PlayerRecord &) {
        got = true;
        ok = k;
    });
    assert(Until(rq, [&] { return got; }));
    assert(ok && flaky->opens == 2 && w.Failed() == 0); // 다시 연결해서 성공
    w.Stop();
    std::printf("reconnect and retry: ok\n");
}

void TestQueueLimitAndDrain()
{
    ResultQueue rq;
    DBWorker w;
    w.Start(std::unique_ptr<IDatabase>(new MemoryDatabase(20)), [&rq](std::function<void()> f) { rq.Post(std::move(f)); },
            5);
    int accepted = 0;
    for (int i = 0; i < 50; ++i)
        accepted += w.SaveSession(SessionResult{"c", 1, false, 0}) ? 1 : 0;
    assert(accepted < 50 && w.Dropped() == 50 - accepted);
    w.Stop(); // 받은 것은 모두 처리하고 멈춘다
    assert(w.Done() == accepted && w.Queued() == 0);
    assert(!w.SaveSession(SessionResult{"c", 1, false, 0})); // 멈춘 뒤에는 받지 않는다
    std::printf("queue limit (%d of 50 accepted, rest dropped) and drain on stop: ok\n", accepted);
}
} // namespace

int main()
{
    TestRecordsAndOrder();
    TestCallerNeverWaits();
    TestReconnect();
    TestQueueLimitAndDrain();
    std::printf("DBWorkerTest: OK\n");
    return 0;
}
