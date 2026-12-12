#pragma once

// 높이맵 (8비트 raw). 서버의 기존 CHeightMapImage 와 같은 좌표 규칙과 보간을 쓴다.
//  - 파일의 행을 위아래로 뒤집어 저장: 저장[x + z * W] = 파일[x + (W - 1 - z) * W]
//  - 높이 = 보간한 픽셀 값 * scale.y (월드 단위로 돌려준다)
//  - 기존 코드는 마지막 행/열에서 배열 밖을 읽었으므로 이웃 인덱스를 범위 안으로 제한한다.

#include "MapData.h"

#include <cmath>
#include <cstdint>
#include <fstream>
#include <string>
#include <vector>

namespace mapdata
{
class HeightField
{
public:
    bool Load(const std::string &path, int size, const Vec3 &scale, std::string &error)
    {
        std::ifstream f(path, std::ios::binary);
        if (!f)
        {
            error = "cannot open height map " + path;
            return false;
        }
        std::vector<std::uint8_t> file(static_cast<size_t>(size) * size);
        f.read(reinterpret_cast<char *>(file.data()), static_cast<std::streamsize>(file.size()));
        const size_t n = static_cast<size_t>(f.gcount());
        if (n != file.size())
        {
            error = "height map " + path + " is " + std::to_string(n) + " bytes, expected " +
                    std::to_string(file.size());
            return false;
        }
        size_ = size;
        scale_ = scale;
        pixels_.assign(file.size(), 0);
        for (int y = 0; y < size; ++y)
            for (int x = 0; x < size; ++x)
                pixels_[x + (size - 1 - y) * size] = file[x + y * size];
        return true;
    }

    bool Loaded() const { return !pixels_.empty(); }
    int Size() const { return size_; }
    const Vec3 &Scale() const { return scale_; }

    // 저장 배열 기준 (x, z) 픽셀 값. z 가 클수록 월드 +Z.
    int Pixel(int x, int z) const { return pixels_[static_cast<size_t>(x) + static_cast<size_t>(z) * size_]; }

    // 월드 크기 (x, z 방향 길이)
    float WorldWidth() const { return size_ * scale_.x; }
    float WorldDepth() const { return size_ * scale_.z; }

    bool Inside(float world_x, float world_z) const
    {
        const float fx = world_x / scale_.x, fz = world_z / scale_.z;
        return fx >= 0.f && fz >= 0.f && fx < size_ && fz < size_;
    }

    // 월드 (x, z) 의 지형 높이 (월드 단위). 맵 밖이면 0 (기존 서버와 같음).
    float HeightAt(float world_x, float world_z) const
    {
        if (!Loaded())
            return 0.f;
        float fx = world_x / scale_.x;
        float fz = world_z / scale_.z;
        if (fx < 0.f || fz < 0.f || fx >= size_ || fz >= size_)
            return 0.f;

        const int x = static_cast<int>(fx);
        const int z = static_cast<int>(fz);
        const float px = fx - x;
        const float pz = fz - z;
        const int x1 = x + 1 < size_ ? x + 1 : x;
        const int z1 = z + 1 < size_ ? z + 1 : z;

        const float bottom_left = static_cast<float>(Pixel(x, z));
        const float bottom_right = static_cast<float>(Pixel(x1, z));
        const float top_left = static_cast<float>(Pixel(x, z1));
        float top_right = static_cast<float>(Pixel(x1, z1));
        float bl = bottom_left;

        // 기존 서버의 "반대 모서리 근사" (지형 메시의 삼각형 분할과 맞춤)
        if (pz < (1.0f - px))
            top_right = top_left + (bottom_right - bl);
        else
            bl = top_left + (bottom_right - top_right);

        const float top = top_left * (1 - px) + top_right * px;
        const float bottom = bl * (1 - px) + bottom_right * px;
        return (bottom * (1 - pz) + top * pz) * scale_.y;
    }

    // origin 에서 dir 방향으로 쏜 광선이 지형에 처음 닿는 거리. 닿지 않으면 false.
    // 5 단위 간격으로 진행하다가 지형 아래로 들어가면 이분 탐색으로 좁힌다.
    bool Raycast(const Vec3 &origin, const Vec3 &dir, float max_distance, float *hit_distance) const
    {
        if (!Loaded())
            return false;
        const float len = std::sqrt(dir.x * dir.x + dir.y * dir.y + dir.z * dir.z);
        if (len < 1e-6f)
            return false;
        const Vec3 d{dir.x / len, dir.y / len, dir.z / len};
        auto below = [&](float t) {
            const float x = origin.x + d.x * t, y = origin.y + d.y * t, z = origin.z + d.z * t;
            return Inside(x, z) && y < HeightAt(x, z);
        };
        if (below(0.f))
            return false; // 시작점이 이미 지형 아래면 판정하지 않음
        const float step = 5.f;
        float prev = 0.f;
        for (float t = step; t <= max_distance + step; t += step)
        {
            const float cur = (std::min)(t, max_distance);
            if (below(cur))
            {
                float lo = prev, hi = cur;
                for (int i = 0; i < 12; ++i)
                {
                    const float mid = (lo + hi) * 0.5f;
                    if (below(mid))
                        hi = mid;
                    else
                        lo = mid;
                }
                *hit_distance = hi;
                return true;
            }
            prev = cur;
            if (cur >= max_distance)
                break;
        }
        return false;
    }

private:
    int size_ = 0;
    Vec3 scale_{1, 1, 1};
    std::vector<std::uint8_t> pixels_;
};
} // namespace mapdata
