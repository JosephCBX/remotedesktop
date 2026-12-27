#include "lantern/app.hpp"
#include "lantern/keymap.hpp"
#include "lantern/preferences.hpp"
#include "cursor_windows.hpp"
#include "windows_update.hpp"
#include <algorithm>
#include <charconv>
#include <commctrl.h>
#include <dwmapi.h>
#include <iomanip>
#include <shellapi.h>
#include <shobjidl.h>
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
    } else if (d.move_absolute)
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
    ID_NEW_CODE,
    ID_ALLOW_DEVICE,
    ID_DENY_DEVICE,
    ID_DISCONNECT,
    ID_RESOLUTION,
    ID_FPS,
    ID_BITRATE,
    ID_CODEC,
    ID_MONITOR,
    ID_AUDIO,
    ID_ADAPTIVE,
    ID_GAMING,
    ID_OVERLAY,
    ID_RELEASE,
    ID_PASTE_INVITE,
    ID_STARTUP,
    ID_RESET_PAIRING,
    ID_FORGET_HOST,
    ID_VIRTUAL_CURSOR,
    ID_CHECK_UPDATES,
    ID_TRAY_OPEN,
    ID_TRAY_QUIT,
    ID_TABS
};
struct Update {
    int type;
    std::string text;
    uint64_t request = 0;
    std::vector<Discovered> nearby;
    std::optional<ConnectionDetails> connection;
    uint64_t session = 0;
    CursorPosition cursor;
};
struct SavedHost {
    ConnectionDetails connection;
    std::string name;
};
class WindowApp {
  public:
    enum class Page { Connect, Host };
    enum class PointerMode { Desktop, Virtual, Gaming };
    static constexpr UINT_PTR settings_timer = 2;
    static constexpr UINT_PTR update_timer = 3;
    static constexpr UINT update_interval_ms = 24 * 60 * 60 * 1000;
    static constexpr UINT tray_message = WM_APP + 4;
    static constexpr UINT reopen_message = WM_APP + 5;
    static constexpr auto window_class = L"LanternNative";
    HWND stream_stats = nullptr, main = nullptr, stream = nullptr, status = nullptr,
         stats = nullptr, pair = nullptr, ip = nullptr, code = nullptr, hosts = nullptr,
         saved_hosts = nullptr, approval = nullptr,
         resolution = nullptr, fps = nullptr, bitrate = nullptr, slider = nullptr, codec = nullptr,
         monitor = nullptr, audio = nullptr, gaming = nullptr, overlay = nullptr,
         release_key = nullptr, network_buffer = nullptr, host_fps = nullptr,
         host_bitrate = nullptr, host_audio = nullptr, startup = nullptr, adaptive = nullptr;
    HWND tabs = nullptr, virtual_cursor = nullptr, cursor_option = nullptr;
    HFONT font = nullptr, title_font = nullptr, section_font = nullptr;
    HBRUSH background = CreateSolidBrush(RGB(14, 18, 29)),
           field = CreateSolidBrush(RGB(29, 38, 57)),
           header = CreateSolidBrush(RGB(22, 29, 48)),
           accent = CreateSolidBrush(RGB(165, 178, 255));
    std::unique_ptr<Engine> engine;
    std::thread discover_worker;
    std::thread update_worker;
    bool checking_updates = false, update_requested = false, closing = false;
    UINT taskbar_created = 0;
    bool tray_registered = false, tray_version_4 = false;
    std::string available_update, offered_update;
    bool discovering = false, joining = false, input_active = false, desktop_position = false;
    bool hosting = false;
    bool remote_viewer_connected = false;
    uint64_t session = 1;
    std::optional<ConnectionDetails> pending_connection;
    std::string host_pairing, forgotten_fingerprint;
    uint64_t approval_request = 0, code_expires = 0;
    uint16_t hosting_port = 47990;
    InputState input;
    bool captured = false, client_connected = false, fullscreen = false;
    bool have_statistics = false;
    std::string host_statistics;
    std::string saved_stream_settings;
    bool stream_settings_dirty = false, stream_settings_ready = false;
    int last_bitrate = 0;
    int cursor_hides = 0;
    SIZE video_size{};
    POINT cursor_position{};
    CursorPosition host_cursor;
    CursorShape drawn_cursor = CursorShape::Hidden;
    POINT cursor_hotspot{1, 1};
    HCURSOR cursor_image = nullptr;
    bool cursor_visible = false;
    static constexpr int cursor_size = 32;
    static constexpr COLORREF cursor_key = RGB(255, 0, 255);
    RECT windowed{};
    uint64_t last_heartbeat = 0;
    std::vector<Discovered> discovered;
    std::vector<SavedHost> saved_devices;
    static constexpr auto saved_prefix = "saved-device/";
    std::optional<Page> building_page;
    std::array<std::vector<HWND>, 2> page_controls;
    NOTIFYICONDATAW tray_icon() const {
        NOTIFYICONDATAW icon{};
        icon.cbSize = sizeof(icon);
        icon.hWnd = main;
        icon.uID = 1;
        return icon;
    }
    bool add_tray_icon() {
        if (tray_registered)
            return true;
        auto icon = tray_icon();
        icon.uFlags = NIF_ICON | NIF_TIP | NIF_MESSAGE | NIF_SHOWTIP;
        icon.uCallbackMessage = tray_message;
        icon.hIcon = reinterpret_cast<HICON>(GetClassLongPtrW(main, GCLP_HICONSM));
        if (!icon.hIcon)
            icon.hIcon = reinterpret_cast<HICON>(GetClassLongPtrW(main, GCLP_HICON));
        wcscpy_s(icon.szTip, std::size(icon.szTip), L"Lantern");
        tray_registered = Shell_NotifyIconW(NIM_ADD, &icon) != FALSE;
        if (tray_registered) {
            icon.uVersion = NOTIFYICON_VERSION_4;
            tray_version_4 = Shell_NotifyIconW(NIM_SETVERSION, &icon) != FALSE;
        }
        return tray_registered;
    }
    void restore_window() {
        if (closing)
            return;
        ShowWindow(main, IsIconic(main) ? SW_RESTORE : SW_SHOW);
        SetForegroundWindow(main);
    }
    void hide_to_tray() {
        flush_stream_settings();
        if (add_tray_icon())
            ShowWindow(main, SW_HIDE);
        else
            SetWindowTextW(status, L"The Windows tray is unavailable. Lantern is still open.");
    }
    void recreate_tray_icon() {
        tray_registered = false;
        if (!closing && !add_tray_icon() && !IsWindowVisible(main))
            restore_window();
    }
    void quit() {
        if (closing)
            return;
        closing = true;
        if (tray_registered) {
            auto icon = tray_icon();
            Shell_NotifyIconW(NIM_DELETE, &icon);
            tray_registered = false;
        }
        flush_stream_settings();
        unlock();
        if (engine)
            engine->stop();
        DestroyWindow(stream);
        DestroyWindow(main);
    }
    void tray_action(WPARAM location, LPARAM message) {
        if (closing)
            return;
        const auto event = tray_version_4 ? LOWORD(message) : UINT(message);
        if (event == NIN_SELECT || event == NIN_KEYSELECT ||
            (!tray_version_4 && event == WM_LBUTTONDBLCLK)) {
            restore_window();
            return;
        }
        if (event != WM_CONTEXTMENU && (tray_version_4 || event != WM_RBUTTONUP))
            return;
        auto menu = CreatePopupMenu();
        if (!menu)
            return;
        AppendMenuW(menu, MF_STRING, ID_TRAY_OPEN, L"Open Lantern");
        AppendMenuW(menu, MF_STRING, ID_CHECK_UPDATES, L"Check for updates");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, ID_TRAY_QUIT, L"Quit Lantern");
        SetMenuDefaultItem(menu, ID_TRAY_OPEN, FALSE);
        POINT point{GET_X_LPARAM(location), GET_Y_LPARAM(location)};
        if (!tray_version_4 || (point.x == -1 && point.y == -1))
            GetCursorPos(&point);
        SetForegroundWindow(main);
        const auto selection = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_NONOTIFY,
                                               point.x, point.y, 0, main, nullptr);
        DestroyMenu(menu);
        PostMessageW(main, WM_NULL, 0, 0);
        switch (selection) {
        case ID_TRAY_OPEN:
            restore_window();
            break;
        case ID_CHECK_UPDATES:
            restore_window();
            check_updates(true);
            break;
        case ID_TRAY_QUIT:
            quit();
            break;
        default: {
            auto icon = tray_icon();
            Shell_NotifyIconW(NIM_SETFOCUS, &icon);
            break;
        }
        }
    }
    HWND control(const wchar_t* cls, const wchar_t* label, int x, int y, int w, int h, int id = 0,
                 DWORD style = 0) {
        if (std::wstring_view(cls) == L"BUTTON" && (style & BS_TYPEMASK) == BS_PUSHBUTTON)
            style |= BS_OWNERDRAW;
        auto c = CreateWindowExW(std::wstring_view(cls) == L"EDIT" ? WS_EX_CLIENTEDGE : 0, cls,
                                 label, WS_CHILD | (building_page ? 0 : WS_VISIBLE) | style, x, y,
                                 w, h, main, reinterpret_cast<HMENU>(intptr_t(id)),
                                 GetModuleHandleW(nullptr), nullptr);
        SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
        if (building_page)
            page_controls[static_cast<size_t>(*building_page)].push_back(c);
        return c;
    }
    static constexpr auto statistics_hint =
        L"Statistics appear here and in the stream while connected.\r\n"
        L"Click the stream to capture input. F11 toggles fullscreen. F8 releases the mouse.";
    void position_statistics() {
        if (!stream_stats)
            return;
        if (!client_connected || !have_statistics || !IsWindowVisible(stream) || IsIconic(stream) ||
            SendMessageW(overlay, BM_GETCHECK, 0, 0) != BST_CHECKED) {
            ShowWindow(stream_stats, SW_HIDE);
            return;
        }
        RECT viewport{};
        GetClientRect(stream, &viewport);
        if (viewport.right <= 20 || viewport.bottom <= 20) {
            ShowWindow(stream_stats, SW_HIDE);
            return;
        }
        POINT origin{10, 10};
        ClientToScreen(stream, &origin);
        SetWindowPos(stream_stats, nullptr, origin.x, origin.y, std::min(760L, viewport.right - 20),
                     std::min(175L, viewport.bottom - 20),
                     SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_SHOWWINDOW);
    }
    void display_statistics(const std::string& report) {
        constexpr std::string_view client_heading = "\n\nClient:\n";
        const auto client = report.find(client_heading);
        if (client != std::string::npos)
            host_statistics = report.substr(0, client + client_heading.size());
        const auto summary = client == std::string::npos ? report
                                                         : report.substr(client + client_heading.size());
        auto lines = wide(host_statistics + summary);
        for (size_t at = 0; (at = lines.find(L'\n', at)) != std::wstring::npos; at += 2)
            lines.insert(at, 1, L'\r');
        SetWindowTextW(stats, lines.c_str());
        SetWindowTextW(stream_stats, wide(summary).c_str());
        have_statistics = true;
        position_statistics();
    }
    void set_connected(bool connected) {
        client_connected = connected;
        EnableWindow(GetDlgItem(main, ID_CONNECT), !connected);
        EnableWindow(GetDlgItem(main, ID_DISCONNECT), connected);
        if (!connected) {
            host_cursor = {};
            unlock();
            have_statistics = false;
            host_statistics.clear();
            SetWindowTextW(stats, statistics_hint);
            ShowWindow(stream, SW_HIDE);
        }
        position_statistics();
    }
    void set_hosting(bool active) {
        hosting = active;
        EnableWindow(GetDlgItem(main, ID_HOST), !active);
        EnableWindow(GetDlgItem(main, ID_STOP), active);
        if (!active) {
            remote_viewer_connected = false;
            host_pairing.clear();
            code_expires = 0;
            set_pairing_request(0, {});
            SetWindowTextW(pair, L"Start hosting to pair a device.");
            EnableWindow(GetDlgItem(main, ID_COPY), FALSE);
        }
    }
    void stop_session() {
        set_connected(false);
        engine->stop();
        ++session;
        joining = false;
        pending_connection.reset();
        set_hosting(false);
    }
    void select_page() {
        const auto visible = TabCtrl_GetCurSel(tabs);
        InvalidateRect(tabs, nullptr, FALSE);
        auto batch = BeginDeferWindowPos(int(page_controls[0].size() + page_controls[1].size()));
        for (int page = 0; batch && page < int(page_controls.size()); ++page) {
            for (auto control : page_controls[page]) {
                const UINT visibility = page == visible ? SWP_SHOWWINDOW : SWP_HIDEWINDOW;
                batch = DeferWindowPos(batch, control, nullptr, 0, 0, 0, 0,
                                       SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE |
                                           visibility);
                if (!batch)
                    break;
            }
        }
        if (batch && EndDeferWindowPos(batch))
            return;
        for (int page = 0; page < int(page_controls.size()); ++page)
            for (auto control : page_controls[page])
                ShowWindow(control, page == visible ? SW_SHOWNA : SW_HIDE);
    }
    void draw_tab(const DRAWITEMSTRUCT& item) {
        RECT box = item.rcItem;
        const bool selected = int(item.itemID) == TabCtrl_GetCurSel(tabs);
        FillRect(item.hDC, &box, selected ? field : header);
        SetBkMode(item.hDC, TRANSPARENT);
        SetTextColor(item.hDC, selected ? RGB(243, 249, 248) : RGB(174, 183, 198));
        auto previous_font = SelectObject(item.hDC, section_font);
        const auto* caption = item.itemID == 0 ? L"Connect" : L"Host";
        DrawTextW(item.hDC, caption, -1, &box, DT_CENTER | DT_SINGLELINE | DT_VCENTER);
        SelectObject(item.hDC, previous_font);
        if (selected) {
            const RECT underline{box.left + 8, box.bottom - 3, box.right - 8, box.bottom - 1};
            FillRect(item.hDC, &underline, accent);
            if (GetFocus() == tabs) {
                InflateRect(&box, -4, -4);
                DrawFocusRect(item.hDC, &box);
            }
        }
    }
    static LRESULT CALLBACK paint_tabs(HWND window, UINT msg, WPARAM w, LPARAM l, UINT_PTR subclass,
                                       DWORD_PTR context) {
        auto* view = reinterpret_cast<WindowApp*>(context);
        switch (msg) {
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT: {
            PAINTSTRUCT paint{};
            const auto dc = BeginPaint(window, &paint);
            RECT bounds{};
            GetClientRect(window, &bounds);
            FillRect(dc, &bounds, view->header);
            const int count = TabCtrl_GetItemCount(window);
            for (int index = 0; index < count; ++index) {
                DRAWITEMSTRUCT item{};
                item.hDC = dc;
                item.itemID = UINT(index);
                if (TabCtrl_GetItemRect(window, index, &item.rcItem))
                    view->draw_tab(item);
            }
            EndPaint(window, &paint);
            return 0;
        }
        case WM_SETFOCUS:
        case WM_KILLFOCUS:
            InvalidateRect(window, nullptr, FALSE);
            break;
        case WM_NCDESTROY:
            RemoveWindowSubclass(window, paint_tabs, subclass);
            break;
        }
        return DefSubclassProc(window, msg, w, l);
    }
    static LRESULT CALLBACK paint_cursor(HWND window, UINT msg, WPARAM w, LPARAM l,
                                         UINT_PTR subclass, DWORD_PTR context) {
        switch (msg) {
        case WM_NCHITTEST:
            return HTTRANSPARENT;
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT: {
            PAINTSTRUCT paint{};
            const auto dc = BeginPaint(window, &paint);
            SetBkColor(dc, cursor_key);
            ExtTextOutW(dc, 0, 0, ETO_OPAQUE, &paint.rcPaint, L"", 0, nullptr);
            const auto* app = reinterpret_cast<WindowApp*>(context);
            if (app->cursor_image) {
                DrawIconEx(dc, 0, 0, app->cursor_image, cursor_size, cursor_size, 0, nullptr,
                           DI_NORMAL);
            } else {
                const POINT arrow[]{{1, 1}, {1, 19}, {6, 15}, {9, 22}, {12, 21},
                                    {9, 14}, {16, 14}};
                const auto old_pen = SelectObject(dc, GetStockObject(BLACK_PEN));
                const auto old_brush = SelectObject(dc, GetStockObject(WHITE_BRUSH));
                Polygon(dc, arrow, int(std::size(arrow)));
                SelectObject(dc, old_brush);
                SelectObject(dc, old_pen);
            }
            EndPaint(window, &paint);
            return 0;
        }
        case WM_NCDESTROY:
            RemoveWindowSubclass(window, paint_cursor, subclass);
            break;
        }
        return DefSubclassProc(window, msg, w, l);
    }
    static LRESULT CALLBACK paint_statistics(HWND window, UINT msg, WPARAM w, LPARAM l,
                                             UINT_PTR subclass, DWORD_PTR context) {
        auto* app = reinterpret_cast<WindowApp*>(context);
        switch (msg) {
        case WM_NCHITTEST:
            return HTTRANSPARENT;
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT: {
            PAINTSTRUCT paint{};
            const auto dc = BeginPaint(window, &paint);
            RECT bounds{};
            GetClientRect(window, &bounds);
            FillRect(dc, &bounds, app->background);
            InflateRect(&bounds, -10, -8);
            SetBkMode(dc, TRANSPARENT);
            SetTextColor(dc, RGB(243, 246, 255));
            const auto previous = SelectObject(dc, app->font);
            std::wstring report(GetWindowTextLengthW(window) + 1, L'\0');
            const auto length = GetWindowTextW(window, report.data(), int(report.size()));
            DrawTextW(dc, report.data(), length, &bounds, DT_WORDBREAK | DT_NOPREFIX);
            SelectObject(dc, previous);
            EndPaint(window, &paint);
            return 0;
        }
        case WM_SETTEXT: {
            const auto result = DefSubclassProc(window, msg, w, l);
            InvalidateRect(window, nullptr, FALSE);
            return result;
        }
        case WM_NCDESTROY:
            RemoveWindowSubclass(window, paint_statistics, subclass);
            break;
        }
        return DefSubclassProc(window, msg, w, l);
    }
    void draw_button(const DRAWITEMSTRUCT& item) {
        const bool primary = item.CtlID == ID_CONNECT || item.CtlID == ID_HOST ||
                             item.CtlID == ID_NEW_CODE || item.CtlID == ID_ALLOW_DEVICE;
        const bool disabled = item.itemState & ODS_DISABLED;
        const bool pressed = item.itemState & ODS_SELECTED;
        const COLORREF fill = disabled  ? RGB(29, 38, 57)
                              : primary ? (pressed ? RGB(127, 147, 241) : RGB(165, 178, 255))
                                        : (pressed ? RGB(53, 64, 97) : RGB(34, 44, 68));
        FillRect(item.hDC, &item.rcItem, background);
        auto brush = CreateSolidBrush(fill);
        auto pen =
            CreatePen(PS_SOLID, 1, primary && !disabled ? RGB(185, 195, 255) : RGB(66, 80, 113));
        auto previous_brush = SelectObject(item.hDC, brush);
        auto previous_pen = SelectObject(item.hDC, pen);
        const RECT box = item.rcItem;
        RoundRect(item.hDC, box.left, box.top, box.right, box.bottom, 10, 10);
        SelectObject(item.hDC, previous_pen);
        SelectObject(item.hDC, previous_brush);
        DeleteObject(pen);
        DeleteObject(brush);
        SetBkMode(item.hDC, TRANSPARENT);
        SetTextColor(item.hDC, disabled  ? RGB(151, 159, 172)
                              : primary ? RGB(15, 23, 54)
                                        : RGB(243, 246, 255));
        auto previous_font = SelectObject(item.hDC, font);
        wchar_t caption[100]{};
        GetWindowTextW(item.hwndItem, caption, int(std::size(caption)));
        RECT drawing = box;
        DrawTextW(item.hDC, caption, -1, &drawing, DT_SINGLELINE | DT_CENTER | DT_VCENTER);
        SelectObject(item.hDC, previous_font);
        if (item.itemState & ODS_FOCUS) {
            InflateRect(&drawing, -4, -4);
            DrawFocusRect(item.hDC, &drawing);
        }
    }
    void label(const wchar_t* s, int x, int y, int w = 170) { control(L"STATIC", s, x, y, w, 24); }
    void section(const wchar_t* caption, int y) {
        auto label = control(L"STATIC", caption, 26, y, 350, 26);
        SendMessageW(label, WM_SETFONT, reinterpret_cast<WPARAM>(section_font), TRUE);
    }
    HWND combo(const std::vector<std::wstring>& values, int selected, int x, int y, int w, int id) {
        auto c =
            control(L"COMBOBOX", L"", x, y, w, 260, id, CBS_DROPDOWNLIST | WS_TABSTOP | WS_VSCROLL);
        for (const auto& v : values)
            SendMessageW(c, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(v.c_str()));
        SendMessageW(c, CB_SETCURSEL, selected, 0);
        return c;
    }
    void update(int type, const std::string& s) {
        post_session_update({type, s});
    }
    void post_session_update(Update change) {
        change.session = session;
        post_update(std::move(change));
    }
    void post_update(Update change) {
        auto message = std::make_unique<Update>(std::move(change));
        if (PostMessageW(main, WM_APP + 1, 0, reinterpret_cast<LPARAM>(message.get())))
            message.release();
    }
    void check_updates(bool requested) {
        if (checking_updates)
            return;
        if (requested && !available_update.empty()) {
            offer_update(true);
            return;
        }
        if (update_worker.joinable())
            update_worker.join();
        checking_updates = true;
        update_requested = requested;
        auto button = GetDlgItem(main, ID_CHECK_UPDATES);
        SetWindowTextW(button, L"Checking for updates…");
        EnableWindow(button, FALSE);
        try {
            update_worker = std::thread([this] {
                try {
                    auto version = check_windows_update();
                    post_update({9, version.value_or("")});
                } catch (const std::exception& e) {
                    post_update({10, e.what()});
                }
            });
        } catch (const std::exception& e) {
            finish_update_check({}, e.what());
        }
    }
    void offer_update(bool requested) {
        if (closing || available_update.empty() ||
            (!requested && (GetForegroundWindow() != main || joining || remote_viewer_connected ||
                            offered_update == available_update)))
            return;
        offered_update = available_update;
        const auto prompt = wide("Lantern " + available_update +
                                 " is available. Download the installer from GitHub?");
        if (MessageBoxW(main, prompt.c_str(), L"Lantern update", MB_YESNO | MB_ICONINFORMATION) == IDYES) {
            const auto download = windows_update_download(available_update);
            if (reinterpret_cast<INT_PTR>(ShellExecuteW(main, L"open", download.c_str(), nullptr,
                                                       nullptr, SW_SHOWNORMAL)) <= 32)
                SetWindowTextW(status, L"Windows could not open the update download.");
        }
    }
    void finish_update_check(std::string version, const std::string& error) {
        checking_updates = false;
        const auto requested = update_requested;
        update_requested = false;
        if (error.empty())
            available_update = std::move(version);
        auto button = GetDlgItem(main, ID_CHECK_UPDATES);
        SetWindowTextW(button, available_update.empty() ? L"Check for updates"
                                                       : L"Update available…");
        EnableWindow(button, TRUE);
        if (!available_update.empty())
            offer_update(requested);
        else if (requested)
            SetWindowTextW(status, error.empty() ? L"Lantern is up to date." : wide(error).c_str());
    }
    static int selected(HWND combo_box) {
        return int(SendMessageW(combo_box, CB_GETCURSEL, 0, 0));
    }
    void select_saved_host(int index) {
        SendMessageW(saved_hosts, CB_SETCURSEL, index, 0);
        SendMessageW(hosts, CB_SETCURSEL, -1, 0);
        const bool valid = index >= 0 && size_t(index) < saved_devices.size();
        EnableWindow(GetDlgItem(main, ID_FORGET_HOST), valid);
        if (valid) {
            SetWindowTextW(ip, wide(saved_devices[index].connection.endpoint()).c_str());
            SetWindowTextW(code, L"");
        }
    }
    void select_nearby_host(int index) {
        select_saved_host(-1);
        SendMessageW(hosts, CB_SETCURSEL, index, 0);
        if (index >= 0 && size_t(index) < discovered.size()) {
            const auto& host = discovered[index];
            SetWindowTextW(ip, wide(host.ip + ":" + std::to_string(host.port)).c_str());
        }
    }
    void refresh_saved_hosts(std::string preferred = {}) {
        saved_devices.clear();
        if (auto last = read_secret("last-host"); last && preferred.empty())
            preferred = connection_details("", *last).pairing.substr(0, 64);
        for (const auto& [fingerprint, entry] : list_secrets(saved_prefix)) {
            try {
                const auto separator = entry.find('\n');
                auto connection = connection_details("", entry.substr(0, separator));
                if (connection.pairing.substr(0, 64) != fingerprint)
                    continue;
                auto name = separator == std::string::npos ? connection.ip : entry.substr(separator + 1);
                saved_devices.push_back({std::move(connection), std::move(name)});
            } catch (const std::exception&) {
                // A damaged entry should not prevent opening the rest of the saved devices.
            }
        }
        std::sort(saved_devices.begin(), saved_devices.end(), [](const auto& a, const auto& b) {
            return a.name < b.name;
        });
        SendMessageW(saved_hosts, CB_RESETCONTENT, 0, 0);
        int index_to_select = -1;
        for (size_t index = 0; index < saved_devices.size(); ++index) {
            const auto& device = saved_devices[index];
            const auto label = wide(device.name + " · " + device.connection.ip);
            SendMessageW(saved_hosts, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label.c_str()));
            if (device.connection.pairing.starts_with(preferred) && !preferred.empty())
                index_to_select = int(index);
        }
        if (saved_devices.empty()) {
            SendMessageW(saved_hosts, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"No saved devices yet"));
            EnableWindow(saved_hosts, FALSE);
        } else {
            EnableWindow(saved_hosts, TRUE);
            if (index_to_select < 0)
                index_to_select = 0;
        }
        select_saved_host(index_to_select);
    }
    void save_connected_device(const ConnectionDetails& details) {
        const auto fingerprint = details.pairing.substr(0, 64);
        if (fingerprint == forgotten_fingerprint)
            return;
        const auto key = std::string(saved_prefix) + fingerprint;
        auto name = details.ip;
        const auto current = read_secret(key);
        if (current) {
            auto separator = current->find('\n');
            if (separator != std::string::npos)
                name = current->substr(separator + 1);
        }
        for (const auto& host : discovered)
            if (host.fingerprint == fingerprint && host.ip == details.ip && !host.name.empty()) {
                name = host.name;
                break;
            }
        const auto entry = details.invite() + "\n" + name;
        if (current != entry)
            save_secret(key, entry);
        remember_connection(details);
        refresh_saved_hosts(fingerprint);
    }
    void set_pairing_request(uint64_t request, const std::string& check) {
        approval_request = request;
        SetWindowTextW(approval, request ? wide("Match " + check + " on the other PC before allowing.").c_str()
                                         : L"");
        EnableWindow(GetDlgItem(main, ID_ALLOW_DEVICE), request != 0);
        EnableWindow(GetDlgItem(main, ID_DENY_DEVICE), request != 0);
        EnableWindow(GetDlgItem(main, ID_NEW_CODE), !request && !host_pairing.empty());
        if (request) {
            code_expires = 0;
            SetWindowTextW(pair, L"Pairing request received");
            TabCtrl_SetCurSel(tabs, int(Page::Host));
            select_page();
            FLASHWINFO flash{sizeof(flash), main, FLASHW_TRAY, 3, 0};
            FlashWindowEx(&flash);
        } else if (!host_pairing.empty()) {
            SetWindowTextW(pair, L"Generate a 4-digit code to pair another PC.");
        }
    }
    SIZE display_resolution() const {
        MONITORINFO info{sizeof(info)};
        if (!GetMonitorInfoW(MonitorFromWindow(main, MONITOR_DEFAULTTONEAREST), &info))
            return {1920, 1080};
        const auto& rect = info.rcMonitor;
        const LONG width = rect.right - rect.left, height = rect.bottom - rect.top;
        if (width <= 0 || height <= 0)
            return {1920, 1080};
        const double scale = std::min({1.0, 3840.0 / width, 2160.0 / height});
        return {std::max(160L, LONG(width * scale) & ~1L),
                std::max(64L, LONG(height * scale) & ~1L)};
    }
    static bool checked(HWND checkbox) {
        return SendMessageW(checkbox, BM_GETCHECK, 0, 0) == BST_CHECKED;
    }
    static void check(HWND checkbox, bool enabled) {
        SendMessageW(checkbox, BM_SETCHECK, enabled ? BST_CHECKED : BST_UNCHECKED, 0);
    }
    PointerMode pointer_mode() const {
        if (checked(gaming))
            return PointerMode::Gaming;
        return checked(cursor_option) ? PointerMode::Virtual : PointerMode::Desktop;
    }
    void select_pointer_mode(PointerMode mode) {
        check(gaming, mode == PointerMode::Gaming);
        check(cursor_option, virtual_cursor && mode == PointerMode::Virtual);
    }
    auto stream_combos() const {
        return std::array{resolution, fps, codec, network_buffer, release_key};
    }
    std::optional<int> entered_bitrate() const {
        const auto value = text(bitrate);
        int rate = 0;
        const auto end = value.data() + value.size();
        const auto parsed = std::from_chars(value.data(), end, rate);
        if (parsed.ec != std::errc{} || parsed.ptr != end || rate < 5 || rate > 500)
            return {};
        return rate;
    }
    void set_bitrate(int rate) {
        last_bitrate = rate;
        SetWindowTextW(bitrate, std::to_wstring(rate).c_str());
        SendMessageW(slider, TBM_SETPOS, TRUE, rate);
    }
    void restore_stream_settings() {
        const auto stored = read_secret("stream-settings");
        if (!stored) {
            if (const auto cursor = read_secret("virtual-cursor"); cursor && *cursor == "0")
                select_pointer_mode(PointerMode::Desktop);
            return;
        }
        std::array<std::string, 5> choices;
        std::istringstream record(*stored);
        int version, rate, mode;
        bool audio_enabled, adaptive_enabled, statistics_enabled;
        std::string extra;
        if (!(record >> version >> std::quoted(choices[0]) >> std::quoted(choices[1]) >>
              std::quoted(choices[2]) >> std::quoted(choices[3]) >> std::quoted(choices[4]) >>
              rate >> mode >> audio_enabled >> adaptive_enabled >> statistics_enabled) ||
            version != 1 || rate < 5 || rate > 500 || mode < int(PointerMode::Desktop) ||
            mode > int(PointerMode::Gaming) || (record >> extra))
            throw std::runtime_error("Could not read saved stream settings. Using defaults.");
        const auto combos = stream_combos();
        for (size_t i = 0; i < combos.size(); ++i) {
            const auto choice = wide(choices[i]);
            const auto index = SendMessageW(combos[i], CB_FINDSTRINGEXACT, -1,
                                            reinterpret_cast<LPARAM>(choice.c_str()));
            if (index != CB_ERR)
                SendMessageW(combos[i], CB_SETCURSEL, index, 0);
        }
        set_bitrate(rate);
        select_pointer_mode(static_cast<PointerMode>(mode));
        check(audio, audio_enabled);
        check(adaptive, adaptive_enabled);
        check(overlay, statistics_enabled);
        saved_stream_settings = *stored;
    }
    void initialize_stream_settings() {
        select_pointer_mode(PointerMode::Virtual);
        try {
            restore_stream_settings();
        } catch (const std::exception& e) {
            SetWindowTextW(status, wide(e.what()).c_str());
        }
        ShowWindow(stats, checked(overlay) ? SW_SHOW : SW_HIDE);
        stream_settings_ready = true;
    }
    void schedule_stream_settings_save() {
        if (!stream_settings_ready)
            return;
        stream_settings_dirty = true;
        SetTimer(main, settings_timer, 300, nullptr);
    }
    void flush_stream_settings() {
        if (!stream_settings_dirty)
            return;
        KillTimer(main, settings_timer);
        std::ostringstream record;
        record << 1;
        for (auto combo : stream_combos())
            record << ' ' << std::quoted(text(combo));
        record << ' ' << last_bitrate << ' ' << int(pointer_mode()) << ' ' << checked(audio) << ' '
               << checked(adaptive) << ' ' << checked(overlay);
        auto snapshot = record.str();
        try {
            if (snapshot != saved_stream_settings) {
                save_secret("stream-settings", snapshot);
                saved_stream_settings = std::move(snapshot);
            }
            stream_settings_dirty = false;
        } catch (const std::exception&) {
            SetWindowTextW(status, L"Windows could not save the stream settings.");
        }
    }
    void stream_setting_changed(HWND changed, WORD notification) {
        if (notification == CBN_SELCHANGE) {
            const auto combos = stream_combos();
            if (std::find(combos.begin(), combos.end(), changed) != combos.end())
                schedule_stream_settings_save();
        } else if (changed == bitrate && notification == EN_CHANGE) {
            if (const auto rate = entered_bitrate()) {
                last_bitrate = *rate;
                SendMessageW(slider, TBM_SETPOS, TRUE, *rate);
                schedule_stream_settings_save();
            }
        }
    }
    Config config() {
        Config c;
        auto r = text(resolution);
        if (r == "Match this display") {
            auto size = display_resolution();
            c.width = size.cx;
            c.height = size.cy;
        } else if (r == "Native (host)") {
            c.width = c.height = 0;
        } else {
            auto p = r.find('x');
            c.width = std::stoi(r.substr(0, p));
            c.height = std::stoi(r.substr(p + 1));
        }
        c.fps = std::stoi(text(fps));
        const auto rate = entered_bitrate();
        if (!rate)
            throw std::runtime_error("Enter a bitrate between 5 and 500 Mbps.");
        c.bitrate = *rate * 1000;
        c.codec = text(codec);
        constexpr int buffers[]{2, 6, 12, 24};
        const auto selected = SendMessageW(network_buffer, CB_GETCURSEL, 0, 0);
        c.jitter_ms = selected >= 0 && selected < std::size(buffers) ? buffers[selected] : 12;
        c.audio = SendMessageW(audio, BM_GETCHECK, 0, 0) == BST_CHECKED;
        c.gaming = SendMessageW(gaming, BM_GETCHECK, 0, 0) == BST_CHECKED;
        c.overlay = SendMessageW(overlay, BM_GETCHECK, 0, 0) == BST_CHECKED;
        c.automatic = SendMessageW(adaptive, BM_GETCHECK, 0, 0) == BST_CHECKED;
        c.validate();
        return c;
    }
    Config host_config() {
        Config c;
        c.monitor = std::stoi(text(monitor));
        c.fps = std::stoi(text(host_fps));
        c.bitrate = std::stoi(text(host_bitrate)) * 1000;
        c.audio = SendMessageW(host_audio, BM_GETCHECK, 0, 0) == BST_CHECKED;
        c.validate();
        return c;
    }
    static constexpr auto run_key = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
    static constexpr auto run_value = L"Lantern LAN Host";
    bool starts_at_login() {
        DWORD size = 0;
        return RegGetValueW(HKEY_CURRENT_USER, run_key, run_value, RRF_RT_REG_SZ, nullptr, nullptr,
                            &size) == ERROR_SUCCESS;
    }
    void change_startup(bool enabled) {
        if (!enabled) {
            auto result = RegDeleteKeyValueW(HKEY_CURRENT_USER, run_key, run_value);
            if (result != ERROR_SUCCESS && result != ERROR_FILE_NOT_FOUND)
                throw std::runtime_error("Could not remove Lantern from Windows startup.");
            return;
        }
        wchar_t path[32768]{};
        DWORD length = GetModuleFileNameW(nullptr, path, DWORD(std::size(path)));
        if (!length || length >= std::size(path))
            throw std::runtime_error("Could not locate the Lantern launcher.");
        auto launcher = std::wstring(path, length);
        launcher.resize(launcher.find_last_of(L"\\") + 1);
        launcher += L"lantern-ui.exe";
        if (GetFileAttributesW(launcher.c_str()) == INVALID_FILE_ATTRIBUTES)
            throw std::runtime_error("Start at sign-in requires the packaged Lantern launcher.");
        save_secret("host-settings", host_config().serialize());
        auto command = L"\"" + launcher + L"\"";
        if (RegSetKeyValueW(HKEY_CURRENT_USER, run_key, run_value, REG_SZ, command.c_str(),
                            DWORD((command.size() + 1) * sizeof(wchar_t))) != ERROR_SUCCESS)
            throw std::runtime_error("Could not add Lantern to Windows startup.");
    }
    void create_connect_page() {
        building_page = Page::Connect;
        section(L"Connect to a PC", 151);
        label(L"Saved devices", 26, 181, 250);
        label(L"Nearby hosts", 299, 181, 335);
        saved_hosts = combo({}, -1, 26, 204, 250, 0);
        hosts = combo({L"Looking for hosts…"}, 0, 298, 204, 330, 0);
        control(L"BUTTON", L"Refresh hosts", 641, 203, 149, 29, ID_DISCOVER, WS_TABSTOP);
        label(L"Host address", 26, 233, 250);
        ip = control(L"EDIT", L"", 26, 254, 250, 30, 0, ES_AUTOHSCROLL | WS_TABSTOP);
        SendMessageW(ip, EM_SETCUEBANNER, FALSE,
                     reinterpret_cast<LPARAM>(L"Select a host or enter its address"));
        label(L"Pairing code or invite", 298, 233, 330);
        code =
            control(L"EDIT", L"", 298, 254, 330, 30, 0, ES_AUTOHSCROLL | ES_PASSWORD | WS_TABSTOP);
        SendMessageW(code, EM_SETCUEBANNER, FALSE,
                     reinterpret_cast<LPARAM>(L"4-digit code for a new device"));
        control(L"BUTTON", L"Paste invite", 641, 253, 149, 31, ID_PASTE_INVITE, WS_TABSTOP);
        control(L"BUTTON", L"Connect", 26, 301, 155, 36, ID_CONNECT, WS_TABSTOP);
        control(L"BUTTON", L"Disconnect", 193, 301, 155, 36, ID_DISCONNECT, WS_TABSTOP);
        EnableWindow(GetDlgItem(main, ID_DISCONNECT), FALSE);
        control(L"BUTTON", L"Forget device", 641, 301, 149, 36, ID_FORGET_HOST, WS_TABSTOP);
        EnableWindow(GetDlgItem(main, ID_FORGET_HOST), FALSE);

        section(L"Stream settings", 365);
        label(L"Resolution", 26, 404);
        resolution = combo({L"1280x720", L"1920x1080", L"2560x1440", L"3840x2160",
                            L"Match this display", L"Native (host)"},
                           4, 26, 429, 220, ID_RESOLUTION);
        label(L"FPS", 270, 404, 124);
        fps = combo({L"30", L"60", L"90", L"120", L"144", L"165", L"180", L"240"}, 1, 270, 429, 110,
                    ID_FPS);
        label(L"Codec", 402, 404, 130);
        codec = combo({L"h264", L"h265", L"av1"}, 0, 402, 429, 130, ID_CODEC);
        label(L"Network buffer", 558, 404, 230);
        network_buffer = combo({L"Ultra low delay · 2 ms", L"Low delay · 6 ms", L"Balanced · 12 ms",
                                L"Smooth Wi-Fi · 24 ms"},
                               2, 558, 429, 232, 0);
        label(L"Bitrate (Mbps)", 26, 471);
        slider =
            control(TRACKBAR_CLASSW, L"", 180, 466, 352, 32, ID_BITRATE, TBS_NOTICKS | WS_TABSTOP);
        SendMessageW(slider, TBM_SETRANGE, TRUE, MAKELPARAM(5, 500));
        const auto rate = default_bitrate();
        last_bitrate = rate;
        SendMessageW(slider, TBM_SETPOS, TRUE, rate);
        bitrate = control(L"EDIT", std::to_wstring(rate).c_str(), 558, 467, 94, 28,
                          ID_BITRATE, ES_NUMBER | WS_TABSTOP);
        adaptive =
            control(L"BUTTON", L"Adaptive", 670, 466, 120, 28, ID_ADAPTIVE, BS_AUTOCHECKBOX | WS_TABSTOP);
        SendMessageW(adaptive, BM_SETCHECK, BST_CHECKED, 0);

        audio = control(L"BUTTON", L"System audio", 26, 510, 150, 28, ID_AUDIO,
                        BS_AUTOCHECKBOX | WS_TABSTOP);
        SendMessageW(audio, BM_SETCHECK, BST_CHECKED, 0);
        gaming = control(L"BUTTON", L"Gaming input", 181, 510, 136, 28, ID_GAMING,
                         BS_AUTOCHECKBOX | WS_TABSTOP);
        cursor_option = control(L"BUTTON", L"Virtual cursor only", 324, 510, 207, 28,
                                ID_VIRTUAL_CURSOR, BS_AUTOCHECKBOX | WS_TABSTOP);
        overlay = control(L"BUTTON", L"Statistics", 26, 545, 125, 28, ID_OVERLAY,
                          BS_AUTOCHECKBOX | WS_TABSTOP);
        label(L"Virtual cursor uses desktop input.", 181, 548, 350);
        label(L"Release mouse", 558, 512, 130);
        release_key = combo({L"F8", L"F9", L"F10"}, 0, 690, 510, 100, ID_RELEASE);
        building_page.reset();
    }
    void create_host_page() {
        building_page = Page::Host;
        section(L"Host on this PC", 151);
        control(L"BUTTON", L"Start hosting", 26, 185, 155, 36, ID_HOST, WS_TABSTOP);
        control(L"BUTTON", L"Stop hosting", 193, 185, 155, 36, ID_STOP, WS_TABSTOP);
        EnableWindow(GetDlgItem(main, ID_STOP), FALSE);
        startup = control(L"BUTTON", L"Host at Windows sign-in", 385, 190, 280, 28, ID_STARTUP,
                          BS_AUTOCHECKBOX | WS_TABSTOP);
        section(L"Pair a device", 248);
        pair = control(L"STATIC", L"Start hosting to pair a device.", 26, 289, 400, 24);
        SendMessageW(pair, WM_SETFONT, reinterpret_cast<WPARAM>(section_font), TRUE);
        control(L"BUTTON", L"New 4-digit code", 432, 284, 165, 30, ID_NEW_CODE, WS_TABSTOP);
        control(L"BUTTON", L"Copy invite", 609, 284, 181, 30, ID_COPY, WS_TABSTOP);
        approval = control(L"STATIC", L"", 26, 333, 470, 30);
        control(L"BUTTON", L"Allow", 500, 324, 90, 30, ID_ALLOW_DEVICE, WS_TABSTOP);
        control(L"BUTTON", L"Deny", 600, 324, 77, 30, ID_DENY_DEVICE, WS_TABSTOP);
        control(L"BUTTON", L"Reset pairing", 687, 324, 103, 30, ID_RESET_PAIRING, WS_TABSTOP);
        for (const int id : {ID_NEW_CODE, ID_COPY, ID_ALLOW_DEVICE, ID_DENY_DEVICE})
            EnableWindow(GetDlgItem(main, id), FALSE);

        section(L"Host settings", 365);
        label(L"Monitor", 26, 404, 147);
        monitor = control(L"EDIT", L"0", 26, 429, 130, 28, ID_MONITOR, ES_NUMBER | WS_TABSTOP);
        label(L"FPS limit", 184, 404, 132);
        host_fps = combo({L"30", L"60", L"90", L"120", L"144", L"165", L"180", L"240"}, 3, 184, 429,
                         130, 0);
        label(L"Bitrate limit (Mbps)", 342, 404, 211);
        host_bitrate = control(L"EDIT", L"50", 342, 429, 155, 28, 0, ES_NUMBER | WS_TABSTOP);
        host_audio =
            control(L"BUTTON", L"Share audio", 558, 429, 204, 28, 0, BS_AUTOCHECKBOX | WS_TABSTOP);
        SendMessageW(host_audio, BM_SETCHECK, BST_CHECKED, 0);
        label(L"Select Start hosting to apply these settings.", 26, 479, 600);
        building_page.reset();
    }
    void initialize() {
        font = CreateFontW(-16, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                           OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                           DEFAULT_PITCH, L"Segoe UI");
        title_font = CreateFontW(-30, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                 OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                 DEFAULT_PITCH, L"Segoe UI");
        section_font = CreateFontW(-17, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                   OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                   DEFAULT_PITCH, L"Segoe UI");
        auto title = control(L"STATIC", L"Lantern", 80, 15, 300, 40);
        SendMessageW(title, WM_SETFONT, reinterpret_cast<WPARAM>(title_font), TRUE);
        label(L"Game streaming over your local network", 80, 56, 480);
        control(L"BUTTON", L"Check for updates", 606, 28, 184, 32, ID_CHECK_UPDATES, WS_TABSTOP);
        label(L"Version " LANTERN_VERSION, 606, 67, 184);
        tabs = control(WC_TABCONTROLW, L"", 24, 94, 768, 41, ID_TABS,
                       TCS_OWNERDRAWFIXED | TCS_FIXEDWIDTH | WS_TABSTOP);
        SetWindowSubclass(tabs, paint_tabs, 1, reinterpret_cast<DWORD_PTR>(this));
        TabCtrl_SetItemSize(tabs, 144, 35);
        for (auto caption : {L"Connect", L"Host"}) {
            TCITEMW item{};
            item.mask = TCIF_TEXT;
            item.pszText = const_cast<wchar_t*>(caption);
            SendMessageW(tabs, TCM_INSERTITEMW, TabCtrl_GetItemCount(tabs),
                         reinterpret_cast<LPARAM>(&item));
        }
        create_connect_page();
        create_host_page();
        TabCtrl_SetCurSel(tabs, 0);
        select_page();
        status = control(L"STATIC", L"Select a saved device or pair with a nearby host.", 26, 594, 764, 30);
        stats = control(L"EDIT", statistics_hint, 26, 628, 764, 75, 0,
                        ES_MULTILINE | ES_READONLY | WS_VSCROLL | WS_TABSTOP);
        Hooks hooks;
        hooks.video_handle = reinterpret_cast<uintptr_t>(stream);
        hooks.inject = native_inject;
        hooks.video_size = [this](int width, int height) {
            PostMessageW(stream, WM_APP + 2, WPARAM(width), LPARAM(height));
        };
        hooks.cursor = [this](CursorPosition cursor) {
            Update update{11, {}};
            update.cursor = cursor;
            post_session_update(std::move(update));
        };
        Events events;
        events.status = [this](const auto& s) { update(0, s); };
        events.pairing = [this](const auto& s) { update(1, s); };
        events.listening = [this](uint16_t port) { update(5, std::to_string(port)); };
        events.hosting_ended = [this] { update(8, {}); };
        events.statistics = [this](const auto& s) { update(2, s); };
        events.connected = [this](bool b) { update(3, b ? "1" : "0"); };
        events.pairing_request = [this](uint64_t request, const std::string& check) {
            post_session_update({6, check, request});
        };
        events.device_paired = [this](const ConnectionDetails& details) {
            Update update{7, {}};
            update.connection = details;
            post_session_update(std::move(update));
        };
        engine = std::make_unique<Engine>(hooks, events);
        stream_stats = CreateWindowExW(
            WS_EX_TRANSPARENT | WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
            L"STATIC", L"", WS_POPUP, 0, 0, 1, 1, stream, nullptr, GetModuleHandleW(nullptr), nullptr);
        if (stream_stats) {
            SetWindowSubclass(stream_stats, paint_statistics, 1, reinterpret_cast<DWORD_PTR>(this));
            SetLayeredWindowAttributes(stream_stats, 0, 228, LWA_ALPHA);
        }
        virtual_cursor = CreateWindowExW(
            WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"STATIC", L"",
            WS_POPUP, 0, 0, cursor_size, cursor_size, stream, nullptr, GetModuleHandleW(nullptr), nullptr);
        if (virtual_cursor) {
            SetWindowSubclass(virtual_cursor, paint_cursor, 1, reinterpret_cast<DWORD_PTR>(this));
            SetLayeredWindowAttributes(virtual_cursor, cursor_key, 0, LWA_COLORKEY);
        } else {
            EnableWindow(cursor_option, FALSE);
        }
        SetTimer(main, 1, 20, nullptr);
        initialize_stream_settings();
        try {
            if (auto stored = read_secret("host-settings")) {
                auto settings = Config::parse(*stored);
                auto rate = std::to_wstring(settings.fps);
                SendMessageW(host_fps, CB_SELECTSTRING, -1, reinterpret_cast<LPARAM>(rate.c_str()));
                SetWindowTextW(host_bitrate, std::to_wstring(settings.bitrate / 1000).c_str());
                SetWindowTextW(monitor, std::to_wstring(settings.monitor).c_str());
                SendMessageW(host_audio, BM_SETCHECK, settings.audio ? BST_CHECKED : BST_UNCHECKED,
                             0);
            }
            if (auto saved = read_secret("last-host")) {
                auto details = connection_details("", *saved);
                const auto key = std::string(saved_prefix) + details.pairing.substr(0, 64);
                if (!read_secret(key))
                    save_secret(key, details.invite() + "\n" + details.ip);
            }
            refresh_saved_hosts();
        } catch (const std::exception& e) {
            SetWindowTextW(status, wide(e.what()).c_str());
        }
        if (starts_at_login()) {
            SendMessageW(startup, BM_SETCHECK, BST_CHECKED, 0);
            command(ID_HOST);
        }
        command(ID_DISCOVER);
        SetTimer(main, update_timer, 1500, nullptr);
    }
    int default_bitrate() const {
        const auto size = display_resolution();
        const auto pixels = size.cx * size.cy;
        if (pixels <= 1280 * 720)
            return 12;
        if (pixels <= 1920 * 1080)
            return 24;
        return pixels <= 2560 * 1440 ? 36 : 50;
    }
    bool held(unsigned usage) { return (input.keys[usage / 8] & (1 << (usage % 8))) != 0; }
    void transmit(bool reliable) {
        ++input.sequence;
        engine->input(input, reliable);
    }
    void unlock() {
        input_active = desktop_position = false;
        hide_stream_cursor();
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
    RECT viewport() const {
        RECT rect{};
        GetClientRect(stream, &rect);
        if (video_size.cx <= 0 || video_size.cy <= 0 || rect.right <= 0 || rect.bottom <= 0)
            return rect;
        const LONG width = rect.right;
        const LONG height = rect.bottom;
        if (int64_t(width) * video_size.cy > int64_t(height) * video_size.cx) {
            const LONG fitted = MulDiv(height, video_size.cx, video_size.cy);
            rect.left = (width - fitted) / 2;
            rect.right = rect.left + fitted;
        } else {
            const LONG fitted = MulDiv(width, video_size.cy, video_size.cx);
            rect.top = (height - fitted) / 2;
            rect.bottom = rect.top + fitted;
        }
        return rect;
    }
    bool draws_cursor() const { return captured && !input.gaming; }
    void hide_stream_cursor() {
        if (cursor_visible) {
            ShowWindow(virtual_cursor, SW_HIDE);
            cursor_visible = false;
        }
    }
    void draw_stream_cursor(POINT screen, CursorShape shape) {
        if (!virtual_cursor || (cursor_visible && screen.x == cursor_position.x &&
                                screen.y == cursor_position.y && drawn_cursor == shape))
            return;
        if (drawn_cursor != shape) {
            drawn_cursor = shape;
            cursor_image = system_cursor(shape);
            cursor_hotspot = {1, 1};
            ICONINFO icon{};
            if (cursor_image && GetIconInfo(cursor_image, &icon)) {
                BITMAP bitmap{};
                if (GetObjectW(icon.hbmColor ? icon.hbmColor : icon.hbmMask,
                               sizeof(bitmap), &bitmap)) {
                    const auto height = icon.hbmColor ? bitmap.bmHeight : bitmap.bmHeight / 2;
                    cursor_hotspot = {
                        MulDiv(int(icon.xHotspot), cursor_size, std::max(1L, bitmap.bmWidth)),
                        MulDiv(int(icon.yHotspot), cursor_size, std::max(1L, height))};
                }
                if (icon.hbmColor)
                    DeleteObject(icon.hbmColor);
                if (icon.hbmMask)
                    DeleteObject(icon.hbmMask);
            }
            InvalidateRect(virtual_cursor, nullptr, FALSE);
        }
        SetWindowPos(virtual_cursor, HWND_TOP, screen.x - cursor_hotspot.x,
                     screen.y - cursor_hotspot.y, 0, 0,
                     SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_SHOWWINDOW);
        cursor_position = screen;
        cursor_visible = true;
    }
    void show_host_cursor() {
        if (!input_active || !input.gaming)
            return;
        if (host_cursor.shape == CursorShape::Hidden || !IsWindowVisible(stream) || IsIconic(stream)) {
            hide_stream_cursor();
            return;
        }
        const auto rect = viewport();
        if (rect.right <= rect.left || rect.bottom <= rect.top)
            return;
        POINT point{rect.left + MulDiv(host_cursor.x, rect.right - rect.left - 1, 65535),
                    rect.top + MulDiv(host_cursor.y, rect.bottom - rect.top - 1, 65535)};
        ClientToScreen(stream, &point);
        draw_stream_cursor(point, host_cursor.shape);
    }
    void confine_pointer() {
        auto rect = input.gaming ? RECT{} : viewport();
        if (input.gaming)
            GetClientRect(stream, &rect);
        POINT points[] = {{rect.left, rect.top}, {rect.right, rect.bottom}};
        MapWindowPoints(stream, nullptr, points, 2);
        rect = {points[0].x, points[0].y, points[1].x, points[1].y};
        ClipCursor(&rect);
    }
    void desktop_pointer() {
        POINT screen{};
        if (!GetCursorPos(&screen))
            return;
        auto point = screen;
        ScreenToClient(stream, &point);
        const auto rect = viewport();
        input.absolute_x = uint16_t(std::clamp(
            MulDiv(point.x - rect.left, 65535, std::max(1L, rect.right - rect.left - 1)), 0, 65535));
        input.absolute_y = uint16_t(std::clamp(
            MulDiv(point.y - rect.top, 65535, std::max(1L, rect.bottom - rect.top - 1)), 0, 65535));
        desktop_position = true;
        if (draws_cursor())
            draw_stream_cursor(screen, CursorShape::Hidden);
    }
    void lock() {
        if (!client_connected || input_active)
            return;
        input.gaming = SendMessageW(gaming, BM_GETCHECK, 0, 0) == BST_CHECKED;
        SetFocus(stream);
        RAWINPUTDEVICE devices[] = {{1, 2, DWORD(input.gaming ? RIDEV_NOLEGACY : 0), stream},
                                    {1, 6, RIDEV_NOLEGACY, stream}};
        if (!RegisterRawInputDevices(devices, 2, sizeof(RAWINPUTDEVICE))) {
            update(0, "Raw input registration failed");
            return;
        }
        input_active = true;
        if (input.gaming || (virtual_cursor &&
                             SendMessageW(cursor_option, BM_GETCHECK, 0, 0) == BST_CHECKED)) {
            captured = true;
            confine_pointer();
            SetCapture(stream);
            do {
                ++cursor_hides;
            } while (ShowCursor(FALSE) >= 0);
        }
        if (input.gaming)
            show_host_cursor();
        else
            desktop_pointer();
    }
    void raw(LPARAM l) {
        if (!input_active || !client_connected || GetFocus() != stream)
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
            if (!input.gaming)
                desktop_pointer();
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
            case ID_CHECK_UPDATES:
                check_updates(true);
                break;
            case ID_HOST: {
                if (!IsWindowEnabled(GetDlgItem(main, ID_HOST)))
                    break;
                auto settings = host_config();
                save_secret("host-settings", settings.serialize());
                stop_session();
                SetWindowTextW(pair, L"Starting the host…");
                SetWindowTextW(status, L"Starting the host…");
                engine->host(settings, 47990, false, true);
                EnableWindow(GetDlgItem(main, ID_HOST), FALSE);
                break;
            }
            case ID_STARTUP:
                try {
                    change_startup(SendMessageW(startup, BM_GETCHECK, 0, 0) == BST_CHECKED);
                } catch (...) {
                    SendMessageW(startup, BM_SETCHECK,
                                 starts_at_login() ? BST_CHECKED : BST_UNCHECKED, 0);
                    throw;
                }
                break;
            case ID_RESET_PAIRING:
                if (MessageBoxW(main,
                                L"Reset pairing and disconnect every device paired with this host?",
                                L"Reset Lantern pairing", MB_YESNO | MB_ICONQUESTION) == IDYES) {
                    stop_session();
                    forget_secret("host-identity");
                    SetWindowTextW(status, L"Pairing reset. Start hosting and copy a new invite.");
                }
                break;
            case ID_FORGET_HOST:
                if (const int index = selected(saved_hosts);
                    index >= 0 && size_t(index) < saved_devices.size()) {
                    const auto fingerprint = saved_devices[index].connection.pairing.substr(0, 64);
                    forget_secret(std::string(saved_prefix) + fingerprint);
                    if (auto last = read_secret("last-host");
                        last && connection_details("", *last).pairing.starts_with(fingerprint))
                        forget_secret("last-host");
                    forgotten_fingerprint = fingerprint;
                    SetWindowTextW(ip, L"");
                    SetWindowTextW(code, L"");
                    refresh_saved_hosts();
                    SetWindowTextW(status, L"Device removed from this PC.");
                }
                break;
            case ID_STOP:
                if (hosting) {
                    stop_session();
                    SetWindowTextW(status, L"Hosting stopped.");
                }
                break;
            case ID_DISCONNECT:
                if (client_connected) {
                    stop_session();
                    SetWindowTextW(status, L"Disconnected.");
                }
                break;
            case ID_CONNECT: {
                if (client_connected)
                    break;
                auto c = config();
                auto address = text(ip);
                auto entered = text(code);
                ConnectionDetails details;
                std::string short_code;
                if (is_pairing_code(entered)) {
                    const auto host = std::find_if(discovered.begin(), discovered.end(),
                        [&](const Discovered& candidate) {
                            return address == candidate.ip + ":" + std::to_string(candidate.port) ||
                                   (address == candidate.ip && candidate.port == 47990);
                        });
                    if (host == discovered.end() || host->fingerprint.empty())
                        throw std::runtime_error("Select the nearby host, or paste its private invite.");
                    details = {host->ip, host->fingerprint, host->port};
                    short_code = std::move(entered);
                } else if (!entered.empty()) {
                    details = connection_details(address, entered);
                } else {
                    const auto index = selected(saved_hosts);
                    if (index < 0 || size_t(index) >= saved_devices.size() ||
                        address != saved_devices[index].connection.endpoint())
                        throw std::runtime_error("Select a saved device or enter the nearby host's 4-digit code.");
                    details = saved_devices[index].connection;
                }
                stop_session();
                joining = true;
                forgotten_fingerprint.clear();
                input = InputState{};
                input.gaming = c.gaming;
                video_size = {};
                engine->connect(details.ip, details.pairing, c, details.port, true, short_code);
                break;
            }
            case ID_NEW_CODE: {
                const auto pin = engine->new_pairing_code();
                code_expires = now_us() + 120000000;
                SetWindowTextW(pair, wide("Pairing code  " + pin + "   ·   Expires in 2 minutes").c_str());
                break;
            }
            case ID_ALLOW_DEVICE:
            case ID_DENY_DEVICE:
                engine->respond_to_pairing(approval_request, id == ID_ALLOW_DEVICE);
                EnableWindow(GetDlgItem(main, ID_ALLOW_DEVICE), FALSE);
                EnableWindow(GetDlgItem(main, ID_DENY_DEVICE), FALSE);
                break;
            case ID_COPY: {
                auto s = wide(connection_invite(host_pairing, hosting_port));
                if (OpenClipboard(main)) {
                    auto h = GlobalAlloc(GMEM_MOVEABLE, (s.size() + 1) * sizeof(wchar_t));
                    if (h) {
                        auto* p = GlobalLock(h);
                        if (p) {
                            memcpy(p, s.c_str(), (s.size() + 1) * sizeof(wchar_t));
                            GlobalUnlock(h);
                            EmptyClipboard();
                            if (SetClipboardData(CF_UNICODETEXT, h)) {
                                h = nullptr;
                                SetWindowTextW(
                                    status,
                                    L"Invite copied. Paste it into Lantern on the other device.");
                            }
                        }
                        if (h)
                            GlobalFree(h);
                    }
                    CloseClipboard();
                }
                break;
            }
            case ID_PASTE_INVITE: {
                std::wstring value;
                if (OpenClipboard(main)) {
                    if (auto data = GetClipboardData(CF_UNICODETEXT)) {
                        if (auto* contents = static_cast<const wchar_t*>(GlobalLock(data))) {
                            value.assign(contents,
                                         wcsnlen(contents, GlobalSize(data) / sizeof(wchar_t)));
                            GlobalUnlock(data);
                        }
                    }
                    CloseClipboard();
                }
                auto details = connection_details(text(ip), narrow(value));
                select_saved_host(-1);
                SetWindowTextW(ip, wide(details.ip + ":" + std::to_string(details.port)).c_str());
                SetWindowTextW(code, wide(details.pairing).c_str());
                SetWindowTextW(status, L"Invite loaded. Select Connect to start streaming.");
                SetFocus(GetDlgItem(main, ID_CONNECT));
                break;
            }
            case ID_DISCOVER:
                if (discovering)
                    break;
                if (discover_worker.joinable())
                    discover_worker.join();
                discovering = true;
                EnableWindow(GetDlgItem(main, ID_DISCOVER), FALSE);
                discover_worker = std::thread([this] {
                    Update result{4, {}};
                    try {
                        result.nearby = discover(1000);
                    } catch (const std::exception&) {
                    }
                    post_update(std::move(result));
                });
                break;
            case ID_GAMING:
            case ID_VIRTUAL_CURSOR: {
                unlock();
                const bool gaming_clicked = id == ID_GAMING;
                const auto mode = !checked(gaming_clicked ? gaming : cursor_option)
                                      ? PointerMode::Desktop
                                      : gaming_clicked ? PointerMode::Gaming : PointerMode::Virtual;
                select_pointer_mode(mode);
                schedule_stream_settings_save();
                break;
            }
            case ID_AUDIO:
            case ID_ADAPTIVE:
                schedule_stream_settings_save();
                break;
            case ID_OVERLAY: {
                ShowWindow(stats, checked(overlay) ? SW_SHOW : SW_HIDE);
                position_statistics();
                schedule_stream_settings_save();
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
        if (update_worker.joinable())
            update_worker.join();
        DeleteObject(font);
        DeleteObject(title_font);
        DeleteObject(section_font);
        DeleteObject(background);
        DeleteObject(field);
        DeleteObject(header);
        DeleteObject(accent);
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
        case WM_APP + 2:
            app->video_size = {LONG(w), LONG(l)};
            if (app->captured) {
                app->confine_pointer();
                if (app->draws_cursor())
                    app->desktop_pointer();
                else
                    app->show_host_cursor();
            }
            return 0;
        case WM_WINDOWPOSCHANGED:
            app->position_statistics();
            if (app->captured) {
                const auto* position = reinterpret_cast<const WINDOWPOS*>(l);
                if (!(position->flags & SWP_NOMOVE) || !(position->flags & SWP_NOSIZE)) {
                    app->confine_pointer();
                    if (app->draws_cursor())
                        app->desktop_pointer();
                    else
                        app->show_host_cursor();
                }
            }
            break;
        case WM_KILLFOCUS:
            app->unlock();
            return 0;
        case WM_CLOSE:
            app->command(ID_DISCONNECT);
            return 0;
        case WM_ERASEBKGND: {
            RECT r;
            GetClientRect(h, &r);
            FillRect(reinterpret_cast<HDC>(w), &r, app->background);
            return 1;
        }
        case WM_SETCURSOR:
            if (app->captured && LOWORD(l) == HTCLIENT) {
                SetCursor(nullptr);
                return TRUE;
            }
            break;
        }
        return DefWindowProcW(h, msg, w, l);
    }
    if (app->taskbar_created && msg == app->taskbar_created) {
        app->recreate_tray_icon();
        return 0;
    }
    switch (msg) {
    case WindowApp::tray_message:
        app->tray_action(w, l);
        return 0;
    case WindowApp::reopen_message:
        app->restore_window();
        return 0;
    case WM_DRAWITEM: {
        const auto& item = *reinterpret_cast<const DRAWITEMSTRUCT*>(l);
        if (item.CtlType == ODT_BUTTON) {
            app->draw_button(item);
            return TRUE;
        }
        if (item.hwndItem == app->tabs) {
            app->draw_tab(item);
            return TRUE;
        }
        break;
    }
    case WM_NOTIFY: {
        const auto& notice = *reinterpret_cast<const NMHDR*>(l);
        if (notice.hwndFrom == app->tabs && notice.code == TCN_SELCHANGE) {
            app->select_page();
            return 0;
        }
        break;
    }
    case WM_COMMAND:
        app->stream_setting_changed(reinterpret_cast<HWND>(l), HIWORD(w));
        if (HIWORD(w) == CBN_SELCHANGE) {
            const auto changed = reinterpret_cast<HWND>(l);
            if (changed == app->hosts)
                app->select_nearby_host(app->selected(changed));
            else if (changed == app->saved_hosts)
                app->select_saved_host(app->selected(changed));
        } else if (HIWORD(w) == BN_CLICKED)
            app->command(LOWORD(w));
        return 0;
    case WM_HSCROLL:
        if (reinterpret_cast<HWND>(l) == app->slider)
            SetWindowTextW(app->bitrate,
                           std::to_wstring(SendMessageW(app->slider, TBM_GETPOS, 0, 0)).c_str());
        return 0;
    case WM_ACTIVATE:
        if (LOWORD(w) != WA_INACTIVE)
            PostMessageW(h, WM_APP + 3, 0, 0);
        break;
    case WM_APP + 3:
        app->offer_update(false);
        return 0;
    case WM_TIMER:
        if (w == app->update_timer) {
            SetTimer(h, app->update_timer, app->update_interval_ms, nullptr);
            app->check_updates(false);
            return 0;
        }
        if (w == app->settings_timer) {
            app->flush_stream_settings();
            return 0;
        }
        if (app->code_expires && now_us() >= app->code_expires) {
            app->code_expires = 0;
            SetWindowTextW(app->pair, L"Code expired. Generate a new code.");
        }
        if (app->client_connected && app->input_active && now_us() - app->last_heartbeat > 50000) {
            app->transmit(true);
            if (app->input.gaming || app->desktop_position)
                app->transmit(false);
            app->last_heartbeat = now_us();
        }
        return 0;
    case WM_APP + 1: {
        std::unique_ptr<Update> u(reinterpret_cast<Update*>(l));
        if (u->session && u->session != app->session)
            return 0;
        if (u->type == 0)
            SetWindowTextW(app->status, wide(u->text).c_str());
        else if (u->type == 1) {
            app->host_pairing = std::move(u->text);
            app->set_pairing_request(0, {});
            EnableWindow(GetDlgItem(h, ID_COPY), TRUE);
        } else if (u->type == 2) {
            if (app->client_connected)
                app->display_statistics(u->text);
        } else if (u->type == 3) {
            app->remote_viewer_connected = app->hosting && u->text == "1";
            app->set_connected(app->joining && u->text == "1");
            if (app->client_connected) {
                try {
                    if (app->pending_connection) {
                        app->save_connected_device(*app->pending_connection);
                        app->pending_connection.reset();
                    }
                } catch (const std::exception& e) {
                    SetWindowTextW(app->status, wide(e.what()).c_str());
                }
                ShowWindow(app->stream, SW_SHOW);
            }
        } else if (u->type == 4) {
            app->discovering = false;
            EnableWindow(GetDlgItem(h, ID_DISCOVER), TRUE);
            const auto address = text(app->ip);
            app->discovered = std::move(u->nearby);
            SendMessageW(app->hosts, CB_RESETCONTENT, 0, 0);
            int matching = -1;
            for (size_t index = 0; index < app->discovered.size(); ++index) {
                const auto& host = app->discovered[index];
                auto label = wide(host.name + " · " + host.ip);
                SendMessageW(app->hosts, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label.c_str()));
                if (address == host.ip + ":" + std::to_string(host.port))
                    matching = int(index);
            }
            if (app->discovered.empty()) {
                SendMessageW(
                    app->hosts, CB_ADDSTRING, 0,
                    reinterpret_cast<LPARAM>(L"No hosts found · Paste an invite to connect"));
                SendMessageW(app->hosts, CB_SETCURSEL, 0, 0);
            } else if (app->selected(app->saved_hosts) < 0) {
                if (address.empty())
                    app->select_nearby_host(0);
                else
                    SendMessageW(app->hosts, CB_SETCURSEL, matching, 0);
            }
        } else if (u->type == 5) {
            app->hosting_port = uint16_t(std::stoi(u->text));
            app->set_hosting(true);
        } else if (u->type == 6) {
            if (!app->host_pairing.empty())
                app->set_pairing_request(u->request, u->text);
        } else if (u->type == 7) {
            if (app->joining)
                app->pending_connection = std::move(u->connection);
        } else if (u->type == 8) {
            app->set_hosting(false);
        } else if (u->type == 9) {
            app->finish_update_check(std::move(u->text), {});
        } else if (u->type == 10) {
            app->finish_update_check({}, u->text);
        } else if (u->type == 11) {
            app->host_cursor = u->cursor;
            app->show_host_cursor();
        }
        return 0;
    }
    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLOREDIT:
    case WM_CTLCOLORLISTBOX: {
        auto dc = reinterpret_cast<HDC>(w);
        SetTextColor(dc, RGB(222, 228, 237));
        if (msg == WM_CTLCOLORSTATIC) {
            RECT bounds{};
            GetWindowRect(reinterpret_cast<HWND>(l), &bounds);
            MapWindowPoints(nullptr, h, reinterpret_cast<POINT*>(&bounds), 2);
            if (bounds.top < 140) {
                SetBkColor(dc, RGB(22, 29, 48));
                return reinterpret_cast<LRESULT>(app->header);
            }
        }
        SetBkColor(dc, msg == WM_CTLCOLORSTATIC ? RGB(14, 18, 29) : RGB(29, 38, 57));
        return reinterpret_cast<LRESULT>(msg == WM_CTLCOLORSTATIC ? app->background : app->field);
    }
    case WM_ERASEBKGND: {
        RECT r;
        GetClientRect(h, &r);
        auto dc = reinterpret_cast<HDC>(w);
        FillRect(dc, &r, app->background);
        const RECT header{0, 0, r.right, 140};
        FillRect(dc, &header, app->header);
        const RECT mark{27, 25, 65, 66};
        FillRect(dc, &mark, app->field);
        for (const RECT bar : {RECT{36, 48, 40, 57}, RECT{44, 41, 48, 57}, RECT{52, 34, 56, 57}})
            FillRect(dc, &bar, app->accent);
        for (const LONG y : {140, 350, 583}) {
            const RECT line{26, y, 790, y + 1};
            FillRect(dc, &line, app->field);
        }
        return 1;
    }
    case WM_CLOSE:
        app->hide_to_tray();
        return 0;
    case WM_QUERYENDSESSION:
        return TRUE;
    case WM_ENDSESSION:
        if (w)
            app->quit();
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, msg, w, l);
}
int native_app() {
    const std::unique_ptr<void, decltype(&CloseHandle)> instance_mutex(
        CreateMutexW(nullptr, FALSE, L"Local\\Lantern.Stream.Desktop"), CloseHandle);
    const auto mutex_error = GetLastError();
    if (instance_mutex && mutex_error == ERROR_ALREADY_EXISTS) {
        for (int attempt = 0; attempt < 25; ++attempt) {
            if (auto running = FindWindowW(WindowApp::window_class, L"Lantern")) {
                DWORD process = 0;
                GetWindowThreadProcessId(running, &process);
                if (process)
                    AllowSetForegroundWindow(process);
                PostMessageW(running, WindowApp::reopen_message, 0, 0);
                break;
            }
            Sleep(20);
        }
        return 0;
    }
    SetCurrentProcessExplicitAppUserModelID(L"Lantern.Stream");
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    INITCOMMONCONTROLSEX init{sizeof(init), ICC_BAR_CLASSES | ICC_TAB_CLASSES};
    InitCommonControlsEx(&init);
    WindowApp instance;
    instance.taskbar_created = RegisterWindowMessageW(L"TaskbarCreated");
    app = &instance;
    WNDCLASSEXW cls{sizeof(cls)};
    cls.lpfnWndProc = procedure;
    cls.hInstance = GetModuleHandleW(nullptr);
    cls.lpszClassName = WindowApp::window_class;
    cls.hCursor = LoadCursor(nullptr, IDC_ARROW);
    cls.hIcon = LoadIconW(cls.hInstance, MAKEINTRESOURCEW(101));
    cls.hIconSm = static_cast<HICON>(LoadImageW(
        cls.hInstance, MAKEINTRESOURCEW(101), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON),
        GetSystemMetrics(SM_CYSMICON), LR_SHARED));
    RegisterClassExW(&cls);
    constexpr DWORD main_style =
        WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN;
    RECT window_size{0, 0, 816, 720};
    AdjustWindowRectEx(&window_size, main_style, FALSE, 0);
    instance.main =
        CreateWindowExW(0, cls.lpszClassName, L"Lantern", main_style, CW_USEDEFAULT, CW_USEDEFAULT,
                        window_size.right - window_size.left, window_size.bottom - window_size.top,
                        nullptr, nullptr, cls.hInstance, nullptr);
    instance.stream = CreateWindowExW(
        0, cls.lpszClassName, L"Lantern stream — click to capture • F8 releases • F11 fullscreen",
        WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, 1280, 750, nullptr, nullptr,
        cls.hInstance, nullptr);
    BOOL dark = TRUE;
    DwmSetWindowAttribute(instance.main, 20, &dark, sizeof(dark));
    DwmSetWindowAttribute(instance.stream, 20, &dark, sizeof(dark));
    instance.initialize();
    instance.add_tray_icon();
    ShowWindow(instance.main, SW_SHOW);
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (GetActiveWindow() == instance.main && IsDialogMessageW(instance.main, &msg))
            continue;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    app = nullptr;
    return 0;
}
} // namespace lantern
