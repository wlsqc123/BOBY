#pragma once

// 패킷 테스터 창 (Win32). TestClient2D 에서 F2 로 열고 닫는다.
//
//  - 받은 / 보낸 패킷을 시간순 목록으로 보여 준다. 고르면 아래에 필드와 16진수 덤프.
//  - 스냅샷(초당 30개)은 기본으로 숨긴다. "Snapshots" 를 켜면 보인다.
//  - 보낼 패킷: 템플릿을 고르면 16진수로 채워지고, 고쳐서 Send. 목록을 더블클릭하면 그 패킷이 채워진다.
//    "Fix size" 는 앞 4바이트(size)를 실제 길이로 맞춘다 (끄면 잘못된 크기를 일부러 보낼 수 있다).
//  - "Manual" 을 켜면 이 클라이언트의 자동 입력(30Hz)을 멈춰서, 테스터로 보낸 것만 서버에 간다.
//  - "Record" 를 켜면 보이는 패킷을 실행 파일 옆 packet_log_<시각>.txt 에 계속 적는다. "Save" 는 지금 목록을 저장.

#include "GameSession.h"
#include "PacketLog.h"

#include <ctime>
#include <functional>
#include <string>
#include <vector>

class PacketTesterWindow
{
public:
    // 연결된 클라이언트 정보 (TestClient2D 가 채운다)
    std::function<GameSession *()> session;
    std::function<std::string()> playerName;
    std::function<WEAPON_TYPE()> weapon;
    std::string logDirectory; // 기록 파일을 둘 폴더
    bool manualInput = false; // 켜면 TestClient2D 가 자동 입력을 보내지 않는다

    bool Create(HINSTANCE inst)
    {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = &PacketTesterWindow::StaticProc;
        wc.hInstance = inst;
        wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
        wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
        wc.lpszClassName = L"BobyPacketTester";
        RegisterClassExW(&wc);

        hwnd_ = CreateWindowExW(0, wc.lpszClassName, L"BOBY Packet Tester", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT,
                                CW_USEDEFAULT, 1000, 760, nullptr, nullptr, inst, this);
        if (!hwnd_)
            return false;
        log_.SetStartTime(GetTickCount64());
        mono_ = CreateFontW(-13, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                            CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, FIXED_PITCH | FF_MODERN, L"Consolas");
        ui_ = static_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT));
        BuildControls();
        SetTimer(hwnd_, 1, 500, nullptr);
        SetRecording(true);
        return true;
    }

    void Destroy()
    {
        log_.CloseFile();
        if (hwnd_)
            DestroyWindow(hwnd_);
        hwnd_ = nullptr;
        if (mono_)
            DeleteObject(mono_);
        mono_ = nullptr;
    }

    void Toggle()
    {
        if (!hwnd_)
            return;
        const bool visible = IsWindowVisible(hwnd_) != 0;
        ShowWindow(hwnd_, visible ? SW_HIDE : SW_SHOW);
        if (!visible)
            SetForegroundWindow(hwnd_);
    }

    // GameSession::onPacket 에서 부른다 (보낸 패킷과 받은 패킷 모두)
    void OnPacket(bool outgoing, const unsigned char *p, int n)
    {
        const packettester::Entry &e = log_.Add(outgoing, p, n, GetTickCount64());
        if (hwnd_ && !paused_ && log_.Visible(e))
            AppendToList(e);
    }

private:
    enum
    {
        kShowSnapshots = 101,
        kPause,
        kRecord,
        kManual,
        kClear,
        kSave,
        kList,
        kDetail,
        kTemplate,
        kHex,
        kFixSize,
        kSend,
        kStatus,
        kStats,
    };
    static constexpr int kMaxListLines = 3000;

    static std::wstring Wide(const std::string &s)
    {
        if (s.empty())
            return std::wstring();
        const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
        std::wstring w(static_cast<size_t>(n), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), &w[0], n);
        return w;
    }

    static std::string Narrow(const std::wstring &w)
    {
        if (w.empty())
            return std::string();
        const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
        std::string s(static_cast<size_t>(n), '\0');
        WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), &s[0], n, nullptr, nullptr);
        return s;
    }

    // 에디트 컨트롤은 줄바꿈으로 \r\n 이 필요하다
    static std::wstring EditText(const std::string &s)
    {
        std::string out;
        out.reserve(s.size() + s.size() / 16);
        for (char c : s)
        {
            if (c == '\n')
                out += '\r';
            out += c;
        }
        return Wide(out);
    }

    static std::string TimeStamp()
    {
        const std::time_t t = std::time(nullptr);
        std::tm tm_buf;
        localtime_s(&tm_buf, &t);
        char buf[32];
        std::strftime(buf, sizeof(buf), "%Y%m%d_%H%M%S", &tm_buf);
        return buf;
    }

    HWND Add(const wchar_t *cls, const wchar_t *text, DWORD style, int id, HFONT font)
    {
        HWND h = CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style, 0, 0, 10, 10, hwnd_,
                                 reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), GetModuleHandleW(nullptr), nullptr);
        SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
        return h;
    }

    void BuildControls()
    {
        Add(L"BUTTON", L"Snapshots", BS_AUTOCHECKBOX, kShowSnapshots, ui_);
        Add(L"BUTTON", L"Pause", BS_AUTOCHECKBOX, kPause, ui_);
        Add(L"BUTTON", L"Record", BS_AUTOCHECKBOX, kRecord, ui_);
        Add(L"BUTTON", L"Manual (stop auto input)", BS_AUTOCHECKBOX, kManual, ui_);
        Add(L"BUTTON", L"Clear", BS_PUSHBUTTON, kClear, ui_);
        Add(L"BUTTON", L"Save", BS_PUSHBUTTON, kSave, ui_);
        stats_ = Add(L"STATIC", L"", SS_LEFTNOWORDWRAP, kStats, ui_);
        list_ = Add(L"LISTBOX", L"", WS_VSCROLL | WS_HSCROLL | WS_BORDER | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT, kList, mono_);
        SendMessageW(list_, LB_SETHORIZONTALEXTENT, 2400, 0);
        detail_ = Add(L"EDIT", L"", WS_BORDER | WS_VSCROLL | WS_HSCROLL | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL |
                                        ES_AUTOHSCROLL,
                      kDetail, mono_);
        template_ = Add(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL, kTemplate, ui_);
        for (const auto &t : packettester::Templates())
            SendMessageW(template_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(Wide(t.name).c_str()));
        hex_ = Add(L"EDIT", L"", WS_BORDER | WS_VSCROLL | ES_MULTILINE | ES_AUTOVSCROLL | ES_WANTRETURN, kHex, mono_);
        Add(L"BUTTON", L"Fix size", BS_AUTOCHECKBOX, kFixSize, ui_);
        Add(L"BUTTON", L"Send", BS_PUSHBUTTON, kSend, ui_);
        status_ = Add(L"STATIC", L"Pick a template, edit the bytes, Send. Double-click a packet to copy it here.",
                      SS_LEFTNOWORDWRAP, kStatus, ui_);
        CheckDlgButton(hwnd_, kRecord, BST_CHECKED);
        CheckDlgButton(hwnd_, kFixSize, BST_CHECKED);
        SendMessageW(template_, CB_SETCURSEL, 0, 0);
        FillTemplate();
        Layout();
    }

    void Layout()
    {
        RECT rc;
        GetClientRect(hwnd_, &rc);
        const int w = rc.right, h = rc.bottom, m = 8;
        auto at = [this](int id, int x, int y, int cw, int ch) {
            MoveWindow(GetDlgItem(hwnd_, id), x, y, cw, ch, TRUE);
        };
        at(kShowSnapshots, m, m, 90, 22);
        at(kPause, m + 95, m, 65, 22);
        at(kRecord, m + 165, m, 70, 22);
        at(kManual, m + 240, m, 170, 22);
        at(kClear, m + 420, m, 60, 22);
        at(kSave, m + 485, m, 60, 22);
        at(kStats, m + 555, m + 4, w - m * 2 - 555, 18);

        const int bottom = 150, detail = 190;
        const int list_top = m + 30, list_h = (std::max)(60, h - list_top - bottom - detail - m * 3);
        at(kList, m, list_top, w - m * 2, list_h);
        at(kDetail, m, list_top + list_h + m, w - m * 2, detail);

        const int send_top = h - bottom;
        at(kTemplate, m, send_top, 380, 300);
        at(kFixSize, m + 390, send_top + 2, 80, 22);
        at(kSend, w - m - 90, send_top, 90, 26);
        at(kHex, m, send_top + 32, w - m * 2, 80);
        at(kStatus, m, h - 26, w - m * 2, 18);
    }

    void SetStatus(const std::string &text) { SetWindowTextW(status_, Wide(text).c_str()); }

    void SetRecording(bool on)
    {
        if (!on)
        {
            log_.CloseFile();
            SetStatus("recording off");
            return;
        }
        const std::string path = logDirectory + "\\packet_log_" + TimeStamp() + ".txt";
        if (log_.OpenFile(path))
            SetStatus("recording to " + path);
        else
        {
            SetStatus("cannot write " + path);
            CheckDlgButton(hwnd_, kRecord, BST_UNCHECKED);
        }
    }

    void AppendToList(const packettester::Entry &e)
    {
        SendMessageW(list_, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(Wide(packettester::Line(e)).c_str()));
        listIds_.push_back(e.id);
        if (static_cast<int>(listIds_.size()) > kMaxListLines)
        {
            SendMessageW(list_, LB_DELETESTRING, 0, 0);
            listIds_.erase(listIds_.begin());
        }
        // 고른 줄이 없을 때만 맨 아래를 따라간다
        if (SendMessageW(list_, LB_GETCURSEL, 0, 0) == LB_ERR)
            SendMessageW(list_, LB_SETTOPINDEX, listIds_.size() - 1, 0);
    }

    void Rebuild()
    {
        SendMessageW(list_, WM_SETREDRAW, FALSE, 0);
        SendMessageW(list_, LB_RESETCONTENT, 0, 0);
        listIds_.clear();
        for (const auto &e : log_.Entries())
            if (log_.Visible(e))
                AppendToList(e);
        SendMessageW(list_, WM_SETREDRAW, TRUE, 0);
        InvalidateRect(list_, nullptr, TRUE);
    }

    const packettester::Entry *Selected() const
    {
        const LRESULT sel = SendMessageW(list_, LB_GETCURSEL, 0, 0);
        if (sel == LB_ERR || sel < 0 || static_cast<size_t>(sel) >= listIds_.size())
            return nullptr;
        const unsigned long long id = listIds_[static_cast<size_t>(sel)];
        const auto &entries = log_.Entries();
        for (auto it = entries.rbegin(); it != entries.rend(); ++it)
            if (it->id == id)
                return &*it;
        return nullptr;
    }

    void FillTemplate()
    {
        const int kind = static_cast<int>(SendMessageW(template_, CB_GETCURSEL, 0, 0));
        if (kind < 0)
            return;
        GameSession *s = session ? session() : nullptr;
        const std::string name = playerName ? playerName() : std::string("tester");
        const WEAPON_TYPE wp = weapon ? weapon() : WeaponRifle;
        const auto bytes = packettester::MakeTemplate(kind, name, wp, s ? s->MyIndex() : 0);
        SetWindowTextW(hex_, EditText(packettester::ToHex(bytes)).c_str());
        SetStatus(packettester::Templates()[static_cast<size_t>(kind)].help);
        // 크기를 일부러 틀리게 보내는 템플릿은 "Fix size" 를 끈다
        CheckDlgButton(hwnd_, kFixSize, kind >= 6 ? BST_UNCHECKED : BST_CHECKED);
    }

    void Send()
    {
        GameSession *s = session ? session() : nullptr;
        if (!s || !s->Connected())
        {
            SetStatus("not connected (press C in the game window to reconnect)");
            return;
        }
        const int len = GetWindowTextLengthW(hex_);
        std::wstring text(static_cast<size_t>(len) + 1, L'\0');
        GetWindowTextW(hex_, &text[0], len + 1);
        text.resize(static_cast<size_t>(len));
        std::vector<unsigned char> bytes;
        std::string error;
        if (!packettester::ParseHex(Narrow(text), bytes, error))
        {
            SetStatus("cannot send: " + error);
            return;
        }
        if (IsDlgButtonChecked(hwnd_, kFixSize) == BST_CHECKED)
            packettester::FixSizeField(bytes);
        s->SendRaw(bytes.data(), static_cast<int>(bytes.size())); // onPacket 으로 목록에도 들어간다
        SetStatus("sent " + std::to_string(bytes.size()) + " bytes");
    }

    void UpdateStats()
    {
        using packettester::detail::Format;
        const std::string text =
            Format("in %lld KB  out %lld KB  |  snapshots %lld  objects %lld  shots %lld  |  inputs %lld",
                   log_.Bytes(false) / 1024, log_.Bytes(true) / 1024, log_.Count(false, SC_SNAPSHOT_PACKET),
                   log_.Count(false, SC_OBJECT_PACKET), log_.Count(false, SC_SHOT_PACKET),
                   log_.Count(true, CS_INGAME_PACKET) + log_.Count(true, CS_SHOOT_PACKET));
        SetWindowTextW(stats_, Wide(text).c_str());
    }

    LRESULT Proc(UINT msg, WPARAM wp, LPARAM lp)
    {
        switch (msg)
        {
        case WM_SIZE:
            Layout();
            return 0;
        case WM_TIMER:
            UpdateStats();
            return 0;
        case WM_CLOSE:
            ShowWindow(hwnd_, SW_HIDE); // 닫아도 기록은 계속된다. F2 로 다시 연다.
            return 0;
        case WM_COMMAND:
        {
            const int id = LOWORD(wp), code = HIWORD(wp);
            switch (id)
            {
            case kShowSnapshots:
                log_.showSnapshots = IsDlgButtonChecked(hwnd_, kShowSnapshots) == BST_CHECKED;
                Rebuild();
                break;
            case kPause:
                paused_ = IsDlgButtonChecked(hwnd_, kPause) == BST_CHECKED;
                if (!paused_)
                    Rebuild();
                break;
            case kRecord: SetRecording(IsDlgButtonChecked(hwnd_, kRecord) == BST_CHECKED); break;
            case kManual: manualInput = IsDlgButtonChecked(hwnd_, kManual) == BST_CHECKED; break;
            case kClear:
                log_.Clear();
                Rebuild();
                SetWindowTextW(detail_, L"");
                break;
            case kSave:
            {
                const std::string path = logDirectory + "\\packet_log_saved_" + TimeStamp() + ".txt";
                SetStatus(log_.SaveVisible(path) ? "saved " + path : "cannot write " + path);
                break;
            }
            case kList:
                if (code == LBN_SELCHANGE)
                {
                    if (const packettester::Entry *e = Selected())
                        SetWindowTextW(detail_, EditText(packettester::Detail(*e)).c_str());
                }
                else if (code == LBN_DBLCLK)
                {
                    if (const packettester::Entry *e = Selected())
                    {
                        SetWindowTextW(hex_, EditText(packettester::ToHex(e->bytes)).c_str());
                        SetStatus("copied packet #" + std::to_string(e->id) + " to the send box");
                    }
                }
                break;
            case kTemplate:
                if (code == CBN_SELCHANGE)
                    FillTemplate();
                break;
            case kSend: Send(); break;
            default: break;
            }
            return 0;
        }
        default: return DefWindowProcW(hwnd_, msg, wp, lp);
        }
    }

    static LRESULT CALLBACK StaticProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
    {
        PacketTesterWindow *self;
        if (msg == WM_NCCREATE)
        {
            self = static_cast<PacketTesterWindow *>(reinterpret_cast<CREATESTRUCTW *>(lp)->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
            self->hwnd_ = hwnd;
        }
        else
            self = reinterpret_cast<PacketTesterWindow *>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (!self || !self->list_) // 컨트롤을 만들기 전 (WM_CREATE, 첫 WM_SIZE)
            return DefWindowProcW(hwnd, msg, wp, lp);
        return self->Proc(msg, wp, lp);
    }

    HWND hwnd_ = nullptr;
    HWND list_ = nullptr, detail_ = nullptr, template_ = nullptr, hex_ = nullptr, status_ = nullptr, stats_ = nullptr;
    HFONT mono_ = nullptr, ui_ = nullptr;
    packettester::PacketLog log_;
    std::vector<unsigned long long> listIds_;
    bool paused_ = false;
};
