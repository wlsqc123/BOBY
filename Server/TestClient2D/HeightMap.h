#pragma once

// 서버와 같은 높이맵(map1.raw)을 읽어 2D 지형 이미지로 만든다. (Windows / Linux 공용)
//
// 서버(CHeightMapImage)는 파일의 행을 위아래로 뒤집어 저장한다.
//   서버 배열[x + z * W] = 파일[x + (W - 1 - z) * W]
// 즉 파일의 첫 행이 월드 +Z 끝이고, 위에서 내려다본 화면(위쪽 = +Z)에서는 그대로 위쪽이다.
// 그래서 파일을 위에서 아래로 그대로 그리면 방향이 맞는다.

#include "../../Common/MapLayout.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

class HeightMap
{
public:
    static constexpr int kSize = map_layout::kHeightMapSize;

    bool Load(const std::string &path)
    {
        std::FILE *f = std::fopen(path.c_str(), "rb");
        if (!f)
            return false;
        std::vector<std::uint8_t> data(static_cast<size_t>(kSize) * kSize);
        size_t n = std::fread(data.data(), 1, data.size(), f);
        std::fclose(f);
        if (n != data.size())
            return false;
        file_ = std::move(data);
        path_ = path;
        BuildImage();
        return true;
    }

    bool Loaded() const { return !file_.empty(); }
    const std::string &Path() const { return path_; }

    // 파일 좌표(열, 행)의 원시 값
    int Raw(int col, int row) const { return file_[static_cast<size_t>(row) * kSize + col]; }

    // 서버 GetHeight 와 같은 좌표 규칙으로, 월드 (x, z) 에 가장 가까운 칸의 월드 높이
    bool HeightAt(float world_x, float world_z, float *out) const
    {
        if (!Loaded())
            return false;
        // 서버 GetHeight 처럼 정수로 바꾸기 전에 범위를 검사한다 (-0.5 가 0 칸으로 들어가지 않게)
        const float fx = world_x / map_layout::kScaleX, fz = world_z / map_layout::kScaleZ;
        if (fx < 0.f || fz < 0.f || fx >= kSize || fz >= kSize)
            return false;
        const int x = static_cast<int>(fx), z = static_cast<int>(fz);
        *out = Raw(x, kSize - 1 - z) * map_layout::kScaleY;
        return true;
    }

    // 위에서 아래 순서의 BGRA 픽셀 (Windows DIB 형식, 행 0 = 월드 +Z 끝)
    const std::vector<std::uint32_t> &Pixels() const { return pixels_; }

    // 파일 열 / 행의 왼쪽 위 모서리에 해당하는 월드 좌표 (칸 중심이 정수 * 스케일)
    static float ColumnLeftX(float col) { return (col - 0.5f) * map_layout::kScaleX; }
    static float RowTopZ(float row) { return (kSize - 1 - row + 0.5f) * map_layout::kScaleZ; }
    static float WorldXToColumn(float x) { return x / map_layout::kScaleX + 0.5f; }
    static float WorldZToRow(float z) { return (kSize - 1) + 0.5f - z / map_layout::kScaleZ; }

private:
    void BuildImage()
    {
        int lo = 255, hi = 0;
        for (std::uint8_t v : file_)
        {
            lo = (std::min)(lo, static_cast<int>(v));
            hi = (std::max)(hi, static_cast<int>(v));
        }
        const float range = hi > lo ? static_cast<float>(hi - lo) : 1.f;

        pixels_.assign(file_.size(), 0);
        for (int row = 0; row < kSize; ++row)
        {
            for (int col = 0; col < kSize; ++col)
            {
                const int h = Raw(col, row);
                const float t = (h - lo) / range; // 0: 가장 낮음, 1: 가장 높음

                // 낮은 곳은 어두운 청회색, 높은 곳은 밝은 황토색
                float r = 34 + t * 150, g = 40 + t * 130, b = 52 + t * 80;

                // 경사 음영: 북서쪽에서 빛이 온다고 보고 밝기를 조절 (행이 위로 갈수록 +Z)
                const int l = Raw((std::max)(col - 1, 0), row), rr = Raw((std::min)(col + 1, kSize - 1), row);
                const int up = Raw(col, (std::max)(row - 1, 0)), dn = Raw(col, (std::min)(row + 1, kSize - 1));
                const float dx = static_cast<float>(rr - l), dz = static_cast<float>(up - dn);
                float shade = 1.f + (-dx + dz) * 0.035f;
                shade = (std::max)(0.55f, (std::min)(1.45f, shade));

                // 높이 차가 큰 곳(절벽, 방 경계)은 어둡게 강조
                if (std::fabs(dx) + std::fabs(dz) > 12.f)
                    shade *= 0.6f;

                auto clamp8 = [](float v) { return static_cast<std::uint32_t>((std::max)(0.f, (std::min)(255.f, v))); };
                pixels_[static_cast<size_t>(row) * kSize + col] =
                    (clamp8(r * shade) << 16) | (clamp8(g * shade) << 8) | clamp8(b * shade); // 0x00RRGGBB = BGRA
            }
        }
    }

    std::vector<std::uint8_t> file_;
    std::vector<std::uint32_t> pixels_;
    std::string path_;
};

// 위에서 본 벽 / 난간 하나
struct WallDraw
{
    map_layout::Box box;
    bool blocks; // false 면 위층에만 있는 벽 (아래가 통로라서 지나갈 수 있음)
};

// 서버는 플레이어를 (지형 높이 + 100) 에 두고 반 크기 30 박스로 벽과 충돌을 검사한다
// (GameMgr::ProcessPacket, CheckPlayerCollision). 벽 양옆 지형에 선 플레이어의 높이 범위와
// 이 박스가 겹치면 막는 벽이다.
inline bool BlocksPlayer(const HeightMap &map, const map_layout::Box &b)
{
    if (!map.Loaded())
        return true; // 높이를 모르면 막는다고 본다
    const float side = 40.f;
    const bool thin_x = b.ex < b.ez; // 얇은 축 양쪽 지형을 확인
    const float xs[3] = {b.cx, thin_x ? b.cx - b.ex - side : b.cx, thin_x ? b.cx + b.ex + side : b.cx};
    const float zs[3] = {b.cz, thin_x ? b.cz : b.cz - b.ez - side, thin_x ? b.cz : b.cz + b.ez + side};
    bool any = false;
    for (int i = 0; i < 3; ++i)
    {
        float ground;
        if (!map.HeightAt(xs[i], zs[i], &ground))
            continue;
        any = true;
        const float lo = ground + 100.f - 30.f, hi = ground + 100.f + 30.f;
        if (b.cy - b.ey < hi && b.cy + b.ey > lo)
            return true;
    }
    return !any;
}

// 벽은 3층으로 쌓여 있고 통로는 맨 아래층에만 뚫려 있어서, 위에서 보면 위층이 통로를 가린다.
// 같은 사각형(x/z)은 하나로 합치고, 플레이어를 실제로 막는 층이 있는지를 따로 기록한다.
inline std::vector<WallDraw> BuildWallDraws(const HeightMap &map)
{
    std::vector<WallDraw> out;
    for (const auto &b : map_layout::BuildStructures())
    {
        const bool blocks = BlocksPlayer(map, b);
        bool merged = false;
        for (auto &w : out)
            if (w.box.cx == b.cx && w.box.cz == b.cz && w.box.ex == b.ex && w.box.ez == b.ez && w.box.fence == b.fence)
            {
                w.blocks = w.blocks || blocks;
                merged = true;
                break;
            }
        if (!merged)
            out.push_back(WallDraw{b, blocks});
    }
    return out;
}
