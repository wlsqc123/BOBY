#pragma once

// 공용 패킷 정의(Common/Protocol.h)를 include 하기 위한 준비.
//
// Protocol.h 는 Vector3 를 사용한다. 서버와 Veles 는 MathUtil 의 Vector3(DirectX::XMFLOAT3 상속)를 쓰지만,
// 테스트 클라이언트는 패킷 데이터만 필요하므로 같은 메모리 배치(float 3개)를 가진 단순 구조체로 대신한다.
// (크기는 Protocol.h 의 static_assert 가 검사한다)

#ifdef _WIN32
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601 // Windows 7+ (GetTickCount64, inet_pton)
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <windows.h>
#endif

struct Vector3
{
    float x;
    float y;
    float z;
};

#include "../../Common/Protocol.h"

// 서버가 보내는 패킷 중 가장 큰 것 (수신 버퍼 크기와 패킷 검증에 사용)
constexpr int MAX_SC_PACKET_SIZE = static_cast<int>(
    sizeof(sc_ingame_packet) > sizeof(sc_lobby_packet) ? sizeof(sc_ingame_packet) : sizeof(sc_lobby_packet));
