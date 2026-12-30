#include "pm/video/control_coords.hpp"
#include "pm/video/stream_session.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <limits>
#include <string>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <dwmapi.h>
#endif

namespace {

int g_failures = 0;

void check(bool cond, const char* expr, int line)
{
    if (!cond) {
        std::cerr << "FAIL line " << line << ": " << expr << "\n";
        ++g_failures;
    }
}

#define CHECK(expr) check(static_cast<bool>(expr), #expr, __LINE__)

int win_abs_to_pixel(int abs_coord, int v_origin, int v_extent)
{
    return v_origin + static_cast<int>(std::floor((static_cast<double>(abs_coord) * v_extent) / 65536.0));
}

void test_pure_mapping()
{
    using namespace pm::video;

    // Empty / invalid rects fail cleanly.
    CHECK(!map_normalized_point(ControlRect{0, 0, 0, 100}, 0.5, 0.5).has_value());
    CHECK(!map_normalized_point(ControlRect{0, 0, 100, 0}, 0.5, 0.5).has_value());
    CHECK(!map_normalized_point(ControlRect{0, 0, -10, 100}, 0.5, 0.5).has_value());

    // 1x1 degenerate rect always maps to origin.
    {
        const auto p = map_normalized_point(ControlRect{42, 99, 1, 1}, 0.5, 0.5);
        CHECK(p && p->x == 42 && p->y == 99);
    }

    // Standard 1920x1080 corners and center.
    {
        const ControlRect r{0, 0, 1920, 1080};
        const auto tl = map_normalized_point(r, 0.0, 0.0);
        const auto br = map_normalized_point(r, 1.0, 1.0);
        const auto mid = map_normalized_point(r, 0.5, 0.5);
        CHECK(tl && tl->x == 0 && tl->y == 0);
        CHECK(br && br->x == 1919 && br->y == 1079);
        CHECK(mid && mid->x == 960 && mid->y == 540);
    }

    // Clamping out-of-range and non-finite inputs.
    {
        const ControlRect r{100, 200, 500, 300};
        const auto under = map_normalized_point(r, -5.0, -0.1);
        const auto over = map_normalized_point(r, 2.5, 1.01);
        const auto nanp = map_normalized_point(r, std::numeric_limits<double>::quiet_NaN(),
                                               std::numeric_limits<double>::infinity());
        CHECK(under && under->x == 100 && under->y == 200);
        CHECK(over && over->x == 599 && over->y == 499);
        CHECK(nanp && nanp->x == 100 && nanp->y == 200);
    }

    // Odd-sized hwnd rect at negative secondary monitor origin.
    {
        const ControlRect r{-1920, -240, 401, 301};
        const auto tl = map_normalized_point(r, 0.0, 0.0);
        const auto mid = map_normalized_point(r, 0.5, 0.5);
        const auto br = map_normalized_point(r, 1.0, 1.0);
        CHECK(tl && tl->x == -1920 && tl->y == -240);
        CHECK(mid && mid->x == -1720 && mid->y == -90);
        CHECK(br && br->x == -1520 && br->y == 60);
    }

    // Virtual desktop absolute round-trip across single & dual-monitor negative origin.
    {
        const ControlRect single{0, 0, 1920, 1080};
        for (int px : {0, 1, 100, 959, 960, 1918, 1919}) {
            for (int py : {0, 1, 250, 539, 540, 1078, 1079}) {
                const auto abs = virtual_desktop_absolute(ControlPoint{px, py}, single);
                CHECK(abs.x >= 0 && abs.x <= 65535);
                CHECK(abs.y >= 0 && abs.y <= 65535);
                CHECK(win_abs_to_pixel(abs.x, single.left, single.width) == px);
                CHECK(win_abs_to_pixel(abs.y, single.top, single.height) == py);
            }
        }
        const ControlRect dual{-1920, -1080, 3840, 2160};
        for (int px : {-1920, -1919, -960, -1, 0, 100, 1919}) {
            for (int py : {-1080, -540, -1, 0, 540, 1079}) {
                const auto abs = virtual_desktop_absolute(ControlPoint{px, py}, dual);
                CHECK(abs.x >= 0 && abs.x <= 65535);
                CHECK(abs.y >= 0 && abs.y <= 65535);
                CHECK(win_abs_to_pixel(abs.x, dual.left, dual.width) == px);
                CHECK(win_abs_to_pixel(abs.y, dual.top, dual.height) == py);
            }
        }
    }
}

#if defined(_WIN32)
struct CursorRestore {
    POINT saved{};
    bool ok = false;
    CursorRestore() { ok = ::GetCursorPos(&saved) != FALSE; }
    ~CursorRestore()
    {
        if (ok)
            ::SetCursorPos(saved.x, saved.y);
    }
};

struct HitRecord {
    UINT msg = 0;
    int cx = 0;
    int cy = 0;
};

struct FixtureState {
    std::vector<HitRecord> hits;
};

LRESULT CALLBACK fixture_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    auto* state = reinterpret_cast<FixtureState*>(::GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        return TRUE;
    }
    if (state && (msg == WM_LBUTTONDOWN || msg == WM_RBUTTONDOWN)) {
        const int cx = static_cast<int>(static_cast<short>(LOWORD(lp)));
        const int cy = static_cast<int>(static_cast<short>(HIWORD(lp)));
        state->hits.push_back(HitRecord{msg, cx, cy});
        return 0;
    }
    if (msg == WM_PAINT) {
        PAINTSTRUCT ps{};
        HDC hdc = ::BeginPaint(hwnd, &ps);
        HBRUSH br = ::CreateSolidBrush(RGB(32, 48, 72));
        ::FillRect(hdc, &ps.rcPaint, br);
        ::DeleteObject(br);
        ::EndPaint(hwnd, &ps);
        return 0;
    }
    return ::DefWindowProcW(hwnd, msg, wp, lp);
}

void pump_messages(int ms)
{
    const DWORD deadline = ::GetTickCount() + static_cast<DWORD>(ms);
    for (;;) {
        MSG msg{};
        while (::PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            ::TranslateMessage(&msg);
            ::DispatchMessageW(&msg);
        }
        if (static_cast<int>(::GetTickCount() - deadline) >= 0)
            break;
        ::Sleep(5);
    }
}

pm::video::ControlRect live_virtual_screen()
{
    return pm::video::ControlRect{
        ::GetSystemMetrics(SM_XVIRTUALSCREEN),
        ::GetSystemMetrics(SM_YVIRTUALSCREEN),
        ::GetSystemMetrics(SM_CXVIRTUALSCREEN),
        ::GetSystemMetrics(SM_CYVIRTUALSCREEN),
    };
}

void send_abs_move_and_click(int x, int y, DWORD down_flag, DWORD up_flag)
{
    const auto vs = live_virtual_screen();
    const auto abs = pm::video::virtual_desktop_absolute(pm::video::ControlPoint{x, y}, vs);
    INPUT in[3]{};
    in[0].type = INPUT_MOUSE;
    in[0].mi.dx = static_cast<LONG>(abs.x);
    in[0].mi.dy = static_cast<LONG>(abs.y);
    in[0].mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;
    UINT count = 1;
    if (down_flag != 0 && up_flag != 0) {
        in[1].type = INPUT_MOUSE;
        in[1].mi.dwFlags = down_flag;
        in[2].type = INPUT_MOUSE;
        in[2].mi.dwFlags = up_flag;
        count = 3;
    }
    CHECK(::SendInput(count, in, sizeof(INPUT)) == count);
}

void test_live_desktop_fixture()
{
    using namespace pm::video;

    ::SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    CursorRestore restore_cursor;

    const wchar_t* cls_name = L"TanitControlCoordsFixture";
    WNDCLASSW wc{};
    wc.lpfnWndProc = fixture_wnd_proc;
    wc.hInstance = ::GetModuleHandleW(nullptr);
    wc.lpszClassName = cls_name;
    wc.hCursor = ::LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
    ::RegisterClassW(&wc);

    FixtureState state;
    const int init_l = 220;
    const int init_t = 180;
    const int init_w = 401;
    const int init_h = 301;

    HWND hwnd = ::CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
        cls_name,
        L"Tanit Control Fixture",
        WS_POPUP | WS_VISIBLE,
        init_l, init_t, init_w, init_h,
        nullptr, nullptr, wc.hInstance, &state);
    CHECK(hwnd != nullptr);
    if (!hwnd)
        return;

    struct WindowGuard {
        HWND h;
        ~WindowGuard() { if (h) ::DestroyWindow(h); }
    } guard{hwnd};

    ::ShowWindow(hwnd, SW_SHOW);
    ::SetForegroundWindow(hwnd);
    pump_messages(100);

    const std::string spec = "screen:0:hwnd=" + std::to_string(reinterpret_cast<std::uintptr_t>(hwnd));
    StreamSessionConfig cfg;
    cfg.input = spec;
    cfg.fps = 10;
    cfg.include_cursor = true;
    StreamSession session(cfg);

    auto run_click_check = [&](double nx, double ny, DWORD down_flag, DWORD up_flag, UINT expect_msg) {
        state.hits.clear();
        int x = 0;
        int y = 0;
        CHECK(session.map_point(nx, ny, x, y));

        RECT wr{};
        CHECK(::GetWindowRect(hwnd, &wr) != FALSE);
        const auto expected = map_normalized_point(
            ControlRect{wr.left, wr.top, wr.right - wr.left, wr.bottom - wr.top}, nx, ny);
        CHECK(expected.has_value());
        CHECK(x == expected->x && y == expected->y);

        send_abs_move_and_click(x, y, down_flag, up_flag);
        pump_messages(60);

        POINT got{};
        CHECK(::GetCursorPos(&got) != FALSE);
        CHECK(std::abs(got.x - x) <= 1 && std::abs(got.y - y) <= 1);

        POINT expected_client{x, y};
        CHECK(::ScreenToClient(hwnd, &expected_client) != FALSE);
        CHECK(!state.hits.empty());
        if (!state.hits.empty()) {
            const auto& h = state.hits.back();
            CHECK(h.msg == expect_msg);
            CHECK(std::abs(h.cx - expected_client.x) <= 1);
            CHECK(std::abs(h.cy - expected_client.y) <= 1);
        }
    };

    // 1. Center left click, off-center right click, near-corner left click with include_cursor=true.
    const auto started = session.start();
    CHECK(started.ok);
    pump_messages(80);
    run_click_check(0.5, 0.5, MOUSEEVENTF_LEFTDOWN, MOUSEEVENTF_LEFTUP, WM_LBUTTONDOWN);
    run_click_check(0.25, 0.75, MOUSEEVENTF_RIGHTDOWN, MOUSEEVENTF_RIGHTUP, WM_RBUTTONDOWN);
    run_click_check(0.9, 0.1, MOUSEEVENTF_LEFTDOWN, MOUSEEVENTF_LEFTUP, WM_LBUTTONDOWN);

    // 2. Move + resize hwnd between frames; next control call must track the live rect.
    CHECK(::SetWindowPos(hwnd, HWND_TOPMOST, 340, 240, 320, 240, SWP_SHOWWINDOW) != FALSE);
    pump_messages(80);
    run_click_check(0.5, 0.5, MOUSEEVENTF_LEFTDOWN, MOUSEEVENTF_LEFTUP, WM_LBUTTONDOWN);

    // 3. Toggle include_cursor = false; coordinates must stay identical.
    StreamCaptureUpdate upd;
    upd.include_cursor = false;
    const auto restarted = session.start(upd);
    CHECK(restarted.ok);
    pump_messages(80);
    run_click_check(0.5, 0.5, MOUSEEVENTF_LEFTDOWN, MOUSEEVENTF_LEFTUP, WM_LBUTTONDOWN);

    // 4. Downsample to rung 2 on a 640x480 window: JPEG shrinks, capture rect
    //    and control mapping stay on the full live hwnd rect, and a quality-only
    //    update skips capture restart.
    CHECK(::SetWindowPos(hwnd, HWND_TOPMOST, 220, 160, 640, 480, SWP_SHOWWINDOW) != FALSE);
    pump_messages(120);
    const auto before_scale = session.wait_frame(0, 1000);
    StreamCaptureUpdate scale_upd;
    scale_upd.adaptive_scale = false;
    scale_upd.scale_rung = 2;
    const auto scaled_res = session.start(scale_upd);
    CHECK(scaled_res.ok && !scaled_res.switched);
    // Force a repaint so WGC emits a fresh frame after the live rung update.
    ::InvalidateRect(hwnd, nullptr, TRUE);
    ::UpdateWindow(hwnd);
    pump_messages(120);
    const auto after_scale = session.wait_frame(before_scale.frame_count, 1500);
    CHECK(after_scale.jpeg != nullptr && after_scale.frame_count > before_scale.frame_count);
    if (after_scale.jpeg) {
        CHECK(after_scale.jpeg->scale_rung == 2);
        CHECK(after_scale.jpeg->source_width >= 600);
        CHECK(after_scale.jpeg->width < after_scale.jpeg->source_width);
        CHECK(after_scale.jpeg->height < after_scale.jpeg->source_height);
    }
    run_click_check(0.5, 0.5, MOUSEEVENTF_LEFTDOWN, MOUSEEVENTF_LEFTUP, WM_LBUTTONDOWN);
    run_click_check(0.9, 0.1, MOUSEEVENTF_LEFTDOWN, MOUSEEVENTF_LEFTUP, WM_LBUTTONDOWN);

    StreamCaptureUpdate qual_upd;
    qual_upd.mjpeg_quality = 55;
    const auto qual_res = session.start(qual_upd);
    CHECK(qual_res.ok && !qual_res.switched);

    session.stop();
}
#endif

} // namespace

int main(int argc, char** argv)
{
    bool run_live = true;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--pure-only") == 0)
            run_live = false;
    }

    test_pure_mapping();
#if defined(_WIN32)
    if (run_live)
        test_live_desktop_fixture();
#else
    (void)run_live;
#endif

    if (g_failures > 0) {
        std::cerr << g_failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "ok: pm-video-control-test (pure mapping"
#if defined(_WIN32)
              << (run_live ? " + live hwnd/cursor/click fixture" : "")
#endif
              << ")\n";
    return 0;
}
