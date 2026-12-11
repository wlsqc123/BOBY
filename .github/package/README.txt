BOBY Windows x64 빌드 결과물 (GitHub Actions, Visual Studio 2022)
=================================================================

server\TCPServer.exe        게임 서버 (포트 9000, Release 빌드). 정적 CRT 라 VS 없이 실행됨
server-debug\TCPServer.exe  같은 서버의 Debug 빌드 (CI 기능 테스트용, 느림)
Map\boby_map.json, map1.raw  서버와 2D 클라이언트가 같이 읽는 맵 (exe 기준 ..\Map\). 폴더 구조를 유지할 것
testclient\TestClient2D.exe 2D 테스트 클라이언트. 정적 CRT 라 VS 없이 실행됨
veles\Veles.exe             3D 클라이언트 (Debug)

빠른 실행 (서버 + 2D 클라이언트)
--------------------------------
1. server\TCPServer.exe 실행
   - 옵션: TCPServer.exe [포트] [--cheats] [--stats 파일.csv] [--stats-interval 초] [--quiet]
     기본 포트 9000. --cheats 는 디버그 치트 키 B/N/M 을 켬.
     5초마다 "[stats]" 줄로 접속자, 방, 틱 시간(평균 / p99 / 최대), 송수신량을 출력합니다.
     --stats 를 주면 1초마다 CSV 로 기록합니다. --quiet 는 접속 종료 로그를 끕니다 (부하 테스트용).
   - DB: --db memory (기본, 서버를 끄면 사라짐) 또는 --db "odbc:<연결 문자열>" (SQL Server / MySQL, 테이블은 자동 생성)
     예) --db "odbc:Driver={ODBC Driver 17 for SQL Server};Server=(localdb)\MSSQLLocalDB;Trusted_Connection=yes;"
     DB 는 전용 스레드가 처리하므로 느려도 게임이 멈추지 않습니다 (--db-latency-ms 300 으로 확인 가능).
     로비에 플레이어별 기록(게임 수, 클리어 수, 최고 기록)이 표시됩니다.
   - 운영: --log server.log (로그 파일, 비동기 기록), 크래시 시 server 폴더에 crash_<시각>.dmp (Visual Studio 로 열기)
     남용 방지: --max-packets-per-sec 240 (도배), --login-timeout 10 (로그인 안 하는 연결), --max-conn-per-ip 32
     (괄호는 기본값, 0 이면 끔. 한 PC 에서 봇 수백 개를 붙이는 부하 테스트는 --max-conn-per-ip 0 으로)
   - "ODBC connect failed" 가 나와도 정상입니다 (DB 없이도 게임은 진행됨)
   - Windows 방화벽 허용 창이 뜨면 허용
2. testclient\TestClient2D.exe 실행
   - 봇 3개가 같이 접속해서 바로 Ready 합니다
   - 로비에서 Space 로 Ready 하면 4명이 모두 Ready 되어 게임이 시작됩니다
   - 이동 WASD, 조준/사격 마우스, 재장전 R, 확대/축소 휠, 종료 Esc
   - 옵션: TestClient2D.exe --ip 127.0.0.1 --port 9000 --name me --bots 3 --weapon rifle|sniper|shotgun [--tester]
   - V: 몬스터 감지 범위 표시, F2: 패킷 테스터 창
   - 봇 3개는 AI 가 조종해서 나를 따라다니며 엄호합니다. P 를 누르면 내 캐릭터도 AI 가 조종해 4명이 알아서 클리어합니다 (--autopilot)

패킷 테스터 (TestClient2D 에서 F2, 또는 --tester 로 시작)
------------------------------------------------------
- 주고받은 패킷을 시간순으로 보여 줍니다. 줄을 고르면 아래에 필드와 16진수가 나옵니다.
  스냅샷(초당 30개)은 기본으로 숨깁니다. "Snapshots" 를 켜면 보입니다.
- 보내기: 템플릿을 고르면 16진수가 채워지고, 고쳐서 Send. 목록의 패킷을 더블클릭하면 그 패킷이 채워집니다.
  "Fix size" 를 끄면 크기 필드가 틀린 패킷을 일부러 보낼 수 있습니다 (서버 검증 확인용).
- "Manual" 을 켜면 이 클라이언트의 자동 입력을 멈춰서, 테스터로 보낸 패킷만 서버에 갑니다.
- "Record" (기본 켜짐): testclient 폴더에 packet_log_<시각>.txt 로 계속 기록합니다. "Save" 는 지금 목록을 저장합니다.

동접 부하 / 스트레스 테스트 (testclient\LoadTest.exe)
----------------------------------------------------
1. 서버를 계측과 함께 실행:  server\TCPServer.exe 9000 --stats server.csv --quiet
   (--tick-threads N: 방 갱신을 나눠 맡을 스레드 수. 기본은 CPU 코어 수 - 1)
2. 다른 창에서:
   - 고정 부하:   LoadTest.exe --clients 400 --duration 60
   - 스트레스:    LoadTest.exe --step 200 --max 2000 --step-seconds 15 --server-stats ..\server\server.csv --report stress.md
     봇을 200명씩 늘려 가며 단계마다 15초씩 재고, 기준(가장 느린 클라이언트 스냅샷 25/s, 간격 p99 100ms,
     입력 지연 p99 150ms, 서버 틱 p99 16.7ms)을 처음 넘는 단계에서 멈춥니다 (--keep-going 이면 끝까지).
   - 단계마다 표 한 줄: 클라이언트 수, 스냅샷 속도, 간격, 입력 지연, 서버 틱 시간, 서버 송신량, 봇 루프 시간
     (봇 루프 p99 가 5ms 를 넘으면 봇 쪽 CPU 가 부족한 것이라 그 단계의 값은 실제보다 나쁘게 나옵니다)
   - 서버와 봇을 다른 PC 에서 돌리려면 --ip 서버주소
3. 서버 최대 인원은 2000명 (방 500개) 입니다.

게임 중 패킷 흐름
-----------------
- 게임 시작 때 한 번 SC_GAME_START (내 번호, 몬스터와 오브젝트의 처음 상태)
- 서버가 30Hz 로 방 전체에 SC_SNAPSHOT (플레이어, 바뀐 몬스터만, 날아가는 투사체만. 보통 250~400 바이트)
- 바뀔 때만 SC_OBJECT (문, 상자), SC_SHOT (맞은 곳), SC_ITEM (아이템 획득), 끝날 때 SC_GAME_END
- 클라이언트 입력(CS_INGAME / CS_SHOOT)에는 응답하지 않습니다. 맵의 변하지 않는 정보는 보내지 않습니다.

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
