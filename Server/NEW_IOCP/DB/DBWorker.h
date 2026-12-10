#pragma once

// DB 작업 스레드 (Windows 없이 컴파일된다)
//
// 게임 / IOCP 스레드는 DB 를 직접 부르지 않고 작업을 큐에 넣기만 한다. DB 스레드 하나가 차례로 처리하고,
// 결과 콜백은 post 함수로 넘긴다. 서버는 post 로 IOCP 큐에 넣어서(PostQueuedCompletionStatus) 콜백이
// IOCP 워커 스레드에서 돌게 한다. 그래서 로비 / 플레이어 상태는 예전처럼 워커 스레드만 고친다.
//
//   예전: 로그인 패킷 처리 중에 워커 스레드가 DB 응답을 기다림 -> DB 가 느리면 모든 접속의 수신 처리가 멈춤
//   지금: 큐에 넣고 바로 다음 패킷 처리. DB 가 느려도 게임과 네트워크는 그대로
//
// 연결이 끊기면 다시 연결해서 한 번 더 시도한다. 큐가 가득 차면 (DB 가 계속 못 따라오면) 새 작업은 버리고 센다.

#include "Database.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <vector>

namespace db
{
class DBWorker
{
public:
    using PostFn = std::function<void(std::function<void()>)>; // 결과 콜백을 받을 스레드로 넘긴다

    ~DBWorker() { Stop(); }

    // database 는 이 객체가 가진다. post 가 비어 있으면 콜백을 DB 스레드에서 바로 부른다 (테스트용)
    void Start(std::unique_ptr<IDatabase> database, PostFn post, size_t max_queue = 10000)
    {
        db_ = std::move(database);
        post_ = std::move(post);
        maxQueue_ = max_queue;
        stop_ = false;
        std::string error;
        connected_ = db_->Open(error);
        lastError_ = error;
        thread_ = std::thread([this] { Run(); });
    }

    // 남은 작업을 모두 처리한 뒤 멈춘다
    void Stop()
    {
        {
            std::lock_guard<std::mutex> lg(m_);
            if (!thread_.joinable())
                return;
            stop_ = true;
        }
        cv_.notify_all();
        thread_.join();
    }

    // 로그인: 기록을 불러와(없으면 만들어) done(ok, record) 를 post 로 부른다
    bool LoadPlayer(const std::string &name, std::function<void(bool, const PlayerRecord &)> done)
    {
        return Enqueue([name, done](IDatabase &d, std::string &error) {
            PlayerRecord r;
            const bool ok = d.LoadOrCreatePlayer(name, r, error);
            return std::function<void()>([done, ok, r] { done(ok, r); });
        });
    }

    // 결과 저장 (응답 없음)
    bool SaveSession(const SessionResult &s)
    {
        return Enqueue([s](IDatabase &d, std::string &error) {
            d.SaveSession(s, error);
            return std::function<void()>();
        });
    }

    // ---- 계측
    const char *Kind() const { return db_ ? db_->Kind() : "none"; }
    bool Connected() const { return connected_; }
    long long Queued() const { return queued_.load(); }    // 지금 큐에 있는 작업
    long long Done() const { return done_.load(); }
    long long Failed() const { return failed_.load(); }
    long long Dropped() const { return dropped_.load(); }  // 큐가 가득 차서 버린 작업
    std::string LastError() const
    {
        std::lock_guard<std::mutex> lg(m_);
        return lastError_;
    }
    // 큐에 넣은 뒤 처리가 끝날 때까지 걸린 시간(ms) 표본을 꺼낸다
    std::vector<double> TakeLatencies()
    {
        std::lock_guard<std::mutex> lg(m_);
        std::vector<double> out;
        out.swap(latencies_);
        return out;
    }

private:
    using Clock = std::chrono::steady_clock;
    // 작업은 DB 스레드에서 돌고, 결과 콜백(없으면 빈 함수)을 돌려준다
    using Job = std::function<std::function<void()>(IDatabase &, std::string &)>;
    struct Item
    {
        Job job;
        Clock::time_point queuedAt;
    };

    bool Enqueue(Job job)
    {
        {
            std::lock_guard<std::mutex> lg(m_);
            if (!thread_.joinable() || stop_)
                return false;
            if (queue_.size() >= maxQueue_)
            {
                ++dropped_;
                return false;
            }
            queue_.push_back(Item{std::move(job), Clock::now()});
            ++queued_;
        }
        cv_.notify_one();
        return true;
    }

    void Run()
    {
        for (;;)
        {
            Item item;
            {
                std::unique_lock<std::mutex> lk(m_);
                cv_.wait(lk, [this] { return stop_ || !queue_.empty(); });
                if (queue_.empty())
                    return; // stop_ 이고 남은 작업 없음
                item = std::move(queue_.front());
                queue_.pop_front();
            }
            std::string error;
            std::function<void()> callback = item.job(*db_, error);
            if (!error.empty())
            {
                // 연결이 끊겼을 수 있다: 다시 연결하고 한 번 더
                std::string reopen_error;
                connected_ = db_->Open(reopen_error);
                if (connected_)
                {
                    error.clear();
                    callback = item.job(*db_, error);
                }
            }
            const double ms = std::chrono::duration<double, std::milli>(Clock::now() - item.queuedAt).count();
            {
                std::lock_guard<std::mutex> lg(m_);
                if (latencies_.size() < 100000)
                    latencies_.push_back(ms);
                if (!error.empty())
                    lastError_ = error;
            }
            if (!error.empty())
                ++failed_;
            ++done_;
            --queued_;
            if (callback)
            {
                if (post_)
                    post_(std::move(callback));
                else
                    callback();
            }
        }
    }

    std::unique_ptr<IDatabase> db_;
    PostFn post_;
    size_t maxQueue_ = 10000;
    mutable std::mutex m_;
    std::condition_variable cv_;
    std::deque<Item> queue_;
    std::thread thread_;
    bool stop_ = false;
    std::atomic<bool> connected_{false};
    std::atomic<long long> queued_{0}, done_{0}, failed_{0}, dropped_{0};
    std::vector<double> latencies_;
    std::string lastError_;
};
} // namespace db
