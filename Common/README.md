# Common: 서버·클라이언트 공용 코드

패킷 형식과 패킷 수신 처리를 한 곳에 둡니다. **복사하지 말고 상대 경로로 include 하세요.**
이 폴더의 파일을 고치면 서버와 모든 클라이언트에 같이 반영됩니다.

| 파일 | 내용 |
|---|---|
| `Protocol.h` | 패킷 구조체, 패킷 타입 번호, enum, 상수 |
| `RecvRingBuffer.h` | TCP 수신용 링 버퍼. `int size` 헤더로 패킷 경계를 나눔 (Windows API 의존 없음) |
| `MapLayout.h` | 맵 배치: 높이맵 크기·스케일, 벽/난간 충돌 박스, 용암 영역. 서버는 충돌에, 2D 클라이언트는 그리기에 사용 |
| `Tests/RecvRingBufferTest.cpp` | 링 버퍼 단위·퍼즈 테스트 |

## 사용하는 곳

| 프로젝트 | include 위치 | `Vector3` 제공 |
|---|---|---|
| 서버 `Server/NEW_IOCP` | `stdafx.h` → `../../Common/Protocol.h`, `../../Common/RecvRingBuffer.h` | `MathUtil/Vector3.h` |
| 3D 클라이언트 `Veles` | `ServerMgr.h` → `../Common/Protocol.h` | `Vector3.h` |
| 3D 클라이언트 사본 `Veles/source` | `ServerMgr.h` → `../../Common/Protocol.h` | `Vector3.h` |
| 2D 테스트 클라이언트 `Server/TestClient2D` | `ProtocolShim.h`, `GameSession.h` | `ProtocolShim.h` (float 3개 구조체) |

## 규칙

- `Protocol.h`를 include 하기 전에 `Vector3`를 선언해야 합니다. 크기는 반드시 12바이트(float 3개)여야 하고, `static_assert`로 검사합니다.
- 모든 패킷은 `int size`, `int type`으로 시작합니다. 수신 측은 `size`로 패킷 경계를 나눕니다.
- 모든 패킷은 `MAX_BUFFER`(4096) 이하여야 합니다. 서버의 송수신 버퍼 크기이며, 역시 `static_assert`로 검사합니다.
- 구조체의 필드 이름을 바꾸면 서버, Veles, TestClient2D를 **함께** 고쳐야 합니다. 예전에 서버 쪽 이름만 바꿔서 Veles가 컴파일되지 않던 적이 있습니다.

## 테스트 (Linux / macOS)

```sh
g++ -std=c++17 -fsanitize=address,undefined -ICommon Common/Tests/RecvRingBufferTest.cpp -o ring_test && ./ring_test
```

`Server/TestClient2D`의 CMake(`ctest`)에도 포함돼 있습니다.
