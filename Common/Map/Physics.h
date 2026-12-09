#pragma once

// 맵 물리: 벽을 따라 미끄러지는 이동, 시간 기반 중력, 광선-박스 판정
//
// 이동은 x 와 z 를 따로 처리한다. 한 축으로 움직일 때 지나가는 구간과 겹치는 박스가 있으면
// 그 박스 면 바로 앞에서 멈추고, 다른 축 이동은 그대로 진행한다. 그래서 벽에 비스듬히 부딪히면
// 벽을 따라 미끄러진다. 박스는 몸의 높이 범위와 겹치는 것만 막는다 (위층 벽 아래 통로는 지나감).

#include "MapData.h"

#include <cmath>
#include <vector>

namespace mapdata
{
namespace physics
{
constexpr float kSkin = 0.01f; // 면에서 띄우는 거리 (다음 이동에서 겹침으로 잡히지 않게)

inline bool Overlap1(float a_min, float a_max, float b_min, float b_max)
{
    return a_min < b_max && a_max > b_min;
}

// 몸(중심 pos, 반 크기 half)이 박스와 겹치는지
inline bool Overlaps(const Vec3 &pos, const Vec3 &half, const Aabb &b)
{
    return Overlap1(pos.x - half.x, pos.x + half.x, b.min.x, b.max.x) &&
           Overlap1(pos.y - half.y, pos.y + half.y, b.min.y, b.max.y) &&
           Overlap1(pos.z - half.z, pos.z + half.z, b.min.z, b.max.z);
}

// 한 축 이동. axis 0 = x, 2 = z
inline float MoveAxis(Vec3 pos, const Vec3 &half, float delta, int axis, const std::vector<const Aabb *> &blockers)
{
    float *p = axis == 0 ? &pos.x : &pos.z;
    const float h = axis == 0 ? half.x : half.z;
    const float from = *p;
    float to = from + delta;
    if (delta == 0.f)
        return from;

    for (const Aabb *b : blockers)
    {
        // 시작할 때 이미 겹쳐 있는 박스는 무시한다 (끼었을 때 빠져나올 수 있게)
        if (Overlaps(pos, half, *b))
            continue;
        // 다른 두 축에서 겹치지 않으면 이 축 이동과 무관
        if (axis == 0)
        {
            if (!Overlap1(pos.y - half.y, pos.y + half.y, b->min.y, b->max.y) ||
                !Overlap1(pos.z - half.z, pos.z + half.z, b->min.z, b->max.z))
                continue;
        }
        else
        {
            if (!Overlap1(pos.y - half.y, pos.y + half.y, b->min.y, b->max.y) ||
                !Overlap1(pos.x - half.x, pos.x + half.x, b->min.x, b->max.x))
                continue;
        }
        const float b_min = axis == 0 ? b->min.x : b->min.z;
        const float b_max = axis == 0 ? b->max.x : b->max.z;
        // 지나가는 구간 [min(from,to)-h, max(from,to)+h] 가 박스와 겹치면 막힘
        const float sweep_min = (std::min)(from, to) - h, sweep_max = (std::max)(from, to) + h;
        if (!Overlap1(sweep_min, sweep_max, b_min, b_max))
            continue;
        if (delta > 0.f)
            to = (std::min)(to, b_min - h - kSkin);
        else
            to = (std::max)(to, b_max + h + kSkin);
    }
    // 막혀서 뒤로 밀리지는 않게
    if (delta > 0.f)
        to = (std::max)(to, from);
    else
        to = (std::min)(to, from);
    return to;
}

// x/z 로 (dx, dz) 만큼 움직이고 막히면 벽을 따라 미끄러진다. y 는 바꾸지 않는다.
inline Vec3 MoveAndSlide(Vec3 pos, const Vec3 &half, float dx, float dz, const std::vector<const Aabb *> &blockers)
{
    pos.x = MoveAxis(pos, half, dx, 0, blockers);
    pos.z = MoveAxis(pos, half, dz, 2, blockers);
    return pos;
}

// 시간 기반 중력. ground_y 는 몸 중심이 있어야 할 높이 (지형 + 오프셋).
// 바닥보다 높으면 가속하며 떨어지고, 바닥보다 낮으면 (오르막, 계단) 바로 올라선다.
inline void ApplyGravity(float &y, float &fall_speed, float ground_y, float dt, float gravity, float max_fall_speed)
{
    if (y > ground_y)
    {
        fall_speed = (std::min)(fall_speed + gravity * dt, max_fall_speed);
        y -= fall_speed * dt;
        if (y <= ground_y)
        {
            y = ground_y;
            fall_speed = 0.f;
        }
    }
    else
    {
        y = ground_y;
        fall_speed = 0.f;
    }
}

// 광선과 박스 (slab 방식). 닿으면 거리(>= 0)를 돌려준다. dir 은 길이 1 이 아니어도 된다 (거리는 dir 배수).
inline bool RayAabb(const Vec3 &origin, const Vec3 &dir, const Aabb &b, float *t_hit)
{
    float t_min = 0.f, t_max = 1e30f;
    const float o[3] = {origin.x, origin.y, origin.z};
    const float d[3] = {dir.x, dir.y, dir.z};
    const float lo[3] = {b.min.x, b.min.y, b.min.z};
    const float hi[3] = {b.max.x, b.max.y, b.max.z};
    for (int i = 0; i < 3; ++i)
    {
        if (std::fabs(d[i]) < 1e-9f)
        {
            if (o[i] < lo[i] || o[i] > hi[i])
                return false;
            continue;
        }
        float t1 = (lo[i] - o[i]) / d[i], t2 = (hi[i] - o[i]) / d[i];
        if (t1 > t2)
            std::swap(t1, t2);
        t_min = (std::max)(t_min, t1);
        t_max = (std::min)(t_max, t2);
        if (t_min > t_max)
            return false;
    }
    *t_hit = t_min;
    return true;
}
} // namespace physics
} // namespace mapdata
