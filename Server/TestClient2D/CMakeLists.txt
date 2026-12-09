cmake_minimum_required(VERSION 3.15)
project(BobyTestClient2D CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(MSVC)
    # 소스 주석이 UTF-8 이므로 CP949 로 읽지 않도록 지정
    add_compile_options(/utf-8 /W3)
    # C 런타임을 정적으로 링크해서 VC++ 재배포 패키지 없이 exe 하나로 실행되게 한다
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

if(WIN32)
    # 2D 테스트 클라이언트 (콘솔 창에 로그 출력)
    add_executable(TestClient2D TestClient2D.cpp GameSession.h ProtocolShim.h HeightMap.h)
    target_link_libraries(TestClient2D PRIVATE ws2_32 gdi32 user32)
else()
    # Linux / macOS: 서버 없이 돌아가는 테스트만 빌드
    find_package(Threads REQUIRED)
    enable_testing()

    add_executable(GameSessionTest Tests/GameSessionTest.cpp)
    target_include_directories(GameSessionTest PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(GameSessionTest PRIVATE Threads::Threads)
    target_compile_options(GameSessionTest PRIVATE -UNDEBUG) # assert 사용
    add_test(NAME GameSessionTest COMMAND GameSessionTest)

    add_executable(RecvRingBufferTest ../../Common/Tests/RecvRingBufferTest.cpp)
    target_include_directories(RecvRingBufferTest PRIVATE ../../Common)
    target_compile_options(RecvRingBufferTest PRIVATE -UNDEBUG)
    add_test(NAME RecvRingBufferTest COMMAND RecvRingBufferTest)

    # 실제 서버 높이맵(map1.raw)으로 지형 좌표 규칙과 벽 분류를 확인
    add_executable(HeightMapTest Tests/HeightMapTest.cpp)
    target_include_directories(HeightMapTest PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_compile_options(HeightMapTest PRIVATE -UNDEBUG)
    add_test(NAME HeightMapTest COMMAND HeightMapTest ${CMAKE_CURRENT_SOURCE_DIR}/../NEW_IOCP/mapImage/map1.raw)
endif()
