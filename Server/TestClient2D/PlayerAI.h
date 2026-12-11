#pragma once

// 플레이어 AI (클라이언트 쪽, Windows / Linux 공용)
//
// 서버가 보내는 게임 상태(GameState)와 서버와 같은 맵 파일(Common/Map)만 보고 입력을 만든다.
// 서버를 고치지 않고 실제 프로토콜로 플레이하므로, 봇이 게임을 끝까지 깨는지가 곧 서버 전체의 통합 테스트가 된다.
//
// 모드
//  - Clear  : 혼자서 게임을 진행한다. 지금 구역의 몬스터를 모두 잡고 → 그 구역의 문을 열고(필요하면 레버 먼저)
//             → 다음 구역. 마지막 구역의 보스(골렘)를 잡으면 게임이 끝난다. 4명 모두 Clear 면 알아서 클리어.
//  - Escort : 사람(leader)을 따라다니며 엄호한다. 리더 근처에 진형을 유지하고, 리더 근처의 몬스터와
//             아군을 쫓는 몬스터를 쏜다. 문 / 레버는 리더가 연다.
//
// 판단 순서 (매 입력마다, 20~30Hz)
//  1) 표적: 살아 있고 지금 구역이거나 이미 누군가를 쫓는 몬스터 중, 보이는(벽 / 지형 / 닫힌 문에 가리지 않는) 가장 가까운 것
//  2) 사격: 표적이 보이면 조준하고 무기 간격마다 쏜다 (탄이 떨어지면 서버가 자동 재장전)
//  3) 이동: 몬스터 종류별 거리 유지 (오거는 거리 두기, 골렘은 문 밖에서 — 골렘은 문을 못 지나감),
//           표적이 없으면 목표(사냥 / 문 / 레버 / 리더)로 A* 길찾기. 가는 길의 닫힌 문은 열고 지나간다.

#include "GameSession.h"
#include "../../Common/Map/NavGrid.h"
#include "../../Common/Map/World.h"

#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

namespace ai
{
enum class Mode
{
    Clear,
    Escort,
};

struct Output
{
    KeyInput keys;
    Vector3 look{0, 0, 1}; // 이동 방향 (W 는 이쪽으로)
    Vector3 aim{0, 0, 1};  // 조준 방향 (사격, 상호작용)
    bool shoot = false;
    std::string status; // 지금 하는 일 (화면 / 로그 표시용)
};

// 맵에서 한 번 만들어 여러 봇이 같이 쓰는 것 (읽기 전용)
struct Knowledge
{
    const mapdata::World *world = nullptr;
    mapdata::NavGrid nav;      // 플레이어 몸 크기
    std::vector<int> monsterZone; // 몬스터 번호 -> 구역 (-1: 쓰지 않는 슬롯)
    int lastZone = 0;
    int lavaCells = 0;

    bool Build(const mapdata::World &w)
    {
        world = &w;
        nav.Build(w, w.data.physics.playerHalfExtents, w.data.physics.playerHeightOffset);
        // 용암 바닥(밟으면 초당 피해)은 길로 쓰지 않는다. 미로의 높은 길은 피해가 없어 그대로 다닌다.
        lavaCells = nav.BlockWhere([&w](float x, float z) { return w.LavaDamagePerSecond(x, z) > 0.f; });
        monsterZone.assign(MAX_NUM_OBJECT, -1);
        for (const auto &m : w.data.monsters)
            if (m.active && m.id >= 0 && m.id < MAX_NUM_OBJECT)
                monsterZone[m.id] = m.zone;
        lastZone = static_cast<int>(w.data.zones.size()) - 1;
        return nav.Built();
    }
};

namespace detail
{
inline mapdata::Vec3 V(const Vector3 &v) { return mapdata::Vec3{v.x, v.y, v.z}; }
inline Vector3 W(const mapdata::Vec3 &v) { return Vector3{v.x, v.y, v.z}; }
inline float Flat(const mapdata::Vec3 &a, const mapdata::Vec3 &b) { return std::hypot(b.x - a.x, b.z - a.z); }
inline Vector3 Dir(const mapdata::Vec3 &from, const mapdata::Vec3 &to, bool flat)
{
    float dx = to.x - from.x, dy = flat ? 0.f : to.y - from.y, dz = to.z - from.z;
    const float len = std::sqrt(dx * dx + dy * dy + dz * dz);
    if (len < 1e-3f)
        return Vector3{0, 0, 1};
    return Vector3{dx / len, dy / len, dz / len};
}
} // namespace detail

class PlayerAI
{
public:
    PlayerAI(const Knowledge &k, int slot) : k_(k), slot_(slot) {}

    int Slot() const { return slot_; }
    int Deaths() const { return deaths_; }

    // now_s: 단조 증가 시간(초). leader: Escort 일 때 따라갈 플레이어 번호
    Output Think(const GameState &s, int me, Mode mode, int leader, double now_s)
    {
        using namespace detail;
        Output out;
        const player_packet &p = s.players[me];
        const bool dead = p.state == Dead || p.status.healthPoints <= 0;
        if (dead)
        {
            if (!wasDead_)
                ++deaths_;
            wasDead_ = true;
            path_.clear();
            out.status = "dead, respawning";
            return out;
        }
        wasDead_ = false;
        pos_ = V(p.position);
        const mapdata::Vec3 eye{pos_.x, pos_.y + 20.f, pos_.z};
        zone_ = s.zoneNumber;
        UpdateBlockers(s);

        // 1) 표적
        const int target = PickTarget(s, eye, mode, leader);
        const bool see = target >= 0 && Visible(eye, V(s.npcs[target].position));

        // 2) 사격
        if (target >= 0 && see)
        {
            out.aim = Dir(eye, V(s.npcs[target].position), false);
            const float interval = (std::max)(p.status.attackSpeed, 0.1f) + 0.02f;
            if (p.ammoCount > 0 && !p.isReloading && now_s - lastShot_ >= interval)
            {
                out.shoot = true;
                lastShot_ = now_s;
            }
        }

        // 3) 이동
        mapdata::Vec3 goal = pos_;
        bool move = false;
        if (mode == Mode::Escort && leader >= 0 && leader != me)
            move = EscortGoal(s, me, leader, target, see, goal, out.status);
        else if (target >= 0)
            move = CombatGoal(s, target, see, goal, out.status);
        else
            move = ObjectiveGoal(s, eye, now_s, goal, out);

        if (move)
            Steer(goal, now_s, out);
        if (!out.shoot && target < 0 && !out.keys.Key_E && move)
            out.aim = out.look; // 할 일이 없으면 가는 방향을 본다
        return out;
    }

private:
    // ---------------------------------------------------------------- 상태 / 판정
    bool MonsterAlive(const GameState &s, int i) const
    {
        return i >= 0 && i < MAX_NUM_OBJECT && k_.monsterZone[i] >= 0 && s.npcs[i].healthPoints > 0 &&
               s.npcs[i].state != Dead;
    }

    bool ZoneCleared(const GameState &s, int zone) const
    {
        for (int i = 0; i < MAX_NUM_OBJECT; ++i)
            if (k_.monsterZone[i] == zone && MonsterAlive(s, i))
                return false;
        return true;
    }

    bool LeverPulled(const GameState &s) const
    {
        for (const auto &o : k_.world->data.objects)
            if (o.kind == mapdata::ObjectKind::Lever && !s.interactions[o.slot].isInteracting)
                return false;
        return true;
    }

    // 서버와 같은 조건 (GameMgr::PickInteractionObject)
    bool DoorOpenable(const GameState &s, const mapdata::MapObject &d) const
    {
        if (d.unlockZone >= 0 && !ZoneCleared(s, d.unlockZone))
            return false;
        if (d.requiresLever && !LeverPulled(s))
            return false;
        return true;
    }

    // 길찾기에 넘길 장애물: 상자 / 레버, 그리고 지금 열 수 없는 닫힌 문 (열 수 있는 문은 지나가며 연다)
    void UpdateBlockers(const GameState &s)
    {
        boxes_.clear();
        doorsClosed_.clear();
        for (const auto &o : k_.world->data.objects)
        {
            if (o.kind == mapdata::ObjectKind::None)
                continue;
            const bool open = s.interactions[o.slot].isInteracting;
            if (o.kind == mapdata::ObjectKind::Door && open)
                continue;
            const mapdata::Aabb box = k_.world->ObjectBox(o);
            if (o.kind == mapdata::ObjectKind::Door)
            {
                doorsClosed_.push_back(std::make_pair(o.slot, box));
                if (DoorOpenable(s, o))
                    continue;
            }
            boxes_.push_back(box);
        }
        blockers_.clear();
        for (const auto &b : boxes_)
            blockers_.push_back(&b);
        closedBoxes_.clear();
        for (const auto &d : doorsClosed_)
            closedBoxes_.push_back(&d.second);
    }

    // 총알이 닿는가: 지형, 벽(난간은 통과), 닫힌 문 (서버의 사격 판정과 같은 장애물)
    bool Visible(const mapdata::Vec3 &eye, const mapdata::Vec3 &target) const
    {
        const float dx = target.x - eye.x, dy = target.y - eye.y, dz = target.z - eye.z;
        const float len = std::sqrt(dx * dx + dy * dy + dz * dz);
        if (len < 1.f)
            return true;
        const mapdata::Vec3 dir{dx / len, dy / len, dz / len};
        const float limit = len - 40.f; // 몬스터 몸 앞까지
        float t;
        if (k_.world->height.Raycast(eye, dir, limit, &t) && t < limit)
            return false;
        for (const auto &b : k_.world->wallBoxes)
            if (mapdata::physics::RayAabb(eye, dir, b, &t) && t < limit)
                return false;
        for (const auto *b : closedBoxes_)
            if (mapdata::physics::RayAabb(eye, dir, *b, &t) && t < limit)
                return false;
        return true;
    }

    int PickTarget(const GameState &s, const mapdata::Vec3 &eye, Mode mode, int leader) const
    {
        using namespace detail;
        int best = -1;
        float best_score = 1e30f;
        const mapdata::Vec3 lead = (mode == Mode::Escort && leader >= 0) ? V(s.players[leader].position) : pos_;
        for (int i = 0; i < MAX_NUM_OBJECT; ++i)
        {
            if (!MonsterAlive(s, i))
                continue;
            const NPCInfo &n = s.npcs[i];
            const bool chasing = n.state == Hit || n.state == Attacking;
            if (k_.monsterZone[i] != zone_ && !chasing)
                continue; // 다른 구역의 몬스터는 건드리지 않는다 (아직 움직이지 않음)
            const mapdata::Vec3 mp = V(n.position);
            const float d = Flat(pos_, mp);
            if (mode == Mode::Escort && Flat(lead, mp) > 1400.f && !chasing)
                continue; // 엄호: 리더 근처만
            if (d > 2600.f)
                continue;
            float score = d;
            if (!Visible(eye, mp))
                score += 3000.f; // 보이는 것을 먼저
            if (score < best_score)
            {
                best_score = score;
                best = i;
            }
        }
        return best;
    }

    // ---------------------------------------------------------------- 이동 목표
    // 표적과의 거리: 오거(근접)는 거리를 두고, 마그마(원거리)는 다가가서 쏘고, 골렘은 멀리서 (문을 못 지나감)
    bool CombatGoal(const GameState &s, int target, bool see, mapdata::Vec3 &goal, std::string &status)
    {
        using namespace detail;
        const NPCInfo &n = s.npcs[target];
        const mapdata::Vec3 mp = V(n.position);
        const float d = Flat(pos_, mp);
        const bool golem = target >= NUM_MAGMA_MONSTERS && target < NUM_MAGMA_MONSTERS + NUM_GOLEM_MONSTER;
        const bool ogre = target >= NUM_MAGMA_MONSTERS + NUM_GOLEM_MONSTER;
        const float keep = golem ? 650.f : ogre ? 380.f : 0.f;
        const float approach = golem ? 1400.f : ogre ? 900.f : 900.f;
        char buf[96];
        std::snprintf(buf, sizeof(buf), "zone %d: fighting %s %d (%.0f, hp %d)", zone_,
                      golem ? "golem" : ogre ? "ogre" : "magma", target, d, n.healthPoints);
        status = buf;
        if (!see || d > approach)
        {
            goal = mp; // 보이지 않거나 멀면 다가간다 (길찾기)
            return true;
        }
        if (d < keep)
        {
            // 너무 가까우면 반대쪽으로 물러난다
            const Vector3 away = Dir(mp, pos_, true);
            goal = mapdata::Vec3{pos_.x + away.x * 300.f, pos_.y, pos_.z + away.z * 300.f};
            retreat_ = true;
            return true;
        }
        retreat_ = false;
        path_.clear();
        return false; // 제자리에서 쏜다
    }

    // 리더 주변 진형: 리더 뒤쪽으로 슬롯마다 다른 각도, 반지름 220
    bool EscortGoal(const GameState &s, int me, int leader, int target, bool see, mapdata::Vec3 &goal,
                    std::string &status)
    {
        using namespace detail;
        const player_packet &l = s.players[leader];
        const mapdata::Vec3 lp = V(l.position);
        const bool leader_dead = l.state == Dead || l.status.healthPoints <= 0;
        const float d = Flat(pos_, lp);
        char buf[96];
        if (leader_dead)
        {
            std::snprintf(buf, sizeof(buf), "leader P%d is down: holding (%s)", leader, target >= 0 ? "fighting" : "idle");
            status = buf;
            return target >= 0 && !see ? (goal = V(s.npcs[target].position), true) : false;
        }
        // 리더가 바라보는 방향 기준, 뒤쪽 120도 안에서 슬롯마다 자리
        const float lx = l.lookDirection.x, lz = l.lookDirection.z;
        const float base = std::atan2(lz, lx) + 3.14159265f;
        const float spread[4] = {-0.9f, 0.f, 0.9f, 0.45f};
        const float a = base + spread[me % 4];
        mapdata::Vec3 spot{lp.x + std::cos(a) * 220.f, lp.y, lp.z + std::sin(a) * 220.f};
        int cx, cz;
        k_.nav.CellOf(spot.x, spot.z, cx, cz);
        if (!k_.nav.Walkable(cx, cz, blockers_))
            spot = lp; // 벽 속이면 리더에게
        std::snprintf(buf, sizeof(buf), "escorting P%d (%.0f away)%s", leader, d,
                      target >= 0 ? (see ? ", covering" : ", target hidden") : "");
        status = buf;
        if (d > 420.f || (d > 150.f && Flat(pos_, spot) > 120.f && target < 0))
        {
            goal = spot;
            return true;
        }
        path_.clear();
        return false;
    }

    // 표적이 없을 때 (Clear): 남은 몬스터 사냥 → 문 / 레버 → 다음 구역
    bool ObjectiveGoal(const GameState &s, const mapdata::Vec3 &eye, double now_s, mapdata::Vec3 &goal, Output &out)
    {
        using namespace detail;
        char buf[96];
        // 지금 구역에 살아 있는 몬스터가 있으면 가장 가까운 것으로
        int hunt = -1;
        float best = 1e30f;
        for (int i = 0; i < MAX_NUM_OBJECT; ++i)
        {
            if (k_.monsterZone[i] != zone_ || !MonsterAlive(s, i))
                continue;
            const float d = Flat(pos_, V(s.npcs[i].position));
            if (d < best)
            {
                best = d;
                hunt = i;
            }
        }
        if (hunt >= 0)
        {
            std::snprintf(buf, sizeof(buf), "zone %d: hunting monster %d (%.0f)", zone_, hunt, best);
            out.status = buf;
            goal = V(s.npcs[hunt].position);
            return true;
        }
        // 구역을 다 잡았다: 이 구역의 문 (레버가 필요하면 레버 먼저)
        const mapdata::MapObject *door = nullptr;
        for (const auto &o : k_.world->data.objects)
            if (o.kind == mapdata::ObjectKind::Door && o.unlockZone == zone_ && !s.interactions[o.slot].isInteracting)
                door = &o;
        const mapdata::MapObject *todo = door;
        if (door && door->requiresLever && !LeverPulled(s))
            for (const auto &o : k_.world->data.objects)
                if (o.kind == mapdata::ObjectKind::Lever && !s.interactions[o.slot].isInteracting)
                    todo = &o;
        if (todo)
            return InteractGoal(s, *todo, eye, now_s, goal, out);
        std::snprintf(buf, sizeof(buf), "zone %d: nothing left to do", zone_);
        out.status = buf;
        return false;
    }

    // 오브젝트를 사용할 수 있는 자리(눈에서 중심까지 135 이내, 걸을 수 있는 칸)로 가서 조준하고 E
    bool InteractGoal(const GameState &s, const mapdata::MapObject &o, const mapdata::Vec3 &eye, double now_s,
                      mapdata::Vec3 &goal, Output &out)
    {
        using namespace detail;
        const mapdata::Vec3 c = k_.world->ObjectCenter(o);
        const float reach = std::sqrt((c.x - eye.x) * (c.x - eye.x) + (c.y - eye.y) * (c.y - eye.y) +
                                      (c.z - eye.z) * (c.z - eye.z));
        char buf[96];
        if (reach < 135.f)
        {
            out.aim = Dir(eye, c, false);
            out.keys.Key_E = true;
            std::snprintf(buf, sizeof(buf), "zone %d: using %s", zone_, o.name.c_str());
            out.status = buf;
            path_.clear();
            (void)now_s;
            (void)s;
            return false;
        }
        goal = InteractSpot(o, c);
        std::snprintf(buf, sizeof(buf), "zone %d: going to %s (%.0f)", zone_, o.name.c_str(), Flat(pos_, c));
        out.status = buf;
        return true;
    }

    // 오브젝트 주변에서 눈높이가 닿는 가장 가까운 걸을 수 있는 칸 (레버처럼 높은 곳은 높은 바닥에서만 닿는다)
    mapdata::Vec3 InteractSpot(const mapdata::MapObject &o, const mapdata::Vec3 &c) const
    {
        int ox, oz;
        k_.nav.CellOf(c.x, c.z, ox, oz);
        mapdata::Vec3 best = c;
        float best_d = 1e30f;
        for (int dz = -7; dz <= 7; ++dz)
            for (int dx = -7; dx <= 7; ++dx)
            {
                if (!k_.nav.Walkable(ox + dx, oz + dz, blockers_))
                    continue;
                const mapdata::Vec3 cell = k_.nav.CellCenter(ox + dx, oz + dz);
                const float ey = cell.y + 20.f;
                const float reach = std::sqrt((c.x - cell.x) * (c.x - cell.x) + (c.y - ey) * (c.y - ey) +
                                              (c.z - cell.z) * (c.z - cell.z));
                if (reach > 115.f)
                    continue;
                const float d = detail::Flat(pos_, cell);
                if (d < best_d)
                {
                    best_d = d;
                    best = cell;
                }
            }
        (void)o;
        return best;
    }

    // ---------------------------------------------------------------- 길 따라가기
    void Steer(const mapdata::Vec3 &goal, double now_s, Output &out)
    {
        using namespace detail;
        // 막혔는지: 1.5초 동안 거의 못 움직였으면 경로를 다시 찾고 잠깐 옆으로
        if (now_s - stuckCheckAt_ > 1.5)
        {
            stuck_ = Flat(pos_, stuckFrom_) < 25.f;
            stuckFrom_ = pos_;
            stuckCheckAt_ = now_s;
            if (stuck_)
            {
                path_.clear();
                sidestepUntil_ = now_s + 0.5;
                sidestepLeft_ = !sidestepLeft_;
            }
        }
        // 경로: 목표가 많이 바뀌었거나 0.7초마다 다시
        if (path_.empty() || Flat(goal, pathGoal_) > 80.f || now_s - plannedAt_ > 0.7)
        {
            if (k_.nav.LineClear(pos_, goal, blockers_))
                path_.assign(1, goal);
            else if (!k_.nav.FindPath(pos_, goal, blockers_, path_))
                path_.assign(1, goal); // 길이 없으면 그냥 그쪽으로 (미끄러지며)
            pathIndex_ = 0;
            pathGoal_ = goal;
            plannedAt_ = now_s;
        }
        while (pathIndex_ + 1 < path_.size() && Flat(pos_, path_[pathIndex_]) < 35.f)
            ++pathIndex_;
        const mapdata::Vec3 next = path_[(std::min)(pathIndex_, path_.size() - 1)];
        out.look = Dir(pos_, next, true);
        out.keys.Key_W = true;
        if (now_s < sidestepUntil_)
        {
            out.keys.Key_A = sidestepLeft_;
            out.keys.Key_D = !sidestepLeft_;
        }

        // 가는 길을 닫힌 문이 막고 있으면 연다 (열 수 있는 문만 경로에 들어 있다)
        for (const auto &d : doorsClosed_)
        {
            const mapdata::Vec3 dc = d.second.Center();
            if (Flat(pos_, dc) > 240.f)
                continue;
            const mapdata::Vec3 dir{next.x - pos_.x, 0.f, next.z - pos_.z};
            float t;
            mapdata::Aabb tall = d.second;
            tall.min.y = -1e6f;
            tall.max.y = 1e6f;
            const float seg = std::hypot(dir.x, dir.z);
            if (seg < 1.f)
                continue;
            const mapdata::Vec3 unit{dir.x / seg, 0.f, dir.z / seg};
            if (!mapdata::physics::RayAabb(pos_, unit, tall, &t) || t > 260.f)
                continue;
            const mapdata::Vec3 eye{pos_.x, pos_.y + 20.f, pos_.z};
            out.aim = Dir(eye, dc, false);
            out.keys.Key_E = true;
            if (Flat(pos_, dc) < 120.f)
                out.keys.Key_W = false; // 문 앞에서 멈추고 연다
            out.status += " (opening a door)";
            break;
        }
    }

    const Knowledge &k_;
    int slot_;
    mapdata::Vec3 pos_{};
    int zone_ = 0;
    std::vector<mapdata::Aabb> boxes_;
    std::vector<std::pair<int, mapdata::Aabb>> doorsClosed_;
    std::vector<const mapdata::Aabb *> blockers_, closedBoxes_;
    std::vector<mapdata::Vec3> path_;
    size_t pathIndex_ = 0;
    mapdata::Vec3 pathGoal_{};
    double plannedAt_ = -10, lastShot_ = -10;
    double stuckCheckAt_ = 0, sidestepUntil_ = 0;
    mapdata::Vec3 stuckFrom_{};
    bool stuck_ = false, sidestepLeft_ = false, retreat_ = false, wasDead_ = false;
    int deaths_ = 0;
};
} // namespace ai
