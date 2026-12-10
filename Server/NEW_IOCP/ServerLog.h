#pragma once

// 서버 로그 (비동기)
//
// 게임 / IOCP 스레드는 줄을 큐에 넣기만 하고, 로그 스레드 하나가 콘솔과 파일(--log)에 쓴다.
// 예전에는 틱 스레드가 cout << ... << endl 로 직접 썼다: 콘솔 출력과 flush 는 느리고 cout 은 락을 잡아서,
// 부하가 클 때 게임 로직이 로그 때문에 밀렸다.
//
//   LOG_INFO("room %d: all ready, game start", r_id);
//
// 줄 형식: 2026-12-10 18:50:52.123 INFO  [t3] room 0: all ready, game start
// 큐가 너무 커지면(로그 스레드가 못 따라가면) 새 줄은 버리고 센다. 크래시 처리기는 Flush 로 남은 줄을 바로 쓴다.

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <ctime>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#ifdef _MSC_VER
#include <share.h>
#endif

namespace slog
{
enum Level
{
    Debug,
    Info,
    Warn,
    Error
};

class Logger
{
public:
    Level minLevel = Info;

    // path 가 비어 있으면 콘솔에만 쓴다
    void Start(const std::string &path)
    {
        if (!path.empty())
        {
#ifdef _MSC_VER
            file_ = _fsopen(path.c_str(), "a", _SH_DENYWR); // 쓰는 동안 다른 프로그램이 읽을 수 있게
#else
            file_ = std::fopen(path.c_str(), "a");
#endif
            if (!file_)
                std::fprintf(stderr, "cannot open log file %s\n", path.c_str());
        }
        running_ = true;
        thread_ = std::thread([this] { Run(); });
    }

    void Stop()
    {
        {
            std::lock_guard<std::mutex> lg(m_);
            if (!running_)
                return;
            running_ = false;
        }
        cv_.notify_all();
        if (thread_.joinable())
            thread_.join();
        if (file_)
            std::fclose(file_);
        file_ = nullptr;
    }

    void Write(Level level, const char *fmt, ...)
    {
        if (level < minLevel)
            return;
        char msg[1024];
        va_list ap;
        va_start(ap, fmt);
        std::vsnprintf(msg, sizeof(msg), fmt, ap);
        va_end(ap);
        std::string line = Prefix(level) + msg;
        {
            std::lock_guard<std::mutex> lg(m_);
            if (!running_)
            {
                // 시작 전 / 종료 후: 바로 쓴다
                WriteLine(line);
                return;
            }
            if (queue_.size() >= kMaxQueue)
            {
                ++dropped_;
                return;
            }
            queue_.push_back(std::move(line));
        }
        cv_.notify_one();
    }

    // 크래시 처리기: 큐에 남은 줄을 지금 스레드에서 바로 쓴다 (로그 스레드를 기다리지 않음)
    void Flush()
    {
        std::deque<std::string> take;
        {
            std::lock_guard<std::mutex> lg(m_);
            take.swap(queue_);
        }
        for (const auto &l : take)
            WriteLine(l);
    }

    long long Dropped() const { return dropped_.load(); }

private:
    static constexpr size_t kMaxQueue = 100000;

    static std::string Prefix(Level level)
    {
        using namespace std::chrono;
        const auto now = system_clock::now();
        const std::time_t t = system_clock::to_time_t(now);
        const int ms = static_cast<int>(duration_cast<milliseconds>(now.time_since_epoch()).count() % 1000);
        std::tm tm_buf;
#ifdef _MSC_VER
        localtime_s(&tm_buf, &t);
#else
        localtime_r(&t, &tm_buf);
#endif
        static const char *kNames[] = {"DEBUG", "INFO ", "WARN ", "ERROR"};
        char buf[64];
        const size_t n = std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tm_buf);
        std::snprintf(buf + n, sizeof(buf) - n, ".%03d %s [t%u] ", ms, kNames[level], ThreadNumber());
        return buf;
    }

    // 읽기 쉬운 짧은 스레드 번호 (처음 로그를 쓴 순서)
    static unsigned ThreadNumber()
    {
        static std::atomic<unsigned> next{0};
        thread_local unsigned id = next++;
        return id;
    }

    void WriteLine(const std::string &line)
    {
        std::fputs(line.c_str(), stdout);
        std::fputc('\n', stdout);
        if (file_)
        {
            std::fputs(line.c_str(), file_);
            std::fputc('\n', file_);
        }
    }

    void Run()
    {
        std::deque<std::string> batch;
        for (;;)
        {
            {
                std::unique_lock<std::mutex> lk(m_);
                cv_.wait(lk, [this] { return !running_ || !queue_.empty(); });
                batch.swap(queue_);
                if (batch.empty() && !running_)
                    return;
            }
            for (const auto &l : batch)
                WriteLine(l);
            batch.clear();
            std::fflush(stdout); // 한 묶음에 한 번만
            if (file_)
                std::fflush(file_);
        }
    }

    std::mutex m_;
    std::condition_variable cv_;
    std::deque<std::string> queue_;
    std::thread thread_;
    bool running_ = false;
    FILE *file_ = nullptr;
    std::atomic<long long> dropped_{0};
};
} // namespace slog

extern slog::Logger g_log;

#define LOG_DEBUG(...) g_log.Write(slog::Debug, __VA_ARGS__)
#define LOG_INFO(...) g_log.Write(slog::Info, __VA_ARGS__)
#define LOG_WARN(...) g_log.Write(slog::Warn, __VA_ARGS__)
#define LOG_ERROR(...) g_log.Write(slog::Error, __VA_ARGS__)
