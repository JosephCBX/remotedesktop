#include "lantern/app.hpp"
#include "lantern/keymap.hpp"
#include <algorithm>
#include <commctrl.h>
#include <dwmapi.h>
#include <sstream>
#include <windows.h>
#include <windowsx.h>

namespace lantern {
void native_inject(const InputDelta& d) {
    std::vector<INPUT> events;
    events.reserve(32);
    auto mouse = [&](DWORD flags, LONG x = 0, LONG y = 0, DWORD data = 0) {
        INPUT i{};
        i.type = INPUT_MOUSE;
        i.mi.dx = x;
        i.mi.dy = y;
        i.mi.dwFlags = flags;
        i.mi.mouseData = data;
        events.push_back(i);
    };
    if (d.gaming) {
        if (d.x || d.y)
            mouse(MOUSEEVENTF_MOVE | MOUSEEVENTF_MOVE_NOCOALESCE, LONG(d.x), LONG(d.y));
    } else
        mouse(MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK, d.absolute_x,
              d.absolute_y);
    if (d.wheel)
        mouse(MOUSEEVENTF_WHEEL, 0, 0, DWORD(d.wheel));
    if (d.horizontal_wheel)
        mouse(MOUSEEVENTF_HWHEEL, 0, 0, DWORD(d.horizontal_wheel));
    constexpr DWORD down[] = {MOUSEEVENTF_LEFTDOWN, MOUSEEVENTF_RIGHTDOWN, MOUSEEVENTF_MIDDLEDOWN,
                              MOUSEEVENTF_XDOWN, MOUSEEVENTF_XDOWN};
    constexpr DWORD up[] = {MOUSEEVENTF_LEFTUP, MOUSEEVENTF_RIGHTUP, MOUSEEVENTF_MIDDLEUP,
                            MOUSEEVENTF_XUP, MOUSEEVENTF_XUP};
    for (unsigned b = 0; b < 5; ++b) {
        DWORD data = b == 3 ? XBUTTON1 : b == 4 ? XBUTTON2 : 0;
        if (d.buttons_down & (1 << b))
            mouse(down[b], 0, 0, data);
        if (d.buttons_up & (1 << b))
            mouse(up[b], 0, 0, data);
    }
    for (unsigned u = 4; u < 256; ++u) {
        auto scan = hid_scans[u];
        if (!scan)
            continue;
        for (bool pressed : {false, true}) {
            auto bits = pressed ? d.pressed[u / 8] : d.released[u / 8];
            if (!(bits & (1 << (u % 8))))
                continue;
            INPUT i{};
            i.type = INPUT_KEYBOARD;
            i.ki.wScan = WORD(scan & 255);
            i.ki.dwFlags = KEYEVENTF_SCANCODE | (scan & 256 ? KEYEVENTF_EXTENDEDKEY : 0) |
                           (pressed ? 0 : KEYEVENTF_KEYUP);
            events.push_back(i);
        }
    }
    if (!events.empty())
        SendInput(UINT(events.size()), events.data(), sizeof(INPUT));
}
static std::wstring wide(const std::string& s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0);
    std::wstring w(n, 0);
    MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), w.data(), n);
    return w;
}
static std::string narrow(const std::wstring& w) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(n, 0);
    WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}
static std::string text(HWND h) {
    int n = GetWindowTextLengthW(h);
    std::wstring w(n + 1, 0);
    GetWindowTextW(h, w.data(), n + 1);
    w.resize(n);
    return narrow(w);
}
enum {
    ID_HOST = 100,
    ID_STOP,
    ID_CONNECT,
    ID_DISCOVER,
    ID_COPY,
    ID_DISCONNECT,
    ID_RESOLUTION,
    ID_FPS,
    ID_BITRATE,
    ID_CODEC,
    ID_MONITOR,
    ID_AUDIO,
    ID_GAMING,
    ID_OVERLAY,
    ID_RELEASE
};
struct Update {
    int type;
    std::string text;
};
class WindowApp {
  public:
    HWND stream_stats = nullptr, main = nullptr, stream = nullptr, status = nullptr,
         stats = nullptr, pair = nullptr, ip = nullptr, code = nullptr, hosts = nullptr,
         resolution = nullptr, fps = nullptr, bitrate = nullptr, slider = nullptr, codec = nullptr,
         monitor = nullptr, audio = nullptr, gaming = nullptr, overlay = nullptr,
         release_key = nullptr;
    HFONT font = nullptr, title_font = nullptr;
    HBRUSH background = CreateSolidBrush(RGB(18, 21, 26)),
           field = CreateSolidBrush(RGB(30, 35, 43));
    std::unique_ptr<Engine> engine;
    std::thread discover_worker;
    InputState input;
    bool captured = false, client_connected = false, fullscreen = false;
    int cursor_hides = 0;
    RECT windowed{};
    uint64_t last_heartbeat = 0;
    std::vector<Discovered> discovered;
    HWND control(const wchar_t* cls, const wchar_t* label, int x, int y, int w, int h, int id = 0,
                 DWORD style = 0) {
        auto c = CreateWindowExW(std::wstring(cls) == L"EDIT" ? WS_EX_CLIENTEDGE : 0, cls, label,
                                 WS_CHILD | WS_VISIBLE | style, x, y, w, h, main,
                                 reinterpret_cast<HMENU>(intptr_t(id)), GetModuleHandleW(nullptr),
                                 nullptr);
        SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
        return c;
    }
    void label(const wchar_t* s, int x, int y, int w = 170) { control(L"STATIC", s, x, y, w, 24); }
    HWND combo(const std::vector<std::wstring>& values, int selected, int x, int y, int w, int id) {
        auto c =
            control(L"COMBOBOX", L"", x, y, w, 260, id, CBS_DROPDOWNLIST | WS_TABSTOP | WS_VSCROLL);
        for (const auto& v : values)
            SendMessageW(c, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(v.c_str()));
        SendMessageW(c, CB_SETCURSEL, selected, 0);
        return c;
    }
    void update(int type, const std::string& s) {
        PostMessageW(main, WM_APP + 1, 0, reinterpret_cast<LPARAM>(new Update{type, s}));
    }
    Config config() {
        Config c;
        auto r = text(resolution);
        if (r == "Native") {
            c.width = c.height = 0;
        } else {
            auto p = r.find('x');
            c.width = std::stoi(r.substr(0, p));
            c.height = std::stoi(r.substr(p + 1));
        }
        c.fps = std::stoi(text(fps));
        c.bitrate = std::stoi(text(bitrate)) * 1000;
        c.codec = text(codec);
        c.monitor = std::stoi(text(monitor));
        c.audio = SendMessageW(audio, BM_GETCHECK, 0, 0) == BST_CHECKED;
        c.gaming = SendMessageW(gaming, BM_GETCHECK, 0, 0) == BST_CHECKED;
        c.overlay = SendMessageW(overlay, BM_GETCHECK, 0, 0) == BST_CHECKED;
        c.validate();
        return c;
    }
    void initialize() {
        font = CreateFontW(-16, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                           OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                           DEFAULT_PITCH, L"Segoe UI");
        title_font = CreateFontW(-26, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                 OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                 DEFAULT_PITCH, L"Segoe UI");
        auto title = control(L"STATIC", L"LANTERN", 26, 20, 300, 38);
        SendMessageW(title, WM_SETFONT, reinterpret_cast<WPARAM>(title_font), TRUE);
        label(L"Direct LAN game streaming", 26, 62, 400);
        label(L"HOST", 26, 104);
        control(L"BUTTON", L"Start hosting", 26, 132, 155, 34, ID_HOST, WS_TABSTOP);
        control(L"BUTTON", L"Stop", 193, 132, 100, 34, ID_STOP, WS_TABSTOP);
        label(L"Pairing code", 26, 180);
        pair = control(L"EDIT", L"Start hosting to generate a pairing code", 26, 206, 650, 30, 0,
                       ES_READONLY | ES_AUTOHSCROLL);
        control(L"BUTTON", L"Copy", 690, 206, 100, 30, ID_COPY, WS_TABSTOP);
        label(L"CLIENT", 26, 254);
        hosts = control(L"COMBOBOX", L"", 26, 282, 420, 180, 0,
                        CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP);
        control(L"BUTTON", L"Discover", 460, 282, 110, 30, ID_DISCOVER, WS_TABSTOP);
        label(L"Host IPv4 address", 26, 328);
        ip = control(L"EDIT", L"", 26, 354, 250, 30, 0, ES_AUTOHSCROLL | WS_TABSTOP);
        label(L"Host pairing code", 298, 328);
        code =
            control(L"EDIT", L"", 298, 354, 492, 30, 0, ES_AUTOHSCROLL | ES_PASSWORD | WS_TABSTOP);
        control(L"BUTTON", L"Connect", 26, 398, 155, 34, ID_CONNECT, WS_TABSTOP);
        control(L"BUTTON", L"Disconnect", 193, 398, 155, 34, ID_DISCONNECT, WS_TABSTOP);
        label(L"STREAM", 26, 458);
        label(L"Resolution", 26, 488);
        label(L"FPS", 270, 488);
        label(L"Codec", 402, 488);
        label(L"Monitor", 558, 488);
        resolution = combo({L"1280x720", L"1920x1080", L"2560x1440", L"3840x2160", L"Native"}, 1,
                           26, 514, 220, ID_RESOLUTION);
        fps = combo({L"30", L"60", L"90", L"120", L"144", L"165", L"180", L"240"}, 1, 270, 514, 110,
                    ID_FPS);
        codec = combo({L"h264", L"h265", L"av1"}, 0, 402, 514, 130, ID_CODEC);
        monitor = control(L"EDIT", L"0", 558, 514, 100, 28, ID_MONITOR, ES_NUMBER | WS_TABSTOP);
        label(L"Bitrate (Mbps)", 26, 558);
        slider =
            control(TRACKBAR_CLASSW, L"", 180, 553, 352, 34, ID_BITRATE, TBS_NOTICKS | WS_TABSTOP);
        SendMessageW(slider, TBM_SETRANGE, TRUE, MAKELPARAM(5, 500));
        SendMessageW(slider, TBM_SETPOS, TRUE, 50);
        bitrate = control(L"EDIT", L"50", 558, 554, 100, 28, ID_BITRATE, ES_NUMBER | WS_TABSTOP);
        audio = control(L"BUTTON", L"System audio", 26, 606, 165, 28, ID_AUDIO,
                        BS_AUTOCHECKBOX | WS_TABSTOP);
        SendMessageW(audio, BM_SETCHECK, BST_CHECKED, 0);
        gaming = control(L"BUTTON", L"Gaming input", 210, 606, 165, 28, ID_GAMING,
                         BS_AUTOCHECKBOX | WS_TABSTOP);
        SendMessageW(gaming, BM_SETCHECK, BST_CHECKED, 0);
        overlay = control(L"BUTTON", L"Statistics", 402, 606, 130, 28, ID_OVERLAY,
                          BS_AUTOCHECKBOX | WS_TABSTOP);
        SendMessageW(overlay, BM_SETCHECK, BST_CHECKED, 0);
        label(L"Release mouse", 558, 608, 130);
        release_key = combo({L"F8", L"F9", L"F10"}, 0, 690, 606, 100, ID_RELEASE);
        status = control(L"STATIC", L"Ready. No network connection is active.", 26, 662, 764, 46);
        stats = control(
            L"EDIT",
            L"Metrics appear after a stream connects.\r\nClick the video to capture input. F11 "
            L"toggles fullscreen.\r\nCtrl+Alt+Shift+Q or the release key frees the mouse.",
            26, 716, 764, 124, 0, ES_MULTILINE | ES_READONLY | WS_VSCROLL);
        Hooks hooks;
        hooks.video_handle = reinterpret_cast<uintptr_t>(stream);
        hooks.inject = native_inject;
        Events events;
        events.status = [this](const auto& s) { update(0, s); };
        events.pairing = [this](const auto& s) { update(1, s); };
        events.statistics = [this](const auto& s) { update(2, s); };
        events.connected = [this](bool b) { update(3, b ? "1" : "0"); };
        engine = std::make_unique<Engine>(hooks, events);
        stream_stats =
            CreateWindowExW(WS_EX_TRANSPARENT | WS_EX_LAYERED, L"STATIC", L"", WS_CHILD, 10, 10,
                            1050, 138, stream, nullptr, GetModuleHandleW(nullptr), nullptr);
        SendMessageW(stream_stats, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
        SetLayeredWindowAttributes(stream_stats, 0, 220, LWA_ALPHA);
        SetTimer(main, 1, 20, nullptr);
    }
    bool held(unsigned usage) { return (input.keys[usage / 8] & (1 << (usage % 8))) != 0; }
    void transmit(bool reliable) {
        ++input.sequence;
        engine->input(input, reliable);
    }
    void unlock() {
        if (captured) {
            captured = false;
            ClipCursor(nullptr);
            ReleaseCapture();
            while (cursor_hides-- > 0)
                ShowCursor(TRUE);
            cursor_hides = 0;
        }
        RAWINPUTDEVICE devices[] = {{1, 2, RIDEV_REMOVE, nullptr}, {1, 6, RIDEV_REMOVE, nullptr}};
        RegisterRawInputDevices(devices, 2, sizeof(RAWINPUTDEVICE));
        input.keys.fill(0);
        input.buttons = 0;
        if (engine)
            transmit(true);
    }
    void lock() {
        if (!client_connected)
            return;
        input.gaming = SendMessageW(gaming, BM_GETCHECK, 0, 0) == BST_CHECKED;
        SetFocus(stream);
        RAWINPUTDEVICE devices[] = {{1, 2, DWORD(input.gaming ? RIDEV_NOLEGACY : 0), stream},
                                    {1, 6, RIDEV_NOLEGACY, stream}};
        if (!RegisterRawInputDevices(devices, 2, sizeof(RAWINPUTDEVICE))) {
            update(0, "Raw input registration failed");
            return;
        }
        if (input.gaming) {
            captured = true;
            RECT rect;
            GetClientRect(stream, &rect);
            POINT points[] = {{rect.left, rect.top}, {rect.right, rect.bottom}};
            MapWindowPoints(stream, nullptr, points, 2);
            rect = {points[0].x, points[0].y, points[1].x, points[1].y};
            ClipCursor(&rect);
            SetCapture(stream);
            do {
                ++cursor_hides;
            } while (ShowCursor(FALSE) >= 0);
        }
    }
    void raw(LPARAM l) {
        if (!client_connected || GetFocus() != stream)
            return;
        UINT size = 0;
        GetRawInputData(reinterpret_cast<HRAWINPUT>(l), RID_INPUT, nullptr, &size,
                        sizeof(RAWINPUTHEADER));
        if (size > 4096)
            return;
        std::vector<uint8_t> buffer(size);
        if (GetRawInputData(reinterpret_cast<HRAWINPUT>(l), RID_INPUT, buffer.data(), &size,
                            sizeof(RAWINPUTHEADER)) != size)
            return;
        const auto* r = reinterpret_cast<const RAWINPUT*>(buffer.data());
        if (r->header.dwType == RIM_TYPEKEYBOARD) {
            const auto& k = r->data.keyboard;
            uint16_t scan = k.MakeCode | (k.Flags & RI_KEY_E0 ? 256 : 0);
            unsigned usage = scan_to_hid(scan);
            if (!usage)
                return;
            bool down = (k.Flags & RI_KEY_BREAK) == 0;
            input.key(usage, down);
            int release = 65 + int(SendMessageW(release_key, CB_GETCURSEL, 0, 0));
            if (down &&
                (int(usage) == release || (usage == 20 && (held(224) || held(228)) &&
                                           (held(225) || held(229)) && (held(226) || held(230))))) {
                unlock();
                return;
            }
            if (down && usage == 68) {
                input.key(usage, false);
                toggle_fullscreen();
                return;
            }
            transmit(true);
        } else if (r->header.dwType == RIM_TYPEMOUSE) {
            const auto& m = r->data.mouse;
            if (input.gaming && captured && !(m.usFlags & MOUSE_MOVE_ABSOLUTE)) {
                input.x += m.lLastX;
                input.y += m.lLastY;
            }
            bool buttons = false;
            for (int b = 0; b < 5; ++b) {
                if (m.usButtonFlags & (1 << (b * 2))) {
                    input.buttons |= uint8_t(1 << b);
                    buttons = true;
                }
                if (m.usButtonFlags & (2 << (b * 2))) {
                    input.buttons &= uint8_t(~(1 << b));
                    buttons = true;
                }
            }
            if (m.usButtonFlags & RI_MOUSE_WHEEL)
                input.wheel += SHORT(m.usButtonData);
            if (m.usButtonFlags & RI_MOUSE_HWHEEL)
                input.horizontal_wheel += SHORT(m.usButtonData);
            if (!input.gaming) {
                POINT p;
                GetCursorPos(&p);
                ScreenToClient(stream, &p);
                RECT rc;
                GetClientRect(stream, &rc);
                input.absolute_x =
                    uint16_t(std::clamp(p.x * 65535 / std::max(1L, rc.right), 0L, 65535L));
                input.absolute_y =
                    uint16_t(std::clamp(p.y * 65535 / std::max(1L, rc.bottom), 0L, 65535L));
            }
            transmit(false);
            if (buttons)
                transmit(true);
        }
    }
    void toggle_fullscreen() {
        if (!fullscreen) {
            GetWindowRect(stream, &windowed);
            auto h = MonitorFromWindow(stream, MONITOR_DEFAULTTONEAREST);
            MONITORINFO m{sizeof(m)};
            GetMonitorInfoW(h, &m);
            SetWindowLongPtrW(stream, GWL_STYLE, WS_POPUP | WS_VISIBLE);
            SetWindowPos(stream, HWND_TOP, m.rcMonitor.left, m.rcMonitor.top,
                         m.rcMonitor.right - m.rcMonitor.left, m.rcMonitor.bottom - m.rcMonitor.top,
                         SWP_FRAMECHANGED);
        } else {
            SetWindowLongPtrW(stream, GWL_STYLE, WS_OVERLAPPEDWINDOW | WS_VISIBLE);
            SetWindowPos(stream, nullptr, windowed.left, windowed.top,
                         windowed.right - windowed.left, windowed.bottom - windowed.top,
                         SWP_FRAMECHANGED | SWP_NOZORDER);
        }
        fullscreen = !fullscreen;
    }
    void command(int id) {
        try {
            switch (id) {
            case ID_HOST:
                unlock();
                engine->host(config());
                break;
            case ID_STOP:
            case ID_DISCONNECT:
                unlock();
                engine->stop();
                client_connected = false;
                ShowWindow(stream, SW_HIDE);
                SetWindowTextW(status, L"Stopped");
                break;
            case ID_CONNECT: {
                unlock();
                auto c = config();
                input = InputState{};
                input.gaming = c.gaming;
                ShowWindow(stream, SW_SHOW);
                engine->connect(text(ip), text(code), c);
                break;
            }
            case ID_COPY: {
                auto s = wide(text(pair));
                if (OpenClipboard(main)) {
                    EmptyClipboard();
                    auto h = GlobalAlloc(GMEM_MOVEABLE, (s.size() + 1) * sizeof(wchar_t));
                    if (h) {
                        auto* p = GlobalLock(h);
                        memcpy(p, s.c_str(), (s.size() + 1) * sizeof(wchar_t));
                        GlobalUnlock(h);
                        SetClipboardData(CF_UNICODETEXT, h);
                    }
                    CloseClipboard();
                }
                break;
            }
            case ID_DISCOVER:
                if (discover_worker.joinable())
                    discover_worker.join();
                discover_worker = std::thread([this] {
                    auto list = discover();
                    std::ostringstream s;
                    for (const auto& h : list)
                        s << h.ip << ' ' << h.port << ' ' << h.name << '\n';
                    update(4, s.str());
                });
                break;
            case ID_GAMING:
                unlock();
                break;
            case ID_OVERLAY: {
                bool show = SendMessageW(overlay, BM_GETCHECK, 0, 0) == BST_CHECKED;
                ShowWindow(stats, show ? SW_SHOW : SW_HIDE);
                ShowWindow(stream_stats, show ? SW_SHOW : SW_HIDE);
                break;
            }
            }
        } catch (const std::exception& e) {
            SetWindowTextW(status, wide(e.what()).c_str());
        }
    }
    ~WindowApp() {
        unlock();
        engine.reset();
        if (discover_worker.joinable())
            discover_worker.join();
        DeleteObject(font);
        DeleteObject(title_font);
        DeleteObject(background);
        DeleteObject(field);
    }
};
static WindowApp* app = nullptr;
static LRESULT CALLBACK procedure(HWND h, UINT msg, WPARAM w, LPARAM l) {
    if (!app)
        return DefWindowProcW(h, msg, w, l);
    if (h == app->stream) {
        switch (msg) {
        case WM_CTLCOLORSTATIC:
            SetTextColor(reinterpret_cast<HDC>(w), RGB(222, 228, 237));
            SetBkColor(reinterpret_cast<HDC>(w), RGB(30, 35, 43));
            return reinterpret_cast<LRESULT>(app->field);
        case WM_INPUT:
            app->raw(l);
            return DefWindowProcW(h, msg, w, l);
        case WM_LBUTTONDOWN:
            app->lock();
            return 0;
        case WM_KILLFOCUS:
            app->unlock();
            return 0;
        case WM_CLOSE:
            app->unlock();
            app->engine->stop();
            app->client_connected = false;
            ShowWindow(h, SW_HIDE);
            return 0;
        case WM_ERASEBKGND: {
            RECT r;
            GetClientRect(h, &r);
            FillRect(reinterpret_cast<HDC>(w), &r, app->background);
            return 1;
        }
        }
        return DefWindowProcW(h, msg, w, l);
    }
    switch (msg) {
    case WM_COMMAND:
        if (HIWORD(w) == CBN_SELCHANGE && reinterpret_cast<HWND>(l) == app->hosts) {
            auto i = SendMessageW(app->hosts, CB_GETCURSEL, 0, 0);
            if (i >= 0 && size_t(i) < app->discovered.size())
                SetWindowTextW(app->ip, wide(app->discovered[i].ip).c_str());
        } else if (HIWORD(w) == BN_CLICKED)
            app->command(LOWORD(w));
        return 0;
    case WM_HSCROLL:
        if (reinterpret_cast<HWND>(l) == app->slider)
            SetWindowTextW(app->bitrate,
                           std::to_wstring(SendMessageW(app->slider, TBM_GETPOS, 0, 0)).c_str());
        return 0;
    case WM_TIMER:
        if (app->client_connected && now_us() - app->last_heartbeat > 50000) {
            app->transmit(true);
            app->transmit(false);
            app->last_heartbeat = now_us();
        }
        return 0;
    case WM_APP + 1: {
        std::unique_ptr<Update> u(reinterpret_cast<Update*>(l));
        if (u->type == 0)
            SetWindowTextW(app->status, wide(u->text).c_str());
        else if (u->type == 1)
            SetWindowTextW(app->pair, wide(u->text).c_str());
        else if (u->type == 2) {
            SetWindowTextW(app->stats, wide(u->text).c_str());
            SetWindowTextW(app->stream_stats, wide(u->text).c_str());
            if (SendMessageW(app->overlay, BM_GETCHECK, 0, 0) == BST_CHECKED)
                SetWindowPos(app->stream_stats, HWND_TOP, 10, 10, 1050, 138, SWP_SHOWWINDOW);
        } else if (u->type == 3) {
            app->client_connected = u->text == "1";
            if (!app->client_connected)
                app->unlock();
        } else if (u->type == 4) {
            app->discovered.clear();
            SendMessageW(app->hosts, CB_RESETCONTENT, 0, 0);
            std::istringstream s(u->text);
            std::string ip, name;
            unsigned port;
            while (s >> ip >> port) {
                std::getline(s, name);
                app->discovered.push_back({ip, name, uint16_t(port)});
                auto label = wide(name + "  " + ip);
                SendMessageW(app->hosts, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label.c_str()));
            }
            if (app->discovered.empty())
                SetWindowTextW(app->status, L"No hosts found. Enter a LAN IPv4 address manually.");
        }
        return 0;
    }
    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLOREDIT:
    case WM_CTLCOLORLISTBOX: {
        auto dc = reinterpret_cast<HDC>(w);
        SetTextColor(dc, RGB(222, 228, 237));
        SetBkColor(dc, msg == WM_CTLCOLORSTATIC ? RGB(18, 21, 26) : RGB(30, 35, 43));
        return reinterpret_cast<LRESULT>(msg == WM_CTLCOLORSTATIC ? app->background : app->field);
    }
    case WM_ERASEBKGND: {
        RECT r;
        GetClientRect(h, &r);
        FillRect(reinterpret_cast<HDC>(w), &r, app->background);
        return 1;
    }
    case WM_CLOSE:
        app->unlock();
        app->engine->stop();
        DestroyWindow(h);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, msg, w, l);
}
int native_app() {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    INITCOMMONCONTROLSEX init{sizeof(init), ICC_BAR_CLASSES};
    InitCommonControlsEx(&init);
    WindowApp instance;
    app = &instance;
    WNDCLASSW cls{};
    cls.lpfnWndProc = procedure;
    cls.hInstance = GetModuleHandleW(nullptr);
    cls.lpszClassName = L"LanternNative";
    cls.hCursor = LoadCursor(nullptr, IDC_ARROW);
    RegisterClassW(&cls);
    instance.main = CreateWindowExW(
        0, cls.lpszClassName, L"Lantern", WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
        CW_USEDEFAULT, CW_USEDEFAULT, 836, 906, nullptr, nullptr, cls.hInstance, nullptr);
    instance.stream = CreateWindowExW(
        0, cls.lpszClassName, L"Lantern stream — click to capture • F8 releases • F11 fullscreen",
        WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, 1280, 750, nullptr, nullptr,
        cls.hInstance, nullptr);
    BOOL dark = TRUE;
    DwmSetWindowAttribute(instance.main, 20, &dark, sizeof(dark));
    DwmSetWindowAttribute(instance.stream, 20, &dark, sizeof(dark));
    instance.initialize();
    ShowWindow(instance.main, SW_SHOW);
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    app = nullptr;
    return 0;
}
} // namespace lantern
