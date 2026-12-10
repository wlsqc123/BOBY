#pragma once


#include <winsock2.h>
#include <stdlib.h>
#include <stdio.h>
#include <conio.h>
#include <directxmath.h>
#include <string>
#include "stdafx.h"
#include "../Common/Protocol.h"       // packet definitions shared with the server
#include "../Common/GameState.h"      // game packets -> full game state (shared with the server and TestClient2D)
#include "../Common/RecvRingBuffer.h" // the server's receive buffer: splits the TCP stream into packets

#define SERVERIP	"127.0.0.1"
#define SERVERPORT	9000

#define WM_SOCKET	WM_USER + 1

using namespace DirectX;
using namespace DirectX::PackedVector;


// Connection to the server. Non-blocking: RecvPacket() takes whatever has arrived and never waits,
// so the frame rate no longer depends on the server's round trip.
//
// In game the server does not answer each input. It sends SC_GAME_START once, then a snapshot on every
// server tick (30 Hz) and events (doors, shots, items, game end) when they happen. GameStateBuilder merges
// them into gameState, which the scenes read like the old full packet.
class ServerMgr
{
private:
	WSADATA		wsa;
	SOCKET		sock = INVALID_SOCKET;
	SOCKADDR_IN serveraddr;
	HWND async_handle;

	RecvRingBuffer<MAX_BUFFER * 4> ring;
	std::string out;           // bytes waiting to be sent (send() may take only part of them)
	cs_lobby_packet lastLobbySent;
	bool lobbySent = false;

	void Queue(const void* data, int len);
	void Flush();
	void Disconnect(const char* why);

public:
	ServerMgr();
	~ServerMgr();

	bool state; // 0: lobby, 1: in game

	KeyInput			key_input;
	cs_ingame_packet	CSpacket_ingame;

	sc_lobby_packet		SCpacket_lobby;
	cs_lobby_packet		CSpacket_lobby;

	gamestate::GameStateBuilder game; // Started(), HasSnapshot(), Ended(), ClearOneShotEvents()
	GameState& gameState;             // the full game state built from the packets

	int myID = 0;

	bool id_init = false;
	bool connectEnable = false;

	void err_display(char* msg);
	void Initialize(HWND& hwnd);
	void ProcessPacket(unsigned char* packet);
	void RecvPacket(); // reads everything that has arrived, never blocks
	void SendPacket(); // lobby: when the lobby packet changed, in game: this frame's input
};
