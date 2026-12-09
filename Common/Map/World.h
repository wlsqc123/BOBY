#pragma once

// 맵 파일 + 높이맵 + 충돌 박스를 한 번에 로드한 결과.
// 서버는 시작할 때 한 번만 로드해서 모든 게임 방이 공유한다 (읽기 전용).

#include "HeightField.h"
#include "MapData.h"
#include "Physics.h"

#include <string>
#include <vector>

namespace mapdata
{
constexpr const char *kDefaultMapFile = "boby_map.json";

class World
{
public:
    MapData data;
    HeightField height;
    std::vector<Aabb> wallBoxes;  // 벽 (총알과 투사체도 막음)
    std::vector<Aabb> fenceBoxes; // 난간 (플레이어와 몬스터만 막고 총알은 통과)
    std::string path;             // 로드한 맵 파일

    bool Load(const std::string &map_path, std::string &error)
    {
        std::string text;
        if (!ReadTextFile(map_path, text))
        {
            error = "cannot open map file " + map_path;
            return false;
        }
        MapData parsed;
        if (!ParseMap(text, parsed, error))
        {
            error = map_path + ": " + error;
            return false;
        }
        parsed.heightMap.resolvedPath = DirectoryOf(map_path) + parsed.heightMap.file;
        HeightField hf;
        if (!hf.Load(parsed.heightMap.resolvedPath, parsed.heightMap.size, parsed.heightMap.scale, error))
            return false;

        data = std::move(parsed);
        height = std::move(hf);
        path = map_path;
        wallBoxes = data.WallBoxes();
        fenceBoxes.clear();
        for (const auto &f : data.fences)
            fenceBoxes.push_back(Aabb::FromCenter(f.center, f.half));
        return true;
    }

    // 후보 경로를 차례로 시도한다. 하나도 없으면 마지막 오류와 시도한 경로를 돌려준다.
    bool LoadFirst(const std::vector<std::string> &candidates, std::string &error)
    {
        std::string tried;
        for (const auto &c : candidates)
        {
            std::string text;
            if (!ReadTextFile(c, text))
            {
                tried += "\n  " + c;
                continue;
            }
            return Load(c, error); // 파일이 있으면 그 파일의 오류를 그대로 알린다
        }
        error = std::string("map file ") + kDefaultMapFile + " not found. Tried:" + tried;
        return false;
    }

    // 실행 파일 폴더와 현재 폴더를 기준으로 맵 파일을 찾는다.
    // 배포 묶음: <exe>/Map/boby_map.json, 저장소: <...>/Common/Map/boby_map.json
    static std::vector<std::string> CandidatePaths(const std::string &exe_dir)
    {
        std::vector<std::string> out;
        const std::string file = kDefaultMapFile;
        std::vector<std::string> bases;
        if (!exe_dir.empty())
            bases.push_back(exe_dir + "/");
        bases.push_back("");
        for (const auto &base : bases)
        {
            out.push_back(base + "Map/" + file);
            out.push_back(base + "../Map/" + file);
            std::string up = base;
            for (int i = 0; i < 6; ++i)
            {
                out.push_back(up + "Common/Map/" + file);
                up += "../";
            }
        }
        return out;
    }

    // 지형 위에 선 몸의 중심 높이
    float GroundY(float x, float z, float offset) const { return height.HeightAt(x, z) + offset; }

    // 오브젝트(상자, 문, 레버)의 중심과 충돌 박스
    Vec3 ObjectCenter(const MapObject &o) const
    {
        const float y = o.absoluteY ? o.y : height.HeightAt(o.position.x, o.position.z) + o.heightOffset;
        return Vec3{o.position.x, y, o.position.z};
    }

    Aabb ObjectBox(const MapObject &o) const { return Aabb::FromCenter(ObjectCenter(o), data.ObjectHalfExtents(o)); }

    // (x, z) 에 선 경우 받는 용암 피해 (초당). 용암 영역 안에서 지형이 용암 표면보다 낮을 때만.
    float LavaDamagePerSecond(float x, float z) const
    {
        float damage = 0.f;
        for (const auto &l : data.lava)
        {
            if (x < l.min.x || x > l.max.x || z < l.min.z || z > l.max.z)
                continue;
            if (height.HeightAt(x, z) < l.surfaceY)
                damage = (std::max)(damage, l.damagePerSecond);
        }
        return damage;
    }

    // 고정 장애물(벽 + 난간) 목록에 추가
    void AppendStaticBlockers(std::vector<const Aabb *> &out) const
    {
        for (const auto &b : wallBoxes)
            out.push_back(&b);
        for (const auto &b : fenceBoxes)
            out.push_back(&b);
    }
};
} // namespace mapdata
