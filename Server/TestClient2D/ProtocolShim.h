#pragma once

// 서버의 Protocol.h 를 그대로 include 하기 위한 준비.
//
// Protocol.h 는 Vector3 (서버의 MathUtil, DirectX::XMFLOAT3 상속) 와 WORD 를 사용한다.
// 테스트 클라이언트는 패킷 데이터만 필요하므로 같은 메모리 배치(float 3개)를 가진
// 단순 구조체로 대신한다. 이렇게 하면 패킷 정의를 복사하지 않고 서버와 공유할 수 있다.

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
#else
#include <cstdint>
typedef std::uint16_t WORD;
#endif

struct Vector3
{
    float x;
    float y;
    float z;
};
static_assert(sizeof(Vector3) == 12, "Vector3 must match DirectX::XMFLOAT3 layout");

#include "../NEW_IOCP/Protocol.h"

// 서버가 보내는 패킷 중 가장 큰 것 (수신 버퍼 크기와 패킷 검증에 사용)
constexpr int MAX_SC_PACKET_SIZE = static_cast<int>(
    sizeof(sc_ingame_packet) > sizeof(sc_lobby_packet) ? sizeof(sc_ingame_packet) : sizeof(sc_lobby_packet));
static_assert(MAX_SC_PACKET_SIZE <= MAX_BUFFER, "server send buffer (MAX_BUFFER) must hold the largest packet");
