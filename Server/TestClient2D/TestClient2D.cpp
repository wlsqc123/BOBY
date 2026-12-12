// BOBY 서버용 2D 테스트 클라이언트 (Windows, Win32 GDI)
//
// 서버의 게임 로직을 3D 클라이언트 없이 위에서 내려다보는 2D 화면으로 확인하기 위한 도구.
//  - 서버는 4명이 모두 Ready 해야 게임을 시작하므로, 봇 연결(기본 3개)을 함께 띄운다.
//  - 이동은 lookDirection 을 (0,0,1) 로 고정해서 보내므로 W/A/S/D 가 월드 +Z/-X/-Z/+X 방향이 된다.
//  - 조준(cameraLook)은 마우스 방향. 커서 근처 몬스터가 있으면 그 몬스터의 3D 위치를 조준한다.
//
// 사용법: TestClient2D.exe [--ip 127.0.0.1] [--port 9000] [--name tester] [--bots 3] [--weapon rifle|sniper|shotgun]
//                          [--tester]
//  - 봇은 플레이어 AI(PlayerAI.h)가 조종한다: 나를 따라다니며 엄호 (Escort).
//    P (또는 --autopilot): 내 캐릭터도 AI 가 조종 -> 4명 모두 알아서 게임을 진행 (Clear)
//  - F2 (또는 --tester): 패킷 테스터 창. 주고받은 패킷 목록과 내용, 패킷 직접 보내기, 파일 기록 (PacketTesterWindow.h)
//  - 게임 중 연결이 끊기면 1초 뒤 로그인 때 받은 토큰으로 같은 자리에 다시 접속한다. K: 연결을 끊어 보기 (RST)

#include "GameSession.h"
#include "MapView.h"
#include "PacketTesterWindow.h"
#include "PlayerAI.h"
#include "../../Common/GameBalance.h"

#include <windowsx.h>
#include <timeapi.h>
#pragma comment(lib, "winmm.lib")

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdlib>
#include <cwchar>
#include <memory>
#include <string>
#include <vector>

namespace
{
// ---------------------------------------------------------------- 설정

struct Config
{
    std::string ip = "127.0.0.1";
    int port = 9000; // 서버 SERVERPORT
    std::string name = "tester";
    int bots = MAX_NUM_PLAYER - 1;
    WEAPON_TYPE weapon = WeaponRifle;
    std::string map_path; // 맵 파일(boby_map.json) 경로. 비어 있으면 자동으로 찾음
    bool open_tester = false; // 시작할 때 패킷 테스터 창을 연다
    bool autopilot = false;   // 시작할 때부터 내 캐릭터도 AI 가 조종
};

constexpr ULONGLONG kInputIntervalMs = 33; // 내 입력 전송 주기 (~30Hz)
constexpr ULONGLONG kBotIntervalMs = 50;   // 봇 입력 전송 주기 (20Hz, AI 판단 주기)
constexpr float kDefaultZoom = 0.18f;      // 픽셀 / 월드 단위

const COLORREF kPlayerColors[MAX_NUM_PLAYER] = {RGB(80, 160, 255), RGB(255, 210, 60), RGB(255, 100, 180),
                                                RGB(120, 230, 230)};

const wchar_t *WeaponName(WEAPON_TYPE w)
{
    switch (w)
    {
    case WeaponRifle: return L"Rifle";
    case WeaponSniper: return L"Sniper";
    case WeaponShotgun: return L"Shotgun";
    }
    return L"?";
}

const wchar_t *StateName(SessionState s)
{
    switch (s)
    {
    case SessionState::Disconnected: return L"Disconnected";
    case SessionState::WaitingLobby: return L"WaitingLobby";
    case SessionState::Lobby: return L"Lobby";
    case SessionState::InGame: return L"InGame";
    case SessionState::Ending: return L"Ending";
    case SessionState::Reconnecting: return L"Reconnecting";
    }
    return L"?";
}

// ---------------------------------------------------------------- 전역 상태

Config g_cfg;
HWND g_hwnd = nullptr;
std::unique_ptr<GameSession> g_me;
std::vector<std::unique_ptr<GameSession>> g_bots;

int g_mouseX = 0, g_mouseY = 0;
bool g_lmb = false;
bool g_showSight = true; // V: 몬스터 감지 범위 표시
PacketTesterWindow g_tester; // F2: 패킷 테스터

// 플레이어 AI: 봇은 나를 엄호(Escort), P 를 누르면 나도 AI 가 조종하고 봇은 알아서 진행(Clear)
ai::Knowledge g_aiKnowledge;
bool g_aiReady = false;
bool g_autopilot = false;
std::unique_ptr<ai::PlayerAI> g_myBrain;
std::vector<std::unique_ptr<ai::PlayerAI>> g_botBrains;
std::string g_myAiStatus;
std::vector<std::string> g_botAiStatus;
double AiClock() { return GetTickCount64() / 1000.0; }

// 서버가 판정한 명중 지점 (SC_SHOT 은 쏠 때 한 번만 오므로 잠깐 남겨 그린다)
struct HitMarker
{
    float x, z;
    int player;
    ULONGLONG until;
};
std::vector<HitMarker> g_hits;
float g_zoom = kDefaultZoom;

ULONGLONG g_lastInputMs = 0, g_lastBotMs = 0, g_lastShotMs = 0, g_flashUntilMs = 0;
ULONGLONG g_statSecMs = 0;
long long g_statSnapBase = 0;
long long g_statBytesBase = 0;
int g_bytesPerSec = 0;
int g_snapshotsPerSec = 0;

Vector3 g_aimTarget{};
int g_aimNpc = -1; // 조준 보정 중인 NPC (-1: 없음)

HFONT g_font = nullptr, g_bigFont = nullptr;
HPEN g_mePen = nullptr, g_flashPen = nullptr, g_aimPen = nullptr;

// 맵: 서버와 같은 Common/Map/boby_map.json (지형 이미지, 벽, 난간, 용암)
MapView g_map;
std::string g_mapError;
HDC g_mapDC = nullptr;
HBITMAP g_mapBitmap = nullptr;
HGDIOBJ g_mapOldBitmap = nullptr;
HBRUSH g_lavaBrush = nullptr;

// 월드 크기 (맵을 못 읽었으면 기본 맵 크기)
float MapSize()
{
    return g_map.Loaded() ? g_map.WorldWidth() : 5130.f;
}

// ---------------------------------------------------------------- 유틸

std::wstring ToWide(const char *s, int max_len)
{
    int len = 0;
    while (len < max_len && s[len] != '\0')
        ++len;
    if (len == 0)
        return L"";
    for (int i = 0; i < len; ++i)
        if (static_cast<unsigned char>(s[i]) < 0x20)
            return L"(?)"; // 서버가 빈 슬롯을 초기화하지 않아 쓰레기 값이 올 수 있음
    int n = MultiByteToWideChar(CP_ACP, 0, s, len, nullptr, 0);
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_ACP, 0, s, len, &out[0], n);
    return out;
}

void Text(HDC dc, int x, int y, COLORREF color, const wchar_t *fmt, ...)
{
    wchar_t buf[512];
    va_list ap;
    va_start(ap, fmt);
    std::vswprintf(buf, 512, fmt, ap);
    va_end(ap);
    SetTextColor(dc, color);
    TextOutW(dc, x, y, buf, static_cast<int>(std::wcslen(buf)));
}

void Circle(HDC dc, POINT c, int r, COLORREF line, COLORREF fill, bool filled)
{
    SelectObject(dc, GetStockObject(DC_PEN));
    SetDCPenColor(dc, line);
    SelectObject(dc, GetStockObject(filled ? DC_BRUSH : NULL_BRUSH));
    SetDCBrushColor(dc, fill);
    Ellipse(dc, c.x - r, c.y - r, c.x + r + 1, c.y + r + 1);
}

void Box(HDC dc, POINT c, int hw, int hh, COLORREF line, COLORREF fill, bool filled)
{
    SelectObject(dc, GetStockObject(DC_PEN));
    SetDCPenColor(dc, line);
    SelectObject(dc, GetStockObject(filled ? DC_BRUSH : NULL_BRUSH));
    SetDCBrushColor(dc, fill);
    Rectangle(dc, c.x - hw, c.y - hh, c.x + hw + 1, c.y + hh + 1);
}

void Line(HDC dc, POINT a, POINT b, COLORREF color)
{
    SelectObject(dc, GetStockObject(DC_PEN));
    SetDCPenColor(dc, color);
    MoveToEx(dc, a.x, a.y, nullptr);
    LineTo(dc, b.x, b.y);
}

void LineWithPen(HDC dc, POINT a, POINT b, HPEN pen)
{
    SelectObject(dc, pen);
    MoveToEx(dc, a.x, a.y, nullptr);
    LineTo(dc, b.x, b.y);
}

int Px(float world, float zoom, int min_px)
{
    return (std::max)(min_px, static_cast<int>(world * zoom));
}

// 위에서 내려다본 화면: 월드 X -> 화면 오른쪽, 월드 Z -> 화면 위쪽
struct View
{
    float cx, cz, zoom;
    int w, h;

    POINT ToScreen(float x, float z) const
    {
        POINT p;
        p.x = static_cast<LONG>(w / 2 + (x - cx) * zoom);
        p.y = static_cast<LONG>(h / 2 - (z - cz) * zoom);
        return p;
    }
    float ScreenToWorldX(int sx) const { return cx + (sx - w / 2) / zoom; }
    float ScreenToWorldZ(int sy) const { return cz - (sy - h / 2) / zoom; }
};

bool MyPlayer(const player_packet **out)
{
    if (!g_me || !g_me->HasSnapshot())
        return false;
    int idx = g_me->MyIndex();
    if (idx < 0 || idx >= MAX_NUM_PLAYER)
        return false;
    *out = &g_me->Snapshot().players[idx];
    return true;
}

View CurrentView()
{
    RECT rc;
    GetClientRect(g_hwnd, &rc);
    View v{MapSize() / 2, MapSize() / 2, g_zoom, static_cast<int>(rc.right - rc.left),
           static_cast<int>(rc.bottom - rc.top)};
    const player_packet *me;
    if (MyPlayer(&me))
    {
        v.cx = me->position.x;
        v.cz = me->position.z;
    }
    return v;
}

bool NpcAlive(const NPCInfo &n)
{
    return n.healthPoints > 0 && n.state != Dead;
}

// ---------------------------------------------------------------- 지형

std::string ExeDirectory()
{
    char buf[MAX_PATH] = {};
    DWORD n = GetModuleFileNameA(nullptr, buf, MAX_PATH);
    std::string path(buf, n);
    size_t slash = path.find_last_of("\\/");
    return slash == std::string::npos ? std::string(".") : path.substr(0, slash);
}

// --map 옵션이 있으면 그 파일, 없으면 서버와 같은 규칙으로 찾는다
// (exe 옆 Map/, 배포 묶음의 ../Map/, 상위 폴더의 Common/Map/)
std::vector<std::string> MapCandidates()
{
    if (!g_cfg.map_path.empty())
        return std::vector<std::string>{g_cfg.map_path};
    return mapdata::World::CandidatePaths(ExeDirectory());
}

void LoadTerrain()
{
    if (!g_map.Load(MapCandidates(), g_mapError))
    {
        std::printf("[map] %s\n", g_mapError.c_str());
        return;
    }
    std::printf("[map] %s\n", g_map.Path().c_str());

    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = g_map.Size();
    bi.bmiHeader.biHeight = -g_map.Size(); // 위에서 아래 순서
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void *bits = nullptr;
    g_mapBitmap = CreateDIBSection(nullptr, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (g_mapBitmap && bits)
    {
        const auto &px = g_map.Pixels();
        std::memcpy(bits, px.data(), px.size() * sizeof(px[0]));
        g_mapDC = CreateCompatibleDC(nullptr);
        g_mapOldBitmap = SelectObject(g_mapDC, g_mapBitmap);
    }

    size_t blocking = 0;
    for (const auto &w : g_map.Walls())
        blocking += w.blocks ? 1 : 0;
    std::printf("[map] %zu walls/fences drawn, %zu block players\n", g_map.Walls().size(), blocking);
}

void DrawTerrain(HDC dc, const View &v)
{
    if (!g_map.Loaded())
        return;
    if (g_mapDC)
    {
        // 화면에 보이는 영역만 잘라서 늘려 그린다 (높이맵 1칸 = 월드 scale)
        float c0 = g_map.WorldXToColumn(v.ScreenToWorldX(0));
        float c1 = g_map.WorldXToColumn(v.ScreenToWorldX(v.w));
        float r0 = g_map.WorldZToRow(v.ScreenToWorldZ(0));
        float r1 = g_map.WorldZToRow(v.ScreenToWorldZ(v.h));
        int col0 = (std::max)(0, static_cast<int>(std::floor(c0)));
        int col1 = (std::min)(g_map.Size(), static_cast<int>(std::ceil(c1)));
        int row0 = (std::max)(0, static_cast<int>(std::floor(r0)));
        int row1 = (std::min)(g_map.Size(), static_cast<int>(std::ceil(r1)));
        if (col1 > col0 && row1 > row0)
        {
            POINT tl = v.ToScreen(g_map.ColumnLeftX(static_cast<float>(col0)), g_map.RowTopZ(static_cast<float>(row0)));
            POINT br = v.ToScreen(g_map.ColumnLeftX(static_cast<float>(col1)), g_map.RowTopZ(static_cast<float>(row1)));
            SetStretchBltMode(dc, COLORONCOLOR);
            StretchBlt(dc, tl.x, tl.y, br.x - tl.x, br.y - tl.y, g_mapDC, col0, row0, col1 - col0, row1 - row0,
                       SRCCOPY);
        }
    }

    // 용암 (영역 안에서 지형이 용암 표면보다 낮은 곳에 서면 피해)
    for (const auto &lava : g_map.World().data.lava)
    {
        POINT la = v.ToScreen(lava.min.x, lava.max.z), lb = v.ToScreen(lava.max.x, lava.min.z);
        SelectObject(dc, GetStockObject(DC_PEN));
        SetDCPenColor(dc, RGB(255, 120, 30));
        SelectObject(dc, g_lavaBrush);
        SetBkMode(dc, TRANSPARENT);
        Rectangle(dc, la.x, la.y, lb.x, lb.y);
        Text(dc, la.x + 4, la.y + 4, RGB(255, 150, 60), L"lava %.0f/s", lava.damagePerSecond);
    }

    // 막는 벽(회색 채움), 위층에만 있는 벽(흐린 윤곽 = 아래는 통로), 난간(하늘색, 총알은 통과)
    for (const auto &w : g_map.Walls())
    {
        const auto &bx = w.box;
        POINT a = v.ToScreen(bx.min.x, bx.max.z), b = v.ToScreen(bx.max.x, bx.min.z);
        if (b.x - a.x < 2)
            b.x = a.x + 2;
        if (b.y - a.y < 2)
            b.y = a.y + 2;
        COLORREF line = w.fence ? RGB(90, 220, 255) : w.blocks ? RGB(215, 218, 226) : RGB(105, 110, 122);
        SelectObject(dc, GetStockObject(DC_PEN));
        SetDCPenColor(dc, line);
        SelectObject(dc, GetStockObject(!w.fence && w.blocks ? DC_BRUSH : NULL_BRUSH));
        SetDCBrushColor(dc, RGB(170, 174, 184));
        Rectangle(dc, a.x, a.y, b.x, b.y);
    }
}

// ---------------------------------------------------------------- 연결

void ConnectAll()
{
    g_me = std::make_unique<GameSession>("me");
    // 접속 직후 보내는 로그인 패킷부터 기록되도록 Connect 전에 연결한다
    g_me->onPacket = [](bool outgoing, const unsigned char *p, int n) { g_tester.OnPacket(outgoing, p, n); };
    g_bots.clear();
    g_botBrains.clear();
    g_botAiStatus.clear();
    g_myBrain.reset();
    g_lmb = false;

    if (!g_me->Connect(g_cfg.ip.c_str(), g_cfg.port, g_cfg.name.c_str(), g_cfg.weapon))
        return;

    for (int i = 0; i < g_cfg.bots; ++i)
    {
        char name[MAX_NUM_NAME];
        std::snprintf(name, sizeof(name), "bot%d", i + 1);
        auto bot = std::make_unique<GameSession>(name);
        if (bot->Connect(g_cfg.ip.c_str(), g_cfg.port, name, WeaponRifle))
            bot->SetReady(true, WeaponRifle); // 봇은 바로 Ready
        g_bots.push_back(std::move(bot));
    }
}

// ---------------------------------------------------------------- 매 프레임 처리

Vector3 ComputeCameraLook(const player_packet &me, const View &v)
{
    // 서버는 CurPos + (0,20,0) 에서 cameraLook 방향으로 레이를 쏜다 (GameMgr::FindCollideObject)
    Vector3 eye{me.position.x, me.position.y + 20.f, me.position.z};

    g_aimNpc = -1;
    float best = 28.f; // 커서에서 이 픽셀 안에 있는 몬스터를 조준
    const auto &snap = g_me->Snapshot();
    for (int i = 0; i < MAX_NUM_OBJECT; ++i)
    {
        if (!NpcAlive(snap.npcs[i]))
            continue;
        POINT p = v.ToScreen(snap.npcs[i].position.x, snap.npcs[i].position.z);
        float d = std::hypot(static_cast<float>(p.x - g_mouseX), static_cast<float>(p.y - g_mouseY));
        if (d < best)
        {
            best = d;
            g_aimNpc = i;
        }
    }

    if (g_aimNpc >= 0)
        g_aimTarget = snap.npcs[g_aimNpc].position;
    else
        g_aimTarget = Vector3{v.ScreenToWorldX(g_mouseX), eye.y, v.ScreenToWorldZ(g_mouseY)};

    Vector3 d{g_aimTarget.x - eye.x, g_aimTarget.y - eye.y, g_aimTarget.z - eye.z};
    float len = std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z);
    if (len < 1e-3f)
        return Vector3{0, 0, 1};
    return Vector3{d.x / len, d.y / len, d.z / len};
}

void SendMyInput(ULONGLONG now)
{
    const player_packet *me = nullptr;
    bool focused = GetForegroundWindow() == g_hwnd;
    auto down = [&](int vk) { return focused && (GetAsyncKeyState(vk) & 0x8000) != 0; };

    KeyInput in;
    in.Key_W = down('W');
    in.Key_A = down('A');
    in.Key_S = down('S');
    in.Key_D = down('D');
    in.Key_R = down('R');
    in.Key_E = down('E');
    in.Key_Q = down('Q');
    in.Key_B = down('B'); // 서버 치트: 4구역으로 이동
    in.Key_N = down('N'); // 서버 치트: 3구역으로 이동
    in.Key_M = down('M'); // 서버 치트: 공격력 500

    const Vector3 look{0, 0, 1}; // WASD = 월드 축 방향
    Vector3 cam{0, 0, 1};
    bool shoot = false;

    if (MyPlayer(&me))
    {
        cam = ComputeCameraLook(*me, CurrentView());

        // 서버는 연사 속도를 제한하지 않으므로 무기의 attackSpeed(초)만큼 간격을 둔다.
        ULONGLONG interval = static_cast<ULONGLONG>((std::max)(0.1f, me->status.attackSpeed) * 1000.f);
        if (g_lmb && focused && now - g_lastShotMs >= interval && me->ammoCount > 0 && !me->isReloading &&
            me->state != Dead)
        {
            shoot = true;
            g_lastShotMs = now;
            g_flashUntilMs = now + 80;
        }
    }

    if (g_autopilot && g_aiReady && me)
    {
        // 자동 조종: 내 캐릭터도 Clear 모드 AI 가 입력을 만든다
        if (!g_myBrain)
            g_myBrain.reset(new ai::PlayerAI(g_aiKnowledge, g_me->MyIndex()));
        const ai::Output o = g_myBrain->Think(g_me->Snapshot(), g_me->MyIndex(), ai::Mode::Clear, -1, AiClock());
        g_myAiStatus = o.status;
        if (o.shoot)
            g_flashUntilMs = now + 80;
        g_me->SendInput(o.keys, o.look, o.aim, o.shoot);
        return;
    }
    g_me->SendInput(in, look, cam, shoot);
}

// 재접속: 게임 중 연결이 끊기면 잠시 뒤 토큰으로 같은 자리에 돌아간다
ULONGLONG g_resumeAt = 0;
SessionState g_prevState = SessionState::Disconnected;

void UpdateReconnect(ULONGLONG now)
{
    const SessionState st = g_me->State();
    if (g_prevState == SessionState::InGame && st == SessionState::Disconnected && g_me->SessionToken() != 0)
        g_resumeAt = now + 1000; // 게임 중에 끊겼다
    g_prevState = st;
    if (g_resumeAt != 0 && now >= g_resumeAt && st == SessionState::Disconnected)
    {
        g_resumeAt = 0;
        g_me->Reconnect(g_cfg.ip.c_str(), g_cfg.port);
    }
    if (st == SessionState::Reconnecting && g_me->ReconnectResult() >= 0 && g_me->ReconnectResult() != ReconnectOk)
    {
        if (g_me->ReconnectResult() == ReconnectRetry)
        {
            g_me->Close("");
            g_prevState = SessionState::Disconnected;
            g_resumeAt = now + 300;
        }
        else
            g_me->SendLogin(); // 자리가 이미 정리됨: 로비부터
    }
}

void Tick()
{
    ULONGLONG now = GetTickCount64();

    if (g_me)
    {
        g_me->Poll();
        UpdateReconnect(now);
    }
    for (auto &b : g_bots)
        b->Poll();

    // 이번에 받은 명중 지점을 0.4초 동안 그리도록 옮기고, 받은 상태에서는 지운다 (한 번만 처리)
    if (g_me)
    {
        GameState &state = g_me->Game().MutableState();
        for (int i = 0; i < MAX_NUM_PLAYER; ++i)
            for (const auto &bl : state.players[i].bullet)
                if (bl.isInUse)
                    g_hits.push_back(HitMarker{bl.position.x, bl.position.z, i, now + 400});
        g_me->Game().ClearOneShotEvents();
    }
    g_hits.erase(std::remove_if(g_hits.begin(), g_hits.end(), [now](const HitMarker &h) { return h.until < now; }),
                 g_hits.end());

    if (g_me && g_me->State() == SessionState::InGame && g_me->MyIndex() >= 0 && now - g_lastInputMs >= kInputIntervalMs &&
        !g_tester.manualInput)
    {
        g_lastInputMs = now;
        SendMyInput(now);
    }

    if (now - g_lastBotMs >= kBotIntervalMs)
    {
        g_lastBotMs = now;
        g_botBrains.resize(g_bots.size());
        g_botAiStatus.resize(g_bots.size());
        for (size_t i = 0; i < g_bots.size(); ++i)
        {
            GameSession &b = *g_bots[i];
            if (b.State() != SessionState::InGame || b.MyIndex() < 0 || !b.HasSnapshot())
                continue;
            b.Game().ClearOneShotEvents();
            if (!g_aiReady)
            {
                b.SendInput(KeyInput{}, Vector3{0, 0, 1}, Vector3{0, 0, 1}, false);
                continue;
            }
            if (!g_botBrains[i])
                g_botBrains[i].reset(new ai::PlayerAI(g_aiKnowledge, b.MyIndex()));
            // 내가 조종하면 나를 따라다니며 엄호, 자동 조종이면 각자 게임을 진행
            const int leader = g_me && g_me->MyIndex() >= 0 ? g_me->MyIndex() : -1;
            const ai::Mode mode = (g_autopilot || leader < 0) ? ai::Mode::Clear : ai::Mode::Escort;
            const ai::Output o = g_botBrains[i]->Think(b.Snapshot(), b.MyIndex(), mode, leader, AiClock());
            g_botAiStatus[i] = o.status;
            b.SendInput(o.keys, o.look, o.aim, o.shoot);
        }
    }

    if (now - g_statSecMs >= 1000)
    {
        long long total = g_me ? g_me->SnapshotsIn() : 0;
        g_bytesPerSec = g_me ? static_cast<int>(g_me->BytesIn() - g_statBytesBase) : 0;
        g_statBytesBase = g_me ? g_me->BytesIn() : 0;
        g_snapshotsPerSec = static_cast<int>(total - g_statSnapBase);
        g_statSnapBase = total;
        g_statSecMs = now;
    }
}

// ---------------------------------------------------------------- 그리기

void DrawWorld(HDC dc, const View &v)
{
    const auto &snap = g_me->Snapshot();

    DrawTerrain(dc, v);

    // 맵 경계와 500 단위 격자
    for (int i = 0; i <= static_cast<int>(MapSize()); i += 500)
    {
        float f = static_cast<float>(i);
        Line(dc, v.ToScreen(f, 0), v.ToScreen(f, MapSize()), RGB(70, 76, 90));
        Line(dc, v.ToScreen(0, f), v.ToScreen(MapSize(), f), RGB(70, 76, 90));
        POINT lx = v.ToScreen(f, 0), lz = v.ToScreen(0, f);
        Text(dc, lx.x + 2, lx.y + 2, RGB(90, 96, 110), L"x%d", i);
        Text(dc, lz.x + 2, lz.y - 16, RGB(90, 96, 110), L"z%d", i);
    }
    POINT a = v.ToScreen(0, MapSize()), b = v.ToScreen(MapSize(), 0);
    SelectObject(dc, GetStockObject(DC_PEN));
    SetDCPenColor(dc, RGB(110, 116, 130));
    SelectObject(dc, GetStockObject(NULL_BRUSH));
    Rectangle(dc, a.x, a.y, b.x, b.y);

    // 상호작용 오브젝트: 0~5 상자, 6~11 문, 12 레버
    for (int i = 0; i < MAX_NUM_INTERACTION; ++i)
    {
        const auto &o = snap.interactions[i];
        if (o.position.x == 0 && o.position.z == 0)
            continue;
        POINT p = v.ToScreen(o.position.x, o.position.z);
        const wchar_t *label = L"obj";
        if (i < NUM_CHEST_OBJECT)
        {
            Box(dc, p, Px(35, v.zoom, 4), Px(20, v.zoom, 3), RGB(230, 190, 60), RGB(120, 95, 30), true);
            label = L"chest";
        }
        else if (i < NUM_CHEST_OBJECT + NUM_DOOR_OBJECT)
        {
            Box(dc, p, Px(80, v.zoom, 5), Px(12, v.zoom, 2), RGB(190, 140, 90), RGB(100, 70, 40), !o.isInteracting);
            label = o.isInteracting ? L"door(open)" : L"door";
        }
        else if (i < NUM_CHEST_OBJECT + NUM_DOOR_OBJECT + NUM_LEVER_OBJECT)
        {
            Box(dc, p, Px(15, v.zoom, 3), Px(15, v.zoom, 3), RGB(90, 220, 255), RGB(30, 90, 110), true);
            label = L"lever";
        }
        else
            Box(dc, p, 3, 3, RGB(140, 140, 140), RGB(60, 60, 60), true);
        Text(dc, p.x + 6, p.y + 4, RGB(150, 150, 120), L"%ls%d", label, i);
    }

    // 골렘 돌 공격 / 원거리 공격
    for (const auto &s : snap.stones)
        if (s.isActive)
        {
            POINT p = v.ToScreen(s.position.x, s.position.z);
            Circle(dc, p, Px(50, v.zoom, 4), RGB(200, 160, 120), RGB(110, 80, 50), true);
        }
    for (const auto &atk : snap.attacks)
        if (atk.isActive)
        {
            POINT p = v.ToScreen(atk.position.x, atk.position.z);
            Circle(dc, p, Px(20, v.zoom, 3), RGB(255, 150, 40), RGB(255, 110, 0), true);
        }

    // 몬스터 감지 범위: 지금 구역의 몬스터만 플레이어를 감지한다 (서버 GameMgr::Update)
    const player_packet *me_for_sight;
    if (g_showSight && MyPlayer(&me_for_sight))
    {
        const auto &spawns = g_map.World().data.monsters;
        for (int i = 0; i < MAX_NUM_OBJECT && i < static_cast<int>(spawns.size()); ++i)
        {
            const auto &n = snap.npcs[i];
            if (!NpcAlive(n) || spawns[i].zone != me_for_sight->zoneNumber)
                continue;
            const float sight = i < NUM_MAGMA_MONSTERS                       ? balance::kMagma.sight
                                : i < NUM_MAGMA_MONSTERS + NUM_GOLEM_MONSTER ? balance::kGolem.sight
                                                                              : balance::kOgre.sight;
            Circle(dc, v.ToScreen(n.position.x, n.position.z), Px(sight, v.zoom, 1), RGB(110, 70, 70), 0, false);
        }
    }

    // 몬스터: 0~8 마그마, 9 골렘, 10~17 오거
    for (int i = 0; i < MAX_NUM_OBJECT; ++i)
    {
        const auto &n = snap.npcs[i];
        POINT p = v.ToScreen(n.position.x, n.position.z);
        COLORREF color;
        float radius;
        const wchar_t *kind;
        if (i < NUM_MAGMA_MONSTERS)
        {
            color = RGB(255, 110, 40);
            radius = 40;
            kind = L"magma";
        }
        else if (i < NUM_MAGMA_MONSTERS + NUM_GOLEM_MONSTER)
        {
            color = RGB(170, 120, 255);
            radius = 120;
            kind = L"golem";
        }
        else
        {
            color = RGB(80, 200, 120);
            radius = 45;
            kind = L"ogre";
        }
        int r = Px(radius, v.zoom, 4);
        if (!NpcAlive(n))
        {
            Circle(dc, p, r, RGB(80, 80, 80), 0, false);
            continue;
        }
        Box(dc, p, r, r, n.isAttack ? RGB(255, 60, 60) : color, color, true);
        if (i == g_aimNpc)
            Circle(dc, p, r + 6, RGB(255, 255, 255), 0, false);
        Text(dc, p.x + r + 3, p.y - 8, color, L"%ls%d %dhp", kind, i, n.healthPoints);
    }

    // 플레이어
    const int my = g_me->MyIndex();
    for (int i = 0; i < MAX_NUM_PLAYER; ++i)
    {
        const auto &pl = snap.players[i];
        POINT p = v.ToScreen(pl.position.x, pl.position.z);
        int r = Px(30, v.zoom, 6);
        bool dead = pl.state == Dead || pl.status.healthPoints <= 0;
        COLORREF c = dead ? RGB(90, 90, 90) : kPlayerColors[i];
        Circle(dc, p, r, c, c, true);
        if (i == my)
        {
            SelectObject(dc, g_mePen);
            SelectObject(dc, GetStockObject(NULL_BRUSH));
            Ellipse(dc, p.x - r - 3, p.y - r - 3, p.x + r + 4, p.y + r + 4);
        }
        // 조준 방향
        POINT tip = v.ToScreen(pl.position.x + pl.cameraLook.x * 90.f, pl.position.z + pl.cameraLook.z * 90.f);
        Line(dc, p, tip, c);
        Text(dc, p.x + r + 4, p.y - 8, c, L"P%d%ls %d/%dhp", i, i == my ? L"(me)" : L"", pl.status.healthPoints,
             pl.status.maxHealthPoints);

    }

    // 서버가 판정한 명중 지점
    for (const auto &hit : g_hits)
    {
        const COLORREF c = kPlayerColors[hit.player];
        POINT h = v.ToScreen(hit.x, hit.z);
        Line(dc, POINT{h.x - 5, h.y - 5}, POINT{h.x + 6, h.y + 6}, c);
        Line(dc, POINT{h.x - 5, h.y + 5}, POINT{h.x + 6, h.y - 6}, c);
    }

    // 내 조준선 (발사 순간에는 굵게)
    const player_packet *me;
    if (MyPlayer(&me))
    {
        POINT from = v.ToScreen(me->position.x, me->position.z);
        POINT to = v.ToScreen(g_aimTarget.x, g_aimTarget.z);
        LineWithPen(dc, from, to, GetTickCount64() < g_flashUntilMs ? g_flashPen : g_aimPen);
    }
}

void DrawHud(HDC dc, const View &v)
{
    int y = 8;
    const COLORREF fg = RGB(220, 224, 232), dim = RGB(140, 146, 160);
    const std::wstring ip = ToWide(g_cfg.ip.c_str(), 64);
    Text(dc, 10, y, fg, L"Server %ls:%d   State: %ls   Player index: %d", ip.c_str(), g_cfg.port,
         StateName(g_me->State()), g_me->MyIndex());
    y += 18;

    const player_packet *me;
    if (MyPlayer(&me))
    {
        Text(dc, 10, y, fg, L"HP %d/%d   Ammo %d%ls   Weapon %ls   Zone %d   Pos (%.0f, %.0f, %.0f)",
             me->status.healthPoints, me->status.maxHealthPoints, me->ammoCount,
             me->isReloading ? L" (reloading)" : L"", WeaponName(g_cfg.weapon), me->zoneNumber, me->position.x,
             me->position.y, me->position.z);
        y += 18;
        int alive = 0;
        for (const auto &n : g_me->Snapshot().npcs)
            alive += NpcAlive(n) ? 1 : 0;
        Text(dc, 10, y, fg, L"Monsters alive %d/%d", alive, MAX_NUM_OBJECT);
        y += 18;
    }

    if (g_me->LastLatencyMs() >= 0)
    {
        Text(dc, 10, y, dim, L"Input delay %.0f ms (input sent -> applied in a snapshot)", g_me->LastLatencyMs());
        y += 16;
        // 플레이어 AI: 내 자동 조종과 봇마다 지금 하는 일
        Text(dc, 10, y, dim, L"AI: autopilot %ls (P)%ls%ls", g_autopilot ? L"ON" : L"off",
             g_autopilot ? L" - me: " : L"", g_autopilot ? ToWide(g_myAiStatus.c_str(), 96).c_str() : L"");
        for (size_t i = 0; i < g_bots.size() && i < g_botAiStatus.size(); ++i)
        {
            y += 16;
            Text(dc, 10, y, dim, L"  bot P%d: %ls", g_bots[i]->MyIndex(), ToWide(g_botAiStatus[i].c_str(), 96).c_str());
        }
        y += 16;
    }
    Text(dc, 10, y, dim, L"Snapshots/s %d (%d B each)   In %.1f KB/s, %.1f KB total   Out %.1f KB   Inputs %lld   Zoom %.2f",
         g_snapshotsPerSec, g_me->LastSnapshotBytes(), g_bytesPerSec / 1024.0, g_me->BytesIn() / 1024.0,
         g_me->BytesOut() / 1024.0, g_me->InputsSent(), v.zoom);
    y += 18;

    // 커서 위치의 월드 좌표와 지형 높이 (서버는 플레이어 y = 지형 높이 + 100 으로 붙임)
    const float cx = v.ScreenToWorldX(g_mouseX), cz = v.ScreenToWorldZ(g_mouseY);
    float ground = 0;
    if (g_map.Loaded() && g_map.HeightAt(cx, cz, &ground))
        Text(dc, 10, y, dim, L"Cursor (%.0f, %.0f)  ground %.0f", cx, cz, ground);
    else if (g_map.Loaded())
        Text(dc, 10, y, dim, L"Cursor (%.0f, %.0f)  outside map", cx, cz);
    else
        Text(dc, 10, y, RGB(255, 160, 120), L"Map not loaded - run with --map <path to boby_map.json> (see console)");
    y += 18;

    std::wstring bots = L"Bots:";
    for (auto &b : g_bots)
    {
        bots += L" ";
        bots += ToWide(b->Tag().c_str(), MAX_NUM_NAME);
        bots += L"=";
        bots += StateName(b->State());
    }
    Text(dc, 10, y, dim, L"%ls", bots.c_str());
    y += 24;

    for (const auto &e : g_me->Events())
    {
        Text(dc, 10, y, RGB(120, 190, 140), L"%ls", ToWide(e.c_str(), 256).c_str());
        y += 16;
    }

    Text(dc, 10, v.h - 22, dim,
         L"WASD move | Mouse aim, LMB fire | R reload | E interact | Q item | Wheel zoom, Home reset | "
         L"P autopilot | V sight | F2 packet tester | B/N zone warp, M dmg (server cheats) | C reconnect | K drop link | Esc quit");
}

void DrawLobby(HDC dc, const View &v)
{
    int x = v.w / 2 - 260, y = v.h / 2 - 150;
    SelectObject(dc, g_bigFont);
    Text(dc, x, y, RGB(230, 230, 240), L"Lobby");
    SelectObject(dc, g_font);
    y += 50;

    if (g_me->HasLobby())
    {
        const auto &lobby = g_me->Lobby();
        for (int i = 0; i < MAX_NUM_PLAYER; ++i)
        {
            const lobby_info &info = lobby.infos[i];
            std::wstring name = ToWide(info.name, MAX_NUM_NAME);
            // DB 기록: 로그인하면 서버의 DB 스레드가 불러와 로비 패킷을 다시 보낸다
            wchar_t record[96] = L"";
            if (!name.empty())
            {
                if (!info.recordLoaded)
                    std::swprintf(record, 96, L"(loading record...)");
                else if (info.bestClearSeconds > 0)
                    std::swprintf(record, 96, L"%d games, %d clears, best %d s", info.playCount, info.clears,
                                  info.bestClearSeconds);
                else
                    std::swprintf(record, 96, L"%d games, no clear yet", info.playCount);
            }
            Text(dc, x, y, kPlayerColors[i], L"slot %d : %-16ls %-6ls %ls", i, name.empty() ? L"(empty)" : name.c_str(),
                 info.isReady ? L"READY" : L"", record);
            y += 20;
        }
    }
    else
    {
        Text(dc, x, y, RGB(180, 180, 180), L"waiting for the first lobby packet...");
        y += 20;
    }

    y += 14;
    Text(dc, x, y, RGB(230, 230, 240), L"Me: %ls   Weapon: %ls", g_me->Ready() ? L"READY" : L"not ready",
         WeaponName(g_cfg.weapon));
    y += 22;
    Text(dc, x, y, RGB(160, 166, 180), L"SPACE toggle ready   1 Rifle  2 Sniper  3 Shotgun");
    y += 18;
    Text(dc, x, y, RGB(160, 166, 180), L"The game starts when 4 players are connected and all are ready.");
    y += 18;
    Text(dc, x, y, RGB(160, 166, 180), L"(server note: only the 'isReady' of slot 0 is filled in lobby packets)");
}

void DrawDisconnected(HDC dc, const View &v)
{
    int x = v.w / 2 - 260, y = v.h / 2 - 60;
    SelectObject(dc, g_bigFont);
    Text(dc, x, y, RGB(255, 140, 120), L"Not connected");
    SelectObject(dc, g_font);
    y += 50;
    std::wstring err = ToWide(g_me->LastError().c_str(), 256);
    Text(dc, x, y, RGB(220, 220, 220), L"%ls", err.empty() ? L"connection closed" : err.c_str());
    y += 22;
    Text(dc, x, y, RGB(160, 166, 180), L"Press C to connect to %ls:%d with %d bot(s).",
         ToWide(g_cfg.ip.c_str(), 64).c_str(), g_cfg.port,
         g_cfg.bots);
}

void Paint(HDC target)
{
    View v = CurrentView();
    if (!g_me || v.w <= 0 || v.h <= 0)
        return;

    // 깜빡임 방지용 더블 버퍼
    HDC dc = CreateCompatibleDC(target);
    HBITMAP bmp = CreateCompatibleBitmap(target, v.w, v.h);
    HGDIOBJ old_bmp = SelectObject(dc, bmp);
    HGDIOBJ old_font = SelectObject(dc, g_font);
    SetBkMode(dc, TRANSPARENT);

    RECT rc{0, 0, v.w, v.h};
    SetDCBrushColor(dc, RGB(24, 26, 30));
    FillRect(dc, &rc, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));

    SessionState st = g_me->State();
    if ((st == SessionState::InGame || st == SessionState::Ending) && g_me->HasSnapshot())
        DrawWorld(dc, v);
    else if (st == SessionState::InGame)
        Text(dc, v.w / 2 - 120, v.h / 2, RGB(200, 200, 200), L"game started - waiting for snapshot...");
    else if (st == SessionState::WaitingLobby || st == SessionState::Lobby)
        DrawLobby(dc, v);
    else
        DrawDisconnected(dc, v);

    if (st == SessionState::Ending)
    {
        SelectObject(dc, g_bigFont);
        Text(dc, v.w / 2 - 200, v.h / 2 - 80, RGB(255, 230, 120), L"GAME CLEAR - play time %d s", g_me->PlayTime());
        SelectObject(dc, g_font);
    }

    DrawHud(dc, v);

    BitBlt(target, 0, 0, v.w, v.h, dc, 0, 0, SRCCOPY);
    SelectObject(dc, old_font);
    SelectObject(dc, old_bmp);
    DeleteObject(bmp);
    DeleteDC(dc);
}

// ---------------------------------------------------------------- 입력 / 윈도우

void OnKeyDown(WPARAM key)
{
    if (!g_me)
        return;
    SessionState st = g_me->State();
    switch (key)
    {
    case VK_ESCAPE:
        DestroyWindow(g_hwnd);
        break;
    case 'C':
        if (st == SessionState::Disconnected || st == SessionState::Ending)
            ConnectAll();
        break;
    case 'K':
        if (st == SessionState::InGame)
            g_me->Abort(); // 네트워크가 끊긴 것처럼 (서버는 자리를 지키고, 1초 뒤 토큰으로 돌아간다)
        break;
    case VK_SPACE:
        if (st == SessionState::Lobby || st == SessionState::WaitingLobby)
            g_me->SetReady(!g_me->Ready(), g_cfg.weapon);
        break;
    case '1':
    case '2':
    case '3':
        if (st == SessionState::Lobby || st == SessionState::WaitingLobby)
        {
            g_cfg.weapon = static_cast<WEAPON_TYPE>(key - '1');
            if (g_me->Ready())
                g_me->SetReady(true, g_cfg.weapon); // 서버는 Ready 패킷의 weaponType 을 사용
        }
        break;
    case VK_F2:
        g_tester.Toggle();
        break;
    case VK_HOME:
        g_zoom = kDefaultZoom;
        break;
    case 'V':
        g_showSight = !g_showSight;
        break;
    case 'P':
        g_autopilot = !g_autopilot;
        g_myBrain.reset();
        std::printf("[ai] autopilot %s\n", g_autopilot ? "on: all 4 clear the game" : "off: bots escort you");
        break;
    default:
        break;
    }
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg)
    {
    case WM_MOUSEMOVE:
        g_mouseX = GET_X_LPARAM(lp);
        g_mouseY = GET_Y_LPARAM(lp);
        return 0;
    case WM_LBUTTONDOWN:
        g_lmb = true;
        SetCapture(hwnd);
        return 0;
    case WM_LBUTTONUP:
        g_lmb = false;
        ReleaseCapture();
        return 0;
    case WM_KILLFOCUS:
        g_lmb = false;
        return 0;
    case WM_MOUSEWHEEL:
    {
        float step = GET_WHEEL_DELTA_WPARAM(wp) > 0 ? 1.15f : 1.f / 1.15f;
        g_zoom = (std::min)(3.0f, (std::max)(0.03f, g_zoom * step));
        return 0;
    }
    case WM_KEYDOWN:
        if ((lp & (1 << 30)) == 0) // 키 반복 무시
            OnKeyDown(wp);
        return 0;
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
    {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(hwnd, &ps);
        Paint(dc);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

bool ParseArgs(int argc, char **argv)
{
    for (int i = 1; i < argc; ++i)
    {
        std::string a = argv[i];
        auto next = [&]() -> const char * { return i + 1 < argc ? argv[++i] : nullptr; };
        const char *v = nullptr;
        if (a == "--ip" && (v = next()))
            g_cfg.ip = v;
        else if (a == "--port" && (v = next()))
            g_cfg.port = std::atoi(v);
        else if (a == "--name" && (v = next()))
            g_cfg.name = std::string(v).substr(0, MAX_NUM_NAME - 1);
        else if (a == "--bots" && (v = next()))
            g_cfg.bots = (std::max)(0, (std::min)(MAX_NUM_PLAYER - 1, std::atoi(v)));
        else if (a == "--tester")
            g_cfg.open_tester = true;
        else if (a == "--autopilot")
            g_cfg.autopilot = true;
        else if (a == "--map" && (v = next()))
            g_cfg.map_path = v;
        else if (a == "--weapon" && (v = next()))
        {
            std::string w = v;
            g_cfg.weapon = w == "sniper" ? WeaponSniper : w == "shotgun" ? WeaponShotgun : WeaponRifle;
        }
        else
        {
            std::printf("usage: TestClient2D [--ip 127.0.0.1] [--port 9000] [--name tester] [--bots 0-3] "
                        "[--weapon rifle|sniper|shotgun] [--map path/to/boby_map.json] [--tester] [--autopilot]\n");
            return false;
        }
    }
    return true;
}
} // namespace

int main(int argc, char **argv)
{
    if (!ParseArgs(argc, argv))
        return 1;
    if (!net::Startup())
    {
        std::printf("WSAStartup failed\n");
        return 1;
    }
    timeBeginPeriod(1); // 기본 15.6ms 타이머로는 Sleep(5) 가 15.6ms 쉬어 입력과 수신이 늦어진다

    HINSTANCE inst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursor(nullptr, IDC_CROSS);
    wc.lpszClassName = L"BobyTestClient2D";
    RegisterClassExW(&wc);

    g_font = CreateFontW(-14, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                         CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, FIXED_PITCH | FF_MODERN, L"Consolas");
    g_bigFont = CreateFontW(-32, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                            CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    g_mePen = CreatePen(PS_SOLID, 3, RGB(255, 255, 255));
    g_flashPen = CreatePen(PS_SOLID, 3, RGB(255, 240, 120));
    g_aimPen = CreatePen(PS_DOT, 1, RGB(200, 200, 200));
    g_lavaBrush = CreateHatchBrush(HS_DIAGCROSS, RGB(255, 110, 20));
    LoadTerrain();
    if (g_map.Loaded())
        g_aiReady = g_aiKnowledge.Build(g_map.World());
    g_autopilot = g_cfg.autopilot;

    g_hwnd = CreateWindowExW(0, wc.lpszClassName, L"BOBY Test Client 2D", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT,
                             CW_USEDEFAULT, 1200, 900, nullptr, nullptr, inst, nullptr);
    if (!g_hwnd)
    {
        std::printf("CreateWindow failed\n");
        return 1;
    }
    ShowWindow(g_hwnd, SW_SHOW);

    g_tester.session = [] { return g_me.get(); };
    g_tester.playerName = [] { return g_cfg.name; };
    g_tester.weapon = [] { return g_cfg.weapon; };
    g_tester.logDirectory = ExeDirectory();
    if (g_tester.Create(inst) && g_cfg.open_tester)
        g_tester.Toggle();

    ConnectAll();

    bool running = true;
    while (running)
    {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
        {
            if (msg.message == WM_QUIT)
            {
                running = false;
                break;
            }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (!running)
            break;

        Tick();
        InvalidateRect(g_hwnd, nullptr, FALSE);
        Sleep(5);
    }

    g_bots.clear();
    g_me.reset();
    g_tester.Destroy(); // g_me 의 onPacket 이 쓰므로 그 다음에
    DeleteObject(g_font);
    DeleteObject(g_bigFont);
    DeleteObject(g_mePen);
    DeleteObject(g_flashPen);
    DeleteObject(g_aimPen);
    DeleteObject(g_lavaBrush);
    if (g_mapDC)
    {
        SelectObject(g_mapDC, g_mapOldBitmap);
        DeleteDC(g_mapDC);
    }
    if (g_mapBitmap)
        DeleteObject(g_mapBitmap);
    net::Cleanup();
    return 0;
}
