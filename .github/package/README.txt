BOBY Windows x64 빌드 결과물 (GitHub Actions, Visual Studio 2022)
=================================================================

server\TCPServer.exe        게임 서버 (포트 9000). 정적 CRT 라 VS 없이 실행됨
Map\boby_map.json, map1.raw  서버와 2D 클라이언트가 같이 읽는 맵 (exe 기준 ..\Map\). 폴더 구조를 유지할 것
testclient\TestClient2D.exe 2D 테스트 클라이언트. 정적 CRT 라 VS 없이 실행됨
veles\Veles.exe             3D 클라이언트 (Debug)

빠른 실행 (서버 + 2D 클라이언트)
--------------------------------
1. server\TCPServer.exe 실행
   - 옵션: TCPServer.exe [포트] [--cheats]  (기본 포트 9000, --cheats 는 디버그 치트 키 B/N/M 을 켬)
   - "ODBC connect failed" 가 나와도 정상입니다 (DB 없이도 게임은 진행됨)
   - Windows 방화벽 허용 창이 뜨면 허용
2. testclient\TestClient2D.exe 실행
   - 봇 3개가 같이 접속해서 바로 Ready 합니다
   - 로비에서 Space 로 Ready 하면 4명이 모두 Ready 되어 게임이 시작됩니다
   - 이동 WASD, 조준/사격 마우스, 재장전 R, 확대/축소 휠, 종료 Esc
   - 옵션: TestClient2D.exe --ip 127.0.0.1 --port 9000 --name me --bots 3 --weapon rifle|sniper|shotgun

방과 접속
---------
- 4명씩 방에 배정되고, 여러 방이 동시에 게임할 수 있습니다. 서버를 재시작할 필요가 없습니다.
- 게임 중 나간 플레이어는 그 자리에 죽은 상태로 남고, 마지막 사람이 나가면 방이 비워져 다음 4명이 새 게임을 시작합니다.
- 여러 방을 보려면 TestClient2D.exe 를 여러 번 실행하세요 (각각 봇 3개와 함께 새 방에 들어갑니다).

3D 클라이언트(Veles) 실행
-------------------------
Veles 는 에셋(Models, Image, 셰이더, 약 1GB)과 assimp/fmod DLL 이 필요해서 exe 만 들어 있습니다.
1. 로컬 저장소의 Veles\Output 폴더에 veles\Veles.exe 를 복사
   (Output 에 Image, Models, *.hlsl, assimp-vc142-mtd.dll, fmod64.dll 이 있음)
2. Veles\Output\Veles.exe 실행
   - Veles 는 저장소의 Common\Map\boby_map.json 을 찾아 읽습니다. 로컬 저장소를 이 빌드와 같은 커밋으로 받아 두세요.
- Debug 빌드이고 assimp 디버그 DLL 을 쓰므로 Visual Studio(C++ 데스크톱 개발)가 설치된 PC 에서만 실행됩니다.
- 3D 클라이언트 1개 + 2D 클라이언트 봇으로 4명을 채우려면: TestClient2D.exe --bots 2 (2D 클라이언트 자신 포함 3명)
