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
    add_executable(TestClient2D TestClient2D.cpp GameSession.h ProtocolShim.h MapView.h PacketLog.h PacketTesterWindow.h PlayerAI.h)
    target_link_libraries(TestClient2D PRIVATE ws2_32 gdi32 user32)

    # 실제 서버에 봇 4개로 접속해서 맵 로직을 확인하는 스모크 테스트 (CI 에서 TCPServer.exe 와 함께 실행)
    add_executable(ServerSmokeTest Tests/ServerSmokeTest.cpp)
    target_include_directories(ServerSmokeTest PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(ServerSmokeTest PRIVATE ws2_32)

    # 접속 / 로비 / 방 수명 주기 테스트 (CI 에서 새로 띄운 TCPServer.exe 와 함께 실행)
    add_executable(ServerLifecycleTest Tests/ServerLifecycleTest.cpp)
    target_include_directories(ServerLifecycleTest PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(ServerLifecycleTest PRIVATE ws2_32)

    # 재접속: 게임 중 연결을 잃은 뒤 토큰으로 같은 자리에 돌아오기, 거절되는 경우, 유예 시간, 입력 없음 판정
    add_executable(ServerReconnectTest Tests/ServerReconnectTest.cpp)
    target_include_directories(ServerReconnectTest PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(ServerReconnectTest PRIVATE ws2_32)

    # 정상 종료: 게임 중 서버가 끝나도 연결을 FIN 으로 닫고 결과를 저장하는지 (--check: 다시 띄운 서버에서 확인)
    add_executable(ServerShutdownTest Tests/ServerShutdownTest.cpp)
    target_include_directories(ServerShutdownTest PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(ServerShutdownTest PRIVATE ws2_32)

    # 플레이어 AI 4명이 실제 서버에서 게임을 끝까지 깨는지 (--escort: 리더 1명 + 엄호 3명)
    add_executable(AutoPlayTest Tests/AutoPlayTest.cpp)
    target_include_directories(AutoPlayTest PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(AutoPlayTest PRIVATE ws2_32)

    # 남용 방지: 로그인 시간 제한, 패킷 도배, IP 당 접속 수
    add_executable(ServerAbuseTest Tests/ServerAbuseTest.cpp)
    target_include_directories(ServerAbuseTest PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(ServerAbuseTest PRIVATE ws2_32)

    # DB 통합 테스트: 기록 저장 / 불러오기, 느린 DB 에서도 로그인이 기다리지 않는지
    add_executable(ServerDbTest Tests/ServerDbTest.cpp)
    target_include_directories(ServerDbTest PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(ServerDbTest PRIVATE ws2_32)

    # 동접 부하 테스트: 봇 수백 개로 실제 서버(Release)에 접속해 스냅샷 속도, 간격, 입력 지연을 잰다
    add_executable(LoadTest Tests/LoadTest.cpp)
    target_include_directories(LoadTest PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(LoadTest PRIVATE ws2_32)
else()
    # Linux / macOS: 서버 없이 돌아가는 테스트만 빌드
    find_package(Threads REQUIRED)
    enable_testing()

    add_executable(GameSessionTest Tests/GameSessionTest.cpp)
    target_include_directories(GameSessionTest PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(GameSessionTest PRIVATE Threads::Threads)
    target_compile_options(GameSessionTest PRIVATE -UNDEBUG) # assert 사용
    add_test(NAME GameSessionTest COMMAND GameSessionTest)

    # 서버 DB 스레드 (Server/NEW_IOCP/DB): 비동기 처리, 순서, 재연결, 큐 한도
    add_executable(DBWorkerTest ../NEW_IOCP/DB/Tests/DBWorkerTest.cpp)
    target_link_libraries(DBWorkerTest PRIVATE Threads::Threads)
    target_compile_options(DBWorkerTest PRIVATE -UNDEBUG)
    add_test(NAME DBWorkerTest COMMAND DBWorkerTest)

    # 플레이어 AI 플레이 테스트 (서버가 필요해서 빌드만 확인)
    add_executable(AutoPlayTest Tests/AutoPlayTest.cpp)
    target_include_directories(AutoPlayTest PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(AutoPlayTest PRIVATE Threads::Threads)

    # 부하 테스트 도구 (서버가 필요해서 ctest 에는 넣지 않고 빌드만 확인)
    add_executable(LoadTest Tests/LoadTest.cpp)
    target_include_directories(LoadTest PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(LoadTest PRIVATE Threads::Threads)

    # 패킷 테스터 핵심: 패킷 해석, 16진수, 템플릿, 파일 기록
    add_executable(PacketLogTest Tests/PacketLogTest.cpp)
    target_include_directories(PacketLogTest PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_compile_options(PacketLogTest PRIVATE -UNDEBUG)
    add_test(NAME PacketLogTest COMMAND PacketLogTest)

    add_executable(RecvRingBufferTest ../../Common/Tests/RecvRingBufferTest.cpp)
    target_include_directories(RecvRingBufferTest PRIVATE ../../Common)
    target_compile_options(RecvRingBufferTest PRIVATE -UNDEBUG)
    add_test(NAME RecvRingBufferTest COMMAND RecvRingBufferTest)

    # 공용 맵 라이브러리 (Common/Map): 옛 서버 벽과 같은지, 이동/충돌/중력/용암, 맵 파일 오류
    set(BOBY_MAP_FILE ${CMAKE_CURRENT_SOURCE_DIR}/../../Common/Map/boby_map.json)
    add_executable(MapTests ../../Common/Tests/MapTests.cpp)
    target_include_directories(MapTests PRIVATE ../../Common)
    target_compile_options(MapTests PRIVATE -UNDEBUG)
    add_test(NAME MapTests COMMAND MapTests ${BOBY_MAP_FILE})

    # 2D 화면용 맵: 지형 이미지 좌표와 벽(통로) 분류
    add_executable(MapViewTest Tests/MapViewTest.cpp)
    target_include_directories(MapViewTest PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_compile_options(MapViewTest PRIVATE -UNDEBUG)
    add_test(NAME MapViewTest COMMAND MapViewTest ${BOBY_MAP_FILE})
endif()
