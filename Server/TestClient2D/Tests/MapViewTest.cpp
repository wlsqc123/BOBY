// MapView 테스트: 2D 화면에 그리는 지형 이미지와 벽이 서버와 같은 맵 데이터에서 나오는지 확인
//   g++ -std=c++14 -I.. MapViewTest.cpp -o map_view_test && ./map_view_test ../../../Common/Map/boby_map.json
#include "MapView.h"

#include <cassert>
#include <cmath>
#include <cstdio>
#include <random>

int main(int argc, char **argv)
{
    const std::string path = argc > 1 ? argv[1] : "../../../Common/Map/boby_map.json";
    MapView view;
    std::string err;
    assert(!view.Load({"does/not/exist.json"}, err) && err.find("does/not/exist.json") != std::string::npos);
    if (!view.Load({"does/not/exist.json", path}, err))
    {
        std::printf("load failed: %s\n", err.c_str());
        return 1;
    }
    const int n = view.Size();
    const mapdata::World &w = view.World();
    assert(n == w.data.heightMap.size && view.Pixels().size() == static_cast<size_t>(n) * n);

    // 그리는 칸(열, 행)과 높이 조회가 같은 칸을 가리키는지
    std::mt19937 rng(7);
    for (int i = 0; i < 20000; ++i)
    {
        const int x = rng() % n, z = rng() % n;
        const float cx = x * w.height.Scale().x, cz = z * w.height.Scale().z; // 칸 중심
        const int col = static_cast<int>(std::floor(view.WorldXToColumn(cx)));
        const int row = static_cast<int>(std::floor(view.WorldZToRow(cz)));
        assert(col == x && row == n - 1 - z);
        assert(view.Raw(col, row) == w.height.Pixel(x, z));
        float h;
        assert(view.HeightAt(cx, cz, &h) && h == w.height.HeightAt(cx, cz));
        assert(std::fabs(view.WorldXToColumn(view.ColumnLeftX(static_cast<float>(col))) - col) < 1e-3f);
        assert(std::fabs(view.WorldZToRow(view.RowTopZ(static_cast<float>(row))) - row) < 1e-3f);
    }
    float h;
    assert(!view.HeightAt(-1.f, 10.f, &h));

    // 벽: x=1170 벽의 통로 칸(z = 450, 1450, 4700)은 위층만 남아 "지나갈 수 있음", 다른 칸은 막힘
    auto find = [&](float x, float z) -> const WallDraw * {
        for (const auto &wd : view.Walls())
        {
            const mapdata::Vec3 c = wd.box.Center();
            if (!wd.fence && std::fabs(c.x - x) < 0.01f && std::fabs(c.z - z) < 0.01f)
                return &wd;
        }
        return nullptr;
    };
    for (float door_z : {450.f, 1450.f, 4700.f})
    {
        const WallDraw *wd = find(1170, door_z);
        assert(wd && !wd->blocks);
    }
    for (float wall_z : {200.f, 700.f, 1200.f, 4450.f})
    {
        const WallDraw *wd = find(1170, wall_z);
        assert(wd && wd->blocks);
    }
    // 위에서 본 벽 칸 수 = 벽 줄마다 타일 수 (모든 층이 빈 칸은 없음), 난간 6
    size_t tiles = 0, fences = 0, blocking = 0;
    for (const auto &l : w.data.walls)
        tiles += l.count;
    for (const auto &wd : view.Walls())
    {
        fences += wd.fence ? 1 : 0;
        blocking += wd.blocks ? 1 : 0;
    }
    assert(view.Walls().size() == tiles + w.data.fences.size() && fences == 6);
    std::printf("walls drawn %zu (%zu block players), fences %zu\n", view.Walls().size(), blocking, fences);

    std::printf("MapViewTest: OK (%s)\n", view.Path().c_str());
    return 0;
}
