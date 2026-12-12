#pragma once

// 서버와 같은 맵 파일 (Common/Map/boby_map.json) 을 한 번 로드해서 돌려준다.
// 벽 배치(Shader.cpp), 지형 높이맵 / 용암 / 구역(SceneGame.cpp) 이 이 데이터를 쓴다.
// 찾는 순서: 실행 파일 옆 Map/, 그 위 폴더들의 Common/Map/, 현재 작업 폴더 기준 같은 경로.

#include "../Common/Map/World.h"

#include <string>

inline const mapdata::World &GetSharedMap()
{
    static const mapdata::World *world = []() {
        auto *w = new mapdata::World;
        char buf[MAX_PATH] = {};
        const DWORD n = GetModuleFileNameA(nullptr, buf, MAX_PATH);
        std::string exe_dir(buf, n);
        const size_t slash = exe_dir.find_last_of("\\/");
        exe_dir = slash == std::string::npos ? std::string(".") : exe_dir.substr(0, slash);

        std::string error;
        if (!w->LoadFirst(mapdata::World::CandidatePaths(exe_dir), error))
        {
            MessageBoxA(nullptr, error.c_str(), "BOBY - map load failed", MB_ICONERROR);
            exit(1);
        }
        return w;
    }();
    return *world;
}
