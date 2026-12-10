#pragma once

// 게임 중 패킷 <-> 전체 상태 (서버, Veles, TestClient2D 공용)
//
//  - 서버: EncodeSnapshot 으로 가변 길이 스냅샷을 만든다.
//  - 클라이언트: GameStateBuilder 에 받은 패킷을 넣으면 GameState(전체 상태)가 갱신된다.
//    게임 화면 코드는 패킷 종류를 몰라도 GameState 만 읽으면 된다.
//
// Protocol.h 와 같은 규칙: 포함하기 전에 Vector3 가 선언되어 있어야 한다. Windows 헤더 없이 컴파일된다.

#include "Protocol.h"

#include <cstring>
#include <vector>

// 클라이언트가 그리는 전체 상태. 예전 sc_ingame_packet 에서 헤더만 뺀 모양이라 화면 코드는 그대로 읽는다.
struct GameState
{
    player_packet players[MAX_NUM_PLAYER];
    NPCInfo npcs[MAX_NUM_OBJECT];
    InteractionPacket interactions[MAX_NUM_INTERACTION];
    attack_packet attacks[NUM_RANGE_ATTACKS];
    attack_packet stones[NUM_STONES];
    int zoneNumber;
    int playTime; // 게임이 끝났을 때 (초)
    unsigned int tick; // 마지막으로 받은 스냅샷의 서버 틱
    unsigned int lastInputSeq[MAX_NUM_PLAYER]; // 서버가 반영한 플레이어별 마지막 입력 번호
};

namespace gamestate
{
// ---------------------------------------------------------------- 서버: 스냅샷 만들기

// header 의 size / type / 개수는 여기서 채운다.
inline std::vector<unsigned char> EncodeSnapshot(sc_snapshot_header header, const std::vector<net_npc> &npcs,
                                                 const std::vector<net_projectile> &attacks,
                                                 const std::vector<net_projectile> &stones)
{
    header.type = SC_SNAPSHOT_PACKET;
    header.npcCount = static_cast<unsigned char>(npcs.size());
    header.attackCount = static_cast<unsigned char>(attacks.size());
    header.stoneCount = static_cast<unsigned char>(stones.size());
    header.size = static_cast<int>(sizeof(header) + sizeof(net_npc) * npcs.size() +
                                   sizeof(net_projectile) * (attacks.size() + stones.size()));

    std::vector<unsigned char> out(static_cast<size_t>(header.size));
    unsigned char *p = out.data();
    std::memcpy(p, &header, sizeof(header));
    p += sizeof(header);
    if (!npcs.empty())
        std::memcpy(p, npcs.data(), sizeof(net_npc) * npcs.size());
    p += sizeof(net_npc) * npcs.size();
    if (!attacks.empty())
        std::memcpy(p, attacks.data(), sizeof(net_projectile) * attacks.size());
    p += sizeof(net_projectile) * attacks.size();
    if (!stones.empty())
        std::memcpy(p, stones.data(), sizeof(net_projectile) * stones.size());
    return out;
}

// 모든 바이트(패딩 포함)를 0 으로 시작한다. 바뀌었는지 memcmp 로 비교하는 값에 쓴다.
template <class T> T Zeroed()
{
    T v;
    std::memset(static_cast<void *>(&v), 0, sizeof(v));
    return v;
}

template <class T> bool SameBytes(const T &a, const T &b) { return std::memcmp(&a, &b, sizeof(T)) == 0; }

// ---------------------------------------------------------------- 클라이언트: 패킷 -> 전체 상태

inline bool IsGamePacket(int type)
{
    return type == SC_GAME_START_PACKET || type == SC_SNAPSHOT_PACKET || type == SC_OBJECT_PACKET ||
           type == SC_SHOT_PACKET || type == SC_ITEM_PACKET || type == SC_GAME_END_PACKET;
}

class GameStateBuilder
{
public:
    GameStateBuilder() { Reset(); }

    void Reset()
    {
        state_ = Zeroed<GameState>();
        for (auto &p : state_.players)
            p.currentItem = ItemEmpty;
        for (auto &a : state_.attacks)
            a.isActive = false;
        for (auto &s : state_.stones)
            s.isActive = false;
        started_ = has_snapshot_ = ended_ = false;
        my_index_ = -1;
        snapshots_ = 0;
        last_snapshot_bytes_ = 0;
        error_ = nullptr;
    }

    // 게임 패킷 하나를 반영한다. 크기나 값이 잘못되면 false (Error() 에 이유).
    bool Apply(const unsigned char *packet, int size)
    {
        if (size < MIN_PACKET_SIZE)
            return Fail("packet shorter than its header");
        int type;
        std::memcpy(&type, packet + sizeof(int), sizeof(int));
        switch (type)
        {
        case SC_GAME_START_PACKET: return ApplyStart(packet, size);
        case SC_SNAPSHOT_PACKET: return ApplySnapshot(packet, size);
        case SC_OBJECT_PACKET: return ApplyObject(packet, size);
        case SC_SHOT_PACKET: return ApplyShot(packet, size);
        case SC_ITEM_PACKET: return ApplyItem(packet, size);
        case SC_GAME_END_PACKET: return ApplyEnd(packet, size);
        default: return Fail("not a game packet");
        }
    }

    // 한 번만 처리할 것(맞은 곳 bullet[], 얻은 아이템 currentItem)을 화면이 처리한 뒤 지운다.
    // SC_SHOT / SC_ITEM 은 일어날 때 한 번만 오므로, 지우지 않으면 다음 프레임에 또 처리된다.
    void ClearOneShotEvents()
    {
        for (auto &p : state_.players)
        {
            for (auto &b : p.bullet)
                b.isInUse = false;
            p.currentItem = ItemEmpty;
        }
    }

    const GameState &State() const { return state_; }
    GameState &MutableState() { return state_; }
    bool Started() const { return started_; }
    bool HasSnapshot() const { return has_snapshot_; }
    bool Ended() const { return ended_; }
    int MyIndex() const { return my_index_; }
    long long Snapshots() const { return snapshots_; }
    int LastSnapshotBytes() const { return last_snapshot_bytes_; }
    const char *Error() const { return error_ ? error_ : ""; }

private:
    template <class T> bool Read(const unsigned char *packet, int size, T &out)
    {
        if (size != static_cast<int>(sizeof(T)))
            return false;
        std::memcpy(&out, packet, sizeof(T));
        return true;
    }

    bool ApplyStart(const unsigned char *packet, int size)
    {
        sc_game_start_packet p;
        if (!Read(packet, size, p))
            return Fail("game start packet with unexpected size");
        if (p.playerIndex < 0 || p.playerIndex >= MAX_NUM_PLAYER)
            return Fail("game start with out-of-range player index");
        Reset();
        started_ = true;
        my_index_ = p.playerIndex;
        state_.zoneNumber = p.zoneNumber;
        std::memcpy(state_.npcs, p.npcs, sizeof(state_.npcs));
        std::memcpy(state_.interactions, p.interactions, sizeof(state_.interactions));
        for (int i = 0; i < MAX_NUM_PLAYER; ++i)
        {
            state_.players[i].id = static_cast<unsigned short>(i);
            state_.players[i].currentItem = ItemEmpty;
        }
        return true;
    }

    bool ApplySnapshot(const unsigned char *packet, int size)
    {
        sc_snapshot_header h;
        if (size < static_cast<int>(sizeof(h)))
            return Fail("snapshot shorter than its header");
        std::memcpy(&h, packet, sizeof(h));
        const size_t expected = sizeof(h) + sizeof(net_npc) * h.npcCount +
                                sizeof(net_projectile) * (static_cast<size_t>(h.attackCount) + h.stoneCount);
        if (static_cast<size_t>(size) != expected)
            return Fail("snapshot size does not match its counts");
        if (h.npcCount > MAX_NUM_OBJECT || h.attackCount > NUM_RANGE_ATTACKS || h.stoneCount > NUM_STONES)
            return Fail("snapshot with too many entries");

        state_.tick = h.tick;
        state_.zoneNumber = h.zoneNumber;
        for (int i = 0; i < MAX_NUM_PLAYER; ++i)
        {
            const net_player &n = h.players[i];
            player_packet &p = state_.players[i];
            p.id = static_cast<unsigned short>(i);
            p.position = n.position;
            p.lookDirection = n.lookDirection;
            p.cameraLook = n.cameraLook;
            p.status.healthPoints = n.healthPoints;
            p.status.maxHealthPoints = n.maxHealthPoints;
            p.status.attackSpeed = n.attackSpeed;
            p.state = static_cast<ObjectState>(n.state);
            p.ammoCount = n.ammoCount;
            p.isReloading = n.isReloading != 0;
            p.zoneNumber = h.zoneNumber;
            state_.lastInputSeq[i] = n.lastInputSeq;
        }

        const unsigned char *cur = packet + sizeof(h);
        for (int i = 0; i < h.npcCount; ++i, cur += sizeof(net_npc))
        {
            net_npc n;
            std::memcpy(&n, cur, sizeof(n));
            if (n.id >= MAX_NUM_OBJECT)
                return Fail("snapshot with an out-of-range monster id");
            NPCInfo &dst = state_.npcs[n.id];
            dst.id = n.id;
            dst.position = n.position;
            dst.lookDirection = n.lookDirection;
            dst.healthPoints = n.healthPoints;
            dst.isAttack = n.isAttack != 0;
            dst.state = static_cast<ObjectState>(n.state);
        }
        if (!ApplyProjectiles(cur, h.attackCount, state_.attacks, NUM_RANGE_ATTACKS))
            return Fail("snapshot with an out-of-range projectile index");
        cur += sizeof(net_projectile) * h.attackCount;
        if (!ApplyProjectiles(cur, h.stoneCount, state_.stones, NUM_STONES))
            return Fail("snapshot with an out-of-range stone index");

        has_snapshot_ = true;
        ++snapshots_;
        last_snapshot_bytes_ = size;
        return true;
    }

    static bool ApplyProjectiles(const unsigned char *cur, int count, attack_packet *slots, int slot_count)
    {
        for (int i = 0; i < slot_count; ++i)
            slots[i].isActive = false; // 목록에 없는 것은 비활성
        for (int i = 0; i < count; ++i, cur += sizeof(net_projectile))
        {
            net_projectile n;
            std::memcpy(&n, cur, sizeof(n));
            if (n.index >= slot_count)
                return false;
            slots[n.index].isActive = true;
            slots[n.index].position = n.position;
        }
        return true;
    }

    bool ApplyObject(const unsigned char *packet, int size)
    {
        sc_object_packet p;
        if (!Read(packet, size, p))
            return Fail("object packet with unexpected size");
        if (p.id < 0 || p.id >= MAX_NUM_INTERACTION)
            return Fail("object packet with an out-of-range id");
        state_.interactions[p.id] = p.object;
        return true;
    }

    bool ApplyShot(const unsigned char *packet, int size)
    {
        sc_shot_packet p;
        if (!Read(packet, size, p))
            return Fail("shot packet with unexpected size");
        if (p.playerIndex < 0 || p.playerIndex >= MAX_NUM_PLAYER)
            return Fail("shot packet with an out-of-range player");
        std::memcpy(state_.players[p.playerIndex].bullet, p.bullet, sizeof(p.bullet));
        return true;
    }

    bool ApplyItem(const unsigned char *packet, int size)
    {
        sc_item_packet p;
        if (!Read(packet, size, p))
            return Fail("item packet with unexpected size");
        if (p.playerIndex < 0 || p.playerIndex >= MAX_NUM_PLAYER || p.item < 0 || p.item >= ItemEmpty)
            return Fail("item packet with an out-of-range player or item");
        state_.players[p.playerIndex].currentItem = static_cast<ITEM_TYPE>(p.item);
        return true;
    }

    bool ApplyEnd(const unsigned char *packet, int size)
    {
        sc_game_end_packet p;
        if (!Read(packet, size, p))
            return Fail("game end packet with unexpected size");
        ended_ = true;
        state_.playTime = p.playTime;
        return true;
    }

    bool Fail(const char *why)
    {
        error_ = why;
        return false;
    }

    GameState state_;
    bool started_ = false, has_snapshot_ = false, ended_ = false;
    int my_index_ = -1;
    long long snapshots_ = 0;
    int last_snapshot_bytes_ = 0;
    const char *error_ = nullptr;
};
} // namespace gamestate
