#include "GameMgr.h"
#include "iostream"
#include <cmath>
#include <random>

namespace
{
std::string ExecutableDirectory()
{
    char buf[MAX_PATH] = {};
    const DWORD n = GetModuleFileNameA(nullptr, buf, MAX_PATH);
    std::string path(buf, n);
    const size_t slash = path.find_last_of("\\/");
    return slash == std::string::npos ? std::string(".") : path.substr(0, slash);
}

// 패킷 배열 크기와 슬롯 의미(몬스터 종류, 오브젝트 종류)는 클라이언트와 약속이므로 맵 파일이 지키는지 확인한다
bool ValidateForProtocol(const mapdata::MapData &m, std::string &error)
{
    if (m.monsters.size() != MAX_NUM_OBJECT)
        error = "monsters: expected " + std::to_string(MAX_NUM_OBJECT) + " entries (packet npcs[] size)";
    else if (m.objects.size() != MAX_NUM_INTERACTION)
        error = "objects: expected " + std::to_string(MAX_NUM_INTERACTION) + " entries (packet interactions[] size)";
    else if (m.playerSpawns.size() < MAX_NUM_PLAYER)
        error = "players.spawns: expected at least " + std::to_string(MAX_NUM_PLAYER) + " spawns";
    if (!error.empty())
        return false;

    for (const auto &s : m.monsters)
    {
        const mapdata::MonsterType expected = s.id < NUM_MAGMA_MONSTERS                       ? mapdata::MonsterType::Magma
                                              : s.id < NUM_MAGMA_MONSTERS + NUM_GOLEM_MONSTER ? mapdata::MonsterType::Golem
                                                                                              : mapdata::MonsterType::Ogre;
        if (s.type != expected)
        {
            error = "monsters[" + std::to_string(s.id) + "].type: clients expect " + mapdata::ToString(expected) +
                    " in this slot";
            return false;
        }
    }
    for (const auto &o : m.objects)
    {
        const mapdata::ObjectKind expected = o.slot < NUM_CHEST_OBJECT ? mapdata::ObjectKind::Chest
                                             : o.slot < NUM_CHEST_OBJECT + NUM_DOOR_OBJECT ? mapdata::ObjectKind::Door
                                             : o.slot < NUM_CHEST_OBJECT + NUM_DOOR_OBJECT + NUM_LEVER_OBJECT
                                                 ? mapdata::ObjectKind::Lever
                                                 : mapdata::ObjectKind::None;
        if (o.kind != expected)
        {
            error = "objects[" + std::to_string(o.slot) + "].kind does not match the slot clients expect";
            return false;
        }
    }
    return true;
}

Vector3 ToVector3(const mapdata::Vec3 &v)
{
    return Vector3(v.x, v.y, v.z);
}

mapdata::Vec3 ToVec3(const Vector3 &v)
{
    return mapdata::Vec3{v.x, v.y, v.z};
}

// 위에서 본 방향 (y = 0, 길이 1)
Vector3 FlatDirection(float from_x, float from_z, float to_x, float to_z)
{
    Vector3 d(to_x - from_x, 0.f, to_z - from_z);
    if (d.x == 0.f && d.z == 0.f)
        return Vector3(1, 0, 0);
    return d.normalized();
}

XMFLOAT3 NpcHalfExtents(Monster mob)
{
    switch (mob)
    {
    case MAGMA: return XMFLOAT3(OBB_SCALE_Magmaa_X, OBB_SCALE_Magmaa_Y, OBB_SCALE_Magmaa_Z);
    case GOLEM: return XMFLOAT3(OBB_SCALE_Golem_X, OBB_SCALE_Golem_Y, OBB_SCALE_Golem_Z);
    default: return XMFLOAT3(OBB_SCALE_Orge_X, OBB_SCALE_Orge_Y, OBB_SCALE_Orge_Z);
    }
}

// 무기 수치 (Common/GameBalance.h). 게임 시작과 부활 때 같은 값을 쓴다.
void ApplyWeaponStats(Player &pl)
{
    balance::WeaponStats w = balance::kRifle;
    switch (pl.wp_type)
    {
    case WeaponShotgun: w = balance::kShotgun; break;
    case WeaponSniper: w = balance::kSniper; break;
    default: break;
    }
    pl.status.attackDamage = w.damage;
    pl.status.attackSpeed = w.attackSpeed;
    pl.status.maxAmmo = w.maxAmmo;
    pl.status.ammo = w.maxAmmo;
}

const balance::MonsterStats &MonsterBalance(Monster mob)
{
    return mob == MAGMA ? balance::kMagma : mob == GOLEM ? balance::kGolem : balance::kOgre;
}

float SecondsBetween(chrono::system_clock::time_point from, chrono::system_clock::time_point to)
{
    return chrono::duration<float>(to - from).count();
}

// ---- 클라이언트 입력 검증

bool IsFinite(const Vector3 &v)
{
    return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
}

// 수평 방향(길이 1)으로 만든다. NaN / 무한대 / 길이 0 이면 false
// (예전에는 받은 값을 그대로 이동에 곱해서, 길이 10 짜리 벡터를 보내면 10배 빨라졌다)
bool ToFlatUnit(const Vector3 &v, Vector3 *out)
{
    if (!IsFinite(v))
        return false;
    const float len = sqrtf(v.x * v.x + v.z * v.z);
    if (len < 1e-4f)
        return false;
    *out = Vector3(v.x / len, 0.f, v.z / len);
    return true;
}

// 3D 방향(길이 1)으로 만든다. NaN / 무한대 / 길이 0 이면 false
bool ToUnit(const Vector3 &v, Vector3 *out)
{
    if (!IsFinite(v))
        return false;
    const float len = sqrtf(v.x * v.x + v.y * v.y + v.z * v.z);
    if (len < 1e-4f)
        return false;
    *out = Vector3(v.x / len, v.y / len, v.z / len);
    return true;
}

constexpr float kLootRange = 300.f;     // 상자에서 아이템을 꺼낼 수 있는 수평 거리
constexpr float kMaxShotBudget = 2.f;   // 사격 여유분 (네트워크 지연으로 입력이 몰려 와도 정상 사격은 통과)
} // namespace

bool GameMgr::cheatsEnabled = false;
bool GameMgr::mergePackets = true;
std::atomic<long long> GameMgr::packetsQueued{0};

const mapdata::World &GameMgr::SharedWorld()
{
    // 함수 안 static 초기화는 한 번만, 스레드 안전하게 실행된다
    static const mapdata::World *world = []() {
        auto *w = new mapdata::World;
        std::string error;
        const std::string exe_dir = ExecutableDirectory();
        if (!w->LoadFirst(mapdata::World::CandidatePaths(exe_dir), error) || !ValidateForProtocol(w->data, error))
        {
            LOG_ERROR("[map] failed to load the map: %s", error.c_str());
            LOG_ERROR("[map] put Map/boby_map.json and Map/map1.raw next to the server executable");
            g_log.Flush();
            exit(1);
        }
        LOG_INFO("[map] loaded %s (%zu wall tiles -> %zu boxes, %zu fences, %zu zones)", w->path.c_str(),
                 w->data.WallTiles().size(), w->wallBoxes.size(), w->fenceBoxes.size(), w->data.zones.size());
        return w;
    }();
    return *world;
}

const mapdata::NavGrid &GameMgr::SharedNav(Monster mob)
{
    // 몸 크기가 다르면 지나갈 수 있는 곳도 다르므로 종류마다 격자를 하나씩 만든다
    static const mapdata::NavGrid *grids = []() {
        const mapdata::World &world = SharedWorld();
        auto *g = new mapdata::NavGrid[3];
        const Monster kinds[3] = {MAGMA, GOLEM, OGRE};
        for (int i = 0; i < 3; ++i)
        {
            const XMFLOAT3 h = NpcHalfExtents(kinds[i]);
            g[i].Build(world, mapdata::Vec3{h.x, h.y, h.z}, world.data.physics.npcHeightOffset);
        }
        LOG_INFO("[map] navigation grids %dx%d (cell %.0f)", g[0].Width(), g[0].Depth(), g[0].CellSize());
        return g;
    }();
    return grids[mob == MAGMA ? 0 : mob == GOLEM ? 1 : 2];
}

GameMgr::GameMgr():
    world_(&SharedWorld()),
    currentZoneLevel_(0),
    roomId(0),
    playerIds{},
    currentUpdateTime(chrono::system_clock::now())
{
}


GameMgr::~GameMgr()
{
}

void GameMgr::InitGame(int id[4])
{
    std::lock_guard<std::mutex> room_lock(roomLock_);
    const mapdata::MapData &map = world_->data;
    const auto now = chrono::system_clock::now();

    // 같은 방을 다시 쓸 때 이전 게임의 상태가 남지 않게 비운다
    npc_.clear();
    interactions_.clear();
    objectBoxes_.clear();
    zones_.clear();
    rangeAttacks_.clear();
    stoneAttacks_.clear();
    isSlowed_ = false;
    isEnding = false;
    outbox_.clear();
    tickCount_ = 0;
    snapshotTick_ = 0;
    endSent_ = false;

    currentZoneLevel_ = 0;
    lastStoneAttackTime_ = now;
    startTime = now;
    roomId = arr_player[id[0]].r_id;

    //PLAYER
    {
        for (int i = 0; i < MAX_NUM_PLAYER; ++i)
        {
            playerIds[i] = id[i];
        }

        for (int i = 0; i != MAX_NUM_PLAYER; ++i)
        {
            // i: 방 안의 순서 (시작 위치 번호), p_id: 전체 플레이어 배열 번호
            const int p_id = playerIds[i];
            Player &pl = arr_player[p_id];
            pl.id = p_id;
            playerActive_[i] = true;

            // 이전 게임(같은 슬롯의 이전 접속자 포함)의 능력치 버프, 아이템, 탄 상태가 남지 않게 초기화
            pl.status = player_status();
            pl.pl_items.clear();
            pl.activeItem = ItemEmpty;
            pl.currentItem = ItemEmpty;
            pl.reloadEnable = false;
            for (auto &b : pl.bullet)
            {
                b.isInUse = false;
                b.type = NoneType;
            }

            const mapdata::Vec2 spawn = map.playerSpawns[i];
            Vector3 pos(spawn.x, world_->GroundY(spawn.x, spawn.z, map.physics.playerHeightOffset), spawn.z);
            pl.InitPos = pos;
            pl.CurPos = pos;
            pl.PrevPos = pos;
            pl.fallSpeed = 0.f;
            pl.lavaDamage = 0.f;
            pl.lastMoveTime = now;
            pl.shotBudget = 1.f;
            pl.lastInputSeq = 0;
            pl.status.hp = pl.status.maxhp = 100;

            ApplyWeaponStats(pl);
            pl.state = NoneState;

            pl.pl_look = FlatDirection(pos.x, pos.z, map.playerLookAt.x, map.playerLookAt.z);
            pl.OOBB = BoundingOrientedBox(pl.CurPos, XMFLOAT3(OBB_SCALE_PLAYER_X, OBB_SCALE_PLAYER_Y, OBB_SCALE_PLAYER_Z),
                                          XMFLOAT4(0, 0, 0, 1));
            pl.cam_look = {1, 0, 0};

            for (int j = 0; j < ItemTypeCount; ++j)
            {
                auto item = static_cast<ITEM_TYPE>(j);
                pl.pl_items.insert({item, 0});
            }
        }
    }

    //NPC: 위치, 바라보는 곳, 구역은 맵 파일. 종류별 능력치는 여기.
    {
        npc_.reserve(MAX_NUM_OBJECT);

        for (const auto &spawn : map.monsters)
        {
            NPC new_npc;
            new_npc.id = spawn.id;
            new_npc.state = NoneState;
            new_npc.zoneNum = spawn.zone;
            new_npc.fallSpeed = 0.f;
            new_npc.isAttack = false;
            new_npc.attackPacketEnable = false;
            new_npc.destPl = playerIds[0];

            switch (spawn.type)
            {
            case mapdata::MonsterType::Magma: new_npc.mob = MAGMA; break;
            case mapdata::MonsterType::Golem: new_npc.mob = GOLEM; break;
            case mapdata::MonsterType::Ogre: new_npc.mob = OGRE; break;
            }
            // 체력, 감지 범위, 사거리, 속도, 공격 간격 (Common/GameBalance.h)
            const balance::MonsterStats &stats = MonsterBalance(new_npc.mob);
            new_npc.hp = stats.hp;
            new_npc.sight = static_cast<int>(stats.sight);
            new_npc.attackRange = static_cast<int>(stats.attackRange);
            new_npc.speed = stats.speed;
            new_npc.coolTime = stats.coolTimeMs;

            float x = spawn.position.x, z = spawn.position.z;
            if (!spawn.active)
            {
                // 쓰지 않는 몬스터: 죽은 상태로 맵 밖에 둔다 (패킷 슬롯만 차지)
                x = -1000.f;
                z = -1000.f;
                new_npc.hp = 0;
                new_npc.state = Dead;
                new_npc.time_death = now - chrono::seconds(10);
            }
            new_npc.CurPos = Vector3(x, world_->GroundY(x, z, map.physics.npcHeightOffset), z);
            new_npc.InitPos = new_npc.CurPos;
            new_npc.PrevPos = new_npc.CurPos;
            new_npc.Lookvec = FlatDirection(spawn.position.x, spawn.position.z, spawn.lookAt.x, spawn.lookAt.z);
            new_npc.OOBB = BoundingOrientedBox(new_npc.CurPos, NpcHalfExtents(new_npc.mob), XMFLOAT4(0, 0, 0, 1));
            npc_.push_back(new_npc);
        }
    }

    //상자, 문, 레버: 위치와 열림 조건은 맵 파일
    {
        interactions_.reserve(MAX_NUM_INTERACTION);

        std::random_device rd;
        std::mt19937 gen(rd());
        std::uniform_int_distribution<int> dis(0, 8);

        for (const auto &def : map.objects)
        {
            INTERACTION object;
            object.id = def.slot;
            object.type = 0;
            object.state = NoneState;
            object.interactEnable = false;
            object.zoneNum = def.unlockZone >= 0 ? def.unlockZone : 99;
            switch (def.kind)
            {
            case mapdata::ObjectKind::Chest: object.objectName = CHEST; break;
            case mapdata::ObjectKind::Door: object.objectName = DOOR; break;
            case mapdata::ObjectKind::Lever: object.objectName = LEVER; break;
            case mapdata::ObjectKind::None: object.objectName = MUD; break;
            }
            if (def.kind == mapdata::ObjectKind::Chest)
            {
                for (int k = 0; k < 4; ++k)
                {
                    item_status item;
                    item.getEnable = false;
                    item.item = static_cast<ITEM_TYPE>(dis(gen));
                    object.item.push_back(item);
                }
            }

            const mapdata::Aabb box = world_->ObjectBox(def);
            object.Pos = ToVector3(world_->ObjectCenter(def));
            object.Lookvec = Vector3(def.look.x, 0.f, def.look.z);
            object.OOBB = BoundingOrientedBox(object.Pos, ToVector3(box.Half()), XMFLOAT4(0, 0, 0, 1));
            interactions_.push_back(object);
            objectBoxes_.push_back(box);
        }
    }

    rangeAttacks_.reserve(20);

    for (int i = 0; i < 20; ++i)
    {
        RangeAttack ra;
        ra.pos = Vector3(0, 0, 0);

        ra.OOBB.Center = ra.pos;
        ra.OOBB.Extents = Vector3(20, 20, 20);
        ra.activeEnable = false;

        rangeAttacks_.push_back(ra);
    }

    stoneAttacks_.reserve(10);

    for (int i = 0; i < 5; ++i)
    {
        RangeAttack ra;
        ra.pos = Vector3(0, 0, 0);
        ra.speed = 600; // 낙석: 초당 낙하 거리 (예전 틱당 10)
        ra.OOBB.Center = ra.pos;
        ra.OOBB.Extents = Vector3(50, 37, 75);
        ra.activeEnable = false;
        stoneAttacks_.push_back(ra);
    }
    for (int i = 0; i < 5; ++i)
    {
        RangeAttack ra;
        ra.pos = Vector3(0, 0, 0);
        ra.speed = 600; // 낙석: 초당 낙하 거리 (예전 틱당 10)
        ra.OOBB.Center = ra.pos;
        ra.OOBB.Extents = Vector3(30, 22.5, 37);
        ra.activeEnable = false;
        stoneAttacks_.push_back(ra);
    }

    // 구역: 맵 파일의 구역 순서대로, 각 구역의 몬스터는 monsters[].zone 에서
    for (const auto &z : map.zones)
    {
        ZONE zone;
        zone.isClear = false;
        zone.monsterID = z.monsters;
        zones_.push_back(zone);
    }

    QueueGameStart(); // 첫 스냅샷보다 먼저 나가도록 같은 outbox 에 넣는다
    isRunning = true;
}

GameMgr::PlayerList GameMgr::RoomPlayers() const
{
    PlayerList players;
    for (int i = 0; i < MAX_NUM_PLAYER; ++i)
        if (playerActive_[i])
            players.items[players.count++] = &arr_player[playerIds[i]];
    return players;
}

bool GameMgr::IsActivePlayer(int globalId) const
{
    for (int i = 0; i < MAX_NUM_PLAYER; ++i)
        if (playerActive_[i] && playerIds[i] == globalId)
            return true;
    return false;
}

int GameMgr::RemovePlayer(int globalId)
{
    std::lock_guard<std::mutex> room_lock(roomLock_);
    int remaining = 0;
    for (int i = 0; i < MAX_NUM_PLAYER; ++i)
    {
        if (playerActive_[i] && playerIds[i] == globalId)
        {
            // 나갈 때의 모습을 남겨 두고 (죽은 상태로) 슬롯을 놓는다
            const Player &pl = arr_player[globalId];
            player_packet gone{};
            gone.id = static_cast<unsigned short>(i);
            gone.position = pl.CurPos;
            gone.lookDirection = pl.pl_look;
            gone.cameraLook = pl.cam_look;
            gone.status.healthPoints = 0;
            gone.status.maxHealthPoints = pl.status.maxhp;
            gone.status.attackSpeed = pl.status.attackSpeed;
            gone.state = Dead;
            gone.currentItem = ItemEmpty;
            departed_[i] = gone;
            playerActive_[i] = false;
        }
        remaining += playerActive_[i] ? 1 : 0;
    }
    // 나간 플레이어를 쫓던 몬스터는 멈춘다
    for (auto &npc : npc_)
    {
        if (npc.destPl == globalId && (npc.state == Hit || npc.state == Attacking))
        {
            npc.state = NoneState;
            npc.isAttack = false;
            npc.attackPacketEnable = false;
        }
    }
    return remaining;
}

void GameMgr::SessionInfo(int &playSeconds, bool &cleared, int &clearSeconds) const
{
    std::lock_guard<std::mutex> room_lock(roomLock_);
    const auto until = isEnding ? endTime : chrono::system_clock::now();
    playSeconds = static_cast<int>(chrono::duration_cast<chrono::seconds>(until - startTime).count());
    cleared = isEnding;
    clearSeconds = isEnding ? playSeconds : 0;
}

void GameMgr::EndGame()
{
    std::lock_guard<std::mutex> room_lock(roomLock_);
    isRunning = false;
    outbox_.clear();
    for (bool &active : playerActive_)
        active = false;
}

std::vector<const mapdata::Aabb *> GameMgr::CollectBlockers() const
{
    std::vector<const mapdata::Aabb *> blockers;
    blockers.reserve(world_->wallBoxes.size() + world_->fenceBoxes.size() + objectBoxes_.size());
    world_->AppendStaticBlockers(blockers);
    const std::vector<const mapdata::Aabb *> objects = CollectObjectBlockers();
    blockers.insert(blockers.end(), objects.begin(), objects.end());
    return blockers;
}

std::vector<const mapdata::Aabb *> GameMgr::CollectObjectBlockers() const
{
    std::vector<const mapdata::Aabb *> blockers;
    for (size_t i = 0; i < interactions_.size(); ++i)
    {
        const INTERACTION &o = interactions_[i];
        if (o.objectName == MUD)
            continue; // 미사용 슬롯
        if (o.objectName == DOOR && o.interactEnable)
            continue; // 열린 문
        blockers.push_back(&objectBoxes_[i]);
    }
    return blockers;
}

bool GameMgr::AllLeversPulled() const
{
    for (const auto &o : interactions_)
        if (o.objectName == LEVER && !o.interactEnable)
            return false;
    return true;
}

bool GameMgr::HasLineOfSight(const Vector3 &from, const Vector3 &to) const
{
    const Vector3 delta = to - from;
    const float distance = delta.length();
    if (distance < 1.f)
        return true;
    const Vector3 dir = delta / distance;
    if (StaticHitDistance(from, dir, distance) < distance)
        return false;
    const mapdata::Vec3 o = ToVec3(from), d = ToVec3(dir);
    for (size_t i = 0; i < interactions_.size(); ++i)
    {
        if (interactions_[i].objectName != DOOR || interactions_[i].interactEnable)
            continue; // 닫힌 문만 시야를 가린다
        float t;
        if (mapdata::physics::RayAabb(o, d, objectBoxes_[i], &t) && t < distance)
            return false;
    }
    return true;
}

float GameMgr::StaticHitDistance(const Vector3 &origin, const Vector3 &direction, float max_distance) const
{
    float nearest = FLT_MAX;
    const mapdata::Vec3 o = ToVec3(origin), d = ToVec3(direction);
    float t;
    if (world_->height.Raycast(o, d, (std::min)(max_distance, 10000.f), &t))
        nearest = t;
    for (const auto &b : world_->wallBoxes) // 난간은 총알이 통과
        if (mapdata::physics::RayAabb(o, d, b, &t) && t < nearest)
            nearest = t;
    return nearest;
}

void GameMgr::Update()
{
    std::lock_guard<std::mutex> room_lock(roomLock_);
    UpdateLocked();
}

namespace
{
double MsSince(chrono::steady_clock::time_point &from)
{
    const auto now = chrono::steady_clock::now();
    const double ms = chrono::duration<double, std::milli>(now - from).count();
    from = now;
    return ms;
}
} // namespace

void GameMgr::UpdateLocked(TickPhases *phases)
{
    auto mark = chrono::steady_clock::now();
    const mapdata::PhysicsConfig &physics = world_->data.physics;
    const auto now = chrono::system_clock::now();
    // 지난 Update 이후 흐른 시간 (중력용). 너무 길면 한 번에 멀리 떨어지지 않게 제한
    const float dt = (std::min)((std::max)(SecondsBetween(currentUpdateTime, now), 0.f), 0.1f);
    updateSeconds_ = dt; // TracePlayer 의 이동량에 사용 (몬스터, 투사체, 낙석 속도는 모두 초당)

    for (int n_id = 0; n_id < MAX_NUM_OBJECT; ++n_id)
    {
        switch (npc_[n_id].state)
        {
        case NoneState:
        {
            // 지금 구역의 몬스터만 깨어난다 (플레이어마다가 아니라 몬스터마다 한 번만 확인)
            const auto &zone_mobs = zones_.at(currentZoneLevel_).monsterID;
            if (find(zone_mobs.begin(), zone_mobs.end(), n_id) == zone_mobs.end())
                break;
            for (Player &p : RoomPlayers())
            {
                if (p.status.hp <= 0)
                    continue;
                if (Vector3::Distance(npc_[n_id].CurPos, p.CurPos) < npc_[n_id].sight)
                {
                    npc_[n_id].destPl = p.id;
                    npc_[n_id].state = Hit;
                }
            }
            break;
        }
        case Hit:
            TracePlayer(n_id);
            break;

        case Attacking:
            AttackPlayer(n_id);
            break;

        case Dead:
        {
            if (chrono::system_clock::now() - npc_[n_id].time_death > chrono::milliseconds(2000))
            {
                npc_[n_id].CurPos.x = -1000.f;
                npc_[n_id].CurPos.z = -1000.f;
                npc_[n_id].PrevPos.x = -1000.f;
                npc_[n_id].PrevPos.z = -1000.f;
            }
            break;
        }
        default:
            break;
        }

        // 중력 (시간 기반). 오르막은 바로 올라선다.
        mapdata::physics::ApplyGravity(npc_[n_id].CurPos.y, npc_[n_id].fallSpeed,
                                       world_->GroundY(npc_[n_id].CurPos.x, npc_[n_id].CurPos.z,
                                                       physics.npcHeightOffset),
                                       dt, physics.gravity, physics.maxFallSpeed);


        if (npc_[n_id].CurPos != npc_[n_id].PrevPos)
        {
            Vector3 Lookvec = npc_[n_id].CurPos - npc_[n_id].PrevPos;
            Lookvec.y = 0.f;
            npc_[n_id].Lookvec = Lookvec.normalized();
        }

        npc_[n_id].OOBB = BoundingOrientedBox(npc_[n_id].CurPos, NpcHalfExtents(npc_[n_id].mob), XMFLOAT4(0, 0, 0, 1));

        // init lookvec
        if (npc_[n_id].Lookvec.x == 0.f && npc_[n_id].Lookvec.y == 0.f && npc_[n_id].Lookvec.z == 0.f)
            npc_[n_id].Lookvec = {1, 0, 0};

        npc_[n_id].PrevPos = npc_[n_id].CurPos;
    }
    if (phases)
        phases->monsters += MsSince(mark);

    for (auto &ra : rangeAttacks_)
    {
        if (!ra.activeEnable)
            continue;
        ra.pos = ra.pos + ra.look * (ra.speed * dt);
        ra.OOBB.Center = ra.pos;
        if (chrono::system_clock::now() - ra.liveTime > chrono::seconds(3))
        {
            ra.activeEnable = false;
            continue;
        }
        for (Player &p : RoomPlayers())
        {
            if (ra.OOBB.Intersects(p.OOBB))
            {
                if (arr_player[p.id].status.block < Mathf::RandF(0, 100))
                    arr_player[p.id].status.hp = Mathf::Max(arr_player[p.id].status.hp - 10, 0);
                ra.activeEnable = false;

                break;
            }
        }
        // 벽이나 지형에 닿으면 사라짐 (난간은 통과)
        const mapdata::Vec3 ra_half{ra.OOBB.Extents.x, ra.OOBB.Extents.y, ra.OOBB.Extents.z};
        if (ra.pos.y < world_->height.HeightAt(ra.pos.x, ra.pos.z))
            ra.activeEnable = false;
        for (const auto &b : world_->wallBoxes)
        {
            if (!ra.activeEnable)
                break;
            if (mapdata::physics::Overlaps(ToVec3(ra.pos), ra_half, b))
                ra.activeEnable = false;
        }

    }
    const mapdata::StoneRain &rain = world_->data.stoneRain;
    if (currentZoneLevel_ == rain.zone && now - lastStoneAttackTime_ > chrono::milliseconds(rain.intervalMs))
    {
        for (auto &st : stoneAttacks_)
        {
            if (!st.activeEnable)
            {
                st.pos = Vector3(Mathf::RandF(rain.min.x, rain.max.x), rain.spawnY, Mathf::RandF(rain.min.z, rain.max.z));
                st.OOBB.Center = st.pos;
                st.activeEnable = true;
                st.liveTime = chrono::system_clock::now();
                break;
            }
        }
        lastStoneAttackTime_ = chrono::system_clock::now();
    }

    for (auto &st : stoneAttacks_)
    {
        if (!st.activeEnable)
            continue;
        st.pos.y -= st.speed * dt;
        st.OOBB.Center = st.pos;
        // 4초가 지나거나 땅에 닿으면 사라짐
        if (chrono::system_clock::now() - st.liveTime > chrono::seconds(4) ||
            st.pos.y - st.OOBB.Extents.y <= world_->height.HeightAt(st.pos.x, st.pos.z))
        {
            st.activeEnable = false;
            continue;
        }
        for (Player &p : RoomPlayers())
        {
            if (st.OOBB.Intersects(p.OOBB))
            {
                if (arr_player[p.id].status.block < Mathf::RandF(0, 100))
                    arr_player[p.id].status.hp = Mathf::Max(arr_player[p.id].status.hp - 20, 0);
                st.activeEnable = false;
                break;
            }
        }
    }

    if (isSlowed_ && chrono::system_clock::now() - slowEffectEndTime > chrono::seconds(20))
        isSlowed_ = false;

    if (npc_[9].state == Dead && chrono::system_clock::now() - npc_[9].time_death > chrono::seconds(4))
    {
        if (isEnding == false)
        {
            isEnding = true;
            endTime = chrono::system_clock::now();
        }
    }

    currentUpdateTime = chrono::system_clock::now();
    if (phases)
        phases->projectiles += MsSince(mark);
}


void GameMgr::TracePlayer(int n_id)
{
    NPC &npc = npc_[n_id];
    int p_id = npc.destPl;
    if (!IsActivePlayer(p_id) || arr_player[p_id].status.hp <= 0)
    {
        npc.state = NoneState;
        npc.path.clear();
        return;
    }
    Vector3 player_pos = arr_player[p_id].CurPos;
    player_pos.y -= 20;
    float dis = Vector3::Distance(npc.CurPos, player_pos);
    float speed = npc.speed * updateSeconds_; // 이번 Update 동안 움직일 거리
    if (isSlowed_)
        speed *= 0.5;

    // 사거리 안이고 벽이나 닫힌 문에 가리지 않을 때만 공격한다 (벽 너머로 쏘지 않게)
    if (dis <= npc.attackRange && HasLineOfSight(npc.CurPos, arr_player[p_id].CurPos))
    {
        npc.state = Attacking;
        npc.isAttack = true;
        npc.time_last_attack = chrono::system_clock::now();
        npc.path.clear();
        return;
    }

    // 어디로 갈지: 직선으로 갈 수 있으면 플레이어에게 바로, 아니면 A* 경로의 다음 지점으로
    const mapdata::NavGrid &nav = SharedNav(npc.mob);
    const std::vector<const mapdata::Aabb *> objects = CollectObjectBlockers();
    const mapdata::Vec3 from = ToVec3(npc.CurPos), target = ToVec3(player_pos);
    mapdata::Vec3 waypoint = target;
    if (nav.LineClear(from, target, objects))
    {
        npc.path.clear();
    }
    else
    {
        const auto now = chrono::system_clock::now();
        if (now >= npc.nextRepath) // 경로는 0.5초마다 다시 찾는다 (플레이어가 움직이므로)
        {
            if (!nav.FindPath(from, target, objects, npc.path))
                npc.path.clear(); // 갈 길이 없음 (닫힌 문 너머 등): 제자리에서 기다린다
            npc.pathIndex = 0;
            npc.nextRepath = now + chrono::milliseconds(500);
        }
        // 도착한 지점은 건너뛴다
        while (npc.pathIndex < npc.path.size())
        {
            const mapdata::Vec3 &p = npc.path[npc.pathIndex];
            const float dx = p.x - from.x, dz = p.z - from.z;
            if (dx * dx + dz * dz > 5.f * 5.f)
                break;
            ++npc.pathIndex;
        }
        if (npc.pathIndex >= npc.path.size())
            return;
        waypoint = npc.path[npc.pathIndex];
    }

    // 수평으로만 다가가고 (높이는 중력과 지형이 정함), 벽 / 난간 / 닫힌 문에 막히면 따라 미끄러진다
    const float dx = waypoint.x - npc.CurPos.x, dz = waypoint.z - npc.CurPos.z;
    const float horizontal = sqrtf(dx * dx + dz * dz);
    if (horizontal > 0.001f)
    {
        const float step = (std::min)(speed, horizontal);
        const XMFLOAT3 half = NpcHalfExtents(npc.mob);
        const mapdata::Vec3 moved =
            mapdata::physics::MoveAndSlide(from, mapdata::Vec3{half.x, half.y, half.z}, dx / horizontal * step,
                                           dz / horizontal * step, CollectBlockers());
        npc.CurPos.x = moved.x;
        npc.CurPos.z = moved.z;
    }
}


void GameMgr::AttackPlayer(int n_id)
{
    int p_id = npc_[n_id].destPl;
    if (!IsActivePlayer(p_id)) // 대상이 게임에서 나감
    {
        npc_[n_id].state = NoneState;
        npc_[n_id].isAttack = false;
        npc_[n_id].attackPacketEnable = false;
        return;
    }

    if (0 < arr_player[p_id].status.hp && chrono::system_clock::now() - npc_[n_id].time_last_attack >
        chrono::milliseconds(npc_[n_id].coolTime) && npc_[n_id].isAttack)
    {
        if (npc_[n_id].mob == OGRE)
        {
            if (arr_player[p_id].status.block < Mathf::RandF(0, 100))
            {
                arr_player[p_id].m_slock.lock();
                arr_player[p_id].status.hp = Mathf::Max(arr_player[p_id].status.hp - 10, 0);
                arr_player[p_id].m_slock.unlock();
            }
        }
        else if (npc_[n_id].mob == MAGMA)
        {
            for (auto &p : rangeAttacks_)
            {
                Matrix4x4 world = Matrix4x4::identity;
                if (!p.activeEnable)
                {
                    p.pos = npc_[n_id].CurPos + npc_[n_id].Lookvec * 30;
                    world._41 = p.pos.x;
                    world._42 = p.pos.y;
                    world._43 = p.pos.z;
                    p.OOBB.Transform(p.OOBB, XMLoadFloat4x4(&world));
                    p.speed = 1500; // 초당 (예전 틱당 25)
                    p.look = (arr_player[p_id].CurPos - npc_[n_id].CurPos).normalized();
                    p.activeEnable = true;
                    p.liveTime = chrono::system_clock::now();
                    break;
                }
            }
        }
        else
        {
            for (Player &p : RoomPlayers())
            {
                if (npc_[n_id].CurPos.x - 400 < p.CurPos.x && npc_[n_id].CurPos.x + 400 > p.CurPos.x
                    && npc_[n_id].CurPos.z - 400 < p.CurPos.z && npc_[n_id].CurPos.z + 400 > p.CurPos.z)
                {
                    if (p.status.block < Mathf::RandF(0, 100))
                    {
                        p.m_slock.lock();
                        p.status.hp = Mathf::Max(p.status.hp - 30, 0);
                        p.m_slock.unlock();
                    }
                }
            }
        }
        npc_[n_id].attackPacketEnable = true;
        npc_[n_id].isAttack = false;
    }
    if (0 < arr_player[p_id].status.hp && chrono::system_clock::now() - npc_[n_id].time_last_attack >
        chrono::milliseconds(npc_[n_id].coolTime + 200))
    {
        npc_[n_id].attackPacketEnable = false;
    }
    if (0 < arr_player[p_id].status.hp && chrono::system_clock::now() - npc_[n_id].time_last_attack >
        chrono::milliseconds(2500))
    {
        npc_[n_id].state = Hit;
    }
    if (arr_player[p_id].status.hp <= 0)
    {
        npc_[n_id].state = NoneState;
        npc_[n_id].attackPacketEnable = false;
    }
}

//버그가 있음
void GameMgr::CheckPlayerDead(const int p_id)
{
    if (arr_player[p_id].status.hp <= 0 && arr_player[p_id].state != Dead)
    {\
        arr_player[p_id].m_slock.lock();
        arr_player[p_id].timeDead = chrono::system_clock::now();
        arr_player[p_id].state = Dead;
        arr_player[p_id].CurPos = arr_player[p_id].InitPos;
        arr_player[p_id].fallSpeed = 0.f;
        arr_player[p_id].lavaDamage = 0.f;
        arr_player[p_id].m_slock.unlock();
    }


    if (arr_player[p_id].state == Dead && chrono::system_clock::now() - arr_player[p_id].timeDead >
        chrono::milliseconds(2000))
    {
        player_status ps;
        arr_player[p_id].m_slock.lock();
        const int hp = arr_player[p_id].status.maxhp;
        arr_player[p_id].status = ps;
        arr_player[p_id].status.maxhp = arr_player[p_id].status.hp = Mathf::Min(hp, 100);
        ApplyWeaponStats(arr_player[p_id]);
        arr_player[p_id].activeItem = ItemEmpty;
        arr_player[p_id].state = NoneState;
        arr_player[p_id].m_slock.unlock();
    }
}

void GameMgr::ProcessKeyInput(cs_ingame_packet cspacket)
{
}

void GameMgr::ProcessPacket(int p_id, unsigned char *p_buf)
{
    std::lock_guard<std::mutex> room_lock(roomLock_);
    const cs_ingame_packet *cs_packet = reinterpret_cast<cs_ingame_packet *>(p_buf);

    // 이 입력으로 생긴 일회성 결과(맞은 곳, 얻은 아이템)는 함수를 나갈 때 방 전체에 보낼 패킷으로 쌓는다.
    // 예전에는 입력에 대한 응답 스냅샷에만 실려서, 쏜 사람만 그 한 번 볼 수 있었다.
    struct QueueEventsOnExit
    {
        GameMgr *game;
        int p_id;
        ~QueueEventsOnExit()
        {
            const int slot = game->SlotOf(p_id);
            if (slot < 0)
                return;
            const Player &pl = arr_player[p_id];
            bool shot = false;
            for (const auto &bullet : pl.bullet)
                shot = shot || bullet.isInUse;
            if (shot)
            {
                sc_shot_packet packet = gamestate::Zeroed<sc_shot_packet>();
                packet.size = sizeof(packet);
                packet.type = SC_SHOT_PACKET;
                packet.playerIndex = slot;
                memcpy(packet.bullet, pl.bullet, sizeof(packet.bullet));
                game->Queue(-1, packet);
            }
            if (pl.currentItem != ItemEmpty)
            {
                sc_item_packet packet{sizeof(sc_item_packet), SC_ITEM_PACKET, slot, pl.currentItem};
                game->Queue(-1, packet);
            }
        }
    } queue_events{this, p_id};
    arr_player[p_id].lastInputSeq = cs_packet->inputSeq; // 이 입력이 반영된 스냅샷에서 클라이언트가 지연을 잰다

    for (int i = 0; i < 5; ++i)
    {
        arr_player[p_id].bullet[i].isInUse = false;
        arr_player[p_id].bullet[i].type = NoneType;
    }
    arr_player[p_id].currentItem = ItemEmpty;


    Player &pl = arr_player[p_id];
    const mapdata::PhysicsConfig &physics = world_->data.physics;

    // 지난 입력 이후 흐른 시간 (이동, 중력, 용암 피해). 첫 패킷이나 오래 끊겼다 온 경우는 제한
    const auto now = chrono::system_clock::now();
    const float dt = (std::min)((std::max)(SecondsBetween(pl.lastMoveTime, now), 0.f), 0.1f);
    pl.lastMoveTime = now;

    // 방향 검증: 이동 방향은 수평 길이 1, 조준 방향은 길이 1. 쓸 수 없는 값(NaN 등)이면
    // 이동하지 않고 조준은 이전 값을 유지한다. 조준은 이번 패킷의 사격 / 상호작용에 바로 쓴다.
    Vector3 look;
    const bool look_ok = ToFlatUnit(cs_packet->lookDirection, &look);
    if (look_ok)
        pl.pl_look = look;
    Vector3 aim;
    if (ToUnit(cs_packet->cameraLook, &aim))
        pl.cam_look = aim;

    // 사격 여유분: 무기의 공격 간격(attackSpeed 초)마다 1 발씩 쌓이고 최대 kMaxShotBudget
    pl.shotBudget = (std::min)(pl.shotBudget + dt / (std::max)(pl.status.attackSpeed, 0.05f), kMaxShotBudget);

    if (pl.state != Dead)
    {
        // 이동량 = 초당 속도 x 지난 입력 이후 시간. 클라이언트가 입력을 30Hz 로 보내든 60Hz 로 보내든
        // 같은 시간 동안 같은 거리를 간다. 바라보는 방향 기준으로 앞뒤 / 좌우
        const float speed = look_ok ? pl.status.speed * dt : 0.f;
        float dx = 0.f, dz = 0.f;
        if (cs_packet->input.Key_W)
        {
            dx += look.x * speed;
            dz += look.z * speed;
        }
        if (cs_packet->input.Key_S)
        {
            dx -= look.x * speed;
            dz -= look.z * speed;
        }
        if (cs_packet->input.Key_A)
        {
            dx -= look.z * speed;
            dz += look.x * speed;
        }
        if (cs_packet->input.Key_D)
        {
            dx += look.z * speed;
            dz -= look.x * speed;
        }
        const bool moving = cs_packet->input.Key_W || cs_packet->input.Key_S || cs_packet->input.Key_A ||
                            cs_packet->input.Key_D;
        pl.state = moving ? Moving : NoneState;

        if (dx != 0.f || dz != 0.f)
        {
            // 벽 / 난간 / 닫힌 문 / 상자에 막히면 그 방향만 막고 벽을 따라 미끄러진다
            const mapdata::Vec3 moved = mapdata::physics::MoveAndSlide(ToVec3(pl.CurPos), physics.playerHalfExtents,
                                                                       dx, dz, CollectBlockers());
            pl.CurPos.x = moved.x;
            pl.CurPos.z = moved.z;
        }

        if (cs_packet->input.Key_Q == true)
        {
            if (pl.activeItem == ItemMaxHpUp)
            {
                pl.status.hp = Mathf::Min(pl.status.hp + 20, pl.status.maxhp);
            }
            else if (pl.activeItem == ItemMonsterSlow)
            {
                isSlowed_ = true;
                slowEffectEndTime = chrono::system_clock::now();
            }
            pl.activeItem = ItemEmpty;
        }

        // 디버그 순간이동 (B, N): 위치와 구역은 맵 파일의 debugWarps. 서버를 --cheats 로 띄웠을 때만
        for (const auto &warp : world_->data.warps)
        {
            const bool pressed = cheatsEnabled && ((warp.key == "B" && cs_packet->input.Key_B) ||
                                                   (warp.key == "N" && cs_packet->input.Key_N));
            if (!pressed)
                continue;
            pl.CurPos = Vector3(warp.position.x,
                                world_->GroundY(warp.position.x, warp.position.z, physics.playerHeightOffset),
                                warp.position.z);
            pl.fallSpeed = 0.f;
            currentZoneLevel_ = warp.zone;
        }
        if (cheatsEnabled && cs_packet->input.Key_M == true)
        {
            pl.status.attackDamage = 500;
        }
    }
    if (cs_packet->input.Key_E == true)
    {
        PickInteractionObject(p_id);
    }

    if (cs_packet->input.Key_R == true)
    {
        if (!arr_player[p_id].reloadEnable && arr_player[p_id].status.ammo < arr_player[p_id].status.maxAmmo)
        {
            arr_player[p_id].reloadEnable = true;
            arr_player[p_id].timeReload = chrono::system_clock::now();
        }
    }

    //아이템 처리: 클라이언트가 고른 상자 / 아이템 번호를 검증한다.
    // (예전에는 검사 없이 interactions_[chestId].item.at(itemId) 를 불러서, 문처럼 아이템이 없는 슬롯을
    //  보내면 예외가 워커 스레드를 빠져나가 서버가 종료됐다)
    if (cs_packet->item.doSend && pl.state != Dead)
    {
        const int chest_id = cs_packet->item.chestId;
        const int item_id = cs_packet->item.itemId;
        bool valid = chest_id >= 0 && chest_id < static_cast<int>(interactions_.size());
        if (valid)
        {
            const INTERACTION &chest = interactions_[chest_id];
            const float dx = chest.Pos.x - pl.CurPos.x, dz = chest.Pos.z - pl.CurPos.z;
            valid = chest.objectName == CHEST && chest.interactEnable // 열린 상자만
                    && item_id >= 0 && item_id < static_cast<int>(chest.item.size()) &&
                    dx * dx + dz * dz <= kLootRange * kLootRange; // 가까이 있을 때만
        }
        if (!valid)
            LOG_WARN("player %d: rejected item pickup (chest %d, item %d)", p_id, chest_id, item_id);
        else
        {
            item_status &item = interactions_[chest_id].item[item_id];
            auto owned = pl.pl_items.find(item.item);
            if (!item.getEnable && owned != pl.pl_items.end())
            {
                owned->second += 1;
                item.getEnable = true;
                SetItem(p_id, item.item);
            }
        }
    }

    // 사격: 탄약, 재장전에 더해 무기 공격 간격을 서버에서 확인한다 (연사 속도 조작 방지)
    if (cs_packet->type == CS_SHOOT_PACKET && arr_player[p_id].state != Dead)
    {
        if (arr_player[p_id].status.ammo > 0 && !arr_player[p_id].reloadEnable && pl.shotBudget >= 1.f)
        {
            pl.shotBudget -= 1.f;
            arr_player[p_id].state = Attacking;
            arr_player[p_id].status.ammo--;
            if (arr_player[p_id].wp_type == WeaponShotgun)
                FindCollideObjectShotGun(p_id);
            else
                FindCollideObject(p_id);
        }

    }
    if (arr_player[p_id].status.ammo == 0)
    {
        if (!arr_player[p_id].reloadEnable)
        {
            arr_player[p_id].reloadEnable = true;
            arr_player[p_id].timeReload = chrono::system_clock::now();
        }
    }
    if (chrono::system_clock::now() - arr_player[p_id].timeReload > chrono::milliseconds(2200) && arr_player[p_id].
        reloadEnable)
    {
        arr_player[p_id].status.ammo = arr_player[p_id].status.maxAmmo;
        arr_player[p_id].reloadEnable = false;
    }
    // 중력 (시간 기반). 오르막과 계단은 바로 올라선다.
    mapdata::physics::ApplyGravity(pl.CurPos.y, pl.fallSpeed,
                                   world_->GroundY(pl.CurPos.x, pl.CurPos.z, physics.playerHeightOffset), dt,
                                   physics.gravity, physics.maxFallSpeed);

    // 용암: 용암 영역에서 지형이 용암 표면보다 낮은 곳에 서 있으면 초당 피해
    const float lava_dps = world_->LavaDamagePerSecond(pl.CurPos.x, pl.CurPos.z);
    if (lava_dps > 0.f && pl.state != Dead && pl.status.hp > 0)
    {
        pl.lavaDamage += lava_dps * dt;
        const int damage = static_cast<int>(pl.lavaDamage);
        pl.lavaDamage -= static_cast<float>(damage);
        pl.status.hp = Mathf::Max(pl.status.hp - damage, 0);
    }
    else
        pl.lavaDamage = 0.f;

    pl.OOBB = BoundingOrientedBox(pl.CurPos, XMFLOAT3(OBB_SCALE_PLAYER_X, OBB_SCALE_PLAYER_Y, OBB_SCALE_PLAYER_Z),
                                  XMFLOAT4(0, 0, 0, 1));

    CheckPlayerDead(p_id);

    arr_player[p_id].PrevPos = arr_player[p_id].CurPos;
}


bool GameMgr::CollideObjectByRayIntersection(const BoundingOrientedBox &objectBoundingBox, const Vector3 &position,
                                             const Vector3 &direction, float *distance)
{
    const XMVECTOR ray_origin = XMLoadFloat3(&position);
    const XMVECTOR ray_direction = XMLoadFloat3(&direction);
    return objectBoundingBox.Intersects(ray_origin, ray_direction, *distance);
} // ���� �߻�

void GameMgr::PickInteractionObject(const int p_id)
{
    // 바라보는 방향 150 안의 가장 가까운 상자 / 문 / 레버
    bool isIntersected = false;
    float hit_distance = 0.f, nearest_hit_distance = 150.f;
    int object_id = -1;
    Vector3 camera_pos = arr_player[p_id].CurPos;
    camera_pos.y += 20;
    Vector3 look = arr_player[p_id].cam_look;
    if (look == Vector3(0, 0, 0))
        return;
    look = look.normalized();

    for (int i = 0; i < MAX_NUM_INTERACTION; ++i)
    {
        if (interactions_[i].objectName == MUD)
            continue; // 미사용 슬롯
        isIntersected = CollideObjectByRayIntersection(interactions_[i].OOBB, camera_pos, look, &hit_distance);
        if (isIntersected && (hit_distance < nearest_hit_distance))
        {
            nearest_hit_distance = hit_distance;
            object_id = i;
        }
    }
    if (object_id < 0 || interactions_[object_id].interactEnable)
        return;

    // 열림 조건 (맵 파일의 objects[].unlockZone / requiresLever)
    //  - unlockZone 구역의 몬스터가 모두 죽어야 하고, requiresLever 면 레버를 먼저 당겨야 한다
    //  - 열리면 다음 구역(unlockZone + 1)으로 진행한다
    const mapdata::MapObject &def = world_->data.objects[object_id];
    bool isOpen = true;
    if (def.unlockZone >= 0)
    {
        for (int m : zones_.at(def.unlockZone).monsterID)
            if (npc_[m].hp > 0)
                isOpen = false;
    }
    if (def.requiresLever && !AllLeversPulled())
        isOpen = false;

    if (isOpen && def.unlockZone >= 0)
    {
        const int last_zone = static_cast<int>(zones_.size()) - 1;
        currentZoneLevel_ = (std::max)(currentZoneLevel_, (std::min)(def.unlockZone + 1, last_zone));
    }
    interactions_[object_id].interactEnable = isOpen;
}

void GameMgr::FindCollideObject(int p_id)
{
    Vector3 camera_pos = arr_player[p_id].CurPos;
    camera_pos.y += 20;
    bool isIntersected = false;
    float hit_distance = FLT_MAX, nearest_hit_distance = FLT_MAX;
    ObjectType object_type = NoneType;
    int object_id = 0;
    if (arr_player[p_id].cam_look == Vector3(0, 0, 0))
        arr_player[p_id].cam_look = Vector3(0, 1, 0);
    // 모든 판정(몬스터, 오브젝트, 벽, 지형)이 같은 거리 단위를 쓰도록 길이 1 로 맞춘다
    arr_player[p_id].cam_look = arr_player[p_id].cam_look.normalized();
    arr_player[p_id].bullet[0].isInUse = true;

    Matrix4x4 collide_position = Matrix4x4::identity; // identity: 4x4 danwi
    for (int i = 0; i < MAX_NUM_OBJECT; ++i) // monster check
    {
        if (npc_[i].hp <= 0)
            continue;
        isIntersected = CollideObjectByRayIntersection(npc_[i].OOBB, camera_pos, arr_player[p_id].cam_look,
                                                       &hit_distance);
        if (isIntersected && (hit_distance < nearest_hit_distance))
        {
            nearest_hit_distance = hit_distance;
            object_type = NPCType;
            object_id = i;
        }
    }

    for (int i = 0; i < MAX_NUM_INTERACTION; ++i) // monster check
    {
        if (interactions_[i].objectName == DOOR && interactions_[i].interactEnable == true)
            continue;
        isIntersected = CollideObjectByRayIntersection(interactions_[i].OOBB, camera_pos, arr_player[p_id].cam_look,
                                                       &hit_distance);
        if (isIntersected && (hit_distance < nearest_hit_distance))
        {
            nearest_hit_distance = hit_distance;
            object_type = StaticType;
            object_id = i;
        }
    }

    // 벽과 지형 (난간은 통과)
    {
        const float static_hit = StaticHitDistance(camera_pos, arr_player[p_id].cam_look);
        if (static_hit < nearest_hit_distance)
        {
            nearest_hit_distance = static_hit;
            object_type = StaticType;
            object_id = -1;
        }
    }

    ////////////////////////////////////////
    if (NoneType != object_type)
    {
        float fDistance = static_cast<float>(pow(nearest_hit_distance, 2));
        float fSumLookPos = static_cast<float>(pow(arr_player[p_id].cam_look.x, 2)) + static_cast<float>(
            pow(arr_player[p_id].cam_look.y, 2)) + static_cast<float>(pow(arr_player[p_id].cam_look.z, 2));
        float fFinal = fDistance / fSumLookPos;
        // return collision CurPos (burn effects)
        collide_position._41 = camera_pos.x + arr_player[p_id].cam_look.x * (sqrt(fFinal) - 2);
        collide_position._42 = camera_pos.y + arr_player[p_id].cam_look.y * (sqrt(fFinal) - 2);
        collide_position._43 = camera_pos.z + arr_player[p_id].cam_look.z * (sqrt(fFinal) - 2);

        arr_player[p_id].bullet[0].position.x = collide_position._41;
        arr_player[p_id].bullet[0].position.y = collide_position._42;
        arr_player[p_id].bullet[0].position.z = collide_position._43;
    }

    switch (object_type)
    {
    case NoneType:
        arr_player[p_id].bullet[0].isInUse = false;
        break;
    case NPCType:
        if (npc_[object_id].state != Dead)
        {
            arr_player[p_id].bullet[0].type = NPCType;
            for (int p : zones_.at(npc_[object_id].zoneNum).monsterID)
            {
                if (npc_[p].state != NoneState)
                    continue;
                npc_[p].destPl = p_id;
                npc_[p].state = Hit;
            }
            if (npc_[object_id].destPl != p_id)
            {
                if (!IsActivePlayer(npc_[object_id].destPl) ||
                    Vector3::Distance(npc_[object_id].CurPos, arr_player[p_id].CurPos) < Vector3::Distance(
                    npc_[object_id].CurPos, arr_player[npc_[object_id].destPl].CurPos))
                {
                    npc_[object_id].destPl = p_id;
                    npc_[object_id].state = Hit;
                }
            }

            if (0 < npc_[object_id].hp)
            {
                //몬스터 즉사 아이템 처리
                if (arr_player[p_id].status.instantDeath > npc_[object_id].hp && npc_[object_id].mob != GOLEM)
                    npc_[object_id].hp = 0;
                else
                {
                    float damage = arr_player[p_id].status.attackDamage;
                    //보스 데미지 증가 아이템처리
                    if (npc_[object_id].mob == GOLEM)
                        damage = damage + damage * arr_player[p_id].status.bossDamage * 0.01;
                    npc_[object_id].hp -= damage;
                    npc_[object_id].hp = Mathf::Max(npc_[object_id].hp, 0);
                }
                // 맞은 몬스터는 감지 범위 밖이라도 쏜 플레이어를 쫓는다
                if (0 < npc_[object_id].hp && npc_[object_id].state == NoneState)
                {
                    npc_[object_id].destPl = p_id;
                    npc_[object_id].state = Hit;
                }

                if (npc_[object_id].hp == 0)
                {
                    arr_player[p_id].status.hp = Mathf::Min(
                        arr_player[p_id].status.hp + arr_player[p_id].status.killMaxHp, arr_player[p_id].status.maxhp);
                    npc_[object_id].state = Dead;
                    npc_[object_id].time_death = chrono::system_clock::now();
                }
            }
            else
            {
                npc_[object_id].state = Dead;
                npc_[object_id].time_death = chrono::system_clock::now();
            }
        }
        break;
    case StaticType:
        arr_player[p_id].bullet[0].type = StaticType;
    //
        break;
    case PlayerType:
        //
        break;
    }
}

void GameMgr::FindCollideObjectShotGun(int p_id)
{
    Vector3 camera_pos = arr_player[p_id].CurPos;
    camera_pos.y += 20;
    if (arr_player[p_id].cam_look == Vector3(0, 0, 0))
        arr_player[p_id].cam_look = Vector3(0, 1, 0);

    for (int j = 0; j < 5; ++j)
    {
        bool isIntersected = false;
        float hit_distance = FLT_MAX, nearest_hit_distance = FLT_MAX;
        ObjectType object_type = NoneType;
        int object_id = 0;

        Vector3 camera_look = arr_player[p_id].cam_look;
        camera_look.x += Mathf::RandF(-0.15f, 0.15f);
        camera_look.y += Mathf::RandF(-0.15f, 0.15f);
        camera_look.z += Mathf::RandF(-0.15f, 0.15f);
        camera_look = camera_look.normalized();
        arr_player[p_id].bullet[j].isInUse = true;
        Matrix4x4 collide_position = Matrix4x4::identity; // identity: 4x4 danwi
        for (int i = 0; i < MAX_NUM_OBJECT; ++i) // monster check
        {
            if (npc_[i].hp <= 0)
                continue;
            isIntersected = CollideObjectByRayIntersection(npc_[i].OOBB, camera_pos, camera_look, &hit_distance);
            if (isIntersected && (hit_distance < nearest_hit_distance))
            {
                nearest_hit_distance = hit_distance;
                object_type = NPCType;
                object_id = i;
            }
        }

        for (int i = 0; i < MAX_NUM_INTERACTION; ++i) // monster check
        {
            if (interactions_[i].objectName == DOOR && interactions_[i].interactEnable == true)
                continue;
            isIntersected = CollideObjectByRayIntersection(interactions_[i].OOBB, camera_pos, camera_look,
                                                           &hit_distance);
            if (isIntersected && (hit_distance < nearest_hit_distance))
            {
                nearest_hit_distance = hit_distance;
                object_type = StaticType;
                object_id = i;
            }
        }

        // 벽과 지형 (난간은 통과)
        {
            const float static_hit = StaticHitDistance(camera_pos, camera_look);
            if (static_hit < nearest_hit_distance)
            {
                nearest_hit_distance = static_hit;
                object_type = StaticType;
                object_id = -1;
            }
        }

        ////////////////////////////////////////
        if (NoneType != object_type)
        {
            const float distance = static_cast<float>(pow(nearest_hit_distance, 2));
            const float sum_look_pos = static_cast<float>(pow(camera_look.x, 2)) + static_cast<float>(
                pow(camera_look.y, 2)) + static_cast<float>(pow(camera_look.z, 2));
            const float final = distance / sum_look_pos;
            // return collision CurPos (burn effects)
            collide_position._41 = camera_pos.x + camera_look.x * (sqrt(final) - 2);
            collide_position._42 = camera_pos.y + camera_look.y * (sqrt(final) - 2);
            collide_position._43 = camera_pos.z + camera_look.z * (sqrt(final) - 2);

            arr_player[p_id].bullet[j].position.x = collide_position._41;
            arr_player[p_id].bullet[j].position.y = collide_position._42;
            arr_player[p_id].bullet[j].position.z = collide_position._43;
        }

        switch (object_type)
        {
        case NoneType:
            arr_player[p_id].bullet[j].isInUse = false;
            break;
        case NPCType:
            if (npc_[object_id].state != Dead)
            {
                arr_player[p_id].bullet[j].type = NPCType;
                for (int p : zones_.at(npc_[object_id].zoneNum).monsterID)
                {
                    if (npc_[p].state != NoneState)
                        continue;
                    npc_[p].destPl = p_id;
                    npc_[p].state = Hit;
                }
                if (npc_[object_id].destPl != p_id)
                {
                    if (!IsActivePlayer(npc_[object_id].destPl) ||
                        Vector3::Distance(npc_[object_id].CurPos, arr_player[p_id].CurPos) < Vector3::Distance(
                        npc_[object_id].CurPos, arr_player[npc_[object_id].destPl].CurPos))
                    {
                        npc_[object_id].destPl = p_id;
                        npc_[object_id].state = Hit;
                    }
                }

                if (0 < npc_[object_id].hp)
                {
                    //몬스터 즉사 아이템 처리
                    if (arr_player[p_id].status.instantDeath > npc_[object_id].hp && npc_[object_id].mob != GOLEM)
                        npc_[object_id].hp = 0;
                    else
                    {
                        float damage = arr_player[p_id].status.attackDamage;
                        //보스 데미지 증가 아이템처리
                        if (npc_[object_id].mob == GOLEM)
                            damage = damage + damage * arr_player[p_id].status.bossDamage * 0.01;
                        npc_[object_id].hp -= damage;
                        npc_[object_id].hp = Mathf::Max(npc_[object_id].hp, 0);
                    }
                    // 맞은 몬스터는 감지 범위 밖이라도 쏜 플레이어를 쫓는다
                    if (0 < npc_[object_id].hp && npc_[object_id].state == NoneState)
                    {
                        npc_[object_id].destPl = p_id;
                        npc_[object_id].state = Hit;
                    }

                    if (npc_[object_id].hp == 0)
                    {
                        arr_player[p_id].status.hp = Mathf::Min(
                            arr_player[p_id].status.hp + arr_player[p_id].status.killMaxHp,
                            arr_player[p_id].status.maxhp);
                        npc_[object_id].state = Dead;
                        npc_[object_id].time_death = chrono::system_clock::now();
                    }
                }
                else
                {
                    npc_[object_id].state = Dead;
                    npc_[object_id].time_death = chrono::system_clock::now();
                }
            }
            break;
        case StaticType:
            arr_player[p_id].bullet[j].type = StaticType;
        //
            break;
        case PlayerType:
            //
            break;
        default: ;
        }
    }
}

void GameMgr::CheckinteractionObject(int p_id)
{
}

void GameMgr::SetHP(const int id, const int hp)
{
    arr_player[id].status.hp = hp;
}


void GameMgr::SetItem(const int id, const ITEM_TYPE item)
{
    arr_player[id].currentItem = item;
    switch (item)
    {
    case ItemDamageUpMaxHpDown:
        //데미지 증가 최대체력 감소 아이템처리
        arr_player[id].status.maxhp /= 2;
        arr_player[id].status.hp = Mathf::Min(arr_player[id].status.maxhp, arr_player[id].status.hp);
        arr_player[id].status.attackDamage *= 2;
        break;
    case ItemBlockDamage:
        arr_player[id].status.block += 10;
        break;
    case ItemBossDamageUp:
        arr_player[id].status.bossDamage += 20;
        break;
    case ItemKillMaxHpUp:
        arr_player[id].status.killMaxHp += 1;
        break;
    case ItemInstantDeath:
        if (arr_player[id].status.instantDeath == 0)
            arr_player[id].status.instantDeath += 10;
        else
            arr_player[id].status.instantDeath += 5;
        break;
    case ItemMonsterSlow:
        arr_player[id].activeItem = item;
    //arr_player[id].currentItem = ITEM_EMPTY;
        break;
    case ItemPlayerSpeedUp:
        //플레이어 스피드업 아이템처리
        arr_player[id].status.speed *= 1.2;
        break;
    case ItemMaxHpUp:
        //최대 체력 증가 아이템 처리
        arr_player[id].activeItem = item;
    //arr_player[id].currentItem = ITEM_EMPTY;
        break;
    case ItemAttackSpeedUp:
        arr_player[id].status.attackSpeed /= 1.2f;
        break;
    default:
        break;
    }
}

Vector3 GameMgr::GetPositionToHeightMap(const float x, const float z, const float addy) const
{
    return Vector3(x, world_->GroundY(x, z, addy), z);
}


// ---------------------------------------------------------------- 보낼 패킷

int GameMgr::RebindPlayer(int oldId, int newId, const std::function<void()> &copy)
{
    std::lock_guard<std::mutex> room_lock(roomLock_);
    int slot = -1;
    for (int i = 0; i < MAX_NUM_PLAYER; ++i)
        if (playerActive_[i] && playerIds[i] == oldId)
            slot = i;
    if (slot < 0 || !isRunning || isEnding)
        return -1;
    copy();
    playerIds[slot] = newId;
    for (auto &npc : npc_)
        if (npc.destPl == oldId)
            npc.destPl = newId;

    // 돌아온 사람에게만 지금 상태 전체. 다른 사람의 변화 기준(lastNpcs_, lastObjects_)은 건드리지 않는다
    sc_game_start_packet start = gamestate::Zeroed<sc_game_start_packet>();
    start.size = sizeof(start);
    start.type = SC_GAME_START_PACKET;
    start.zoneNumber = currentZoneLevel_;
    start.playerIndex = slot;
    for (int i = 0; i < MAX_NUM_OBJECT; ++i)
    {
        NPCInfo &n = start.npcs[i];
        n.id = static_cast<unsigned short>(i);
        n.position = npc_[i].CurPos;
        n.lookDirection = npc_[i].Lookvec;
        n.healthPoints = npc_[i].hp;
        n.isAttack = npc_[i].attackPacketEnable;
        n.state = npc_[i].state;
    }
    for (int i = 0; i < MAX_NUM_INTERACTION; ++i)
        start.interactions[i] = ObjectState(i);
    Queue(slot, start);
    return slot;
}

int GameMgr::SlotOf(int globalId) const
{
    for (int i = 0; i < MAX_NUM_PLAYER; ++i)
        if (playerActive_[i] && playerIds[i] == globalId)
            return i;
    return -1;
}

net_npc GameMgr::NetNpc(int n_id) const
{
    const NPC &npc = npc_[n_id];
    net_npc n = gamestate::Zeroed<net_npc>();
    n.id = static_cast<unsigned char>(n_id);
    n.isAttack = npc.attackPacketEnable ? 1 : 0;
    n.state = static_cast<unsigned char>(npc.state);
    n.healthPoints = npc.hp;
    n.position = npc.CurPos;
    n.lookDirection = npc.Lookvec;
    return n;
}

InteractionPacket GameMgr::ObjectState(int i) const
{
    const INTERACTION &o = interactions_[i];
    InteractionPacket p = gamestate::Zeroed<InteractionPacket>();
    p.id = static_cast<unsigned short>(i);
    p.position = o.Pos;
    p.lookDirection = o.Lookvec;
    p.state = o.state;
    p.isInteracting = o.interactEnable;
    for (int k = 0; k < 4; ++k)
    {
        if (k < static_cast<int>(o.item.size()))
        {
            p.items[k].itemType = o.item[k].item;
            p.items[k].isAlive = !o.item[k].getEnable;
        }
        else
        {
            p.items[k].itemType = ItemEmpty;
            p.items[k].isAlive = false;
        }
    }
    return p;
}

net_player GameMgr::NetPlayer(int slot) const
{
    net_player n = gamestate::Zeroed<net_player>();
    if (!playerActive_[slot])
    {
        // 게임에서 나간 플레이어: 나갈 때의 모습 (죽은 상태)
        const player_packet &gone = departed_[slot];
        n.position = gone.position;
        n.lookDirection = gone.lookDirection;
        n.cameraLook = gone.cameraLook;
        n.maxHealthPoints = gone.status.maxHealthPoints;
        n.attackSpeed = gone.status.attackSpeed;
        n.state = Dead;
        return n;
    }
    const Player &pl = arr_player[playerIds[slot]];
    n.position = pl.CurPos;
    n.lookDirection = pl.pl_look;
    n.cameraLook = pl.cam_look;
    n.healthPoints = pl.status.hp;
    n.maxHealthPoints = pl.status.maxhp;
    n.attackSpeed = pl.status.attackSpeed;
    n.state = pl.state;
    n.ammoCount = pl.status.ammo;
    n.isReloading = pl.reloadEnable ? 1 : 0;
    n.lastInputSeq = pl.lastInputSeq;
    return n;
}

void GameMgr::QueueGameStart()
{
    // 몬스터와 오브젝트의 처음 상태. 이후에는 바뀐 것만 보낸다.
    sc_game_start_packet start = gamestate::Zeroed<sc_game_start_packet>();
    start.size = sizeof(start);
    start.type = SC_GAME_START_PACKET;
    start.zoneNumber = currentZoneLevel_;
    for (int i = 0; i < MAX_NUM_OBJECT; ++i)
    {
        lastNpcs_[i] = NetNpc(i);
        NPCInfo &n = start.npcs[i];
        n.id = static_cast<unsigned short>(i);
        n.position = npc_[i].CurPos;
        n.lookDirection = npc_[i].Lookvec;
        n.healthPoints = npc_[i].hp;
        n.isAttack = npc_[i].attackPacketEnable;
        n.state = npc_[i].state;
    }
    for (int i = 0; i < MAX_NUM_INTERACTION; ++i)
    {
        lastObjects_[i] = ObjectState(i);
        start.interactions[i] = lastObjects_[i];
    }
    for (int slot = 0; slot < MAX_NUM_PLAYER; ++slot)
    {
        start.playerIndex = slot; // 받는 사람마다 자기 번호
        Queue(slot, start);
    }
}

void GameMgr::QueueChangesAndSnapshot()
{
    if (endSent_)
        return;
    if (isEnding)
    {
        // 게임 끝: 한 번만 알리고 스냅샷을 멈춘다
        sc_game_end_packet end{sizeof(sc_game_end_packet), SC_GAME_END_PACKET,
                               static_cast<int>(chrono::duration_cast<chrono::seconds>(endTime - startTime).count())};
        Queue(-1, end);
        endSent_ = true;
        return;
    }

    // 바뀐 오브젝트 (문 열림, 상자 열림, 아이템 획득): 하나씩 따로
    for (int i = 0; i < MAX_NUM_INTERACTION; ++i)
    {
        const InteractionPacket now = ObjectState(i);
        if (gamestate::SameBytes(now, lastObjects_[i]))
            continue;
        lastObjects_[i] = now;
        sc_object_packet packet = gamestate::Zeroed<sc_object_packet>();
        packet.size = sizeof(packet);
        packet.type = SC_OBJECT_PACKET;
        packet.id = i;
        packet.object = now;
        Queue(-1, packet);
    }

    // 스냅샷: 플레이어 전부, 바뀐 몬스터만, 날아가는 투사체만
    sc_snapshot_header header = gamestate::Zeroed<sc_snapshot_header>();
    header.tick = ++snapshotTick_;
    header.zoneNumber = currentZoneLevel_;
    for (int slot = 0; slot < MAX_NUM_PLAYER; ++slot)
        header.players[slot] = NetPlayer(slot);

    std::vector<net_npc> npcs;
    for (int i = 0; i < MAX_NUM_OBJECT; ++i)
    {
        const net_npc now = NetNpc(i);
        if (gamestate::SameBytes(now, lastNpcs_[i]))
            continue;
        lastNpcs_[i] = now;
        npcs.push_back(now);
    }
    auto active = [](const vector<RangeAttack> &list, int limit) {
        std::vector<net_projectile> out;
        for (int i = 0; i < static_cast<int>(list.size()) && i < limit; ++i)
        {
            if (!list[i].activeEnable)
                continue;
            net_projectile p = gamestate::Zeroed<net_projectile>();
            p.index = static_cast<unsigned char>(i);
            p.position = list[i].pos;
            out.push_back(p);
        }
        return out;
    };
    outbox_.push_back(QueuedPacket{
        -1, gamestate::EncodeSnapshot(header, npcs, active(rangeAttacks_, NUM_RANGE_ATTACKS),
                                      active(stoneAttacks_, NUM_STONES))});
}

std::vector<GameMgr::Outgoing> GameMgr::Tick(TickPhases *phases)
{
    std::vector<Outgoing> out;
    auto mark = chrono::steady_clock::now();
    std::lock_guard<std::mutex> room_lock(roomLock_);
    if (phases)
        phases->lockWait += MsSince(mark);
    if (!isRunning)
        return out;
    UpdateLocked(phases);
    mark = chrono::steady_clock::now();
    if (++tickCount_ % 2 == 0) // 로직 60Hz, 스냅샷 30Hz
        QueueChangesAndSnapshot();
    if (phases)
        phases->snapshot += MsSince(mark);

    // 받을 사람을 지금 정한다 (나간 플레이어의 슬롯은 새 접속자가 받았을 수 있으므로 건너뜀).
    // mergePackets: 한 플레이어에게 가는 이번 틱의 패킷을 MAX_BUFFER 안에서 한 버퍼로 붙인다 (TCP 라 받는 쪽은 그대로 나눠 읽음)
    long long queued = 0;
    for (int slot = 0; slot < MAX_NUM_PLAYER; ++slot)
    {
        if (!playerActive_[slot])
            continue;
        int current = -1; // out 안에서 이 플레이어의 마지막 버퍼
        for (auto &q : outbox_)
        {
            if (q.slot >= 0 && q.slot != slot)
                continue;
            ++queued;
            if (mergePackets && current >= 0 &&
                out[static_cast<size_t>(current)].bytes.size() + q.bytes.size() <= static_cast<size_t>(MAX_BUFFER))
            {
                auto &b = out[static_cast<size_t>(current)].bytes;
                b.insert(b.end(), q.bytes.begin(), q.bytes.end());
                continue;
            }
            out.push_back(Outgoing{playerIds[slot], q.bytes});
            current = static_cast<int>(out.size()) - 1;
        }
    }
    outbox_.clear();
    packetsQueued += queued;
    if (phases)
        phases->fanout += MsSince(mark);
    return out;
}

XMFLOAT3 GameMgr::GetPlayerPosition(const int id)
{
    if (id < 0 || id >= MAX_NUM_PLAYER)
        return {0, 0, 0};
    return arr_player[id].CurPos;
}

XMFLOAT3 GameMgr::GetPlayerLook(const int id)
{
    if (id < 0 || id >= MAX_NUM_PLAYER)
        return {0, 0, 0};
    return arr_player[id].pl_look;
}

XMFLOAT3 GameMgr::GetPlayerCameraLook(const int id)
{
    if (id < 0 || id >= MAX_NUM_PLAYER)
        return {0, 0, 0};
    return arr_player[id].cam_look;
}

float GameMgr::GetPlayerHP(const int id)
{
    if (id < 0 || id >= MAX_NUM_PLAYER)
        return 0;
    return arr_player[id].status.hp;
}

XMFLOAT3 GameMgr::GetNPCPosition(const int id)
{
    if (id < 0 || id >= MAX_NUM_OBJECT)
        return {0, 0, 0};
    return npc_[id].CurPos;
}
