# BOBY — Windows IOCP 게임 서버

4인 협동 던전 슈팅 게임의 C++ 서버와 클라이언트입니다. 졸업 작품으로 만든 프로젝트를 다시 열어,
서버를 **측정하고, 병목을 찾고, 고치고, 다시 측정하는** 방식으로 다듬었습니다.

[![Build](https://github.com/wlsqc123/BOBY/actions/workflows/build.yml/badge.svg)](https://github.com/wlsqc123/BOBY/actions/workflows/build.yml)

- **서버** `Server/NEW_IOCP` — C++14, Windows IOCP, 방 단위 멀티스레드 틱, 비동기 DB(ODBC), 비동기 로그, 크래시 덤프
- **3D 클라이언트** `Veles` — DirectX 12
- **2D 테스트 클라이언트와 도구** `Server/TestClient2D` — 위에서 내려다보는 클라이언트, 패킷 테스터, 부하 / 스트레스 테스트
- **공용 코드** `Common` — 패킷 정의, 수신 링 버퍼, 게임 상태 조립, 맵(JSON) / 물리 / 길찾기

> 작업 과정과 판단 근거는 **[docs/PORTFOLIO.md](docs/PORTFOLIO.md)** 에 문제 → 측정 → 해결 → 결과 순서로 정리했습니다.

## 숫자로 보기

모두 GitHub Actions(Windows, 4코어)에서 실제 서버(Release)와 봇으로 잰 값입니다. 서버와 봇이 같은 머신을 나눠 씁니다.

| 항목 | 전 | 후 |
|---|---|---|
| 게임 중 서버 → 클라이언트 패킷 | 입력마다 2,840 B (보낸 사람에게만) | 30Hz 스냅샷 **244 B** (방 전체), 클라이언트당 약 10 KB/s |
| 한 서버가 기준(틱 16.7ms) 안에서 버틴 인원 | 1,000~1,400명 (틱 스레드 1개) | **2,000명 이상** (틱 스레드 3개, 2,000명에서 틱 평균 9ms) |
| 같은 인원(1,000명)의 서버 틱 평균 | 9.8 ms | **4.4 ms** |
| 틱을 구간별로 재서 찾은 병목 (틱의 73% 가 WSASend) → 송신 스레드 분리. 같은 실행 비교 | 3,000명, 3,000명에서 틱 9.0 ms | **3,600명, 3,000명에서 틱 1.2 ms** |
| 송신 줄이기 (플레이어별 묶기, 바로 끝난 송신의 IOCP 통지 생략, 버퍼 풀). 같은 실행 비교 | 3,400명, 3,000명에서 IOCP 통지 19.4만/s | **4,000명, 6.0만/s** |
| 입력 지연 (입력 → 반영된 스냅샷, 400명) | p50 46 ms / p99 63 ms | **p50 24 ms / p99 43 ms** |
| 느린 DB(쿼리 300ms)에서 로그인 | 워커 스레드가 DB 응답을 기다림 | **로비 입장 4 ms**, 기록은 DB 스레드가 1.2초 뒤에 채움 |
| 워커 / 틱 스레드 데이터 경합 (ThreadSanitizer) | 13~14건 | **0건** |
| 장기 실행: 1,000명 10분, 게임 → 나가기 → 재접속 반복 | — | **재접속 14,110번, 끊김 0, 메모리 +0.3 MB, 핸들 증가 0** |
| 게임 중 연결이 끊기면 | 캐릭터가 바로 죽고 로비부터 | **30초 동안 자리를 지키고 토큰으로 같은 자리 복귀** (부하 속 4,220번 복귀, 거절 0) |
| 서버를 내리면 (Ctrl+C) | 진행 중인 게임 결과가 사라짐 | **연결을 FIN 으로 닫고 게임 결과를 저장한 뒤 종료** (CI: SQL Server 로 다시 띄워 확인) |
| 플레이어 AI 4명으로 게임 클리어 | — | **99초, 사망 0** (리더 1 + 엄호 AI 3: 144초) |

## 구조

```mermaid
flowchart LR
    subgraph Clients
        V[Veles 3D]
        T[TestClient2D]
        B[LoadTest 봇]
    end
    subgraph Server[TCPServer]
        W[IOCP 워커 스레드<br/>수신 · 로비 · 접속 정리]
        R1[틱 스레드 0<br/>방 0, 3, 6 ...]
        R2[틱 스레드 1<br/>방 1, 4, 7 ...]
        R3[틱 스레드 2<br/>방 2, 5, 8 ...]
        D[DB 스레드]
        L[로그 스레드]
    end
    DB[(SQL Server / MySQL<br/>또는 메모리)]
    Clients -- 입력 패킷 --> W
    W -- ProcessPacket<br/>방 락 --> R1 & R2 & R3
    R1 & R2 & R3 -- 30Hz 스냅샷 · 이벤트 --> Clients
    W -- 작업 큐 --> D
    D -- PostQueuedCompletionStatus --> W
    D <--> DB
    W & R1 & R2 & R3 -. 로그 줄 .-> L
```

| 스레드 | 하는 일 | 동기화 |
|---|---|---|
| IOCP 워커 | 수신, 패킷 조립(링 버퍼), 로비 / 방 배정, 접속 정리, DB 결과 반영 | 로비·접속 상태는 이 스레드만 고친다. 다른 스레드는 IOCP 큐로 일을 넘긴다 |
| 틱 스레드 N개 | 맡은 방의 게임 로직(60Hz), 스냅샷·이벤트 생성(30Hz), 송신 | 방마다 락. 방끼리는 공유 상태 없음 (맵·길찾기 격자는 읽기 전용) |
| DB 스레드 | 플레이어 기록 불러오기 / 저장 | 작업 큐. 결과는 IOCP 큐로 워커에게 |
| 로그 스레드 | 콘솔 / 파일 쓰기 | 줄 큐 |

### 게임 중 패킷

| 패킷 | 언제 | 내용 |
|---|---|---|
| `SC_GAME_START` | 게임 시작 때 한 번 | 내 번호, 몬스터·오브젝트의 처음 상태 |
| `SC_SNAPSHOT` | 30Hz, 방 전체 | 플레이어 4명, **바뀐 몬스터만**, **날아가는 투사체만** (가변 길이) |
| `SC_OBJECT` / `SC_SHOT` / `SC_ITEM` / `SC_GAME_END` | 일어날 때만 | 문·상자, 맞은 곳, 얻은 아이템, 게임 종료 |
| `CS_INGAME` / `CS_SHOOT` | 클라이언트 입력 | 응답 없음. 입력 번호(`inputSeq`)를 스냅샷이 돌려줘서 지연을 잰다 |

맵에서 바뀌지 않는 정보(벽, 지형, 오브젝트 위치)는 보내지 않습니다. 서버와 클라이언트가 같은 맵 파일(`Common/Map/boby_map.json`)을 읽습니다.

## 실행

GitHub Actions 의 **CI build (latest)** 릴리스에 빌드된 zip 이 있습니다 (`server/`, `testclient/`, `veles/`, `Map/`).

```bat
:: 서버 (기본 포트 9000)
server\TCPServer.exe
server\TCPServer.exe 9000 --stats server.csv --log server.log

:: 2D 클라이언트: 봇 3개와 함께 접속. Space 로 Ready, WASD 이동, 마우스 사격, F2 패킷 테스터
testclient\TestClient2D.exe
:: P: 내 캐릭터도 AI 가 조종 (4명 자동 클리어). 기본은 봇 3명이 나를 엄호

:: 부하 / 스트레스 테스트
testclient\LoadTest.exe --clients 400 --duration 60
:: 스트레스: 상한 없이 200명씩 늘리며 http://localhost:8080 에 실시간 그래프, 끝나면 stress-report.html
server\TCPServer.exe 9000 --stats server.csv --quiet --max-conn-per-ip 0 --max-users 20000
testclient\LoadTest.exe --step 200 --server-stats ..\server\server.csv
```

주요 서버 옵션: `--workers N` (IOCP 워커, 기본 1), `--reconnect-grace N` (기본 30), `--idle-timeout N`, `--tick-threads N`, `--send-threads N` (기본 2), `--max-users N` (기본 5000), `--db "odbc:<연결 문자열>"`, `--max-packets-per-sec`, `--login-timeout`, `--max-conn-per-ip`.
전체 목록과 3D 클라이언트 실행 방법은 `.github/package/README.txt` (zip 안의 README) 에 있습니다.

### 직접 빌드

| 대상 | 방법 |
|---|---|
| 서버 | `Server/NEW_IOCP/TCPServer.sln` (Visual Studio 2022, x64 Debug / Release) |
| 2D 클라이언트와 도구 | `cmake -S Server/TestClient2D -B build -A x64 && cmake --build build --config Release` |
| Linux 테스트 | `cmake -S Server/TestClient2D -B build && cmake --build build && ctest --test-dir build` |

## 테스트와 CI

푸시할 때마다 `.github/workflows/build.yml` 이 돌립니다.

| 단계 | 확인하는 것 |
|---|---|
| MSVC 빌드 | 서버(Debug / Release), Veles, 2D 클라이언트와 도구. 오류와 경고는 annotation 으로 |
| 스모크 테스트 | 실제 서버 + 봇 4개: 맵 충돌, 문, 시간 기반 이동, 동시 입력, 입력 검증 |
| 수명 주기 테스트 | 로비 이탈, 두 방 동시 진행, 게임 중 이탈, 빠른 접속 / 종료 반복, 빈 방 재사용 |
| 남용 방지 테스트 | 로그인 안 하는 연결, 패킷 도배, IP 당 접속 수 |
| 크래시 덤프 | 일부러 크래시시켜 덤프와 로그가 남는지 (Release / Debug) |
| DB 테스트 | 느린 DB 에서도 로그인이 멈추지 않는지, 실제 SQL Server(LocalDB) 저장 → 서버 재시작 후에도 남는지 |
| 정상 종료 | 게임 중 서버가 종료해도 모든 연결이 FIN, 종료 코드 0, 실제 DB 에 그 게임이 저장되는지 |
| 재접속 | 연결을 잃은 캐릭터가 남는지, 토큰으로 같은 자리·위치로 돌아오는지, 남의 / 모르는 / 시간이 지난 토큰 거절, 입력 없는 연결 정리 |
| 장기 실행 | 1,000명 10분 재접속 반복: 끊김 / 로비에 갇힘 0, 서버 메모리와 핸들이 늘지 않는지 (그래프 HTML 은 아티팩트) |
| AI 플레이 | AI 4명이 게임을 끝까지 클리어, 리더 + 엄호 AI 3명으로도 클리어 |
| 부하 / 스트레스 | 400명 60초, 200명씩 상한 없이 (송신 최적화를 끈 `--legacy-send` 로 같은 테스트를 돌려 비교). 결과 표와 틱 구간별 시간은 실행 요약, 그래프 HTML 은 아티팩트 |
| Linux | 링 버퍼(퍼즈), 맵·물리·길찾기, 게임 상태 조립, 세션, DB 스레드, 패킷 로그 단위 테스트 |

## 폴더

```
Common/             서버와 클라이언트 공용 (패킷, 링 버퍼, 게임 상태, 맵 / 물리 / 길찾기)
Server/NEW_IOCP/    서버 (LobbyManager: IOCP·로비, GameManager: 방, DB/, ServerStats·ServerLog·CrashDump)
Server/TestClient2D 2D 클라이언트, 패킷 테스터, Tests/ (스모크, 수명 주기, 남용, DB, 부하 / 스트레스, 단위)
Veles/              DirectX 12 클라이언트
docs/               포트폴리오, 원래 기획 자료, 리소스 출처
```

3D 리소스의 출처는 [docs/리소스 출처.txt](docs/리소스%20출처.txt) 에 있습니다.
