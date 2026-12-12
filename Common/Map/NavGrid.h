#pragma once

// 몬스터 길찾기: 격자 A*
//
// 맵을 cellSize 크기 칸으로 나누고, 몸(반 크기 half)이 그 칸 중심의 지형 위에 섰을 때
// 벽이나 난간과 겹치면 막힌 칸으로 표시한다. 몸 크기만큼 장애물을 부풀린 것과 같아서
// 경로는 몸의 중심이 지나갈 수 있는 곳만 지난다. 높이도 반영하므로 위층 벽 아래 통로는 열려 있다.
//
// 문처럼 열리고 닫히는 장애물은 격자에 굽지 않고 찾을 때마다 dynamic 으로 넘긴다.
// 격자는 몸 크기마다 한 번 만들고 여러 방(스레드)이 같이 읽는다 (읽기 전용).

#include "Physics.h"
#include "World.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <queue>
#include <utility>
#include <vector>

namespace mapdata
{
class NavGrid
{
public:
    void Build(const World &world, const Vec3 &half, float height_offset, float cell_size = 25.f, float margin = 2.f)
    {
        world_ = &world;
        half_ = Vec3{half.x + margin, half.y, half.z + margin};
        heightOffset_ = height_offset;
        cell_ = cell_size;
        width_ = static_cast<int>(std::ceil(world.height.WorldWidth() / cell_));
        depth_ = static_cast<int>(std::ceil(world.height.WorldDepth() / cell_));
        blocked_.assign(static_cast<size_t>(width_) * depth_, 0);

        // 각 박스가 닿을 수 있는 칸만 확인한다
        std::vector<const Aabb *> statics;
        world.AppendStaticBlockers(statics);
        for (const Aabb *b : statics)
        {
            int x0, z0, x1, z1;
            CellRange(*b, x0, z0, x1, z1);
            for (int z = z0; z <= z1; ++z)
                for (int x = x0; x <= x1; ++x)
                    if (!blocked_[Index(x, z)] && Overlaps(BodyAt(x, z), half_, *b))
                        blocked_[Index(x, z)] = 1;
        }
    }

    // 추가로 막을 칸 (예: 플레이어 AI 는 용암 바닥을 피한다). pred(칸 중심 x, z) 가 true 면 막는다. 막은 칸 수를 돌려준다.
    template <class Pred> int BlockWhere(Pred pred)
    {
        int n = 0;
        for (int z = 0; z < depth_; ++z)
            for (int x = 0; x < width_; ++x)
            {
                const Vec3 c = CellCenter(x, z);
                if (!blocked_[Index(x, z)] && pred(c.x, c.z))
                {
                    blocked_[Index(x, z)] = 1;
                    ++n;
                }
            }
        return n;
    }

    bool Built() const { return world_ != nullptr; }
    int Width() const { return width_; }
    int Depth() const { return depth_; }
    float CellSize() const { return cell_; }

    bool InGrid(int x, int z) const { return x >= 0 && z >= 0 && x < width_ && z < depth_; }
    void CellOf(float wx, float wz, int &x, int &z) const
    {
        x = static_cast<int>(std::floor(wx / cell_));
        z = static_cast<int>(std::floor(wz / cell_));
    }
    Vec3 CellCenter(int x, int z) const
    {
        const float wx = (x + 0.5f) * cell_, wz = (z + 0.5f) * cell_;
        return Vec3{wx, world_->GroundY(wx, wz, heightOffset_), wz};
    }

    bool StaticBlocked(int x, int z) const { return !InGrid(x, z) || blocked_[Index(x, z)] != 0; }

    bool Walkable(int x, int z, const std::vector<const Aabb *> &dynamic) const
    {
        if (StaticBlocked(x, z))
            return false;
        const Vec3 body = BodyAt(x, z);
        for (const Aabb *b : dynamic)
            if (Overlaps(body, half_, *b))
                return false;
        return true;
    }

    // a 에서 b 까지 직선으로 걸어갈 수 있는지 (선분이 지나는 칸이 모두 열려 있는지)
    bool LineClear(const Vec3 &a, const Vec3 &b, const std::vector<const Aabb *> &dynamic) const
    {
        return LineClearIf(a, b, [&](int x, int z) { return Walkable(x, z, dynamic); });
    }

    // from 에서 to 까지 경로를 찾는다. out 은 다음에 갈 지점부터 to 까지 (from 은 빼고, 직선 구간은 줄임).
    // 시작이나 끝 칸이 막혀 있으면 (벽에 붙어 선 경우) 가까운 열린 칸에서 시작/끝낸다.
    // max_expand 개 칸을 넘게 살펴도 못 찾으면 실패.
    bool FindPath(const Vec3 &from, const Vec3 &to, const std::vector<const Aabb *> &dynamic, std::vector<Vec3> &out,
                  int max_expand = 40000) const
    {
        out.clear();
        if (!Built())
            return false;
        int sx, sz, gx, gz;
        CellOf(from.x, from.z, sx, sz);
        CellOf(to.x, to.z, gx, gz);
        if (!NearestWalkable(sx, sz, dynamic, 4) || !NearestWalkable(gx, gz, dynamic, 4))
            return false;

        // 이번 탐색용 격자: 고정 장애물 + 닫힌 문 (문 근처 칸만 다시 확인)
        Scratch &sc = ScratchFor();
        sc.grid = blocked_;
        for (const Aabb *b : dynamic)
        {
            int x0, z0, x1, z1;
            CellRange(*b, x0, z0, x1, z1);
            for (int z = z0; z <= z1; ++z)
                for (int x = x0; x <= x1; ++x)
                    if (!sc.grid[Index(x, z)] && Overlaps(BodyAt(x, z), half_, *b))
                        sc.grid[Index(x, z)] = 1;
        }
        const std::uint8_t *grid = sc.grid.data();
        auto open_cell = [&](int x, int z) { return InGrid(x, z) && grid[Index(x, z)] == 0; };

        // 탐색 버퍼는 세대 번호로 재사용한다 (매번 지우지 않음)
        const size_t n = blocked_.size();
        if (sc.stamp.size() != n)
        {
            sc.stamp.assign(n, 0);
            sc.g.assign(n, 0.f);
            sc.parent.assign(n, -1);
            sc.generation = 0;
        }
        sc.generation += 2; // stamp == generation: 열린 목록, generation + 1: 닫힘
        if (sc.generation >= 0xFFFFFFF0u)
        {
            std::fill(sc.stamp.begin(), sc.stamp.end(), 0u);
            sc.generation = 2;
        }
        const std::uint32_t seen = sc.generation, done = sc.generation + 1;

        const int start = static_cast<int>(Index(sx, sz)), goal = static_cast<int>(Index(gx, gz));
        using Node = std::pair<float, int>; // (f, index)
        std::priority_queue<Node, std::vector<Node>, std::greater<Node>> open;
        sc.g[start] = 0.f;
        sc.parent[start] = -1;
        sc.stamp[start] = seen;
        open.push(Node(Heuristic(sx, sz, gx, gz), start));

        static const int kDx[8] = {1, -1, 0, 0, 1, 1, -1, -1};
        static const int kDz[8] = {0, 0, 1, -1, 1, -1, 1, -1};
        int expanded = 0;
        bool found = false;
        while (!open.empty())
        {
            const int cur = open.top().second;
            open.pop();
            if (sc.stamp[cur] == done)
                continue;
            sc.stamp[cur] = done;
            if (cur == goal)
            {
                found = true;
                break;
            }
            if (++expanded > max_expand)
                break;
            const int cx = cur % width_, cz = cur / width_;
            for (int k = 0; k < 8; ++k)
            {
                const int nx = cx + kDx[k], nz = cz + kDz[k];
                if (!open_cell(nx, nz))
                    continue;
                const bool diagonal = k >= 4;
                // 모서리를 깎아 지나가지 않게: 대각선은 양옆 두 칸이 모두 열려 있어야 함
                if (diagonal && (!open_cell(nx, cz) || !open_cell(cx, nz)))
                    continue;
                const int ni = static_cast<int>(Index(nx, nz));
                if (sc.stamp[ni] == done)
                    continue;
                const float cost = sc.g[cur] + (diagonal ? 1.41421356f : 1.f);
                if (sc.stamp[ni] != seen || cost < sc.g[ni])
                {
                    sc.stamp[ni] = seen;
                    sc.g[ni] = cost;
                    sc.parent[ni] = cur;
                    open.push(Node(cost + Heuristic(nx, nz, gx, gz), ni));
                }
            }
        }
        if (!found)
            return false;

        // 칸 목록 (시작 칸 제외)
        std::vector<Vec3> cells;
        for (int i = goal; i != start; i = sc.parent[i])
            cells.push_back(CellCenter(i % width_, i / width_));
        std::reverse(cells.begin(), cells.end());
        if (!cells.empty())
            cells.back() = Vec3{to.x, cells.back().y, to.z}; // 마지막은 실제 목표 위치
        else
            cells.push_back(to);

        // 직선으로 갈 수 있는 중간 지점은 건너뛴다 (앞으로 가며 직선이 끊기기 직전 지점을 남김)
        Vec3 anchor = from;
        for (size_t i = 0; i < cells.size(); ++i)
        {
            if (i + 1 < cells.size() && LineClearOn(grid, anchor, cells[i + 1]))
                continue;
            out.push_back(cells[i]);
            anchor = cells[i];
        }
        return true;
    }

private:
    template <class IsOpen> bool LineClearIf(const Vec3 &a, const Vec3 &b, IsOpen is_open) const
    {
        const float dx = b.x - a.x, dz = b.z - a.z;
        const float len = std::sqrt(dx * dx + dz * dz);
        const int steps = (std::max)(1, static_cast<int>(std::ceil(len / (cell_ * 0.25f))));
        int last_x = 0, last_z = 0;
        bool first = true;
        for (int i = 0; i <= steps; ++i)
        {
            const float t = static_cast<float>(i) / steps;
            int x, z;
            CellOf(a.x + dx * t, a.z + dz * t, x, z);
            if (!first && x == last_x && z == last_z)
                continue;
            // 대각선으로 칸을 건너면 모서리를 스치는 두 칸도 확인한다
            if (!first && x != last_x && z != last_z && (!is_open(x, last_z) || !is_open(last_x, z)))
                return false;
            if (!is_open(x, z))
                return false;
            last_x = x;
            last_z = z;
            first = false;
        }
        return true;
    }

    bool LineClearOn(const std::uint8_t *grid, const Vec3 &a, const Vec3 &b) const
    {
        return LineClearIf(a, b, [&](int x, int z) { return InGrid(x, z) && grid[Index(x, z)] == 0; });
    }

    struct Scratch
    {
        std::vector<std::uint8_t> grid;
        std::vector<std::uint32_t> stamp;
        std::vector<float> g;
        std::vector<int> parent;
        std::uint32_t generation = 0;
    };
    // 탐색 버퍼는 스레드마다 하나 (격자는 여러 스레드가 같이 읽으므로 버퍼를 격자에 두지 않는다)
    static Scratch &ScratchFor()
    {
        static thread_local Scratch scratch;
        return scratch;
    }

    size_t Index(int x, int z) const { return static_cast<size_t>(x) + static_cast<size_t>(z) * width_; }

    Vec3 BodyAt(int x, int z) const { return CellCenter(x, z); }

    static bool Overlaps(const Vec3 &pos, const Vec3 &half, const Aabb &b)
    {
        return physics::Overlaps(pos, half, b);
    }

    void CellRange(const Aabb &b, int &x0, int &z0, int &x1, int &z1) const
    {
        CellOf(b.min.x - half_.x, b.min.z - half_.z, x0, z0);
        CellOf(b.max.x + half_.x, b.max.z + half_.z, x1, z1);
        x0 = (std::max)(x0, 0);
        z0 = (std::max)(z0, 0);
        x1 = (std::min)(x1, width_ - 1);
        z1 = (std::min)(z1, depth_ - 1);
    }

    static float Heuristic(int x, int z, int gx, int gz)
    {
        const float dx = static_cast<float>(std::abs(x - gx)), dz = static_cast<float>(std::abs(z - gz));
        return (dx + dz) + (1.41421356f - 2.f) * (std::min)(dx, dz); // 8방향 거리
    }

    // (x, z) 가 막혀 있으면 radius 칸 안에서 가장 가까운 열린 칸으로 바꾼다
    bool NearestWalkable(int &x, int &z, const std::vector<const Aabb *> &dynamic, int radius) const
    {
        if (Walkable(x, z, dynamic))
            return true;
        int best_x = 0, best_z = 0, best_d = 1 << 30;
        for (int dz = -radius; dz <= radius; ++dz)
            for (int dx = -radius; dx <= radius; ++dx)
            {
                const int d = dx * dx + dz * dz;
                if (d < best_d && Walkable(x + dx, z + dz, dynamic))
                {
                    best_d = d;
                    best_x = x + dx;
                    best_z = z + dz;
                }
            }
        if (best_d == (1 << 30))
            return false;
        x = best_x;
        z = best_z;
        return true;
    }

    const World *world_ = nullptr;
    Vec3 half_;
    float heightOffset_ = 0.f;
    float cell_ = 25.f;
    int width_ = 0, depth_ = 0;
    std::vector<std::uint8_t> blocked_;
};
} // namespace mapdata
