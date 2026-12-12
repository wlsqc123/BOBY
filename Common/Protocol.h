#pragma once

// 서버(Server/NEW_IOCP)와 클라이언트(Veles, Server/TestClient2D)가 함께 쓰는 패킷 정의.
// 이 파일 하나만 고치면 양쪽에 반영된다. 복사해서 쓰지 말 것.
//
// 포함하기 전에 Vector3 가 선언되어 있어야 한다.
//  - 서버 / Veles : MathUtil 의 Vector3 (DirectX::XMFLOAT3 상속)
//  - TestClient2D : float x, y, z 만 가진 구조체 (ProtocolShim.h)
// 어느 쪽이든 float 3개(12바이트)여야 패킷 배치가 같아진다.
static_assert(sizeof(Vector3) == 12, "Vector3 must be 3 floats (12 bytes) so packet layouts match");

enum ObjectType
{
    NoneType,
    NPCType,
    // NPC
    StaticType,
    // 정적 객체
    PlayerType,
    // 플레이어
    ItemType // 아이템
};

enum ObjectState
{
    NoneState,
    Moving,
    // 이동중
    Attacking,
    // 공격중
    Hit,
    // 피격
    Dead,
    // 사망
    Interacting // 상호작용
};

constexpr int MAX_BUFFER = 4096; // 버퍼 최대 크기
constexpr int MIN_PACKET_SIZE = sizeof(int) + sizeof(int); // 모든 패킷의 공통 헤더: int size + int type

//monster
constexpr int NUM_MAGMA_MONSTERS = 9; // 마그마 수
constexpr int NUM_GOLEM_MONSTER = 1; // 골렘 수
constexpr int NUM_ORGE_MONSTER = 8; // 오거 수

//interaction
constexpr int NUM_CHEST_OBJECT = 6;
constexpr int NUM_DOOR_OBJECT = 6;
constexpr int NUM_LEVER_OBJECT = 1;

constexpr int MAX_NUM_OBJECT = NUM_MAGMA_MONSTERS + NUM_GOLEM_MONSTER + NUM_ORGE_MONSTER;
constexpr int MAX_NUM_INTERACTION = NUM_CHEST_OBJECT + NUM_DOOR_OBJECT + NUM_LEVER_OBJECT + 1;
constexpr int MAX_NUM_PLAYER = 4;
constexpr int MAX_NUM_NAME = 16;

enum ITEM_TYPE
{
    ItemInstantDeath,
    // 즉사 아이템
    ItemBlockDamage,
    // 데미지 차단 아이템
    ItemKillMaxHpUp,
    // 최대 HP 증가 아이템
    ItemMonsterSlow,
    // 몬스터 속도 감소 아이템
    ItemDamageUpMaxHpDown,
    // 데미지 증가 및 최대 HP 감소 아이템
    ItemPlayerSpeedUp,
    // 플레이어 속도 증가 아이템
    ItemBossDamageUp,
    // 보스 데미지 증가 아이템
    ItemAttackSpeedUp,
    // 공격 속도 증가 아이템
    ItemMaxHpUp,
    // 최대 HP 증가 아이템
    ItemEmpty,
    // 빈 아이템
    ItemTypeCount // 아이템 타입 개수
};

enum WEAPON_TYPE
{
    WeaponRifle,
    WeaponSniper,
    WeaponShotgun,
};

////////////////////////////////////////

//server to client
//
// 게임 중 패킷 흐름 (서버 -> 방 안 모두, 서버의 AI 스레드가 방마다 순서대로 보낸다)
//  1) SC_GAME_START  게임 시작 때 한 번: 내 번호, 몬스터와 오브젝트(상자, 문, 레버)의 처음 상태
//  2) SC_SNAPSHOT    서버 틱마다 (30Hz): 플레이어 4명, 지난 스냅샷 이후 바뀐 몬스터만,
//                    날아가는 중인 투사체만. 가변 길이.
//  3) SC_OBJECT      오브젝트 하나가 바뀔 때만 (문 열림, 상자 열림, 아이템 획득)
//  4) SC_SHOT        총알이 맞은 곳 (맞힌 효과 표시용). 쏠 때만.
//  5) SC_ITEM        아이템을 얻었을 때 (얻은 플레이어와 아이템)
//  6) SC_GAME_END    게임이 끝날 때 한 번
// 맵에서 바뀌지 않는 것(벽, 지형, 오브젝트 위치)은 보내지 않는다. 양쪽이 같은 맵 파일을 읽는다.
// 클라이언트는 Common/GameState.h 의 GameStateBuilder 로 이 패킷들을 전체 상태(GameState)로 합친다.
constexpr int SC_LOBBY_PACKET = 3;
constexpr int SC_LOBBY_TO_GAME_PACKET = 4;
constexpr int SC_GAME_START_PACKET = 6;
constexpr int SC_SNAPSHOT_PACKET = 7;
constexpr int SC_OBJECT_PACKET = 8;
constexpr int SC_SHOT_PACKET = 9;
constexpr int SC_GAME_END_PACKET = 10;
constexpr int SC_ITEM_PACKET = 11;

// 재접속 (게임 중 연결이 끊겨도 같은 자리로 돌아오기)
//  - 로그인하면 서버가 SC_SESSION 으로 토큰을 준다.
//  - 게임 중 연결을 "잃으면"(리셋, 송신 실패, 입력 없음) 서버는 그 자리를 graceSeconds 동안 비워 두지 않는다.
//    정상 종료(FIN)는 나간 것으로 본다.
//  - 새 연결의 첫 패킷으로 CS_RECONNECT(토큰)을 보내면 SC_RECONNECT_RESULT 와 SC_GAME_START(지금 상태)가 온다.
//    실패하면 같은 연결에서 평소처럼 로그인(로비 패킷)하면 된다.
constexpr int SC_SESSION_PACKET = 12;
constexpr int SC_RECONNECT_RESULT_PACKET = 13;


//client to server
constexpr int CS_INGAME_PACKET = 1;
constexpr int CS_LOBBY_PACKET = 2;
constexpr int CS_READY_PACKET = 3;
constexpr int CS_LOGIN_PACKET = 4;
constexpr int CS_SHOOT_PACKET = 5;
constexpr int CS_RECONNECT_PACKET = 6;

/////////////////////////////////////////

struct KeyInput
{
    bool Key_W = false;
    bool Key_A = false;
    bool Key_S = false;
    bool Key_D = false;
    bool Key_R = false;
    bool Key_E = false;
    bool Key_Q = false;
    bool Key_B = false;
    bool Key_N = false;
    bool Key_M = false;
};

struct Bullet
{
    bool isInUse;
    ObjectType type;
    Vector3 position;
};

struct PlayerStatus
{
    int healthPoints;
    int maxHealthPoints;
    float attackSpeed;
};

struct CS_ITEM
{
    int chestId;
    int itemId;
    bool doSend;
};

struct item_packet
{
    bool isAlive;
    ITEM_TYPE itemType;
};

struct attack_packet
{
    Vector3 position;
    bool isActive;
};

struct player_packet
{
    unsigned short id; // Windows 의 WORD 와 같은 타입
    Vector3 position;
    Vector3 lookDirection;
    Vector3 cameraLook;
    PlayerStatus status;
    ObjectState state;
    Bullet bullet[5];
    bool isReloading;
    short ammoCount;
    ITEM_TYPE currentItem;
    int zoneNumber;
};

struct NPCInfo
{
    unsigned short id; // Windows 의 WORD 와 같은 타입
    Vector3 position;
    Vector3 lookDirection;
    int healthPoints;
    bool isAttack;
    ObjectState state;
};

struct InteractionPacket
{
    unsigned short id; // Windows 의 WORD 와 같은 타입
    Vector3 position;
    Vector3 lookDirection;
    ObjectState state;
    item_packet items[4];
    bool isInteracting;
};

// ---------------------------------------------------------------- 서버 -> 클라이언트 (게임 중)

struct sc_game_start_packet
{
    int size;
    int type; // SC_GAME_START_PACKET
    int playerIndex; // 이 클라이언트의 번호 (players[] 인덱스)
    int zoneNumber;
    NPCInfo npcs[MAX_NUM_OBJECT];                       // 몬스터 처음 상태 (이후 스냅샷은 바뀐 것만)
    InteractionPacket interactions[MAX_NUM_INTERACTION]; // 오브젝트 처음 상태 (이후 SC_OBJECT 로 바뀐 것만)
};

// 스냅샷의 플레이어 한 명
struct net_player
{
    Vector3 position;
    Vector3 lookDirection;
    Vector3 cameraLook;
    int healthPoints;
    int maxHealthPoints;
    float attackSpeed;
    int state; // ObjectState
    short ammoCount;
    unsigned char isReloading;
    unsigned char reserved;
    unsigned int lastInputSeq; // 서버가 마지막으로 반영한 이 플레이어의 입력 번호 (입력 지연 측정, 클라이언트 예측용)
};

// 스냅샷의 몬스터 한 마리 (지난 스냅샷과 달라진 몬스터만 들어간다)
struct net_npc
{
    unsigned char id;
    unsigned char isAttack;
    unsigned char state; // ObjectState
    unsigned char reserved;
    int healthPoints;
    Vector3 position;
    Vector3 lookDirection;
};

// 스냅샷의 투사체 / 낙석 한 개 (날아가는 중인 것만. 빠진 번호는 비활성)
struct net_projectile
{
    unsigned char index;
    unsigned char reserved[3];
    Vector3 position;
};

// 가변 길이: 이 헤더 뒤에 net_npc[npcCount], net_projectile[attackCount], net_projectile[stoneCount]
struct sc_snapshot_header
{
    int size;
    int type; // SC_SNAPSHOT_PACKET
    unsigned int tick;
    int zoneNumber;
    unsigned char npcCount;
    unsigned char attackCount;
    unsigned char stoneCount;
    unsigned char reserved;
    net_player players[MAX_NUM_PLAYER];
};

struct sc_object_packet
{
    int size;
    int type; // SC_OBJECT_PACKET
    int id;   // interactions[] 인덱스
    InteractionPacket object;
};

struct sc_shot_packet
{
    int size;
    int type; // SC_SHOT_PACKET
    int playerIndex;
    Bullet bullet[5]; // isInUse 인 것만 의미 있음 (샷건은 5개)
};

struct sc_item_packet
{
    int size;
    int type; // SC_ITEM_PACKET
    int playerIndex;
    int item; // ITEM_TYPE
};

struct sc_game_end_packet
{
    int size;
    int type; // SC_GAME_END_PACKET
    int playTime; // 초
};

constexpr int NUM_RANGE_ATTACKS = 20; // 마그마 투사체 슬롯
constexpr int NUM_STONES = 10;        // 낙석 슬롯
constexpr int MAX_SNAPSHOT_SIZE = static_cast<int>(sizeof(sc_snapshot_header) + sizeof(net_npc) * MAX_NUM_OBJECT +
                                                   sizeof(net_projectile) * (NUM_RANGE_ATTACKS + NUM_STONES));

struct cs_ingame_packet
{
    int size;
    int type;
    int playerId;
    KeyInput input;
    Vector3 lookDirection;
    Vector3 cameraLook;
    CS_ITEM item;
    unsigned int inputSeq; // 클라이언트가 붙이는 입력 번호 (1부터 증가). 스냅샷의 lastInputSeq 로 돌아온다
};

struct lobby_info
{
    char name[MAX_NUM_NAME];
    bool isReady;
    // DB 에 저장된 이 플레이어의 기록 (로그인 때 DB 스레드가 불러오면 채워서 다시 보낸다. 아직이면 recordLoaded = false)
    bool recordLoaded;
    int playCount;
    int clears;
    int bestClearSeconds; // 0: 기록 없음
};

struct sc_lobby_packet
{
    int size;
    int type;
    lobby_info infos[MAX_NUM_PLAYER];
};

struct cs_lobby_packet
{
    int size;
    int type;
    int roomId;
    char name[MAX_NUM_NAME];
    bool isReady;
    WEAPON_TYPE weaponType;
};

// 재접속 패킷: 채움(padding) 없이 서버 / 클라이언트가 같은 배치가 되도록 8바이트 값은 8의 배수 위치에 둔다
struct sc_session_packet
{
    int size;
    int type; // SC_SESSION_PACKET
    int graceSeconds; // 연결을 잃은 뒤 자리를 지켜 주는 시간 (0 이면 재접속 없음)
    int reserved;
    unsigned long long token;
};
static_assert(sizeof(sc_session_packet) == 24, "sc_session_packet layout");

enum RECONNECT_RESULT
{
    ReconnectOk = 0,
    ReconnectUnknown = 1,  // 모르는 토큰, 시간 초과, 아직 연결 중인 세션
    ReconnectGameOver = 2, // 그사이 게임이 끝남
    ReconnectRetry = 3,    // 서버가 아직 이전 연결을 정리하는 중: 잠시 뒤 다시
};

struct sc_reconnect_result_packet
{
    int size;
    int type; // SC_RECONNECT_RESULT_PACKET
    int result; // RECONNECT_RESULT
    int playerIndex; // 성공이면 방 안의 내 번호 (이어서 SC_GAME_START 가 온다)
};
static_assert(sizeof(sc_reconnect_result_packet) == 16, "sc_reconnect_result_packet layout");

struct cs_reconnect_packet
{
    int size;
    int type; // CS_RECONNECT_PACKET (새 연결의 첫 패킷)
    unsigned long long token;
};
static_assert(sizeof(cs_reconnect_packet) == 16, "cs_reconnect_packet layout");

// 서버는 MAX_BUFFER 크기의 버퍼로 보내고 받으므로 모든 패킷이 그 안에 들어가야 한다.
static_assert(sizeof(sc_game_start_packet) <= MAX_BUFFER, "sc_game_start_packet exceeds MAX_BUFFER");
static_assert(MAX_SNAPSHOT_SIZE <= MAX_BUFFER, "the largest snapshot exceeds MAX_BUFFER");
static_assert(MAX_NUM_OBJECT <= 255 && NUM_RANGE_ATTACKS <= 255 && NUM_STONES <= 255, "counts are sent as one byte");

// 클라이언트가 받을 수 있는 가장 큰 패킷 (수신 버퍼 검사용)
constexpr int MAX_SC_PACKET_SIZE = MAX_BUFFER;
static_assert(sizeof(cs_ingame_packet) <= MAX_BUFFER, "cs_ingame_packet exceeds MAX_BUFFER");
static_assert(sizeof(sc_lobby_packet) <= MAX_BUFFER, "sc_lobby_packet exceeds MAX_BUFFER");
static_assert(sizeof(cs_lobby_packet) <= MAX_BUFFER, "cs_lobby_packet exceeds MAX_BUFFER");
