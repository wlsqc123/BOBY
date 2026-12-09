#pragma once

// 서버와 클라이언트가 함께 쓰는 맵 배치 데이터.
//  - 서버(GameMgr)는 이 배치로 벽/난간 충돌 박스와 용암 영역을 만든다.
//  - 2D 테스트 클라이언트는 같은 배치와 높이맵으로 지형을 그린다.
// 배치를 바꾸려면 이 파일만 고치면 양쪽에 반영된다.

#include <vector>

namespace map_layout
{
// 높이맵: 8비트 raw, 513 x 513. 월드 좌표 = 픽셀 * 스케일
constexpr int kHeightMapSize = 513;
constexpr float kScaleX = 10.0f;
constexpr float kScaleY = 25.0f;
constexpr float kScaleZ = 10.0f;
constexpr const char *kHeightMapFile = "mapImage/map1.raw";

// 축 정렬 박스 (중심, 반 크기)
struct Box
{
    float cx, cy, cz;
    float ex, ey, ez;
    bool fence; // false: 벽, true: 난간 (난간은 총알이 통과함)
};

// 벽과 난간. 서버의 기존 생성 순서와 값을 그대로 유지한다.
inline std::vector<Box> BuildStructures()
{
    std::vector<Box> out;
    auto add = [&out](float cx, float cy, float cz, float ex, float ey, float ez, bool fence) {
        out.push_back(Box{cx, cy, cz, ex, ey, ez, fence});
    };

    // 외벽과 방 사이 벽 (높이 3단)
    {
        constexpr int x_objects = 20;
        constexpr int y_objects = 3;
        constexpr int z_objects = 7;

        constexpr float wall_size = 250;
        float x_pos, y_pos, z_pos;
        float height = 1000;

        for (int x = 0; x < x_objects; x++)
        {
            for (int z = 0; z < z_objects; z++)
            {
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
                        y_pos = height + wall_size * (0.5f + y);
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
                        y_pos = height + wall_size * (0.5f + y);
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
                    {
                        if ((x != 1 && x != 2) || y == 2)
                        {
                            x_pos = x * wall_size + 200;
                            z_pos = 1815;
                            y_pos = height - 50 + wall_size * (0.5f + y);
                            add(x_pos, y_pos, z_pos, wall_size / 2, wall_size / 2, wall_size / 20, false);
                        }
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
            }
        }
    }

    // 중앙방 큰 2층 난간
    add(2140, 1050, 3255, 80, 400, 990, true);   // 2층 위 난간
    add(2410, 1050, 2300, 270, 300, 40, true);   // 계단 난간

    // 중앙방 작은 층 난간
    add(4255.58f, 1050, 2805, 40, 110, 1020, true);

    // 시작방 난간 (입구에서 출구를 바라보고 계단 왼쪽 / 오른쪽)
    add(4276.01f, 1050, 4900.77f, 40, 100, 120, true);
    add(4276.01f, 1050, 4365, 40, 100, 120, true);

    // 중앙방 출구 후 방 계단 난간
    add(3550, 1050, 1564, 40, 100, 200, true);

    return out;
}

// 용암 영역 (들어가면 피해)
inline Box LavaZone()
{
    return Box{665.265f, 1260, 3328.36f, 800, 1.f, 800, false};
}
} // namespace map_layout
