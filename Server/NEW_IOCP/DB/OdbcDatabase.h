#pragma once

// 실제 DB (ODBC). SQL Server 와 MySQL 을 지원한다.
//
//   TCPServer --db "odbc:Driver={ODBC Driver 17 for SQL Server};Server=(localdb)\MSSQLLocalDB;Trusted_Connection=yes;"
//
//  - 연결하면 DBMS 이름(SQLGetInfo)을 보고 그 문법으로 테이블이 없으면 만든다 (DB/schema_*.sql 과 같은 내용).
//  - 데이터 쿼리는 두 DBMS 에서 같은 SQL 을 쓴다. 값은 모두 매개변수(?)로 넘긴다 (SQL 인젝션 방지).
//  - DBWorker 의 DB 스레드 하나에서만 쓴다 (연결 하나, 쿼리마다 문장 핸들을 새로 만든다).

#include "Database.h"

#include <sql.h>
#include <sqlext.h>

#include <string>
#include <vector>

namespace db
{
class OdbcDatabase : public IDatabase
{
public:
    explicit OdbcDatabase(std::string connection_string) : connection_(std::move(connection_string)) {}
    ~OdbcDatabase() override { Close(); }

    const char *Kind() const override { return dbms_.empty() ? "odbc" : dbms_.c_str(); }

    bool Open(std::string &error) override
    {
        Close();
        if (!Ok(SQLAllocHandle(SQL_HANDLE_ENV, SQL_NULL_HANDLE, &env_)))
            return Fail(error, "SQLAllocHandle(ENV) failed");
        SQLSetEnvAttr(env_, SQL_ATTR_ODBC_VERSION, reinterpret_cast<SQLPOINTER>(SQL_OV_ODBC3), 0);
        if (!Ok(SQLAllocHandle(SQL_HANDLE_DBC, env_, &dbc_)))
            return Fail(error, "SQLAllocHandle(DBC) failed");
        SQLSetConnectAttr(dbc_, SQL_LOGIN_TIMEOUT, reinterpret_cast<SQLPOINTER>(5), 0);
        std::vector<SQLCHAR> conn(connection_.begin(), connection_.end());
        conn.push_back(0);
        SQLCHAR out[1024];
        SQLSMALLINT out_len = 0;
        const SQLRETURN r = SQLDriverConnect(dbc_, nullptr, conn.data(), SQL_NTS, out, sizeof(out), &out_len,
                                             SQL_DRIVER_NOPROMPT);
        if (!Ok(r))
        {
            error = "connect failed: " + Diag(SQL_HANDLE_DBC, dbc_);
            Close();
            return false;
        }
        SQLCHAR name[128] = {};
        SQLSMALLINT name_len = 0;
        SQLGetInfo(dbc_, SQL_DBMS_NAME, name, sizeof(name), &name_len);
        dbms_ = reinterpret_cast<char *>(name);
        mysql_ = dbms_.find("MySQL") != std::string::npos || dbms_.find("MariaDB") != std::string::npos;
        if (!EnsureSchema(error))
        {
            Close();
            return false;
        }
        return true;
    }

    bool LoadOrCreatePlayer(const std::string &name, PlayerRecord &out, std::string &error) override
    {
        out = PlayerRecord();
        out.name = name;
        Statement st(dbc_);
        if (!st)
            return Fail(error, "not connected");
        st.BindText(1, name);
        if (!Exec(st, "SELECT play_count, clears, best_clear_seconds, total_play_seconds FROM players WHERE name = ?",
                  error))
            return false;
        SQLINTEGER play = 0, clears = 0, best = 0;
        SQLBIGINT total = 0;
        SQLLEN ind[4];
        SQLBindCol(st.h, 1, SQL_C_SLONG, &play, 0, &ind[0]);
        SQLBindCol(st.h, 2, SQL_C_SLONG, &clears, 0, &ind[1]);
        SQLBindCol(st.h, 3, SQL_C_SLONG, &best, 0, &ind[2]);
        SQLBindCol(st.h, 4, SQL_C_SBIGINT, &total, 0, &ind[3]);
        const SQLRETURN f = SQLFetch(st.h);
        if (Ok(f))
        {
            out.playCount = play;
            out.clears = clears;
            out.bestClearSeconds = best;
            out.totalPlaySeconds = total;
            return true;
        }
        if (f != SQL_NO_DATA)
            return Fail(error, "fetch failed: " + Diag(SQL_HANDLE_STMT, st.h));

        // 처음 온 플레이어
        Statement ins(dbc_);
        ins.BindText(1, name);
        if (!Exec(ins, "INSERT INTO players (name, play_count, clears, best_clear_seconds, total_play_seconds) "
                       "VALUES (?, 0, 0, 0, 0)",
                  error))
            return false;
        out.created = true;
        return true;
    }

    bool SaveSession(const SessionResult &s, std::string &error) override
    {
        const SQLINTEGER cleared = s.cleared ? 1 : 0;
        const SQLINTEGER best = s.cleared ? s.clearSeconds : 0;
        const SQLBIGINT play = s.playSeconds;
        {
            // 누적 기록 (MemoryDatabase 의 Apply 와 같은 규칙)
            Statement up(dbc_);
            if (!up)
                return Fail(error, "not connected");
            up.BindBigInt(1, play);
            up.BindInt(2, cleared);
            up.BindInt(3, best);
            up.BindInt(4, best);
            up.BindInt(5, best);
            up.BindText(6, s.name);
            if (!Exec(up,
                      "UPDATE players SET play_count = play_count + 1, total_play_seconds = total_play_seconds + ?, "
                      "clears = clears + ?, best_clear_seconds = CASE WHEN ? > 0 AND (best_clear_seconds = 0 OR ? < "
                      "best_clear_seconds) THEN ? ELSE best_clear_seconds END, last_played = CURRENT_TIMESTAMP "
                      "WHERE name = ?",
                      error))
                return false;
            SQLLEN rows = 0;
            SQLRowCount(up.h, &rows);
            if (rows == 0)
            {
                // 로그인 기록 없이 저장하는 경우 (예: 로그인 때 DB 가 내려가 있었음): 새로 만든다
                PlayerRecord r;
                Apply(r, s);
                Statement ins(dbc_);
                ins.BindText(1, s.name);
                const SQLINTEGER p = r.playCount, c = r.clears, b = r.bestClearSeconds;
                const SQLBIGINT t = r.totalPlaySeconds;
                ins.BindInt(2, p);
                ins.BindInt(3, c);
                ins.BindInt(4, b);
                ins.BindBigInt(5, t);
                if (!Exec(ins, "INSERT INTO players (name, play_count, clears, best_clear_seconds, total_play_seconds) "
                               "VALUES (?, ?, ?, ?, ?)",
                          error))
                    return false;
            }
        }
        // 게임 한 판의 기록
        Statement hist(dbc_);
        const SQLINTEGER play_int = s.playSeconds, clear_s = s.cleared ? s.clearSeconds : 0;
        hist.BindText(1, s.name);
        hist.BindInt(2, play_int);
        hist.BindInt(3, cleared);
        hist.BindInt(4, clear_s);
        return Exec(hist, "INSERT INTO game_sessions (name, play_seconds, cleared, clear_seconds) VALUES (?, ?, ?, ?)",
                    error);
    }

private:
    // 문장 핸들 하나 (쿼리마다 만들고 버린다). 바인딩한 값은 실행이 끝날 때까지 살아 있어야 해서 여기 보관한다.
    struct Statement
    {
        SQLHSTMT h = SQL_NULL_HSTMT;
        std::vector<std::string> texts;
        std::vector<SQLINTEGER> ints;
        std::vector<SQLBIGINT> bigs;
        std::vector<SQLLEN> lens;
        explicit Statement(SQLHDBC dbc)
        {
            texts.reserve(8);
            ints.reserve(8);
            bigs.reserve(8);
            lens.reserve(8);
            if (dbc != SQL_NULL_HDBC && !Ok(SQLAllocHandle(SQL_HANDLE_STMT, dbc, &h)))
                h = SQL_NULL_HSTMT;
        }
        ~Statement()
        {
            if (h != SQL_NULL_HSTMT)
                SQLFreeHandle(SQL_HANDLE_STMT, h);
        }
        explicit operator bool() const { return h != SQL_NULL_HSTMT; }
        void BindText(SQLUSMALLINT i, const std::string &v)
        {
            texts.push_back(v);
            lens.push_back(SQL_NTS);
            std::string &t = texts.back();
            SQLBindParameter(h, i, SQL_PARAM_INPUT, SQL_C_CHAR, SQL_VARCHAR, 32, 0, &t[0],
                             static_cast<SQLLEN>(t.size() + 1), &lens.back());
        }
        void BindInt(SQLUSMALLINT i, SQLINTEGER v)
        {
            ints.push_back(v);
            lens.push_back(0);
            SQLBindParameter(h, i, SQL_PARAM_INPUT, SQL_C_SLONG, SQL_INTEGER, 0, 0, &ints.back(), 0, &lens.back());
        }
        void BindBigInt(SQLUSMALLINT i, SQLBIGINT v)
        {
            bigs.push_back(v);
            lens.push_back(0);
            SQLBindParameter(h, i, SQL_PARAM_INPUT, SQL_C_SBIGINT, SQL_BIGINT, 0, 0, &bigs.back(), 0, &lens.back());
        }
    };

    static bool Ok(SQLRETURN r) { return r == SQL_SUCCESS || r == SQL_SUCCESS_WITH_INFO; }
    static bool Fail(std::string &error, const std::string &why)
    {
        error = why;
        return false;
    }

    static std::string Diag(SQLSMALLINT type, SQLHANDLE h)
    {
        SQLCHAR state[6] = {}, msg[512] = {};
        SQLINTEGER native = 0;
        SQLSMALLINT len = 0;
        if (h == SQL_NULL_HANDLE || !Ok(SQLGetDiagRec(type, h, 1, state, &native, msg, sizeof(msg), &len)))
            return "unknown ODBC error";
        return std::string(reinterpret_cast<char *>(state)) + " " + reinterpret_cast<char *>(msg);
    }

    bool Exec(Statement &st, const char *sql, std::string &error)
    {
        std::vector<SQLCHAR> text(sql, sql + std::char_traits<char>::length(sql) + 1);
        const SQLRETURN r = SQLExecDirect(st.h, text.data(), SQL_NTS);
        if (Ok(r) || r == SQL_NO_DATA) // UPDATE 가 0 행이면 SQL_NO_DATA
            return true;
        error = Diag(SQL_HANDLE_STMT, st.h);
        return false;
    }

    bool Run(const char *sql, std::string &error)
    {
        Statement st(dbc_);
        return st && Exec(st, sql, error);
    }

    bool EnsureSchema(std::string &error)
    {
        if (mysql_)
            return Run("CREATE TABLE IF NOT EXISTS players (name VARCHAR(32) NOT NULL PRIMARY KEY, "
                       "play_count INT NOT NULL DEFAULT 0, clears INT NOT NULL DEFAULT 0, "
                       "best_clear_seconds INT NOT NULL DEFAULT 0, total_play_seconds BIGINT NOT NULL DEFAULT 0, "
                       "created_at TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP, last_played TIMESTAMP NULL)",
                       error) &&
                   Run("CREATE TABLE IF NOT EXISTS game_sessions (id BIGINT NOT NULL AUTO_INCREMENT PRIMARY KEY, "
                       "name VARCHAR(32) NOT NULL, play_seconds INT NOT NULL, cleared TINYINT NOT NULL, "
                       "clear_seconds INT NOT NULL, ended_at TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP, "
                       "INDEX ix_game_sessions_name (name))",
                       error);
        return Run("IF OBJECT_ID(N'dbo.players', N'U') IS NULL CREATE TABLE dbo.players (name NVARCHAR(32) NOT NULL "
                   "PRIMARY KEY, play_count INT NOT NULL DEFAULT 0, clears INT NOT NULL DEFAULT 0, best_clear_seconds "
                   "INT NOT NULL DEFAULT 0, total_play_seconds BIGINT NOT NULL DEFAULT 0, created_at DATETIME2 NOT "
                   "NULL DEFAULT SYSUTCDATETIME(), last_played DATETIME2 NULL)",
                   error) &&
               Run("IF OBJECT_ID(N'dbo.game_sessions', N'U') IS NULL CREATE TABLE dbo.game_sessions (id BIGINT "
                   "IDENTITY(1,1) NOT NULL PRIMARY KEY, name NVARCHAR(32) NOT NULL, play_seconds INT NOT NULL, "
                   "cleared BIT NOT NULL, clear_seconds INT NOT NULL, ended_at DATETIME2 NOT NULL DEFAULT "
                   "SYSUTCDATETIME(), INDEX ix_game_sessions_name (name))",
                   error);
    }

    void Close()
    {
        if (dbc_ != SQL_NULL_HDBC)
        {
            SQLDisconnect(dbc_);
            SQLFreeHandle(SQL_HANDLE_DBC, dbc_);
            dbc_ = SQL_NULL_HDBC;
        }
        if (env_ != SQL_NULL_HENV)
        {
            SQLFreeHandle(SQL_HANDLE_ENV, env_);
            env_ = SQL_NULL_HENV;
        }
    }

    std::string connection_;
    std::string dbms_;
    bool mysql_ = false;
    SQLHENV env_ = SQL_NULL_HENV;
    SQLHDBC dbc_ = SQL_NULL_HDBC;
};
} // namespace db
