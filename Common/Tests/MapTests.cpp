// Common/Map 테스트 (서버 / 클라이언트 공용 맵 라이브러리)
//   g++ -std=c++14 -I.. MapTests.cpp -o map_tests && ./map_tests ../Map/boby_map.json
//
//  - 맵 파일의 벽/난간이 옛 서버 코드(GameMgr::InitGame 의 벽 생성 반복문)와 같은 박스를 만드는지
//  - 합친 충돌 박스가 타일과 같은 부피인지
//  - 미끄러지는 이동, 통로, 중력, 용암, 높이맵, 광선 판정
//  - 잘못된 맵 파일의 오류 메시지
//  - 몬스터 길찾기 (격자 A*): 벽 돌아가기, 문, 몸 크기, 서버와 같은 방식으로 따라가기

#include "Map/NavGrid.h"
#include "Map/World.h"

#include <cassert>
#include <cmath>
#include <cstdio>
#include <random>
#include <set>
#include <string>
#include <tuple>
#include <vector>

using namespace mapdata;

#define CHECK(cond)                                                                                                    \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(cond))                                                                                                   \
        {                                                                                                              \
            std::printf("FAILED %s:%d: %s\n", __FILE__, __LINE__, #cond);                                              \
            std::exit(1);                                                                                              \
        }                                                                                                              \
    } while (0)

namespace
{
// ---------------------------------------------------------------- 옛 서버의 벽 생성 코드 (비교 기준)
struct LegacyBox
{
    float cx, cy, cz, ex, ey, ez;
    bool fence;
};

std::vector<LegacyBox> LegacyStructures()
{
    std::vector<LegacyBox> out;
    auto add = [&out](float cx, float cy, float cz, float ex, float ey, float ez, bool fence) {
        out.push_back(LegacyBox{cx, cy, cz, ex, ey, ez, fence});
    };
    constexpr int x_objects = 20, y_objects = 3, z_objects = 7;
    constexpr float wall_size = 250;
    float x_pos, y_pos, z_pos;
    float height = 1000;
    for (int x = 0; x < x_objects; x++)
        for (int z = 0; z < z_objects; z++)
            for (int y = 0; y < y_objects; y++)
            {
                if (z == 0)
                {
                    x_pos = x * wall_size + 200;
                    z_pos = z * wall_size * 3 + 100;
                    y_pos = height + wall_size * (0.5f + y);
                    add(x_pos, y_pos, z_pos, wall_size / 2, wall_size / 2, wall_size / 20, false);
                    x_pos = z * wall_size * 3 + 100;
                    z_pos = x * wall_size + 200;
                    add(x_pos, y_pos, z_pos, wall_size / 20, wall_size / 2, wall_size / 2, false);
                }
                if (z == z_objects - 1)
                {
                    x_pos = x * wall_size + 200;
                    z_pos = 5045.f;
                    y_pos = height + wall_size * (0.5f + y);
                    add(x_pos, y_pos, z_pos, wall_size / 2, wall_size / 2, wall_size / 20, false);
                    x_pos = 5045.f;
                    z_pos = x * wall_size + 200;
                    add(x_pos, y_pos, z_pos, wall_size / 20, wall_size / 2, wall_size / 2, false);
                }
                if ((x != 1 && x != 5 && x != x_objects - 2) || y != 0)
                {
                    x_pos = 1170;
                    z_pos = x * wall_size + 200;
                    y_pos = height + 55 + wall_size * (0.5f + y);
                    add(x_pos, y_pos, z_pos, wall_size / 20, wall_size / 2, wall_size / 2, false);
                }
                if ((x != 15 || y != 0))
                    if ((x != 1 && x != 2) || y == 2)
                    {
                        x_pos = x * wall_size + 200;
                        z_pos = 1815;
                        y_pos = height - 50 + wall_size * (0.5f + y);
                        add(x_pos, y_pos, z_pos, wall_size / 2, wall_size / 2, wall_size / 20, false);
                    }
                if ((x != x_objects - 2 || y == 2))
                {
                    x_pos = x * wall_size + 200;
                    z_pos = 4245.f;
                    y_pos = height + 40 + wall_size * (0.5f + y);
                    add(x_pos, y_pos, z_pos, wall_size / 2, wall_size / 2, wall_size / 20, false);
                }
                if (x != 2 || y != 0)
                {
                    x_pos = x * wall_size + 200;
                    z_pos = 1060;
                    y_pos = height + 50 + wall_size * (0.5f + y);
                    add(x_pos, y_pos, z_pos, wall_size / 2, wall_size / 2, wall_size / 20, false);
                }
            }
    add(2140, 1050, 3255, 80, 400, 990, true);
    add(2410, 1050, 2300, 270, 300, 40, true);
    add(4255.58f, 1050, 2805, 40, 110, 1020, true);
    add(4276.01f, 1050, 4900.77f, 40, 100, 120, true);
    add(4276.01f, 1050, 4365, 40, 100, 120, true);
    add(3550, 1050, 1564, 40, 100, 200, true);
    return out;
}

using Key = std::tuple<float, float, float, float, float, float>;

void TestWallsMatchLegacy(const World &w)
{
    std::set<Key> legacy_walls, legacy_fences, walls, fences;
    size_t legacy_total = 0;
    for (const auto &b : LegacyStructures())
    {
        ++legacy_total;
        (b.fence ? legacy_fences : legacy_walls).insert(Key{b.cx, b.cy, b.cz, b.ex, b.ey, b.ez});
    }
    for (const auto &t : w.data.WallTiles())
        walls.insert(Key{t.center.x, t.center.y, t.center.z, t.half.x, t.half.y, t.half.z});
    for (const auto &f : w.data.fences)
        fences.insert(Key{f.center.x, f.center.y, f.center.z, f.half.x, f.half.y, f.half.z});

    CHECK(w.data.WallTiles().size() == walls.size()); // 새 데이터에는 중복 타일이 없음
    CHECK(walls == legacy_walls);
    CHECK(fences == legacy_fences);
    std::printf("walls: %zu tiles == legacy %zu unique boxes (legacy pushed %zu incl. duplicates), %zu fences\n",
                walls.size(), legacy_walls.size(), legacy_total, fences.size());
}

bool InsideAny(const std::vector<Aabb> &boxes, const Vec3 &p)
{
    for (const auto &b : boxes)
        if (p.x > b.min.x && p.x < b.max.x && p.y > b.min.y && p.y < b.max.y && p.z > b.min.z && p.z < b.max.z)
            return true;
    return false;
}

void TestMergedBoxesSameVolume(const World &w)
{
    std::vector<Aabb> tiles;
    for (const auto &t : w.data.WallTiles())
        tiles.push_back(Aabb::FromCenter(t.center, t.half));
    std::mt19937 rng(1);
    std::uniform_real_distribution<float> xz(0, 5200), y(900, 1900);
    int inside = 0;
    for (int i = 0; i < 300000; ++i)
    {
        Vec3 p{xz(rng), y(rng), xz(rng)};
        const bool a = InsideAny(tiles, p), b = InsideAny(w.wallBoxes, p);
        CHECK(a == b);
        inside += a ? 1 : 0;
    }
    // 벽 근처를 집중적으로 (얇아서 무작위로는 잘 안 맞음)
    for (const auto &t : w.data.WallTiles())
        for (int i = 0; i < 20; ++i)
        {
            std::uniform_real_distribution<float> dx(-t.half.x * 1.2f, t.half.x * 1.2f),
                dy(-t.half.y * 1.2f, t.half.y * 1.2f), dz(-t.half.z * 1.2f, t.half.z * 1.2f);
            Vec3 p{t.center.x + dx(rng), t.center.y + dy(rng), t.center.z + dz(rng)};
            CHECK(InsideAny(tiles, p) == InsideAny(w.wallBoxes, p));
        }
    std::printf("merged wall boxes: %zu (from %zu tiles), same volume (%d random hits)\n", w.wallBoxes.size(),
                tiles.size(), inside);
}

// ---------------------------------------------------------------- 높이맵

// 옛 서버 GetHeight (범위 안 칸만, 가장자리 제외)
float LegacyHeight(const HeightField &h, float fx, float fz)
{
    fx /= h.Scale().x;
    fz /= h.Scale().z;
    int x = static_cast<int>(fx), z = static_cast<int>(fz);
    float px = fx - x, pz = fz - z;
    float bl = static_cast<float>(h.Pixel(x, z)), br = static_cast<float>(h.Pixel(x + 1, z));
    float tl = static_cast<float>(h.Pixel(x, z + 1)), tr = static_cast<float>(h.Pixel(x + 1, z + 1));
    if (pz < (1.0f - px))
        tr = tl + (br - bl);
    else
        bl = tl + (br - tr);
    float top = tl * (1 - px) + tr * px, bottom = bl * (1 - px) + br * px;
    return (bottom * (1 - pz) + top * pz) * h.Scale().y;
}

void TestHeightField(const World &w)
{
    const HeightField &h = w.height;
    std::mt19937 rng(2);
    std::uniform_real_distribution<float> d(0, (h.Size() - 1) * h.Scale().x - 0.01f);
    for (int i = 0; i < 100000; ++i)
    {
        float x = d(rng), z = d(rng);
        CHECK(h.HeightAt(x, z) == LegacyHeight(h, x, z));
    }
    // 가장자리와 맵 밖: 배열 밖을 읽지 않고 (ASan), 맵 밖은 0
    const float edge = h.Size() * h.Scale().x - 0.001f;
    CHECK(h.HeightAt(edge, edge) >= 0.f);
    CHECK(h.HeightAt(edge, 100.f) >= 0.f);
    CHECK(h.HeightAt(-1.f, 100.f) == 0.f);
    CHECK(h.HeightAt(100.f, 1e6f) == 0.f);
    // 바닥 높이 (실측): 시작방 1075, 용암 웅덩이 750, 미로 길 1375
    CHECK(h.HeightAt(500, 4680) == 1075.f);
    CHECK(h.HeightAt(300, 3500) == 750.f || h.HeightAt(300, 3500) == 1375.f);
    std::printf("height field matches legacy GetHeight on 100000 points\n");
}

void TestRaycastTerrain(const World &w)
{
    float t = 0;
    // 시작방 바닥(1075) 위 500 에서 아래로
    CHECK(w.height.Raycast(Vec3{500, 1575, 4680}, Vec3{0, -1, 0}, 2000, &t));
    CHECK(std::fabs(t - 500.f) < 0.5f);
    // 위로 쏘면 안 맞음
    CHECK(!w.height.Raycast(Vec3{500, 1575, 4680}, Vec3{0, 1, 0}, 2000, &t));
    // 바닥에서 조금 위로 수평으로 쏘면 (같은 높이 방 안) 짧은 거리에서는 안 맞음
    CHECK(!w.height.Raycast(Vec3{500, 1195, 4680}, Vec3{1, 0, 0}, 200, &t));
    // 사선으로 내려 쏘기: 높이 120 위에서 45도 -> 약 170 거리에서 닿음
    CHECK(w.height.Raycast(Vec3{500, 1195, 4680}, Vec3{1, -1, 0}, 1000, &t));
    CHECK(std::fabs(t - 120.f * std::sqrt(2.f)) < 2.f);
    std::printf("terrain raycast ok\n");
}

// ---------------------------------------------------------------- 이동과 충돌

void TestMovement(const World &w)
{
    const Vec3 half = w.data.physics.playerHalfExtents;
    std::vector<const Aabb *> blockers;
    w.AppendStaticBlockers(blockers);
    auto ground = [&](float x, float z) { return w.GroundY(x, z, w.data.physics.playerHeightOffset); };

    // 1) x=1170 벽: z=4450 (닫힌 칸) 에서 동쪽으로 가면 벽 면(1157.5) 앞에서 멈춤
    {
        Vec3 p{1000, ground(1000, 4450), 4450};
        for (int i = 0; i < 100; ++i)
            p = physics::MoveAndSlide(p, half, 5, 0, blockers);
        CHECK(std::fabs(p.x - (1170 - 12.5f - half.x)) < 0.05f);
    }
    // 2) 같은 벽을 비스듬히 밀면 z 방향으로는 계속 미끄러짐
    {
        Vec3 p{1000, ground(1000, 4300), 4300};
        for (int i = 0; i < 40; ++i)
            p = physics::MoveAndSlide(p, half, 5, 5, blockers);
        CHECK(p.x < 1170 - 12.5f - half.x + 0.05f);
        CHECK(std::fabs(p.z - (4300 + 200)) < 0.01f);
    }
    // 3) 통로 (x=1170 벽 18번 타일, z=4700: 맨 아래층이 비어 있음) 는 지나감 (문은 정적 장애물이 아님)
    {
        Vec3 p{1000, ground(1000, 4700), 4700};
        for (int i = 0; i < 100; ++i)
            p = physics::MoveAndSlide(p, half, 5, 0, blockers);
        CHECK(p.x > 1400);
    }
    // 4) 닫힌 문을 장애물에 넣으면 통로에서도 막힘
    {
        const MapObject &door = w.data.objects[6]; // start room door (1165, 4700)
        CHECK(door.kind == ObjectKind::Door);
        Aabb door_box = w.ObjectBox(door);
        std::vector<const Aabb *> with_door = blockers;
        with_door.push_back(&door_box);
        Vec3 p{1000, ground(1000, 4700), 4700};
        for (int i = 0; i < 100; ++i)
            p = physics::MoveAndSlide(p, half, 5, 0, with_door);
        CHECK(p.x < door_box.min.x - half.x + 0.05f);
    }
    // 5) 끼어 있는 상태에서는 빠져나갈 수 있음
    {
        Vec3 p{1170, ground(1100, 4450), 4450};
        Vec3 q = physics::MoveAndSlide(p, half, -5, 0, blockers);
        CHECK(q.x < p.x);
    }
    // 6) 한 번에 크게 움직여도 벽을 뚫지 않음
    {
        Vec3 p{1000, ground(1000, 4450), 4450};
        p = physics::MoveAndSlide(p, half, 1000, 0, blockers);
        CHECK(p.x < 1170);
    }
    std::printf("movement: walls block, sliding, doorway, door, unstuck, no tunneling ok\n");
}

void TestGravity(const World &w)
{
    const PhysicsConfig &ph = w.data.physics;
    float y = 2000, v = 0;
    const float ground = 1175;
    float t = 0;
    while (y > ground && t < 5)
    {
        physics::ApplyGravity(y, v, ground, 1.f / 30, ph.gravity, ph.maxFallSpeed);
        t += 1.f / 30;
    }
    CHECK(y == ground && v == 0);
    // 825 를 g=2000 으로 떨어지면 약 0.91 초. 프레임 간격과 무관하게 비슷해야 함
    CHECK(t > 0.85f && t < 1.0f);
    float y2 = 2000, v2 = 0, t2 = 0;
    while (y2 > ground && t2 < 5)
    {
        physics::ApplyGravity(y2, v2, ground, 1.f / 120, ph.gravity, ph.maxFallSpeed);
        t2 += 1.f / 120;
    }
    CHECK(std::fabs(t - t2) < 0.06f);
    // 오르막은 바로 올라섬
    float y3 = 1000, v3 = 0;
    physics::ApplyGravity(y3, v3, ground, 1.f / 30, ph.gravity, ph.maxFallSpeed);
    CHECK(y3 == ground);
    std::printf("gravity: lands in %.2fs at 30Hz, %.2fs at 120Hz\n", t, t2);
}

void TestLava(const World &w)
{
    int pit = 0, path = 0;
    const LavaPool &l = w.data.lava.at(0);
    for (float x = l.min.x; x <= l.max.x; x += 10)
        for (float z = l.min.z; z <= l.max.z; z += 10)
        {
            const float g = w.height.HeightAt(x, z);
            const float d = w.LavaDamagePerSecond(x, z);
            if (g < l.surfaceY)
            {
                CHECK(d == l.damagePerSecond);
                ++pit;
            }
            else
            {
                CHECK(d == 0.f);
                ++path;
            }
        }
    CHECK(pit > 1000 && path > 1000);
    CHECK(w.LavaDamagePerSecond(500, 4680) == 0.f);  // 시작방
    CHECK(w.LavaDamagePerSecond(1300, 3300) == 0.f); // 벽 건너편 (바닥 1075 지만 영역 밖)
    std::printf("lava: %d pit samples damage, %d path samples safe\n", pit, path);
}

void TestRayAabb()
{
    Aabb b = Aabb::FromCenter(Vec3{10, 0, 0}, Vec3{1, 1, 1});
    float t;
    CHECK(physics::RayAabb(Vec3{0, 0, 0}, Vec3{1, 0, 0}, b, &t) && std::fabs(t - 9) < 1e-4f);
    CHECK(!physics::RayAabb(Vec3{0, 0, 0}, Vec3{-1, 0, 0}, b, &t));
    CHECK(!physics::RayAabb(Vec3{0, 5, 0}, Vec3{1, 0, 0}, b, &t));
    CHECK(physics::RayAabb(Vec3{10, 0, 0}, Vec3{0, 1, 0}, b, &t) && t == 0); // 안에서 시작
}

// ---------------------------------------------------------------- 맵 데이터

void TestMapData(const World &w)
{
    const MapData &m = w.data;
    CHECK(m.monsters.size() == 18);   // MAX_NUM_OBJECT
    CHECK(m.objects.size() == 14);    // MAX_NUM_INTERACTION
    CHECK(m.playerSpawns.size() == 4); // MAX_NUM_PLAYER
    CHECK(m.zones.size() == 5);
    const std::vector<std::vector<int>> legacy_zones = {{3, 4, 10, 11}, {0, 1, 5, 6, 7, 12, 13, 14}, {2, 15, 16}, {8}, {9}};
    for (size_t z = 0; z < legacy_zones.size(); ++z)
        CHECK(m.zones[z].monsters == legacy_zones[z]);
    CHECK(!m.monsters[17].active);
    // 문 회전: 6,7,8 은 x=1170 벽(세로)에 붙어 있어 x 쪽이 얇아야 함
    CHECK(m.ObjectHalfExtents(m.objects[6]).x == 22.5f && m.ObjectHalfExtents(m.objects[6]).z == 162.f);
    CHECK(m.ObjectHalfExtents(m.objects[9]).x == 162.f);
    // 오브젝트 높이: 지형 + 오프셋 (레버는 절대 높이)
    CHECK(w.ObjectCenter(m.objects[0]).y == w.height.HeightAt(4915.81f, 4840) + 40);
    CHECK(w.ObjectCenter(m.objects[12]).y == 1475.f);
    // 모든 플레이어 시작 위치는 맵 안, 벽과 겹치지 않음
    std::vector<const Aabb *> blockers;
    w.AppendStaticBlockers(blockers);
    for (const auto &s : m.playerSpawns)
    {
        Vec3 p{s.x, w.GroundY(s.x, s.z, m.physics.playerHeightOffset), s.z};
        CHECK(w.height.Inside(s.x, s.z));
        for (const Aabb *b : blockers)
            CHECK(!physics::Overlaps(p, m.physics.playerHalfExtents, *b));
    }
    // 생성하는 몬스터는 모두 맵 안
    for (const auto &s : m.monsters)
        if (s.active)
            CHECK(w.height.Inside(s.position.x, s.position.z));
}

void TestParseErrors(const std::string &good_text)
{
    MapData m;
    std::string err;
    CHECK(ParseMap(good_text, m, err));

    auto expect_error = [&](const std::string &from, const std::string &to, const std::string &needle) {
        std::string t = good_text;
        const size_t pos = t.find(from);
        CHECK(pos != std::string::npos);
        t.replace(pos, from.size(), to);
        MapData out;
        std::string e;
        const bool ok = ParseMap(t, out, e);
        if (ok || e.find(needle) == std::string::npos)
        {
            std::printf("expected error containing '%s', got ok=%d '%s'\n", needle.c_str(), ok, e.c_str());
            std::exit(1);
        }
    };
    expect_error("\"axis\": \"x\"", "\"axis\": \"y\"", "map.walls[0].axis");
    expect_error("\"zone\": 1, \"note\": \"center room 2F\" },", "\"zone\": 9, \"note\": \"center room 2F\" },",
                 "map.monsters[0].zone: no such zone");
    expect_error("{ \"tile\": 1, \"layers\": 1 }", "{ \"tile\": 25, \"layers\": 1 }", "openings[0].tile: out of range");
    expect_error("\"unlockZone\": 2", "\"unlockZone\": 7", "unlockZone: no such zone");
    expect_error("\"type\": \"golem\"", "\"type\": \"dragon\"", "monsters[9].type");
    expect_error("\"size\": 513", "\"size\": \"513\"", "map.heightMap.size: expected a number");
    expect_error("\"name\": \"BOBY dungeon\",", "\"name\": \"BOBY dungeon\"", "json "); // 쉼표 빠짐
    expect_error("\"slot\": 13", "\"slot\": 12", "objects[13].slot");

    // JSON 파서 자체
    json::Value v;
    CHECK(json::Parser::Parse("{\"a\": [1, 2.5e1, -3], \"b\": \"x\\ny\", \"c\": null, \"d\": true}", v, err));
    CHECK(v.Find("a")->items[1].number == 25 && v.Find("b")->text == "x\ny" && v.Find("d")->boolean);
    CHECK(!json::Parser::Parse("{\"a\": 1, \"a\": 2}", v, err) && err.find("duplicate") != std::string::npos);
    CHECK(!json::Parser::Parse("[1, 2", v, err) && err.find("json 1:") == 0);
    CHECK(!json::Parser::Parse("{\n  \"a\": tru\n}", v, err) && err.find("json 2:") == 0);
    std::printf("parse errors point at the right place\n");
}
// ---------------------------------------------------------------- 길찾기

// 서버 GameMgr::TracePlayer 와 같은 방식으로 seconds 동안 쫓아간다. 목표에 reach 안으로 다가가면 true.
// use_path=false 면 길찾기 없이 직선으로만 다가간다 (예전 서버).
bool Chase(const World &w, const NavGrid &nav, const Vec3 &half, Vec3 pos, const Vec3 &goal,
           const std::vector<const Aabb *> &objects, bool use_path, float seconds, float reach, Vec3 *end)
{
    std::vector<const Aabb *> blockers;
    w.AppendStaticBlockers(blockers);
    blockers.insert(blockers.end(), objects.begin(), objects.end());
    const float dt = 1.f / 60.f, speed = 480.f;
    std::vector<Vec3> path;
    size_t index = 0;
    float repath_in = 0.f;
    bool ok = false;
    for (float t = 0.f; t < seconds; t += dt)
    {
        const float gx = goal.x - pos.x, gz = goal.z - pos.z;
        if (std::sqrt(gx * gx + gz * gz) < reach)
        {
            ok = true;
            break;
        }
        Vec3 waypoint = goal;
        repath_in -= dt;
        if (use_path && !nav.LineClear(pos, goal, objects))
        {
            if (repath_in <= 0.f)
            {
                if (!nav.FindPath(pos, goal, objects, path))
                    path.clear();
                index = 0;
                repath_in = 0.5f;
            }
            while (index < path.size() && std::hypot(path[index].x - pos.x, path[index].z - pos.z) <= 5.f)
                ++index;
            if (index >= path.size())
                continue;
            waypoint = path[index];
        }
        const float dx = waypoint.x - pos.x, dz = waypoint.z - pos.z;
        const float len = std::sqrt(dx * dx + dz * dz);
        if (len < 0.001f)
            continue;
        const float step = (std::min)(speed * dt, len);
        pos = physics::MoveAndSlide(pos, half, dx / len * step, dz / len * step, blockers);
        pos.y = w.GroundY(pos.x, pos.z, w.data.physics.npcHeightOffset);
    }
    if (end)
        *end = pos;
    return ok;
}

void TestNavigation(const World &w)
{
    const float offset = w.data.physics.npcHeightOffset;
    const Vec3 ogre_half{45, 65, 25}, golem_half{120, 400, 100};
    NavGrid ogre, golem;
    ogre.Build(w, ogre_half, offset);
    golem.Build(w, golem_half, offset);
    CHECK(ogre.Width() == 206 && ogre.Depth() == 206);

    const std::vector<const Aabb *> none;
    const MapObject &door = w.data.objects[6]; // start room door (1165, 4700), x=1170 벽의 통로
    CHECK(door.kind == ObjectKind::Door);
    const Aabb door_box = w.ObjectBox(door);
    const std::vector<const Aabb *> closed{&door_box};
    auto at = [&](float x, float z) { return Vec3{x, w.GroundY(x, z, offset), z}; };

    // 1) 벽(x=1170) 건너편: 직선은 막혀 있고, 경로는 통로(z~4700)를 지난다
    const Vec3 monster = at(1400, 4450), player = at(1000, 4450);
    CHECK(!ogre.LineClear(monster, player, none));
    std::vector<Vec3> path;
    CHECK(ogre.FindPath(monster, player, none, path));
    CHECK(!path.empty());
    CHECK(std::fabs(path.back().x - player.x) < 0.01f && std::fabs(path.back().z - player.z) < 0.01f);
    bool through_doorway = false;
    Vec3 prev = monster;
    for (const Vec3 &p : path)
    {
        CHECK(ogre.LineClear(prev, p, none) || &p == &path.back()); // 구간마다 직선으로 갈 수 있음
        if (p.z > 4580 && p.z < 4820 && std::fabs(p.x - 1170) < 150)
            through_doorway = true;
        prev = p;
    }
    CHECK(through_doorway);

    // 2) 문이 닫혀 있으면 길이 없다 (시작 방은 그 통로로만 이어짐)
    CHECK(!ogre.FindPath(monster, player, closed, path));

    // 3) 몸이 큰 골렘(폭 240)은 통로를 지나지 못한다 (물리도 똑같이 막는다)
    CHECK(!golem.FindPath(monster, player, none, path));

    // 4) 서버와 같은 방식으로 쫓아가기: 예전 직선 추적은 벽에 막히고, 길찾기는 도착한다
    Vec3 end;
    CHECK(!Chase(w, ogre, ogre_half, monster, player, none, false, 10.f, 80.f, &end));
    CHECK(std::fabs(end.x - (1170 + 12.5f + ogre_half.x)) < 1.f); // 벽 동쪽 면에 붙어 멈춤
    CHECK(Chase(w, ogre, ogre_half, monster, player, none, true, 10.f, 80.f, &end));
    // 문이 닫혀 있으면 벽을 뚫거나 끼지 않고 이쪽에 남는다
    CHECK(!Chase(w, ogre, ogre_half, monster, player, closed, true, 5.f, 80.f, &end));
    CHECK(end.x > 1170);

    // 5) 모든 몬스터 시작 위치는 그 몬스터 크기로 설 수 있는 칸이다
    NavGrid magma;
    magma.Build(w, Vec3{36, 60, 45}, offset);
    for (const auto &m : w.data.monsters)
    {
        if (!m.active)
            continue;
        const NavGrid &g = m.type == MonsterType::Golem ? golem : m.type == MonsterType::Magma ? magma : ogre;
        int x, z;
        g.CellOf(m.position.x, m.position.z, x, z);
        CHECK(g.Walkable(x, z, none));
    }

    // 6) 맵 밖이나 벽 속을 목표로 해도 멈추지 않고 끝난다
    CHECK(!ogre.FindPath(monster, at(-500, -500), none, path));
    ogre.FindPath(monster, at(1170, 4450), none, path); // 벽 속: 가까운 열린 칸으로 (결과는 상관없음)
    std::printf("navigation: path around wall via doorway, closed door, golem size, chase, spawns ok\n");
}

} // namespace

int main(int argc, char **argv)
{
    const std::string path = argc > 1 ? argv[1] : "../Map/boby_map.json";
    World w;
    std::string err;
    if (!w.Load(path, err))
    {
        std::printf("load failed: %s\n", err.c_str());
        return 1;
    }
    std::string text;
    CHECK(ReadTextFile(path, text));

    TestWallsMatchLegacy(w);
    TestMergedBoxesSameVolume(w);
    TestHeightField(w);
    TestRaycastTerrain(w);
    TestMovement(w);
    TestGravity(w);
    TestLava(w);
    TestRayAabb();
    TestMapData(w);
    TestParseErrors(text);
    TestNavigation(w);

    // 후보 경로 탐색
    World w2;
    CHECK(!w2.LoadFirst({"nope/a.json", "nope/b.json"}, err) && err.find("nope/b.json") != std::string::npos);
    CHECK(w2.LoadFirst({"nope/a.json", path}, err));

    std::printf("MapTests: OK\n");
    return 0;
}
