// HeightMap 테스트: 서버와 같은 좌표 규칙으로 높이를 읽고, 그리는 위치와 높이 조회가 같은 칸을 가리키는지 확인
//   g++ -std=c++17 -I.. HeightMapTest.cpp -o heightmap_test && ./heightmap_test ../../NEW_IOCP/mapImage/map1.raw
#include "HeightMap.h"

#include <cassert>
#include <cmath>
#include <cstdio>
#include <random>

int main(int argc, char **argv)
{
    const char *path = argc > 1 ? argv[1] : "../../NEW_IOCP/mapImage/map1.raw";
    HeightMap map;
    assert(!map.Load("does/not/exist.raw"));
    assert(map.Load(path));
    const int W = HeightMap::kSize;

    // 서버(CHeightMapImage)와 똑같이 파일을 뒤집어 저장한 배열
    std::vector<int> server(static_cast<size_t>(W) * W);
    for (int y = 0; y < W; y++)
        for (int x = 0; x < W; x++)
            server[x + ((W - 1 - y) * W)] = map.Raw(x, y);

    std::mt19937 rng(7);
    for (int i = 0; i < 20000; ++i)
    {
        int x = rng() % W, z = rng() % W;
        float wx = x * map_layout::kScaleX + 3.f, wz = z * map_layout::kScaleZ + 3.f; // 칸 안쪽 아무 점

        // 1) 높이 조회 == 서버 배열 값 * Y 스케일 (서버 GetHeight 의 정수 칸 값)
        float h = -1;
        assert(map.HeightAt(wx, wz, &h));
        assert(h == server[x + z * W] * map_layout::kScaleY);

        // 2) 같은 월드 점에 그려지는 픽셀이 같은 칸의 값인지 (칸 중심 x*10 근처)
        float cx = x * map_layout::kScaleX, cz = z * map_layout::kScaleZ;
        int col = static_cast<int>(std::floor(HeightMap::WorldXToColumn(cx)));
        int row = static_cast<int>(std::floor(HeightMap::WorldZToRow(cz)));
        assert(col == x && row == W - 1 - z);
        assert(map.Raw(col, row) == server[x + z * W]);
        // 모서리 좌표 변환이 서로 역함수인지
        assert(std::fabs(HeightMap::WorldXToColumn(HeightMap::ColumnLeftX(static_cast<float>(col))) - col) < 1e-3f);
        assert(std::fabs(HeightMap::WorldZToRow(HeightMap::RowTopZ(static_cast<float>(row))) - row) < 1e-3f);
    }

    float h;
    assert(!map.HeightAt(-1.f, 10.f, &h));
    assert(!map.HeightAt(10.f, W * map_layout::kScaleZ + 1.f, &h));
    assert(map.Pixels().size() == static_cast<size_t>(W) * W);

    // 플레이어 시작 위치(GameMgr::InitGame: x = 500 + id*150, z = 4680) 의 지형 높이 출력
    for (int id = 0; id < 4; ++id)
    {
        float sx = 500 + id * ((2300.f - 1700.f) / 4), sz = 4680.f;
        assert(map.HeightAt(sx, sz, &h));
        std::printf("spawn P%d (%.0f, %.0f) ground %.0f\n", id, sx, sz, h);
    }
    // 벽 분류: x=1170 세로 벽은 서버가 x 칸 1, 5, 18 (z = 450, 1450, 4700) 의 아래층을 빼서 통로를 만든다.
    auto walls = BuildWallDraws(map);
    auto find = [&](float cx, float cz) -> const WallDraw * {
        for (const auto &w : walls)
            if (w.box.cx == cx && w.box.cz == cz && !w.box.fence)
                return &w;
        return nullptr;
    };
    for (float door_z : {450.f, 1450.f, 4700.f})
    {
        const WallDraw *w = find(1170, door_z);
        assert(w && !w->blocks); // 위층만 있음 -> 지나갈 수 있음
    }
    for (float wall_z : {200.f, 700.f, 1200.f, 4450.f})
    {
        const WallDraw *w = find(1170, wall_z);
        assert(w && w->blocks);
    }
    // 높이맵이 없으면 모든 벽을 막는 벽으로 본다
    HeightMap empty;
    for (const auto &w : BuildWallDraws(empty))
        assert(w.blocks);
    size_t blocking = 0;
    for (const auto &w : walls)
        blocking += w.blocks ? 1 : 0;
    std::printf("walls %zu, blocking %zu\n", walls.size(), blocking);

    std::printf("HeightMapTest: OK (%s)\n", map.Path().c_str());
    return 0;
}
