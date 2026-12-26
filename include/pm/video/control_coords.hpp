#pragma once

// Pure coordinate normalization for remote pointer control.
// No Win32 headers, no globals, no side effects.

#include <algorithm>
#include <cmath>
#include <optional>

namespace pm::video {

struct ControlRect {
    int left = 0;
    int top = 0;
    int width = 0;
    int height = 0;
};

struct ControlPoint {
    int x = 0;
    int y = 0;
};

/// Maps normalized [0, 1] coordinates into desktop pixels within `rect`.
/// Non-finite values clamp to 0; out-of-range values clamp to [0, 1].
[[nodiscard]] inline std::optional<ControlPoint> map_normalized_point(
    const ControlRect& rect, double nx, double ny) noexcept
{
    if (rect.width <= 0 || rect.height <= 0)
        return std::nullopt;
    const double cx = std::isfinite(nx) ? std::clamp(nx, 0.0, 1.0) : 0.0;
    const double cy = std::isfinite(ny) ? std::clamp(ny, 0.0, 1.0) : 0.0;
    const int x = rect.left + static_cast<int>(std::llround(cx * static_cast<double>(rect.width - 1)));
    const int y = rect.top + static_cast<int>(std::llround(cy * static_cast<double>(rect.height - 1)));
    return ControlPoint{x, y};
}

/// Converts a desktop pixel coordinate into Windows SendInput
/// (MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK) space [0, 65535].
/// Uses pixel-center (+0.5) scaling so Windows floor(abs * extent / 65536)
/// lands on the exact requested pixel across single and multi-monitor desktops.
[[nodiscard]] inline ControlPoint virtual_desktop_absolute(
    ControlPoint pixel, const ControlRect& virtual_screen) noexcept
{
    if (virtual_screen.width <= 0 || virtual_screen.height <= 0)
        return ControlPoint{0, 0};
    const double mx = std::clamp(
        ((static_cast<double>(pixel.x - virtual_screen.left) + 0.5) * 65536.0)
            / static_cast<double>(virtual_screen.width),
        0.0, 65535.0);
    const double my = std::clamp(
        ((static_cast<double>(pixel.y - virtual_screen.top) + 0.5) * 65536.0)
            / static_cast<double>(virtual_screen.height),
        0.0, 65535.0);
    return ControlPoint{
        static_cast<int>(std::lround(mx)),
        static_cast<int>(std::lround(my)),
    };
}

} // namespace pm::video
