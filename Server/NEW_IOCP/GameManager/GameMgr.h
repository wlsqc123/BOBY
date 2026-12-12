#pragma once
#include "../stdafx.h"

#include <atomic>
#include <functional>
#include <mutex>

class GameMgr
{
private:
    // 맵 (Common/Map/boby_map.json). 서버를 시작할 때 한 번 로드해서 모든 방이 같이 쓴다 (읽기 전용).
    const mapdata::World *world_;

    // 이 방의 게임 상태(몬스터, 오브젝트, 구역, 투사체, 방 안 플레이어의 게임 필드)를 지키는 락.
    // IOCP 워커 스레드(InitGame, ProcessPacket, RemovePlayer)와 AI 스레드(Tick)가 같은 방을
    // 동시에 고치지 않게 한다. 이 네 진입점에서만 잡고, 안에서 부르는 함수들은 다시 잡지 않는다.
    mutable std::mutex roomLock_;

    vector<NPC> npc_;

    chrono::system_clock::time_point lastUpdateDuration_;
    chrono::system_clock::time_point lastUpdateTime_;

    vector<INTERACTION> interactions_;
    vector<mapdata::Aabb> objectBoxes_; // interactions_[i] 의 충돌 박스 (오브젝트는 움직이지 않음)
    vector<ZONE> zones_;
    vector<RangeAttack> rangeAttacks_;

    bool isSlowed_ = false;
    chrono::system_clock::time_point slowEffectEndTime;
    int currentZoneLevel_;

    vector<RangeAttack> stoneAttacks_;
    chrono::system_clock::time_point lastStoneAttackTime_;

    float updateSeconds_ = 0.f; // 지금 Update 가 처리하는 시간 (지난 Update 이후, 최대 0.1초)

    // 게임 중 나간 플레이어. 그 슬롯(arr_player)은 새 접속자가 받을 수 있으므로 더 이상 읽지 않고,
    // 스냅샷에는 나갈 때의 모습을 죽은 상태로 보낸다.
    bool playerActive_[MAX_NUM_PLAYER] = {};
    player_packet departed_[MAX_NUM_PLAYER];

    // ---- 보낼 패킷 (방 락 안에서 쌓고, AI 스레드가 Tick 에서 꺼내 락 밖에서 보낸다)
    struct QueuedPacket
    {
        int slot; // 0~3: 그 플레이어에게만, -1: 방 안 모두
        std::vector<unsigned char> bytes;
    };
    std::vector<QueuedPacket> outbox_;
    unsigned int tickCount_ = 0;    // 게임 로직 틱 (60Hz)
    unsigned int snapshotTick_ = 0; // 보낸 스냅샷 번호
    bool endSent_ = false;
    // 마지막으로 보낸 몬스터 / 오브젝트 상태. 바뀐 것만 보내려고 비교한다.
    net_npc lastNpcs_[MAX_NUM_OBJECT];
    InteractionPacket lastObjects_[MAX_NUM_INTERACTION];

    template <class T> void Queue(int slot, const T &packet)
    {
        const unsigned char *p = reinterpret_cast<const unsigned char *>(&packet);
        outbox_.push_back(QueuedPacket{slot, std::vector<unsigned char>(p, p + sizeof(T))});
    }
    int SlotOf(int globalId) const; // 방 안 번호 (없으면 -1)
    net_npc NetNpc(int n_id) const;
    InteractionPacket ObjectState(int i) const;
    net_player NetPlayer(int slot) const;
    void QueueGameStart();
    void QueueChangesAndSnapshot();
    void UpdateLocked(TickPhases *phases = nullptr);

    // 이 방에 남아 있는 플레이어 (arr_player 전체가 아니라 방 안만 돌기 위해)
    // 방에 있는 플레이어 (최대 4명). 틱마다 몬스터 수만큼 불리므로 힙 할당 없이 고정 배열로 돌려준다.
    struct PlayerList
    {
        Player *items[MAX_NUM_PLAYER] = {};
        int count = 0;
        struct Iter
        {
            Player *const *p;
            Player &operator*() const { return **p; }
            Iter &operator++()
            {
                ++p;
                return *this;
            }
            bool operator!=(const Iter &o) const { return p != o.p; }
        };
        Iter begin() const { return Iter{items}; }
        Iter end() const { return Iter{items + count}; }
    };
    PlayerList RoomPlayers() const;
    // 전체 플레이어 번호가 이 방에 남아 있는 플레이어인지 (몬스터 추적 대상 확인)
    bool IsActivePlayer(int globalId) const;

    // 이동을 막는 박스: 벽, 난간, 그리고 지금 닫혀 있는 문 / 상자 / 레버
    std::vector<const mapdata::Aabb *> CollectBlockers() const;
    // 그중 오브젝트(닫힌 문, 상자, 레버)만. 길찾기 격자에는 벽과 난간만 들어 있으므로 이것을 따로 넘긴다.
    std::vector<const mapdata::Aabb *> CollectObjectBlockers() const;
    // from 에서 to 가 보이는지: 지형, 벽, 닫힌 문에 가리지 않는지 (몬스터가 공격을 시작하는 조건)
    bool HasLineOfSight(const Vector3 &from, const Vector3 &to) const;
    bool AllLeversPulled() const;
    // 광선이 지형이나 벽(난간 제외)에 처음 닿는 거리. 닿지 않으면 FLT_MAX.
    // max_distance 보다 먼 곳은 찾지 않는다 (그보다 가까운 것만 쓰는 곳에서 지형 광선을 짧게)
    float StaticHitDistance(const Vector3 &origin, const Vector3 &direction, float max_distance = 10000.f) const;

public:
    GameMgr();
    ~GameMgr();

    std::atomic<bool> isRunning{false}; // AI 스레드가 Update 를 부를지 (워커가 InitGame 끝에서 켬)
    bool isEnding = false;
    int roomId;
    int playerIds[MAX_NUM_PLAYER];

    // 디버그 치트 키 (B/N 순간이동, M 공격력 500). 기본은 꺼짐: 서버를 --cheats 로 실행할 때만 켠다.
    // 스레드를 만들기 전에 main 에서 한 번만 설정한다.
    static bool cheatsEnabled;

    // 공용 맵을 로드한다 (처음 한 번). 실패하면 이유를 출력하고 서버를 종료한다.
    static const mapdata::World &SharedWorld();
    // 몬스터 종류(몸 크기)별 길찾기 격자 (처음 한 번 만들고 모든 방이 같이 쓴다)
    static const mapdata::NavGrid &SharedNav(Monster mob);

    Vector3 GetPositionToHeightMap(float x, float z, float addy) const;

    void InitGame(int id[4]);
    // 게임 중 나간 플레이어를 뺀다. 남은 플레이어 수를 돌려준다.
    int RemovePlayer(int globalId);
    // 재접속: oldId 의 자리를 newId 에게 넘긴다 (방 락 안에서 copy 로 캐릭터 상태를 옮기고, 그 자리에 지금 상태를
    // SC_GAME_START 로 보낸다). 성공하면 방 안의 번호, 그 자리가 없으면 -1
    int RebindPlayer(int oldId, int newId, const std::function<void()> &copy);
    // 모두 나간 방을 멈춘다 (AI 스레드가 더 이상 Update 하지 않음). 다음 InitGame 으로 다시 쓴다.
    void EndGame();
    // DB 저장용: 게임 시작부터 지금까지(끝났으면 끝날 때까지)의 시간, 보스를 잡았는지, 클리어 시간
    void SessionInfo(int &playSeconds, bool &cleared, int &clearSeconds) const;

    // AI 스레드가 60Hz 로 부른다: 게임을 한 틱 진행하고, 2틱마다 (30Hz) 스냅샷을 만든다.
    // 보낼 패킷을 (전체 플레이어 번호, 바이트) 로 돌려준다. 보내는 것은 부른 쪽이 방 락 밖에서 한다.
    struct Outgoing
    {
        int playerId;
        std::vector<unsigned char> bytes;
    };
    std::vector<Outgoing> Tick(TickPhases *phases = nullptr); // phases: 구간별 시간을 더한다 (계측)
    // 켜면 한 틱에 한 플레이어에게 가는 패킷(이벤트 + 스냅샷)을 한 버퍼로 붙여 WSASend 를 한 번만 부르게 한다
    static bool mergePackets;
    static std::atomic<long long> packetsQueued; // 플레이어에게 보낸 게임 패킷 수 (합치기 전, 계측)
    void Update(); // 게임 로직 한 틱 (테스트용, Tick 이 안에서 부른다)
    void TracePlayer(int n_id);
    void AttackPlayer(int n_id);

    void CheckPlayerDead(int p_id);
    void ProcessKeyInput(cs_ingame_packet cspacket);
    void ProcessPacket(int p_id, unsigned char *p_buf);

    //bullet collision
    bool CollideObjectByRayIntersection(const BoundingOrientedBox &objectBoundingBox, const Vector3 &position,
                                        const Vector3 &direction, float *distance);
    void FindCollideObject(int p_id);
    void FindCollideObjectShotGun(int p_id);
    void PickInteractionObject(int p_id);
    static void CheckinteractionObject(int p_id);

    static void SetHP(int id, int hp);
    void SetPosition(int id, XMFLOAT3 pos);
    static void SetItem(int id, ITEM_TYPE item);


    static XMFLOAT3 GetPlayerPosition(int id);
    static XMFLOAT3 GetPlayerLook(int id);
    static XMFLOAT3 GetPlayerCameraLook(int id);
    static float GetPlayerHP(int id);
    XMFLOAT3 GetNPCPosition(int id);

    chrono::system_clock::time_point currentUpdateTime;
    chrono::system_clock::time_point startTime;
    chrono::system_clock::time_point endTime;
};
