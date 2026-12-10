#pragma once

// 게임 DB 인터페이스 (Windows 없이 컴파일된다)
//
//  - IDatabase: 플레이어 기록 불러오기 / 게임 결과 저장. DB 스레드(DBWorker)에서만 부른다.
//  - MemoryDatabase: DB 서버 없이 돌릴 때 (기본값). --db-latency-ms 로 느린 DB 를 흉내 낼 수 있다.
//  - OdbcDatabase (OdbcDatabase.h): 실제 DB (SQL Server / MySQL, ODBC 연결 문자열)

#include <chrono>
#include <map>
#include <mutex>
#include <string>
#include <thread>

namespace db
{
// 플레이어 한 명의 누적 기록
struct PlayerRecord
{
    std::string name;
    int playCount = 0;          // 끝까지 플레이했거나 중간에 나간 게임 수
    int clears = 0;             // 보스를 잡은 게임 수
    int bestClearSeconds = 0;   // 가장 빠른 클리어 (0: 기록 없음)
    long long totalPlaySeconds = 0;
    bool created = false;       // 이번에 처음 만든 기록이면 true
};

// 게임 하나가 끝났을 때 (플레이어가 게임에서 나갈 때) 저장하는 결과
struct SessionResult
{
    std::string name;
    int playSeconds = 0;
    bool cleared = false;
    int clearSeconds = 0; // cleared 일 때만
};

class IDatabase
{
public:
    virtual ~IDatabase() = default;
    virtual const char *Kind() const = 0;
    // 연결 (끊겼을 때 다시 부를 수 있다)
    virtual bool Open(std::string &error) = 0;
    // 이름으로 찾고, 없으면 새로 만든다
    virtual bool LoadOrCreatePlayer(const std::string &name, PlayerRecord &out, std::string &error) = 0;
    virtual bool SaveSession(const SessionResult &result, std::string &error) = 0;
};

// 결과 하나를 기록에 반영하는 규칙 (MemoryDatabase 와 SQL 이 같은 규칙을 따른다)
inline void Apply(PlayerRecord &r, const SessionResult &s)
{
    r.playCount += 1;
    r.totalPlaySeconds += s.playSeconds;
    if (s.cleared)
    {
        r.clears += 1;
        if (s.clearSeconds > 0 && (r.bestClearSeconds == 0 || s.clearSeconds < r.bestClearSeconds))
            r.bestClearSeconds = s.clearSeconds;
    }
}

class MemoryDatabase : public IDatabase
{
public:
    explicit MemoryDatabase(int latency_ms = 0) : latencyMs_(latency_ms) {}

    const char *Kind() const override { return "memory"; }
    bool Open(std::string &) override { return true; }

    bool LoadOrCreatePlayer(const std::string &name, PlayerRecord &out, std::string &) override
    {
        Wait();
        std::lock_guard<std::mutex> lg(m_);
        auto it = players_.find(name);
        if (it == players_.end())
        {
            PlayerRecord r;
            r.name = name;
            it = players_.emplace(name, r).first;
            out = it->second;
            out.created = true;
            return true;
        }
        out = it->second;
        out.created = false;
        return true;
    }

    bool SaveSession(const SessionResult &s, std::string &) override
    {
        Wait();
        std::lock_guard<std::mutex> lg(m_);
        PlayerRecord &r = players_[s.name];
        r.name = s.name;
        Apply(r, s);
        return true;
    }

private:
    void Wait() const
    {
        if (latencyMs_ > 0)
            std::this_thread::sleep_for(std::chrono::milliseconds(latencyMs_));
    }

    int latencyMs_;
    std::mutex m_;
    std::map<std::string, PlayerRecord> players_;
};
} // namespace db
