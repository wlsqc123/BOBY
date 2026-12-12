#pragma once

#include <winsock2.h>
#include <vector>
#include <chrono>
#include <thread>
#include <mutex>
#include <atomic>
#include <map>
#include <array>
#include <memory>

#include <d3d12.h>
#include <DirectXMath.h>
#include <DirectXPackedVector.h>
#include <DirectXCollision.h>

#include "_pack.h"
#include "../../Common/Protocol.h"       // 서버/클라이언트 공용 패킷 정의
#include "../../Common/GameState.h"      // 게임 중 패킷 (스냅샷 만들기)
#include "../../Common/RecvRingBuffer.h" // 서버/클라이언트 공용 수신 링 버퍼
#include "../../Common/Map/World.h"      // 서버/클라이언트 공용 맵 (boby_map.json 로더, 높이맵, 충돌)
#include "../../Common/Map/NavGrid.h"    // 몬스터 길찾기 (격자 A*)
#include "../../Common/GameBalance.h"     // 데미지, 속도, 감지 범위 같은 게임 수치
#include "ServerStats.h"                   // 동접 / 부하 측정용 카운터와 틱 시간
#include "ServerLog.h"                     // 비동기 로그 (LOG_INFO / LOG_WARN ...)

#include <tchar.h>

#pragma comment(lib,"ws2_32")
#pragma comment(lib, "MSWSock.lib")

// 게임 시간(쿨타임, 이동량, 유예 시간)은 모두 단조 시계로 잰다. 예전에는 system_clock(벽시계)이라
// 시간 동기화(NTP)나 시계 변경으로 시각이 뒤로 가거나 건너뛰면 쿨타임과 이동량이 튈 수 있었다.
// 로그와 통계의 unix 시각(ServerLog, ServerStats)만 벽시계를 쓴다.
using GameClock = std::chrono::steady_clock;

constexpr int MAX_AMMO = 0;
// 동시 접속 상한: 실행 옵션 --max-users N (기본 kDefaultMaxUsers). 방은 4명씩이라 N / 4 개.
// 시작할 때 SetCapacity 로 정하고, 스레드를 만든 뒤에는 바꾸지 않는다.
constexpr int kDefaultMaxUsers = 5000;
extern int MAX_USERS;
extern int MAX_ROOM;

constexpr float PLAYER_SPEED = 10;

constexpr float OBB_SCALE_PLAYER_X = 30.f;
constexpr float OBB_SCALE_PLAYER_Y = 30.f;
constexpr float OBB_SCALE_PLAYER_Z = 30.f;

constexpr float OBB_SCALE_Magmaa_X = 36.f;
constexpr float OBB_SCALE_Magmaa_Y = 60.f;
constexpr float OBB_SCALE_Magmaa_Z = 45.f;
constexpr int HP_Magmaa = 10;

constexpr float OBB_SCALE_Golem_X = 120.f;
constexpr float OBB_SCALE_Golem_Y = 400.f;
constexpr float OBB_SCALE_Golem_Z = 100.f;
constexpr int HP_Golem = 10;

constexpr float OBB_SCALE_Orge_X = 45.f;
constexpr float OBB_SCALE_Orge_Y = 65.f;
constexpr float OBB_SCALE_Orge_Z = 25.f;
constexpr int HP_Orge = 10;

constexpr float OBB_SCALE_Chest_X = 70.f;
constexpr float OBB_SCALE_Chest_Y = 35.f;
constexpr float OBB_SCALE_Chest_Z = 38.5f;

constexpr float OBB_SCALE_Lever_X = 20.f;
constexpr float OBB_SCALE_Lever_Y = 30.f;
constexpr float OBB_SCALE_Lever_Z = 30.f;

constexpr float OBB_SCALE_Door_X = 162.f;
constexpr float OBB_SCALE_Door_Y = 112.f;
constexpr float OBB_SCALE_Door_Z = 22.5f;

using namespace std;
using namespace DirectX::PackedVector;
using namespace DirectX;


enum Monster { MAGMA, GOLEM, OGRE };

enum STATIC_OBJECT { CHEST, DOOR, LEVER, STONE, MUD, ROCKS };

enum OP_TYPE { OP_RECV, OP_SEND, OP_ACCEPT, OP_DB }; // OP_DB: DB 스레드가 넘긴 결과 콜백 (LobbyMgr)

// 슬롯 상태. CLOSING: 소켓은 닫았지만 걸려 있던 수신의 완료 통지를 아직 받지 못한 상태.
// 그 통지까지 받아야 FREE 로 돌려서, 이전 연결의 늦은 통지가 새 접속자에게 가지 않게 한다.
// PLST_AWAY: 게임 중 연결을 잃었고 재접속을 기다리는 중 (소켓은 닫혔지만 자리와 캐릭터 상태를 지킨다. 새 접속자에게 주지 않음)
enum PL_STATE { PLST_FREE, PLST_CONNECTED, PLST_INLOBBY, PLST_INGAME, PLST_CLOSING, PLST_END, PLST_AWAY };

enum WALL_TYPE { wall, fence };


struct EX_OVER
{
    WSAOVERLAPPED m_over;
    WSABUF m_wsabuf[2]; // 수신 시 링 버퍼의 빈 구간이 둘로 나뉠 수 있어 2개
    unsigned char m_packetbuf[MAX_BUFFER];
    OP_TYPE m_op;
    SOCKET m_csocket; // OP_ACCEPT������ ���
};

struct player_status
{
    int maxhp = 0;
    int hp = 0;
    float speed = balance::kPlayerSpeed; // 초당 이동 거리 (Common/GameBalance.h)
    float attackSpeed = 0;
    float attackDamage = 0;
    int heal = 0;
    int block = 0;
    int bossDamage = 0;
    int killMaxHp = 0;
    int instantDeath = 0;
    short ammo;
    short maxAmmo;
};

struct item_status
{
    ITEM_TYPE item;
    bool getEnable = false;
};

struct Player
{
    mutex m_slock;
    atomic<PL_STATE> m_state;
    SOCKET m_socket;

    EX_OVER m_recv_over;                    // 수신용 OVERLAPPED (데이터는 m_recv_ring 에 받음)
    bool m_recvPending = false;             // WSARecv 를 걸어 두고 완료 통지를 기다리는 중 (워커 스레드만 사용)
    // FILE_SKIP_COMPLETION_PORT_ON_SUCCESS 를 켠 소켓: 바로 끝난 WSASend / WSARecv 는 IOCP 통지가 오지 않는다
    std::atomic<bool> skipIocpOnSuccess{false};
    RecvRingBuffer<MAX_BUFFER> m_recv_ring; // 수신 링 버퍼

    ////////
    int r_id;
    bool ready;
    char name[MAX_NUM_NAME];
    //...
    /// /////
    int id;
    player_status status;
    map<ITEM_TYPE, int> pl_items;
    ITEM_TYPE currentItem;
    ITEM_TYPE activeItem;
    WEAPON_TYPE wp_type;

    Vector3 InitPos;
    Vector3 CurPos;
    Vector3 PrevPos;
    Vector3 pl_look;
    Vector3 cam_look;

    ObjectState state;

    Bullet bullet[5];
    bool reloadEnable;

    GameClock::time_point timeDead;
    GameClock::time_point timeReload;

    // 맵 물리 (GameMgr::ProcessPacket)
    GameClock::time_point lastMoveTime{}; // 지난 입력 패킷 시각 (중력, 용암 피해의 시간 간격)
    float fallSpeed = 0.f;                                 // 초당 낙하 속도
    float lavaDamage = 0.f;                                // 아직 깎지 않은 용암 피해 (소수점 누적)
    float shotBudget = 1.f;                                // 쏠 수 있는 탄 수 (공격 간격마다 1 씩 쌓임, 최대 2)
    unsigned int lastInputSeq = 0;                         // 마지막으로 반영한 입력 번호 (스냅샷으로 돌려줌)

    // 접속 번호: 슬롯을 새 접속자가 받을 때마다 늘린다. DB 결과처럼 늦게 오는 응답이 같은 접속의 것인지 확인한다
    // 송신 스레드가 락 없이 읽으므로 atomic (바꾸는 것은 워커 스레드가 플레이어 락 안에서)
    std::atomic<unsigned int> connSerial{0};
    // 남용 방지 (LobbyMgr): 접속 IP, 초당 패킷 토큰, 로그인 대기 시간
    unsigned long peerIp = 0;
    double packetTokens = 0.0;
    std::chrono::steady_clock::time_point tokenTime{}, connectedAt{};
    bool loginTimedOut = false;
    // DB 기록 (로그인 때 비동기로 불러옴)
    bool dbLoaded = false;
    int dbPlayCount = 0, dbClears = 0, dbBestClear = 0;
    // 재접속 (워커 스레드가 고친다)
    unsigned long long sessionToken = 0;            // 로그인 때 발급 (SC_SESSION)
    bool keepForReconnect = false;                  // 연결을 잃어서 닫는 중: 다 닫히면 FREE 대신 AWAY
    std::chrono::steady_clock::time_point awayUntil{}; // 이때까지 다시 오지 않으면 게임에서 뺀다
    std::atomic<long long> lastRecvMs{0};           // 마지막으로 받은 시각 (입력 없음 판정, 틱 스레드가 읽음)

    BoundingOrientedBox OOBB;
};


struct NPC
{
    int id;
    int type;
    int hp;
    float speed;
    int destPl;

    Monster mob;
    ObjectState state;

    int attackRange;
    int sight;
    int zoneNum;
    bool isAttack;
    LONGLONG coolTime;
    bool attackPacketEnable;

    Vector3 InitPos;
    Vector3 CurPos;
    Vector3 PrevPos;
    Vector3 Lookvec;
    Vector3 camLookvec;

    GameClock::time_point time_last_attack;
    GameClock::time_point time_death;

    float fallSpeed = 0.f; // 초당 낙하 속도

    // 길찾기 (GameMgr::TracePlayer). 벽에 막혀 직선으로 못 갈 때 A* 경로를 따라간다.
    std::vector<mapdata::Vec3> path; // 다음에 갈 지점들
    size_t pathIndex = 0;
    GameClock::time_point nextRepath{}; // 이 시각 이후에 경로를 다시 찾는다

    BoundingOrientedBox OOBB;
};

struct INTERACTION
{
    int id;
    int type;
    ObjectState state;
    STATIC_OBJECT objectName;

    Vector3 Pos;
    Vector3 Lookvec;
    Vector3 camLookvec;
    vector<item_status> item;
    bool interactEnable;
    int zoneNum;

    BoundingOrientedBox OOBB;
};

struct Structure
{
    Vector3 center;
    Vector3 extend;
    WALL_TYPE type;

    BoundingOrientedBox OOBB;
};

struct RangeAttack
{
    Vector3 pos;
    Vector3 look;

    BoundingOrientedBox OOBB;
    bool activeEnable;
    float speed;
    GameClock::time_point liveTime;
};

struct Client
{
    SOCKET sock;
    WORD id;

    KeyInput input;
    Vector3 pos;
    Vector3 look;
    Vector3 camera_look;

    int hp;
    float speed;

    BoundingOrientedBox bounding_box;

    void SetOOBB(XMFLOAT3 xmCenter, XMFLOAT3 xmExtends, XMFLOAT4 xmOrientation)
    {
        bounding_box = BoundingOrientedBox(xmCenter, xmExtends, xmOrientation);
    }
};

struct OBJECT
{
    ObjectType type;
    WORD id;

    Vector3 pos;
    Vector3 look;
    Vector3 prev_pos;
    float speed;
};

struct LOBBY_PLAYER_INFO
{
    int id;
    char name[MAX_NUM_NAME];
    bool ready;
};

struct LOBBY_ROOM
{
    vector<LOBBY_PLAYER_INFO> pl; // 로비 순서대로 (게임 중에는 아직 남아 있는 플레이어)
    bool inGame = false;          // 게임 중인 방에는 새 접속자를 넣지 않는다. 모두 나가면 false 로 돌아감
};

struct ZONE
{
    vector<int> monsterID;
    bool isClear;
};


extern std::unique_ptr<Player[]> arr_player;    // MAX_USERS 개
extern std::unique_ptr<LOBBY_ROOM[]> arr_lobby; // MAX_ROOM 개
void SetCapacity(int max_users); // main 에서 스레드를 만들기 전에


////////////////////////////////////////////////////////////////


//queue <PLAYER_INFO> Lobby;
//queue <PLAYER_INFO> from_Gamemgr_to_Lobby;
