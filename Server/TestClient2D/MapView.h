#pragma once

// 2D 화면용 맵: 서버와 같은 맵 파일(Common/Map/boby_map.json)을 같은 로더(mapdata::World)로 읽어서
// 지형 이미지와 위에서 본 벽을 만든다. (Windows / Linux 공용)
//
// 이미지 좌표: 높이맵 파일 그대로 (행 0 = 월드 +Z 끝 = 화면 위쪽, 열 0 = 월드 x 0).
// 칸 (열 c, 행 r) 의 중심은 월드 (c * scale.x, (size - 1 - r) * scale.z).

#include "../../Common/Map/World.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

// 위에서 본 벽 / 난간 하나
struct WallDraw
{
    mapdata::Aabb box;
    bool blocks; // false 면 위층에만 있는 벽 (아래가 통로라서 지나갈 수 있음)
    bool fence;  // 난간 (총알은 통과)
};

class MapView
{
public:
    bool Load(const std::vector<std::string> &candidates, std::string &error)
    {
        mapdata::World w;
        if (!w.LoadFirst(candidates, error))
            return false;
        world_ = std::move(w);
        BuildImage();
        BuildWalls();
        return true;
    }

    bool Loaded() const { return world_.height.Loaded(); }
    const mapdata::World &World() const { return world_; }
    const std::string &Path() const { return world_.path; }
    int Size() const { return world_.height.Size(); }
    float WorldWidth() const { return world_.height.WorldWidth(); }
    float WorldDepth() const { return world_.height.WorldDepth(); }

    // 맵 안이면 지형 높이 (월드 단위)
    bool HeightAt(float x, float z, float *out) const
    {
        if (!Loaded() || !world_.height.Inside(x, z))
            return false;
        *out = world_.height.HeightAt(x, z);
        return true;
    }

    // 파일 좌표(열, 행)의 원시 값
    int Raw(int col, int row) const { return world_.height.Pixel(col, Size() - 1 - row); }

    // 위에서 아래 순서의 0x00RRGGBB 픽셀 (Windows DIB 형식)
    const std::vector<std::uint32_t> &Pixels() const { return pixels_; }
    const std::vector<WallDraw> &Walls() const { return walls_; }

    // 열 / 행의 왼쪽 위 모서리 <-> 월드 좌표
    float ColumnLeftX(float col) const { return (col - 0.5f) * world_.height.Scale().x; }
    float RowTopZ(float row) const { return (Size() - 1 - row + 0.5f) * world_.height.Scale().z; }
    float WorldXToColumn(float x) const { return x / world_.height.Scale().x + 0.5f; }
    float WorldZToRow(float z) const { return (Size() - 1) + 0.5f - z / world_.height.Scale().z; }

    // 서버는 플레이어를 (지형 + playerHeightOffset) 에 두고 반 크기 박스로 충돌을 검사한다.
    // 박스 양옆 지형에 선 플레이어의 높이 범위와 겹치면 막는 박스다.
    bool BlocksPlayer(const mapdata::Aabb &b) const
    {
        const mapdata::PhysicsConfig &ph = world_.data.physics;
        const mapdata::Vec3 c = b.Center(), h = b.Half();
        const float side = (std::max)(ph.playerHalfExtents.x, ph.playerHalfExtents.z) + 10.f;
        const bool thin_x = h.x < h.z; // 얇은 축 양쪽 지형을 확인
        const float xs[3] = {c.x, thin_x ? c.x - h.x - side : c.x, thin_x ? c.x + h.x + side : c.x};
        const float zs[3] = {c.z, thin_x ? c.z : c.z - h.z - side, thin_x ? c.z : c.z + h.z + side};
        bool any = false;
        for (int i = 0; i < 3; ++i)
        {
            float ground;
            if (!HeightAt(xs[i], zs[i], &ground))
                continue;
            any = true;
            const float center = ground + ph.playerHeightOffset;
            const float lo = center - ph.playerHalfExtents.y, hi = center + ph.playerHalfExtents.y;
            if (b.min.y < hi && b.max.y > lo)
                return true;
        }
        return !any;
    }

private:
    void BuildImage()
    {
        const int n = Size();
        int lo = 255, hi = 0;
        for (int r = 0; r < n; ++r)
            for (int c = 0; c < n; ++c)
            {
                lo = (std::min)(lo, Raw(c, r));
                hi = (std::max)(hi, Raw(c, r));
            }
        const float range = hi > lo ? static_cast<float>(hi - lo) : 1.f;

        pixels_.assign(static_cast<size_t>(n) * n, 0);
        for (int row = 0; row < n; ++row)
            for (int col = 0; col < n; ++col)
            {
                const float t = (Raw(col, row) - lo) / range; // 0: 가장 낮음, 1: 가장 높음

                // 낮은 곳은 어두운 청회색, 높은 곳은 밝은 황토색
                const float r = 34 + t * 150, g = 40 + t * 130, b = 52 + t * 80;

                // 경사 음영: 북서쪽에서 빛이 온다고 보고 밝기 조절 (행이 위로 갈수록 +Z)
                const int l = Raw((std::max)(col - 1, 0), row), rr = Raw((std::min)(col + 1, n - 1), row);
                const int up = Raw(col, (std::max)(row - 1, 0)), dn = Raw(col, (std::min)(row + 1, n - 1));
                const float dx = static_cast<float>(rr - l), dz = static_cast<float>(up - dn);
                float shade = 1.f + (-dx + dz) * 0.035f;
                shade = (std::max)(0.55f, (std::min)(1.45f, shade));
                if (std::fabs(dx) + std::fabs(dz) > 12.f) // 절벽, 방 경계 강조
                    shade *= 0.6f;

                auto clamp8 = [](float v) {
                    return static_cast<std::uint32_t>((std::max)(0.f, (std::min)(255.f, v)));
                };
                pixels_[static_cast<size_t>(row) * n + col] =
                    (clamp8(r * shade) << 16) | (clamp8(g * shade) << 8) | clamp8(b * shade);
            }
    }

    // 벽은 층으로 쌓여 있고 통로는 아래층만 비어 있어서, 위에서 보면 위층이 통로를 가린다.
    // 타일 칸마다 남아 있는 층을 하나의 사각형으로 합치고, 그중 플레이어를 막는 층이 있는지 기록한다.
    void BuildWalls()
    {
        walls_.clear();
        const mapdata::MapData &m = world_.data;
        for (int w = 0; w < static_cast<int>(m.walls.size()); ++w)
            for (int t = 0; t < m.walls[w].count; ++t)
            {
                bool any = false, blocks = false;
                mapdata::Aabb column;
                for (int l = 0; l < m.tiles.layers; ++l)
                {
                    if (m.walls[w].IsOpen(t, l))
                        continue;
                    const mapdata::WallTile tile = m.MakeTile(w, t, l);
                    const mapdata::Aabb box = mapdata::Aabb::FromCenter(tile.center, tile.half);
                    blocks = blocks || BlocksPlayer(box);
                    if (!any)
                        column = box;
                    column.min.y = (std::min)(column.min.y, box.min.y);
                    column.max.y = (std::max)(column.max.y, box.max.y);
                    any = true;
                }
                if (any)
                    walls_.push_back(WallDraw{column, blocks, false});
            }
        for (const auto &f : world_.fenceBoxes)
            walls_.push_back(WallDraw{f, BlocksPlayer(f), true});
    }

    mapdata::World world_;
    std::vector<std::uint32_t> pixels_;
    std::vector<WallDraw> walls_;
};
