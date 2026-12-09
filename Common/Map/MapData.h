#pragma once

// 서버와 클라이언트(Veles, TestClient2D)가 함께 읽는 맵 데이터 (Common/Map/boby_map.json)
//
//  - 벽: 같은 크기 타일이 한 줄로 늘어선 "벽 줄"과, 아래 몇 층을 비운 통로(openings)로 표현한다.
//  - 오브젝트: 패킷의 interactions[] 슬롯 순서 그대로 (상자, 문, 레버, 미사용 슬롯)
//  - 몬스터: 패킷의 npcs[] 순서 그대로. 각 몬스터의 구역(zone)에서 구역별 몬스터 목록을 만든다.
//
// C++14, Windows 헤더에 의존하지 않는다. (windows.h 의 min/max 매크로를 피하려고 (std::min) 형태 사용)

#include "Json.h"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace mapdata
{
struct Vec2
{
    float x = 0, z = 0;
};

struct Vec3
{
    float x = 0, y = 0, z = 0;
};

// 축 정렬 박스
struct Aabb
{
    Vec3 min, max;

    Vec3 Center() const { return Vec3{(min.x + max.x) * 0.5f, (min.y + max.y) * 0.5f, (min.z + max.z) * 0.5f}; }
    Vec3 Half() const { return Vec3{(max.x - min.x) * 0.5f, (max.y - min.y) * 0.5f, (max.z - min.z) * 0.5f}; }

    static Aabb FromCenter(const Vec3 &c, const Vec3 &h)
    {
        Aabb b;
        b.min = Vec3{c.x - h.x, c.y - h.y, c.z - h.z};
        b.max = Vec3{c.x + h.x, c.y + h.y, c.z + h.z};
        return b;
    }
};

struct HeightMapInfo
{
    std::string file;         // JSON 파일 기준 상대 경로
    std::string resolvedPath; // 로드할 때 채움
    int size = 0;             // 정사각형 한 변의 픽셀 수
    Vec3 scale;               // 월드 = 픽셀 * scale (y 는 높이 값 배율)
};

struct PhysicsConfig
{
    float playerHeightOffset = 100; // 플레이어 중심 y = 지형 높이 + 이 값
    Vec3 playerHalfExtents{30, 30, 30};
    float npcHeightOffset = 80;
    float gravity = 2000;      // 초당 낙하 가속도
    float maxFallSpeed = 1500; // 초당 최대 낙하 속도
};

struct WallTileConfig
{
    float size = 250;      // 타일 한 변 (길이, 높이)
    float thickness = 25;  // 벽 두께
    float baseY = 1000;    // 맨 아래층 타일의 바닥 높이
    int layers = 3;        // 쌓는 층 수
};

enum class WallAxis
{
    X, // x 축을 따라 늘어선 벽 (z 가 일정, z 방향으로 얇음)
    Z  // z 축을 따라 늘어선 벽 (x 가 일정, x 방향으로 얇음)
};

struct WallOpening
{
    int tile = 0;   // 비울 타일 번호
    int layers = 1; // 아래에서부터 비울 층 수
};

struct WallLine
{
    std::string name;
    WallAxis axis = WallAxis::X;
    float line = 0;    // 벽이 놓인 좌표 (axis X 면 z, Z 면 x)
    float start = 0;   // 첫 타일 중심 (axis 방향 좌표)
    int count = 0;     // 타일 수
    float yOffset = 0; // 층 전체를 위아래로 옮김
    std::vector<WallOpening> openings;

    // 해당 타일의 해당 층이 비어 있는지 (통로)
    bool IsOpen(int tile, int layer) const
    {
        for (const auto &o : openings)
            if (o.tile == tile && layer < o.layers)
                return true;
        return false;
    }
};

struct WallTile
{
    int wall = 0; // walls[] 인덱스
    int tile = 0;
    int layer = 0;
    WallAxis axis = WallAxis::X;
    Vec3 center;
    Vec3 half;
};

struct Fence
{
    std::string name;
    Vec3 center, half;
};

struct LavaPool
{
    std::string name;
    Vec2 min, max;              // 피해를 주는 영역 (x/z)
    float surfaceY = 0;         // 이 높이보다 지형이 낮은 곳이 용암
    float damagePerSecond = 0;
    Vec2 visualCenter, visualSize; // 3D 클라이언트의 용암 표면 그리기용
};

enum class MonsterType
{
    Magma,
    Golem,
    Ogre
};

struct MonsterSpawn
{
    int id = 0;
    MonsterType type = MonsterType::Magma;
    Vec2 position;
    Vec2 lookAt;
    int zone = 0;
    bool active = true; // false 면 생성하지 않음 (죽은 상태로 맵 밖에 둔다)
    std::string note;
};

enum class ObjectKind
{
    Chest,
    Door,
    Lever,
    None // 패킷 슬롯만 차지하는 미사용 오브젝트
};

struct MapObject
{
    int slot = 0;
    ObjectKind kind = ObjectKind::None;
    std::string name;
    Vec2 position;
    bool absoluteY = false; // true 면 y 를 그대로, 아니면 지형 높이 + heightOffset
    float y = 0;
    float heightOffset = 0;
    bool rotated = false; // y 축 90도 회전 (충돌 박스의 x/z 크기가 바뀜)
    Vec2 look{-1, 0};
    int unlockZone = -1;        // 문: 이 구역 몬스터가 모두 죽어야 열림 (-1: 조건 없음)
    bool requiresLever = false; // 문: 레버를 먼저 당겨야 열림
};

struct Zone
{
    int id = 0;
    std::string name;
    std::vector<int> monsters; // 로드할 때 monsters[].zone 에서 채움 (active 인 몬스터만)
};

struct Warp
{
    std::string key; // 디버그 키 (예: "B")
    Vec2 position;
    int zone = 0;
};

struct StoneRain
{
    int zone = -1;
    Vec2 min, max;
    float spawnY = 0;
    int intervalMs = 0;
};

struct MapData
{
    std::string name;
    HeightMapInfo heightMap;
    PhysicsConfig physics;
    WallTileConfig tiles;
    std::vector<WallLine> walls;
    std::vector<Fence> fences;
    std::vector<LavaPool> lava;
    Vec3 chestHalfExtents, doorHalfExtents, leverHalfExtents;
    std::vector<Vec2> playerSpawns;
    Vec2 playerLookAt;
    std::vector<MonsterSpawn> monsters;
    std::vector<MapObject> objects;
    std::vector<Zone> zones;
    std::vector<Warp> warps;
    StoneRain stoneRain;

    // 오브젝트 크기 (회전하면 x/z 를 바꿈)
    Vec3 ObjectHalfExtents(const MapObject &o) const
    {
        Vec3 h;
        switch (o.kind)
        {
        case ObjectKind::Chest: h = chestHalfExtents; break;
        case ObjectKind::Door: h = doorHalfExtents; break;
        case ObjectKind::Lever: h = leverHalfExtents; break;
        case ObjectKind::None: break;
        }
        if (o.rotated)
            std::swap(h.x, h.z);
        return h;
    }

    // 모든 벽 타일 (통로는 제외)
    std::vector<WallTile> WallTiles() const
    {
        std::vector<WallTile> out;
        for (int w = 0; w < static_cast<int>(walls.size()); ++w)
        {
            const WallLine &line = walls[w];
            for (int t = 0; t < line.count; ++t)
                for (int l = 0; l < tiles.layers; ++l)
                {
                    if (line.IsOpen(t, l))
                        continue;
                    out.push_back(MakeTile(w, t, l));
                }
        }
        return out;
    }

    WallTile MakeTile(int wall, int tile, int layer) const
    {
        const WallLine &line = walls[wall];
        WallTile t;
        t.wall = wall;
        t.tile = tile;
        t.layer = layer;
        t.axis = line.axis;
        const float along = line.start + tile * tiles.size;
        const float y = tiles.baseY + line.yOffset + tiles.size * (0.5f + layer);
        if (line.axis == WallAxis::X)
        {
            t.center = Vec3{along, y, line.line};
            t.half = Vec3{tiles.size * 0.5f, tiles.size * 0.5f, tiles.thickness * 0.5f};
        }
        else
        {
            t.center = Vec3{line.line, y, along};
            t.half = Vec3{tiles.thickness * 0.5f, tiles.size * 0.5f, tiles.size * 0.5f};
        }
        return t;
    }

    // 충돌용 박스: 같은 벽 줄, 같은 층에서 이어진 타일을 하나의 박스로 합친다 (부피는 타일 합과 같음)
    std::vector<Aabb> WallBoxes() const
    {
        std::vector<Aabb> out;
        for (int w = 0; w < static_cast<int>(walls.size()); ++w)
        {
            const WallLine &line = walls[w];
            for (int l = 0; l < tiles.layers; ++l)
            {
                int t = 0;
                while (t < line.count)
                {
                    if (line.IsOpen(t, l))
                    {
                        ++t;
                        continue;
                    }
                    int end = t;
                    while (end + 1 < line.count && !line.IsOpen(end + 1, l))
                        ++end;
                    const WallTile a = MakeTile(w, t, l), b = MakeTile(w, end, l);
                    Aabb box;
                    box.min = Vec3{(std::min)(a.center.x - a.half.x, b.center.x - b.half.x), a.center.y - a.half.y,
                                   (std::min)(a.center.z - a.half.z, b.center.z - b.half.z)};
                    box.max = Vec3{(std::max)(a.center.x + a.half.x, b.center.x + b.half.x), a.center.y + a.half.y,
                                   (std::max)(a.center.z + a.half.z, b.center.z + b.half.z)};
                    out.push_back(box);
                    t = end + 1;
                }
            }
        }
        return out;
    }
};

// ---------------------------------------------------------------- 파싱

namespace detail
{
// 경로를 붙여 가며 값을 읽고, 처음 만난 오류를 기록한다
class Reader
{
public:
    std::string error;

    bool Ok() const { return error.empty(); }

    void Fail(const std::string &path, const std::string &msg)
    {
        if (error.empty())
            error = path + ": " + msg;
    }

    const json::Value *Get(const json::Value &obj, const std::string &path, const char *key, bool required)
    {
        if (!obj.IsObject())
        {
            Fail(path, "expected an object");
            return nullptr;
        }
        const json::Value *v = obj.Find(key);
        if (!v && required)
            Fail(path + "." + key, "missing");
        return v;
    }

    float Number(const json::Value &obj, const std::string &path, const char *key, float fallback, bool required)
    {
        const json::Value *v = Get(obj, path, key, required);
        if (!v)
            return fallback;
        if (!v->IsNumber())
        {
            Fail(path + "." + key, "expected a number");
            return fallback;
        }
        return static_cast<float>(v->number);
    }

    int Int(const json::Value &obj, const std::string &path, const char *key, int fallback, bool required)
    {
        const float f = Number(obj, path, key, static_cast<float>(fallback), required);
        if (std::floor(f) != f)
            Fail(path + "." + key, "expected an integer");
        return static_cast<int>(f);
    }

    bool Bool(const json::Value &obj, const std::string &path, const char *key, bool fallback)
    {
        const json::Value *v = Get(obj, path, key, false);
        if (!v)
            return fallback;
        if (!v->IsBool())
        {
            Fail(path + "." + key, "expected true or false");
            return fallback;
        }
        return v->boolean;
    }

    std::string String(const json::Value &obj, const std::string &path, const char *key, bool required)
    {
        const json::Value *v = Get(obj, path, key, required);
        if (!v)
            return std::string();
        if (!v->IsString())
        {
            Fail(path + "." + key, "expected a string");
            return std::string();
        }
        return v->text;
    }

    bool Floats(const json::Value &obj, const std::string &path, const char *key, float *out, size_t n,
                bool required)
    {
        const json::Value *v = Get(obj, path, key, required);
        if (!v)
            return false;
        if (!v->IsArray() || v->items.size() != n)
        {
            Fail(path + "." + key, "expected an array of " + std::to_string(n) + " numbers");
            return false;
        }
        for (size_t i = 0; i < n; ++i)
        {
            if (!v->items[i].IsNumber())
            {
                Fail(path + "." + key + "[" + std::to_string(i) + "]", "expected a number");
                return false;
            }
            out[i] = static_cast<float>(v->items[i].number);
        }
        return true;
    }

    Vec2 V2(const json::Value &obj, const std::string &path, const char *key, Vec2 fallback, bool required)
    {
        float f[2];
        if (!Floats(obj, path, key, f, 2, required))
            return fallback;
        return Vec2{f[0], f[1]};
    }

    Vec3 V3(const json::Value &obj, const std::string &path, const char *key, Vec3 fallback, bool required)
    {
        float f[3];
        if (!Floats(obj, path, key, f, 3, required))
            return fallback;
        return Vec3{f[0], f[1], f[2]};
    }

    const json::Value *Array(const json::Value &obj, const std::string &path, const char *key, bool required)
    {
        const json::Value *v = Get(obj, path, key, required);
        if (v && !v->IsArray())
        {
            Fail(path + "." + key, "expected an array");
            return nullptr;
        }
        return v;
    }

    const json::Value *Object(const json::Value &obj, const std::string &path, const char *key, bool required)
    {
        const json::Value *v = Get(obj, path, key, required);
        if (v && !v->IsObject())
        {
            Fail(path + "." + key, "expected an object");
            return nullptr;
        }
        return v;
    }
};

inline std::string Index(const std::string &path, size_t i)
{
    return path + "[" + std::to_string(i) + "]";
}
} // namespace detail

inline const char *ToString(MonsterType t)
{
    switch (t)
    {
    case MonsterType::Magma: return "magma";
    case MonsterType::Golem: return "golem";
    case MonsterType::Ogre: return "ogre";
    }
    return "?";
}

// JSON 텍스트를 MapData 로. 실패하면 error 에 위치와 이유를 담는다.
inline bool ParseMap(const std::string &text, MapData &out, std::string &error)
{
    json::Value root;
    if (!json::Parser::Parse(text, root, error))
        return false;

    detail::Reader r;
    MapData m;
    const std::string kRoot = "map";

    m.name = r.String(root, kRoot, "name", false);

    if (const json::Value *hm = r.Object(root, kRoot, "heightMap", true))
    {
        const std::string p = kRoot + ".heightMap";
        m.heightMap.file = r.String(*hm, p, "file", true);
        m.heightMap.size = r.Int(*hm, p, "size", 0, true);
        m.heightMap.scale = r.V3(*hm, p, "scale", Vec3{}, true);
        if (r.Ok() && (m.heightMap.size < 2 || m.heightMap.scale.x <= 0 || m.heightMap.scale.z <= 0))
            r.Fail(p, "size must be >= 2 and scale x/z must be positive");
    }

    if (const json::Value *ph = r.Object(root, kRoot, "physics", false))
    {
        const std::string p = kRoot + ".physics";
        m.physics.playerHeightOffset = r.Number(*ph, p, "playerHeightOffset", m.physics.playerHeightOffset, false);
        m.physics.playerHalfExtents = r.V3(*ph, p, "playerHalfExtents", m.physics.playerHalfExtents, false);
        m.physics.npcHeightOffset = r.Number(*ph, p, "npcHeightOffset", m.physics.npcHeightOffset, false);
        m.physics.gravity = r.Number(*ph, p, "gravity", m.physics.gravity, false);
        m.physics.maxFallSpeed = r.Number(*ph, p, "maxFallSpeed", m.physics.maxFallSpeed, false);
    }

    if (const json::Value *wt = r.Object(root, kRoot, "wallTiles", true))
    {
        const std::string p = kRoot + ".wallTiles";
        m.tiles.size = r.Number(*wt, p, "size", 0, true);
        m.tiles.thickness = r.Number(*wt, p, "thickness", 0, true);
        m.tiles.baseY = r.Number(*wt, p, "baseY", 0, true);
        m.tiles.layers = r.Int(*wt, p, "layers", 0, true);
        if (r.Ok() && (m.tiles.size <= 0 || m.tiles.thickness <= 0 || m.tiles.layers < 1))
            r.Fail(p, "size and thickness must be positive and layers >= 1");
    }

    if (const json::Value *walls = r.Array(root, kRoot, "walls", true))
        for (size_t i = 0; i < walls->items.size() && r.Ok(); ++i)
        {
            const json::Value &w = walls->items[i];
            const std::string p = detail::Index(kRoot + ".walls", i);
            WallLine line;
            line.name = r.String(w, p, "name", false);
            const std::string axis = r.String(w, p, "axis", true);
            if (axis == "x")
                line.axis = WallAxis::X;
            else if (axis == "z")
                line.axis = WallAxis::Z;
            else if (r.Ok())
                r.Fail(p + ".axis", "expected \"x\" or \"z\"");
            line.line = r.Number(w, p, "line", 0, true);
            line.start = r.Number(w, p, "start", 0, true);
            line.count = r.Int(w, p, "count", 0, true);
            line.yOffset = r.Number(w, p, "yOffset", 0, false);
            if (r.Ok() && line.count < 1)
                r.Fail(p + ".count", "must be >= 1");
            if (const json::Value *ops = r.Array(w, p, "openings", false))
                for (size_t k = 0; k < ops->items.size() && r.Ok(); ++k)
                {
                    const std::string op = detail::Index(p + ".openings", k);
                    WallOpening o;
                    o.tile = r.Int(ops->items[k], op, "tile", 0, true);
                    o.layers = r.Int(ops->items[k], op, "layers", 1, false);
                    if (r.Ok() && (o.tile < 0 || o.tile >= line.count))
                        r.Fail(op + ".tile", "out of range (0.." + std::to_string(line.count - 1) + ")");
                    if (r.Ok() && (o.layers < 1 || o.layers > m.tiles.layers))
                        r.Fail(op + ".layers", "must be 1.." + std::to_string(m.tiles.layers));
                    line.openings.push_back(o);
                }
            m.walls.push_back(line);
        }

    if (const json::Value *fences = r.Array(root, kRoot, "fences", false))
        for (size_t i = 0; i < fences->items.size() && r.Ok(); ++i)
        {
            const std::string p = detail::Index(kRoot + ".fences", i);
            Fence f;
            f.name = r.String(fences->items[i], p, "name", false);
            f.center = r.V3(fences->items[i], p, "center", Vec3{}, true);
            f.half = r.V3(fences->items[i], p, "halfExtents", Vec3{}, true);
            m.fences.push_back(f);
        }

    if (const json::Value *lava = r.Array(root, kRoot, "lava", false))
        for (size_t i = 0; i < lava->items.size() && r.Ok(); ++i)
        {
            const json::Value &v = lava->items[i];
            const std::string p = detail::Index(kRoot + ".lava", i);
            LavaPool l;
            l.name = r.String(v, p, "name", false);
            l.min = r.V2(v, p, "min", Vec2{}, true);
            l.max = r.V2(v, p, "max", Vec2{}, true);
            l.surfaceY = r.Number(v, p, "surfaceY", 0, true);
            l.damagePerSecond = r.Number(v, p, "damagePerSecond", 0, true);
            l.visualCenter = r.V2(v, p, "visualCenter", Vec2{(l.min.x + l.max.x) / 2, (l.min.z + l.max.z) / 2}, false);
            l.visualSize = r.V2(v, p, "visualSize", Vec2{l.max.x - l.min.x, l.max.z - l.min.z}, false);
            if (r.Ok() && (l.min.x >= l.max.x || l.min.z >= l.max.z))
                r.Fail(p, "min must be smaller than max");
            m.lava.push_back(l);
        }

    if (const json::Value *sizes = r.Object(root, kRoot, "objectSizes", true))
    {
        const std::string p = kRoot + ".objectSizes";
        m.chestHalfExtents = r.V3(*sizes, p, "chest", Vec3{}, true);
        m.doorHalfExtents = r.V3(*sizes, p, "door", Vec3{}, true);
        m.leverHalfExtents = r.V3(*sizes, p, "lever", Vec3{}, true);
    }

    if (const json::Value *zones = r.Array(root, kRoot, "zones", true))
        for (size_t i = 0; i < zones->items.size() && r.Ok(); ++i)
        {
            const std::string p = detail::Index(kRoot + ".zones", i);
            Zone z;
            z.id = r.Int(zones->items[i], p, "id", 0, true);
            z.name = r.String(zones->items[i], p, "name", false);
            if (r.Ok() && z.id != static_cast<int>(i))
                r.Fail(p + ".id", "zones must be listed in order 0, 1, 2, ...");
            m.zones.push_back(z);
        }
    const int zone_count = static_cast<int>(m.zones.size());

    if (const json::Value *players = r.Object(root, kRoot, "players", true))
    {
        const std::string p = kRoot + ".players";
        if (const json::Value *spawns = r.Array(*players, p, "spawns", true))
            for (size_t i = 0; i < spawns->items.size() && r.Ok(); ++i)
            {
                const json::Value &s = spawns->items[i];
                const std::string sp = detail::Index(p + ".spawns", i);
                float f[2];
                if (!s.IsArray() || s.items.size() != 2 || !s.items[0].IsNumber() || !s.items[1].IsNumber())
                {
                    r.Fail(sp, "expected [x, z]");
                    break;
                }
                f[0] = static_cast<float>(s.items[0].number);
                f[1] = static_cast<float>(s.items[1].number);
                m.playerSpawns.push_back(Vec2{f[0], f[1]});
            }
        m.playerLookAt = r.V2(*players, p, "lookAt", Vec2{}, true);
    }

    if (const json::Value *monsters = r.Array(root, kRoot, "monsters", true))
        for (size_t i = 0; i < monsters->items.size() && r.Ok(); ++i)
        {
            const json::Value &v = monsters->items[i];
            const std::string p = detail::Index(kRoot + ".monsters", i);
            MonsterSpawn s;
            s.id = r.Int(v, p, "id", 0, true);
            const std::string type = r.String(v, p, "type", true);
            if (type == "magma")
                s.type = MonsterType::Magma;
            else if (type == "golem")
                s.type = MonsterType::Golem;
            else if (type == "ogre")
                s.type = MonsterType::Ogre;
            else if (r.Ok())
                r.Fail(p + ".type", "expected \"magma\", \"golem\" or \"ogre\"");
            s.position = r.V2(v, p, "position", Vec2{}, true);
            s.lookAt = r.V2(v, p, "lookAt", Vec2{}, true);
            s.zone = r.Int(v, p, "zone", 0, true);
            s.active = r.Bool(v, p, "active", true);
            s.note = r.String(v, p, "note", false);
            if (r.Ok() && s.id != static_cast<int>(i))
                r.Fail(p + ".id", "monsters must be listed in packet order 0, 1, 2, ...");
            if (r.Ok() && (s.zone < 0 || s.zone >= zone_count))
                r.Fail(p + ".zone", "no such zone");
            m.monsters.push_back(s);
        }

    if (const json::Value *objects = r.Array(root, kRoot, "objects", true))
        for (size_t i = 0; i < objects->items.size() && r.Ok(); ++i)
        {
            const json::Value &v = objects->items[i];
            const std::string p = detail::Index(kRoot + ".objects", i);
            MapObject o;
            o.slot = r.Int(v, p, "slot", 0, true);
            const std::string kind = r.String(v, p, "kind", true);
            if (kind == "chest")
                o.kind = ObjectKind::Chest;
            else if (kind == "door")
                o.kind = ObjectKind::Door;
            else if (kind == "lever")
                o.kind = ObjectKind::Lever;
            else if (kind == "none")
                o.kind = ObjectKind::None;
            else if (r.Ok())
                r.Fail(p + ".kind", "expected \"chest\", \"door\", \"lever\" or \"none\"");
            o.name = r.String(v, p, "name", false);
            o.position = r.V2(v, p, "position", Vec2{}, true);
            if (v.IsObject() && v.Find("y"))
            {
                o.absoluteY = true;
                o.y = r.Number(v, p, "y", 0, true);
            }
            else
                o.heightOffset = r.Number(v, p, "heightOffset", 0, o.kind != ObjectKind::None);
            o.rotated = r.Bool(v, p, "rotated", false);
            o.look = r.V2(v, p, "look", o.look, false);
            o.unlockZone = r.Int(v, p, "unlockZone", -1, false);
            o.requiresLever = r.Bool(v, p, "requiresLever", false);
            if (r.Ok() && o.slot != static_cast<int>(i))
                r.Fail(p + ".slot", "objects must be listed in packet slot order 0, 1, 2, ...");
            if (r.Ok() && o.kind != ObjectKind::Door && (o.unlockZone != -1 || o.requiresLever))
                r.Fail(p, "only doors can have unlockZone / requiresLever");
            if (r.Ok() && (o.unlockZone < -1 || o.unlockZone >= zone_count))
                r.Fail(p + ".unlockZone", "no such zone");
            m.objects.push_back(o);
        }

    if (const json::Value *warps = r.Array(root, kRoot, "debugWarps", false))
        for (size_t i = 0; i < warps->items.size() && r.Ok(); ++i)
        {
            const std::string p = detail::Index(kRoot + ".debugWarps", i);
            Warp w;
            w.key = r.String(warps->items[i], p, "key", true);
            w.position = r.V2(warps->items[i], p, "position", Vec2{}, true);
            w.zone = r.Int(warps->items[i], p, "zone", 0, true);
            if (r.Ok() && (w.zone < 0 || w.zone >= zone_count))
                r.Fail(p + ".zone", "no such zone");
            m.warps.push_back(w);
        }

    if (const json::Value *sr = r.Object(root, kRoot, "stoneRain", false))
    {
        const std::string p = kRoot + ".stoneRain";
        m.stoneRain.zone = r.Int(*sr, p, "zone", -1, true);
        m.stoneRain.min = r.V2(*sr, p, "min", Vec2{}, true);
        m.stoneRain.max = r.V2(*sr, p, "max", Vec2{}, true);
        m.stoneRain.spawnY = r.Number(*sr, p, "spawnY", 0, true);
        m.stoneRain.intervalMs = r.Int(*sr, p, "intervalMs", 0, true);
        if (r.Ok() && (m.stoneRain.zone < 0 || m.stoneRain.zone >= zone_count))
            r.Fail(p + ".zone", "no such zone");
    }

    if (r.Ok() && m.playerSpawns.empty())
        r.Fail(kRoot + ".players.spawns", "at least one spawn is required");

    if (!r.Ok())
    {
        error = r.error;
        return false;
    }

    // 구역별 몬스터 목록 (생성하는 몬스터만)
    for (const auto &s : m.monsters)
        if (s.active)
            m.zones[s.zone].monsters.push_back(s.id);

    out = std::move(m);
    return true;
}

inline bool ReadTextFile(const std::string &path, std::string &out)
{
    std::ifstream f(path, std::ios::binary);
    if (!f)
        return false;
    std::ostringstream ss;
    ss << f.rdbuf();
    out = ss.str();
    return true;
}

// 경로의 폴더 부분 ("a/b/c.json" -> "a/b/", 폴더가 없으면 "")
inline std::string DirectoryOf(const std::string &path)
{
    const size_t slash = path.find_last_of("/\\");
    return slash == std::string::npos ? std::string() : path.substr(0, slash + 1);
}
} // namespace mapdata
