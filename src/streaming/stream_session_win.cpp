#if !defined(_WIN32)
#error stream_session_win.cpp is the Win32 stream target body
#endif

#include "stream_session_target.hpp"

#include "pm/video/hooks.hpp"
#include "pm/video/screen.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <string>

namespace pm::video {
namespace {

std::string narrow_wide(const std::wstring& s)
{
    if (s.empty())
        return {};
    const int n = ::WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()),
                                        nullptr, 0, nullptr, nullptr);
    if (n <= 0)
        return {};
    std::string out(static_cast<size_t>(n), '\0');
    if (::WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()),
                              out.data(), n, nullptr, nullptr) <= 0)
        return {};
    return out;
}

struct FindHwndCtx {
    std::string glob;
    HWND result = nullptr;
};

BOOL CALLBACK find_hwnd_cb(HWND hwnd, LPARAM lp)
{
    if (!::IsWindowVisible(hwnd))
        return TRUE;
    wchar_t title[512] = {};
    ::GetWindowTextW(hwnd, title, 512);
    if (title[0] == L'\0')
        return TRUE;
    auto* ctx = reinterpret_cast<FindHwndCtx*>(lp);
    if (wintitle_glob_match(narrow_wide(title), ctx->glob)) {
        ctx->result = ::GetAncestor(hwnd, GA_ROOT);
        return FALSE;
    }
    return TRUE;
}

HWND resolve_target_hwnd(const ScreenSpec& spec)
{
    if (spec.hwnd != 0) {
        HWND hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(spec.hwnd));
        if (::IsWindow(hwnd))
            return ::GetAncestor(hwnd, GA_ROOT);
    }
    if (!spec.wintitle_glob.empty()) {
        FindHwndCtx ctx;
        ctx.glob = spec.wintitle_glob;
        ::EnumWindows(find_hwnd_cb, reinterpret_cast<LPARAM>(&ctx));
        return ctx.result;
    }
    return nullptr;
}

} // namespace

bool stream_refresh_target(StreamTarget& target)
{
    ScreenSpec spec;
    if (!parse_screen_spec(target.input, spec)) {
        log_info("[video-stream/control] target refresh skipped: input is not screen spec input="
                 + target.input);
        return false;
    }
    const RECT r = resolve_screen_rect(spec);
    const int w = r.right - r.left;
    const int h = r.bottom - r.top;
    if (w <= 0 || h <= 0) {
        log_info("[video-stream/control] target refresh failed: empty rect input=" + target.input);
        return false;
    }
    HWND hwnd = resolve_target_hwnd(spec);
    target.has_rect = true;
    target.l = r.left;
    target.t = r.top;
    target.w = w;
    target.h = h;
    target.hwnd = reinterpret_cast<std::uintptr_t>(hwnd);
    log_info("[video-stream/control] target refresh input=" + target.input
             + " rect=" + std::to_string(r.left) + "," + std::to_string(r.top)
             + "," + std::to_string(w) + "x" + std::to_string(h)
             + " hwnd=" + std::to_string(target.hwnd));
    return true;
}

nlohmann::json screens_windows_json_impl()
{
    const auto monitors = ScreenSource::enumerate_monitors();
    const auto windows = ScreenSource::enumerate_windows();
    nlohmann::json out;
    auto& mons = out["monitors"] = nlohmann::json::array();
    for (const auto& m : monitors) {
        mons.push_back({{"index", m.index},
                        {"name", m.name},
                        {"x", m.x},
                        {"y", m.y},
                        {"w", m.w},
                        {"h", m.h},
                        {"primary", m.is_primary},
                        {"is_primary", m.is_primary},
                        {"refreshHz", m.refresh_hz},
                        {"dpiX", m.dpi_x},
                        {"dpiY", m.dpi_y},
                        {"spec", "screen:" + std::to_string(m.index)}});
    }
    auto& wins = out["windows"] = nlohmann::json::array();
    for (const auto& w : windows) {
        const auto hwnd_value = reinterpret_cast<std::uintptr_t>(w.hwnd);
        wins.push_back({{"title", w.title},
                        {"pid", w.pid},
                        {"hwnd", hwnd_value},
                        {"x", w.x},
                        {"y", w.y},
                        {"w", w.w},
                        {"h", w.h},
                        {"spec", "screen:0:hwnd=" + std::to_string(hwnd_value)}});
    }
    return out;
}

} // namespace pm::video
