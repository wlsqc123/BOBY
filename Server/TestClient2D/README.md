# BOBY 2D 테스트 클라이언트

3D 클라이언트(`Veles`) 없이 서버(`Server/NEW_IOCP`)의 로비·게임 로직을 확인하기 위한 도구입니다.
게임 화면을 위에서 내려다본 2D로 보여 주고, 서버가 보내는 스냅샷을 그대로 그립니다.

- 패킷 정의는 서버·Veles와 같은 `Common/Protocol.h`를 include 합니다 (`ProtocolShim.h`). 복사본이 없어서 서버와 어긋나지 않습니다.
- 수신은 서버와 같은 `Common/RecvRingBuffer.h`로 패킷 경계를 나눕니다 (TCP 단편화 대응).
- 서버는 **4명이 모두 Ready 해야** 게임을 시작하므로, 봇 연결(기본 3개)을 함께 띄웁니다.

## 파일

| 파일 | 내용 |
|---|---|
| `TestClient2D.cpp` | Win32 GDI 창, 입력, 그리기 (Windows 전용) |
| `GameSession.h` | 서버 연결 1개: 논블로킹 소켓, 패킷 처리, 상태 (Windows / Linux 공용) |
| `ProtocolShim.h` | `Common/Protocol.h`를 include 하기 위한 `Vector3` 정의 (float 3개) |
| `MapView.h` | 서버와 같은 맵 파일(`Common/Map/boby_map.json`)을 같은 로더로 읽어 지형 이미지와 위에서 본 벽을 만들고, 벽이 플레이어를 막는지 판정 (Windows / Linux 공용) |
| `Tests/GameSessionTest.cpp` | mock 서버로 로비 → 게임 → 엔딩 흐름을 검증하는 테스트 (Linux) |

## 빌드 (Windows)

**Visual Studio**: `파일 > 열기 > 폴더`로 이 폴더(`Server/TestClient2D`)를 열면 `CMakeLists.txt`를 인식합니다. 대상 `TestClient2D.exe`를 빌드하세요.

**개발자 명령 프롬프트**:

```bat
cd Server\TestClient2D
cl /nologo /std:c++17 /EHsc /utf-8 /W3 TestClient2D.cpp ws2_32.lib gdi32.lib user32.lib
```

## 실행

1. 서버(`TCPServer`)를 **새로 실행**합니다. (아래 "서버 쪽 제약" 참고)
2. 테스트 클라이언트를 실행합니다.

```bat
TestClient2D.exe                                   :: 127.0.0.1:9000, 봇 3개
TestClient2D.exe --ip 192.168.0.10 --name me --bots 3 --weapon shotgun
```

| 옵션 | 기본값 | 설명 |
|---|---|---|
| `--ip` | `127.0.0.1` | 서버 주소 |
| `--port` | `9000` | 서버 포트 (`SERVERPORT`) |
| `--name` | `tester` | 내 닉네임 (최대 15자) |
| `--bots` | `3` | 함께 접속할 봇 수 (0~3). 실제 3D 클라이언트와 섞어 테스트하려면 줄이세요 |
| `--weapon` | `rifle` | `rifle` / `sniper` / `shotgun` |
| `--map` | 자동 | 맵 파일(`boby_map.json`) 경로. 생략하면 서버와 같은 규칙으로 찾음 (exe 옆 `Map/`, 배포 묶음의 `../Map/`, 상위 폴더의 `Common/Map/`) |

콘솔 창에 접속, 로비, 게임 시작, 에러 같은 이벤트 로그가 출력됩니다.

## 조작

| 화면 | 키 | 동작 |
|---|---|---|
| 로비 | `Space` | Ready 켜기/끄기 (봇은 접속하자마자 Ready) |
| 로비 | `1` `2` `3` | 무기 Rifle / Sniper / Shotgun |
| 게임 | `W` `A` `S` `D` | 이동. 화면 위 = 월드 +Z, 오른쪽 = +X |
| 게임 | 마우스 / 왼쪽 버튼 | 조준 / 사격 (무기의 `attackSpeed` 간격으로 연사) |
| 게임 | `R` `E` `Q` | 재장전 / 상호작용 / 아이템 사용 |
| 게임 | `B` `N` `M` | 서버 치트 키: 4구역 이동 / 3구역 이동 / 공격력 500. **서버를 `TCPServer.exe --cheats` 로 실행했을 때만** 동작 |
| 게임 | 휠, `Home` | 확대·축소, 배율 초기화 |
| 공통 | `C`, `Esc` | 재접속 (끊겼거나 게임이 끝난 뒤), 종료 |

조준은 마우스 방향으로 `cameraLook`을 보냅니다. 서버는 `CurPos + (0,20,0)`에서 이 방향으로 레이를 쏘므로,
커서 가까이(28px)에 몬스터가 있으면 그 몬스터의 3D 위치를 조준하도록 보정합니다(흰 테두리 표시).

## 화면

- 배경: 서버와 같은 높이맵. 낮은 곳은 어두운 청회색, 높은 곳은 밝은 황토색이고, 높이 차가 큰 곳(절벽, 방 경계)은 어둡게 강조
- 벽: 맵 파일(`Common/Map/boby_map.json`)의 벽 줄과 통로 그대로
  - 회색 채움: 플레이어를 막는 벽
  - 흐린 윤곽: 위층에만 있는 벽. 아래가 통로라서 지나갈 수 있음 (서버 벽은 3층이고 통로는 맨 아래층에만 뚫려 있음)
  - 하늘색 윤곽: 난간 (총알은 통과)
- 주황 빗금: 용암 영역
- HUD에 커서 위치의 월드 좌표와 지형 높이를 표시. 높이맵을 못 찾으면 빨간 안내가 뜸

- 파랑/노랑/분홍/하늘색 원: 플레이어 P0~P3 (내 캐릭터는 흰 테두리), 선은 조준 방향, X는 서버가 판정한 명중 지점
- 주황 사각형: 마그마(0~8), 보라: 골렘(9), 초록: 오거(10~17), 빨간 테두리는 공격 중, 회색 원은 사망
- 노랑: 상자(0~5), 갈색: 문(6~11), 하늘색: 레버(12)
- 주황 점: 원거리 공격, 갈색 원: 골렘 돌 공격
- 왼쪽 위 HUD: 상태, HP, 탄약, 구역, 초당 스냅샷 수, 송수신량, 봇 상태, 최근 이벤트

## 동작 방식 (서버 흐름)

```
접속 → cs_lobby_packet(로그인)     → 서버: 로비 등록, sc_lobby_packet 브로드캐스트
     → cs_lobby_packet(isReady)    → 서버: sc_lobby_packet 응답
       4명 모두 Ready              → SC_LOBBY_TO_GAME_PACKET, SC_SET_ID_PACKET(내 인덱스)
게임 → cs_ingame_packet 1개 (30Hz) → sc_ingame_packet 스냅샷 1개
종료 →                              SC_GAME_TO_ENDING_PACKET (playTime)
```

서버는 **입력을 받을 때마다 스냅샷을 1개 보냅니다**. 그래서 HUD의 "Snapshots/s"는 입력 전송 주기(약 30)와 같아야 정상입니다.

## 서버 쪽 제약 (테스트하며 알아 둘 점)

- **서버를 켠 뒤 처음 접속한 4명만 정상 동작합니다.** `LobbyMgr`가 로비 목록 `arr_lobby[r_id].pl`을 전역 플레이어 id(`p_id`)로 인덱싱하고, 로비를 비우지 않습니다. 다시 테스트하려면 서버를 재시작하세요.
- 로비 패킷의 `isReady`는 슬롯 0만 채워집니다 (`get_packet`의 `packet.infos->isReady`). 빈 슬롯의 이름은 초기화되지 않아 `(?)`로 보일 수 있습니다.
- 게임이 끝난 뒤 다시 하려면 서버를 재시작해야 합니다.

## 테스트 (Linux / macOS)

서버 없이 mock 서버로 흐름을 검증합니다. mock 서버는 패킷을 1~9바이트 조각으로 쪼개 보냅니다.

```sh
cmake -S Server/TestClient2D -B build && cmake --build build && (cd build && ctest --output-on-failure)
```

- `MapTests`: 공용 맵 라이브러리 (`Common/README.md` 참고)
- `MapViewTest`: 그리는 지형 칸과 높이 조회가 같은 칸인지, 통로(x=1170 벽의 z=450/1450/4700)가 "지나갈 수 있음"으로 나오는지
- `ServerSmokeTest` (Windows CI): 실제 서버에 봇 4개로 접속해 시작 위치, 오브젝트 배치, 닫힌 문에 막힘, 문 열고 통과, 벽 따라 미끄러짐, 지형 높이를 확인
- `GameSessionTest`: 4명 접속 → 로비 → Ready → 인덱스 배정 → 이동(W 20번 = z+100) → 사격 → 엔딩, 비정상 크기 헤더 시 연결 종료, 알 수 없는 타입 무시
- `RecvRingBufferTest`: 공용 링 버퍼 단위 테스트 (`Common/Tests`)
