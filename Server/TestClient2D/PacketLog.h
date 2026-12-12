#pragma once

// 패킷 테스터의 핵심 (Windows 없이 컴파일된다. 창은 PacketTesterWindow.h)
//
//  - 보내고 받은 패킷을 기록하고, 종류와 내용을 사람이 읽을 수 있게 풀어 쓴다.
//  - 보낼 패킷을 템플릿으로 만들고, 16진수 문자열로 고쳐서 보낼 수 있게 한다.
//  - 기록을 파일에 남긴다.
//
// 클라이언트 -> 서버와 서버 -> 클라이언트의 패킷 번호가 겹치므로(예: 3 은 CS_READY 이자 SC_LOBBY)
// 항상 방향과 함께 해석한다.

#include "ProtocolShim.h"

#include <cstdarg>
#ifdef _MSC_VER
#include <share.h>
#endif
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <string>
#include <vector>

namespace packettester
{
// MSVC 는 fopen 에 C4996 경고를 낸다. fopen_s 는 파일을 독점으로 열어 기록 중에 다른 프로그램이 읽지 못하므로
// _fsopen + _SH_DENYWR (쓰기만 막고 읽기는 허용)
inline FILE *OpenForWrite(const std::string &path)
{
#ifdef _MSC_VER
    return _fsopen(path.c_str(), "w", _SH_DENYWR);
#else
    return std::fopen(path.c_str(), "w");
#endif
}

struct Entry
{
    unsigned long long id = 0;     // 기록 순서
    unsigned long long timeMs = 0; // 기록 시작부터 지난 시간
    bool outgoing = false;         // true: 클라이언트 -> 서버
    int type = -1;
    int size = 0;
    std::vector<unsigned char> bytes;
};

// ---------------------------------------------------------------- 16진수

inline std::string ToHex(const unsigned char *p, size_t n)
{
    static const char kDigits[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(n * 3);
    for (size_t i = 0; i < n; ++i)
    {
        if (i > 0)
            out += (i % 16 == 0) ? '\n' : ' ';
        out += kDigits[p[i] >> 4];
        out += kDigits[p[i] & 15];
    }
    return out;
}

inline std::string ToHex(const std::vector<unsigned char> &v) { return ToHex(v.data(), v.size()); }

// 오프셋 | 16진수 | 글자 형식의 덤프
inline std::string HexDump(const std::vector<unsigned char> &v)
{
    std::string out;
    char line[100];
    for (size_t off = 0; off < v.size(); off += 16)
    {
        int pos = std::snprintf(line, sizeof(line), "%04zx  ", off);
        for (size_t i = 0; i < 16; ++i)
        {
            if (off + i < v.size())
                pos += std::snprintf(line + pos, sizeof(line) - pos, "%02X ", v[off + i]);
            else
                pos += std::snprintf(line + pos, sizeof(line) - pos, "   ");
            if (i == 7)
                pos += std::snprintf(line + pos, sizeof(line) - pos, " ");
        }
        pos += std::snprintf(line + pos, sizeof(line) - pos, " ");
        for (size_t i = 0; i < 16 && off + i < v.size(); ++i)
        {
            const unsigned char c = v[off + i];
            line[pos++] = (c >= 0x20 && c < 0x7f) ? static_cast<char>(c) : '.';
        }
        line[pos] = 0;
        out += line;
        out += '\n';
    }
    return out;
}

// "0C 00 00 00", "0x0c,0x00", "0c000000" 모두 받는다. 공백, 쉼표, 줄바꿈, 0x 는 무시.
inline bool ParseHex(const std::string &text, std::vector<unsigned char> &out, std::string &error)
{
    out.clear();
    int high = -1;
    for (size_t i = 0; i < text.size(); ++i)
    {
        const char c = text[i];
        if (c == ' ' || c == ',' || c == '\n' || c == '\r' || c == '\t')
            continue;
        if (c == '0' && i + 1 < text.size() && (text[i + 1] == 'x' || text[i + 1] == 'X') && high < 0)
        {
            ++i;
            continue;
        }
        int v;
        if (c >= '0' && c <= '9')
            v = c - '0';
        else if (c >= 'a' && c <= 'f')
            v = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F')
            v = c - 'A' + 10;
        else
        {
            error = std::string("not a hex digit: '") + c + "'";
            return false;
        }
        if (high < 0)
            high = v;
        else
        {
            out.push_back(static_cast<unsigned char>(high * 16 + v));
            high = -1;
        }
    }
    if (high >= 0)
    {
        error = "odd number of hex digits";
        return false;
    }
    if (out.empty())
    {
        error = "no bytes";
        return false;
    }
    return true;
}

// 앞 4바이트(size)를 실제 길이로 맞춘다
inline void FixSizeField(std::vector<unsigned char> &bytes)
{
    if (bytes.size() < sizeof(int))
        return;
    const int n = static_cast<int>(bytes.size());
    std::memcpy(bytes.data(), &n, sizeof(int));
}

// ---------------------------------------------------------------- 패킷 이름과 내용

inline const char *TypeName(bool outgoing, int type)
{
    if (outgoing)
    {
        switch (type)
        {
        case CS_INGAME_PACKET: return "CS_INGAME";
        case CS_LOBBY_PACKET: return "CS_LOBBY";
        case CS_READY_PACKET: return "CS_READY";
        case CS_LOGIN_PACKET: return "CS_LOGIN";
        case CS_SHOOT_PACKET: return "CS_SHOOT";
        case CS_RECONNECT_PACKET: return "CS_RECONNECT";
        default: return "CS_?";
        }
    }
    switch (type)
    {
    case SC_LOBBY_PACKET: return "SC_LOBBY";
    case SC_LOBBY_TO_GAME_PACKET: return "SC_LOBBY_TO_GAME";
    case SC_GAME_START_PACKET: return "SC_GAME_START";
    case SC_SNAPSHOT_PACKET: return "SC_SNAPSHOT";
    case SC_OBJECT_PACKET: return "SC_OBJECT";
    case SC_SHOT_PACKET: return "SC_SHOT";
    case SC_ITEM_PACKET: return "SC_ITEM";
    case SC_GAME_END_PACKET: return "SC_GAME_END";
    case SC_SESSION_PACKET: return "SC_SESSION";
    case SC_RECONNECT_RESULT_PACKET: return "SC_RECONNECT_RESULT";
    default: return "SC_?";
    }
}

inline const char *WeaponText(int w)
{
    switch (w)
    {
    case WeaponRifle: return "rifle";
    case WeaponSniper: return "sniper";
    case WeaponShotgun: return "shotgun";
    default: return "?";
    }
}

inline const char *StateText(int s)
{
    switch (s)
    {
    case NoneState: return "none";
    case Moving: return "moving";
    case Attacking: return "attacking";
    case Hit: return "chasing";
    case Dead: return "dead";
    case Interacting: return "interacting";
    default: return "?";
    }
}

namespace detail
{
template <class T> bool As(const std::vector<unsigned char> &b, T &out)
{
    if (b.size() != sizeof(T))
        return false;
    std::memcpy(&out, b.data(), sizeof(T));
    return true;
}

inline std::string Format(const char *fmt, ...)
{
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    return buf;
}

inline std::string Name(const char (&name)[MAX_NUM_NAME])
{
    size_t n = 0;
    while (n < MAX_NUM_NAME && name[n] != 0)
        ++n;
    return std::string(name, n);
}

inline std::string Keys(const KeyInput &k)
{
    std::string s;
    const struct
    {
        bool on;
        char c;
    } keys[] = {{k.Key_W, 'W'}, {k.Key_A, 'A'}, {k.Key_S, 'S'}, {k.Key_D, 'D'}, {k.Key_R, 'R'},
                {k.Key_E, 'E'}, {k.Key_Q, 'Q'}, {k.Key_B, 'B'}, {k.Key_N, 'N'}, {k.Key_M, 'M'}};
    for (const auto &key : keys)
        if (key.on)
            s += key.c;
    return s.empty() ? "-" : s;
}
} // namespace detail

// 한 줄 요약. 크기가 맞지 않으면 그렇게 적는다.
inline std::string Summary(const Entry &e)
{
    using detail::Format;
    const std::vector<unsigned char> &b = e.bytes;
    const int header_size = e.bytes.size() >= 4 ? [&] { int s; std::memcpy(&s, b.data(), 4); return s; }() : -1;
    std::string mismatch;
    if (header_size != static_cast<int>(b.size()))
        mismatch = Format(" [size field %d != %zu bytes]", header_size, b.size());

    if (e.outgoing)
    {
        if (e.type == CS_INGAME_PACKET || e.type == CS_SHOOT_PACKET)
        {
            cs_ingame_packet p;
            if (!detail::As(b, p))
                return Format("expected %zu bytes", sizeof(cs_ingame_packet)) + mismatch;
            std::string s = Format("keys %s look (%.2f, %.2f, %.2f) cam (%.2f, %.2f, %.2f)",
                                   detail::Keys(p.input).c_str(), p.lookDirection.x, p.lookDirection.y,
                                   p.lookDirection.z, p.cameraLook.x, p.cameraLook.y, p.cameraLook.z);
            if (p.item.doSend)
                s += Format(" item request chest %d item %d", p.item.chestId, p.item.itemId);
            return s + mismatch;
        }
        cs_lobby_packet p;
        if (!detail::As(b, p))
            return Format("expected %zu bytes for a lobby packet", sizeof(cs_lobby_packet)) + mismatch;
        return Format("name \"%s\" ready %d weapon %s", detail::Name(p.name).c_str(), p.isReady ? 1 : 0,
                      WeaponText(p.weaponType)) +
               mismatch;
    }

    switch (e.type)
    {
    case SC_LOBBY_PACKET:
    case SC_LOBBY_TO_GAME_PACKET:
    {
        sc_lobby_packet p;
        if (!detail::As(b, p))
            return "unexpected size" + mismatch;
        std::string s;
        for (const auto &info : p.infos)
        {
            if (info.name[0] == 0)
                continue;
            if (!s.empty())
                s += ", ";
            s += detail::Name(info.name) + (info.isReady ? "(ready)" : "");
        }
        return (s.empty() ? std::string("empty lobby") : s) + mismatch;
    }
    case SC_GAME_START_PACKET:
    {
        sc_game_start_packet p;
        if (!detail::As(b, p))
            return "unexpected size" + mismatch;
        return Format("my index %d, zone %d, initial state of %d monsters and %d objects", p.playerIndex,
                      p.zoneNumber, MAX_NUM_OBJECT, MAX_NUM_INTERACTION);
    }
    case SC_SNAPSHOT_PACKET:
    {
        sc_snapshot_header h;
        if (b.size() < sizeof(h))
            return "shorter than the snapshot header" + mismatch;
        std::memcpy(&h, b.data(), sizeof(h));
        return Format("tick %u zone %d, %d monsters changed, %d projectiles, %d stones", h.tick, h.zoneNumber,
                      h.npcCount, h.attackCount, h.stoneCount) +
               mismatch;
    }
    case SC_OBJECT_PACKET:
    {
        sc_object_packet p;
        if (!detail::As(b, p))
            return "unexpected size" + mismatch;
        int items = 0;
        for (const auto &it : p.object.items)
            items += it.isAlive ? 1 : 0;
        return Format("object %d %s, %d items left", p.id, p.object.isInteracting ? "open" : "closed", items);
    }
    case SC_SHOT_PACKET:
    {
        sc_shot_packet p;
        if (!detail::As(b, p))
            return "unexpected size" + mismatch;
        std::string s = Format("player %d hit:", p.playerIndex);
        for (const auto &bl : p.bullet)
            if (bl.isInUse)
                s += Format(" %s(%.0f, %.0f, %.0f)", bl.type == NPCType ? "monster" : "wall", bl.position.x,
                            bl.position.y, bl.position.z);
        return s;
    }
    case SC_ITEM_PACKET:
    {
        sc_item_packet p;
        if (!detail::As(b, p))
            return "unexpected size" + mismatch;
        return Format("player %d got item %d", p.playerIndex, p.item);
    }
    case SC_GAME_END_PACKET:
    {
        sc_game_end_packet p;
        if (!detail::As(b, p))
            return "unexpected size" + mismatch;
        return Format("play time %d s", p.playTime);
    }
    default: return "unknown type" + mismatch;
    }
}

// 여러 줄 상세: 필드 전체와 16진수 덤프
inline std::string Detail(const Entry &e)
{
    using detail::Format;
    std::string s = Format("#%llu  %.3f s  %s  %s (type %d)  %d bytes\n", e.id, e.timeMs / 1000.0,
                           e.outgoing ? "client -> server" : "server -> client", TypeName(e.outgoing, e.type), e.type,
                           e.size);
    s += Summary(e) + "\n";

    if (!e.outgoing && e.type == SC_SNAPSHOT_PACKET && e.bytes.size() >= sizeof(sc_snapshot_header))
    {
        sc_snapshot_header h;
        std::memcpy(&h, e.bytes.data(), sizeof(h));
        for (int i = 0; i < MAX_NUM_PLAYER; ++i)
        {
            const net_player &p = h.players[i];
            s += Format("  player %d  pos (%.1f, %.1f, %.1f)  hp %d/%d  ammo %d%s  %s\n", i, p.position.x,
                        p.position.y, p.position.z, p.healthPoints, p.maxHealthPoints, p.ammoCount,
                        p.isReloading ? " (reloading)" : "", StateText(p.state));
        }
        const size_t expected = sizeof(h) + sizeof(net_npc) * h.npcCount +
                                sizeof(net_projectile) * (static_cast<size_t>(h.attackCount) + h.stoneCount);
        if (expected == e.bytes.size())
        {
            const unsigned char *cur = e.bytes.data() + sizeof(h);
            for (int i = 0; i < h.npcCount; ++i, cur += sizeof(net_npc))
            {
                net_npc n;
                std::memcpy(&n, cur, sizeof(n));
                s += Format("  monster %d  pos (%.1f, %.1f, %.1f)  hp %d  %s%s\n", n.id, n.position.x, n.position.y,
                            n.position.z, n.healthPoints, StateText(n.state), n.isAttack ? " attacking" : "");
            }
            for (int i = 0; i < h.attackCount + h.stoneCount; ++i, cur += sizeof(net_projectile))
            {
                net_projectile pr;
                std::memcpy(&pr, cur, sizeof(pr));
                s += Format("  %s %d  pos (%.1f, %.1f, %.1f)\n", i < h.attackCount ? "projectile" : "stone",
                            pr.index, pr.position.x, pr.position.y, pr.position.z);
            }
        }
        else
            s += Format("  (size %zu does not match the counts: expected %zu)\n", e.bytes.size(), expected);
    }
    s += "\n" + HexDump(e.bytes);
    return s;
}

// 목록 / 파일 한 줄
inline std::string Line(const Entry &e)
{
    return detail::Format("%9.3f  %s  %-17s %5d  ", e.timeMs / 1000.0, e.outgoing ? "->" : "<-",
                          TypeName(e.outgoing, e.type), e.size) +
           Summary(e);
}

// ---------------------------------------------------------------- 보낼 패킷 템플릿

struct Template
{
    const char *name;
    const char *help;
};

// 템플릿 번호는 MakeTemplate 의 kind 와 같다
inline const std::vector<Template> &Templates()
{
    static const std::vector<Template> list = {
        {"CS_LOBBY  - login / lobby (name, not ready)", "First packet after connecting logs in; later ones update the lobby."},
        {"CS_READY  - ready with the current weapon", "All four ready starts the game."},
        {"CS_INGAME - no keys (idle input)", "In game: applied by the server, no reply (state comes in snapshots)."},
        {"CS_INGAME - W (walk along look)", "Walks one input's worth along look (1, 0, 0)."},
        {"CS_SHOOT  - fire along (1, 0, 0)", "Shoots once if the weapon is ready."},
        {"CS_INGAME - item request (chest 0, item 0)", "Validation test: the server ignores requests for closed or far chests."},
        {"Bad: 8-byte packet (size and type only)", "Validation test: the server drops packets of the wrong size."},
        {"Bad: size field 0", "Validation test: a size of 0 used to make the old server loop forever."},
    };
    return list;
}

inline std::vector<unsigned char> Bytes(const void *p, size_t n)
{
    const unsigned char *b = static_cast<const unsigned char *>(p);
    return std::vector<unsigned char>(b, b + n);
}

inline std::vector<unsigned char> MakeTemplate(int kind, const std::string &name, WEAPON_TYPE weapon, int my_index)
{
    cs_lobby_packet lobby;
    std::memset(&lobby, 0, sizeof(lobby));
    lobby.size = sizeof(lobby);
    std::snprintf(lobby.name, sizeof(lobby.name), "%s", name.c_str());
    lobby.weaponType = weapon;

    cs_ingame_packet in;
    std::memset(static_cast<void *>(&in), 0, sizeof(in));
    in.size = sizeof(in);
    in.type = CS_INGAME_PACKET;
    in.playerId = my_index < 0 ? 0 : my_index;
    in.lookDirection = Vector3{1, 0, 0};
    in.cameraLook = Vector3{1, 0, 0};

    switch (kind)
    {
    case 0:
        lobby.type = CS_LOBBY_PACKET;
        return Bytes(&lobby, sizeof(lobby));
    case 1:
        lobby.type = CS_READY_PACKET;
        lobby.isReady = true;
        return Bytes(&lobby, sizeof(lobby));
    case 2: return Bytes(&in, sizeof(in));
    case 3:
        in.input.Key_W = true;
        return Bytes(&in, sizeof(in));
    case 4:
        in.type = CS_SHOOT_PACKET;
        return Bytes(&in, sizeof(in));
    case 5:
        in.item.doSend = true;
        in.item.chestId = 0;
        in.item.itemId = 0;
        return Bytes(&in, sizeof(in));
    case 6:
    {
        const int bad[2] = {8, CS_INGAME_PACKET};
        return Bytes(bad, sizeof(bad));
    }
    default:
    {
        const int bad[2] = {0, CS_INGAME_PACKET};
        return Bytes(bad, sizeof(bad));
    }
    }
}

// ---------------------------------------------------------------- 기록

class PacketLog
{
public:
    explicit PacketLog(size_t capacity = 5000) : capacity_(capacity) {}
    ~PacketLog() { CloseFile(); }

    // 기록 시작 시각을 기준으로 시간을 적는다
    void SetStartTime(unsigned long long now_ms) { start_ms_ = now_ms; }

    // 패킷 하나를 기록하고 기록된 항목을 돌려준다. 파일에는 필터를 통과한 것만 적는다.
    const Entry &Add(bool outgoing, const unsigned char *p, int n, unsigned long long now_ms)
    {
        Entry e;
        e.id = ++next_id_;
        e.timeMs = now_ms >= start_ms_ ? now_ms - start_ms_ : 0;
        e.outgoing = outgoing;
        e.size = n;
        if (n >= 8)
            std::memcpy(&e.type, p + 4, sizeof(int));
        e.bytes.assign(p, p + n);
        ++counts_[outgoing ? 1 : 0][TypeSlot(e.type)];
        bytes_[outgoing ? 1 : 0] += n;
        entries_.push_back(std::move(e));
        if (entries_.size() > capacity_)
            entries_.pop_front();
        const Entry &added = entries_.back();
        if (file_ && Visible(added))
        {
            const std::string line = Line(added);
            std::fprintf(file_, "%s\n", line.c_str());
            if (record_hex_)
                std::fprintf(file_, "           %s\n", ToHex(added.bytes).c_str());
            std::fflush(file_);
        }
        return added;
    }

    // 필터: 스냅샷은 초당 30개라 기본으로 숨긴다
    bool showSnapshots = false;
    bool Visible(const Entry &e) const { return showSnapshots || e.outgoing || e.type != SC_SNAPSHOT_PACKET; }

    const std::deque<Entry> &Entries() const { return entries_; }
    void Clear() { entries_.clear(); }
    long long Count(bool outgoing, int type) const { return counts_[outgoing ? 1 : 0][TypeSlot(type)]; }
    long long Bytes(bool outgoing) const { return bytes_[outgoing ? 1 : 0]; }

    // 파일 기록 (보이는 패킷만, record_hex 면 16진수도)
    bool OpenFile(const std::string &path, bool record_hex = true)
    {
        CloseFile();
        file_ = OpenForWrite(path);
        if (!file_)
            return false;
        path_ = path;
        record_hex_ = record_hex;
        std::fprintf(file_, "# BOBY packet log: time(s)  direction  type  size  summary\n");
        std::fflush(file_);
        return true;
    }
    void CloseFile()
    {
        if (file_)
            std::fclose(file_);
        file_ = nullptr;
    }
    bool Recording() const { return file_ != nullptr; }
    const std::string &FilePath() const { return path_; }

    // 지금 목록(보이는 것)을 파일 하나에 저장
    bool SaveVisible(const std::string &path) const
    {
        FILE *f = OpenForWrite(path);
        if (!f)
            return false;
        for (const auto &e : entries_)
            if (Visible(e))
                std::fprintf(f, "%s\n           %s\n", Line(e).c_str(), ToHex(e.bytes).c_str());
        std::fclose(f);
        return true;
    }

private:
    static int TypeSlot(int type) { return type >= 0 && type < 16 ? type : 15; }

    size_t capacity_;
    std::deque<Entry> entries_;
    unsigned long long next_id_ = 0;
    unsigned long long start_ms_ = 0;
    long long counts_[2][16] = {};
    long long bytes_[2] = {};
    FILE *file_ = nullptr;
    std::string path_;
    bool record_hex_ = true;
};
} // namespace packettester
