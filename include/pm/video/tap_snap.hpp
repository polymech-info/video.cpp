#pragma once

// Pure tap auto-correction (target snapping) policy for remote pointer control.
// No Win32 headers, no COM/UIA calls, no globals, no side effects.

#include "pm/video/control_coords.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pm::video {

enum class TapTargetKind {
    Container, ///< Non-interactive layout container (Pane, Group, Window, ToolBar, ...)
    Clickable, ///< Discrete interactive control (Button, CheckBox, TabItem, MenuItem, ...)
    Editable,  ///< Precision text/canvas/editable surface (Edit, Document, text input)
};

struct TapRect {
    int left = 0;
    int top = 0;
    int right = 0;
    int bottom = 0;

    [[nodiscard]] constexpr int width() const noexcept { return right - left; }
    [[nodiscard]] constexpr int height() const noexcept { return bottom - top; }
    [[nodiscard]] constexpr bool valid() const noexcept { return width() > 0 && height() > 0; }
    [[nodiscard]] constexpr long long area() const noexcept
    {
        return valid() ? static_cast<long long>(width()) * static_cast<long long>(height()) : 0;
    }
    [[nodiscard]] constexpr bool contains(ControlPoint p) const noexcept
    {
        return valid() && p.x >= left && p.x < right && p.y >= top && p.y < bottom;
    }
    [[nodiscard]] constexpr bool operator==(const TapRect& other) const noexcept = default;
};

struct NormalizedTapPoint {
    double nx = 0.0;
    double ny = 0.0;
};

struct NormalizedTapRect {
    double nl = 0.0;
    double nt = 0.0;
    double nr = 0.0;
    double nb = 0.0;
};

struct TapSnapCandidate {
    TapRect rect{};
    std::optional<ControlPoint> clickable_point{};
    TapTargetKind kind = TapTargetKind::Container;
    bool enabled = false;
    bool offscreen = false;
    bool password = false;
    std::string role;
    std::string label;
};

struct TapSnapPolicy {
    int radius_px = 24;            ///< Max edge distance (desktop px) from raw tap to clickable rect.
    long long max_control_area = 260000; ///< Ignore huge backdrop panes (> ~510x510 px) as snap magnets.
    int ambiguity_margin_px = 3;   ///< Skip snap when 2 distinct controls are nearly equidistant.
    int edge_inset_px = 3;         ///< Nudge taps within this border of a small clickable control.
    int edge_nudge_max_w = 140;    ///< Only edge-nudge small/medium controls (width <= this or height <= max_h).
    int edge_nudge_max_h = 64;
};

struct TapSnapDecision {
    bool snapped = false;
    ControlPoint point{};
    TapRect rect{};
    std::string role;
    std::string label;
    std::string reason; ///< direct_clickable | direct_editable | edge_nudged | snapped_nearby | ambiguous | none
};

/// Normalizes a UIA control type string (ASCII lowercase, strips spaces/dashes/underscores).
[[nodiscard]] inline std::string compact_role_ascii(std::string_view raw)
{
    std::string out;
    out.reserve(raw.size());
    for (unsigned char ch : raw) {
        if (ch == ' ' || ch == '-' || ch == '_')
            continue;
        out.push_back(static_cast<char>(std::tolower(ch)));
    }
    return out;
}

/// Classifies a UIA element into Container / Clickable / Editable.
[[nodiscard]] inline TapTargetKind classify_uia_role(
    std::string_view control_type,
    bool has_invoke,
    bool has_toggle,
    bool has_selection_item,
    bool has_expand_collapse,
    bool has_value,
    bool has_text,
    bool keyboard_focusable)
{
    const std::string ct = compact_role_ascii(control_type);
    if (ct == "edit" || ct == "document" || ct == "richedit")
        return TapTargetKind::Editable;

    if (ct == "button" || ct == "splitbutton" || ct == "hyperlink" || ct == "tabitem"
        || ct == "radiobutton" || ct == "checkbox" || ct == "menuitem" || ct == "switch"
        || ct == "combobox" || ct == "listitem" || ct == "treeitem")
        return TapTargetKind::Clickable;

    if (has_invoke || has_toggle || has_selection_item || has_expand_collapse)
        return TapTargetKind::Clickable;

    if (has_value || (has_text && keyboard_focusable))
        return TapTargetKind::Editable;

    return TapTargetKind::Container;
}

/// Squared Euclidean distance from `pt` to the nearest pixel inside `rect` (0 when inside).
[[nodiscard]] inline long long distance_sq_to_rect(ControlPoint pt, TapRect rect) noexcept
{
    if (!rect.valid())
        return 0x3FFFFFFFFFFFFFFFLL;
    const int max_x = rect.right - 1;
    const int max_y = rect.bottom - 1;
    const long long dx = pt.x < rect.left ? static_cast<long long>(rect.left - pt.x)
                       : (pt.x > max_x ? static_cast<long long>(pt.x - max_x) : 0LL);
    const long long dy = pt.y < rect.top ? static_cast<long long>(rect.top - pt.y)
                       : (pt.y > max_y ? static_cast<long long>(pt.y - max_y) : 0LL);
    return dx * dx + dy * dy;
}

/// Picks the safest click coordinate inside a candidate: UIA ClickablePoint when valid
/// and inside the bounding rect, otherwise the integer rect center.
[[nodiscard]] inline ControlPoint safe_target_point(const TapSnapCandidate& candidate) noexcept
{
    if (candidate.clickable_point && candidate.rect.contains(*candidate.clickable_point))
        return *candidate.clickable_point;
    return ControlPoint{
        candidate.rect.left + candidate.rect.width() / 2,
        candidate.rect.top + candidate.rect.height() / 2,
    };
}

/// Converts a client-supplied normalized touch radius (e.g. fingerDp / drawWidth) into
/// desktop physical pixels, clamped to [min_px, max_px].
[[nodiscard]] inline int compute_snap_radius_px(
    double norm_radius, const ControlRect& target, int min_px = 8, int max_px = 48) noexcept
{
    if (!std::isfinite(norm_radius) || norm_radius <= 0.0 || target.width <= 0 || target.height <= 0)
        return 0;
    const double extent = static_cast<double>(std::max(target.width, target.height));
    const int raw = static_cast<int>(std::lround(norm_radius * extent));
    return std::clamp(raw, min_px, max_px);
}

/// Converts a desktop pixel coordinate back to normalized [0, 1] space in `target`.
[[nodiscard]] inline std::optional<NormalizedTapPoint> normalize_point_in_target(
    ControlPoint pt, const ControlRect& target) noexcept
{
    if (target.width <= 0 || target.height <= 0)
        return std::nullopt;
    const double nx = target.width <= 1
        ? 0.0
        : std::clamp(static_cast<double>(pt.x - target.left) / static_cast<double>(target.width - 1), 0.0, 1.0);
    const double ny = target.height <= 1
        ? 0.0
        : std::clamp(static_cast<double>(pt.y - target.top) / static_cast<double>(target.height - 1), 0.0, 1.0);
    return NormalizedTapPoint{nx, ny};
}

/// Converts a desktop bounding rect into normalized [0, 1] space clipped to `target`.
[[nodiscard]] inline std::optional<NormalizedTapRect> normalize_rect_in_target(
    TapRect rect, const ControlRect& target) noexcept
{
    if (!rect.valid() || target.width <= 0 || target.height <= 0)
        return std::nullopt;
    const double nl = std::clamp(static_cast<double>(rect.left - target.left) / static_cast<double>(target.width), 0.0, 1.0);
    const double nt = std::clamp(static_cast<double>(rect.top - target.top) / static_cast<double>(target.height), 0.0, 1.0);
    const double nr = std::clamp(static_cast<double>(rect.right - target.left) / static_cast<double>(target.width), 0.0, 1.0);
    const double nb = std::clamp(static_cast<double>(rect.bottom - target.top) / static_cast<double>(target.height), 0.0, 1.0);
    if (nr <= nl || nb <= nt)
        return std::nullopt;
    return NormalizedTapRect{nl, nt, nr, nb};
}

/// Pure snap decision over a direct hit plus nearby candidates.
[[nodiscard]] inline TapSnapDecision choose_tap_snap(
    ControlPoint raw,
    const std::optional<TapSnapCandidate>& direct_hit,
    const std::vector<TapSnapCandidate>& nearby,
    TapSnapPolicy policy = {})
{
    TapSnapDecision out;
    out.point = raw;
    out.reason = "none";

    if (policy.radius_px <= 0)
        return out;

    if (direct_hit && direct_hit->enabled && !direct_hit->offscreen && direct_hit->rect.valid()) {
        if (direct_hit->kind == TapTargetKind::Editable) {
            out.rect = direct_hit->rect;
            out.role = direct_hit->role;
            out.label = direct_hit->password ? std::string{} : direct_hit->label;
            out.reason = "direct_editable";
            return out;
        }
        if (direct_hit->kind == TapTargetKind::Clickable && !direct_hit->password) {
            out.rect = direct_hit->rect;
            out.role = direct_hit->role;
            out.label = direct_hit->label;
            const bool compact = direct_hit->rect.width() <= policy.edge_nudge_max_w
                              || direct_hit->rect.height() <= policy.edge_nudge_max_h;
            const int inset = std::max(0, policy.edge_inset_px);
            const bool near_edge = compact && inset > 0 && direct_hit->rect.contains(raw)
                && ((raw.x - direct_hit->rect.left) < inset
                    || (direct_hit->rect.right - 1 - raw.x) < inset
                    || (raw.y - direct_hit->rect.top) < inset
                    || (direct_hit->rect.bottom - 1 - raw.y) < inset);
            if (near_edge) {
                const ControlPoint safe = safe_target_point(*direct_hit);
                if (safe.x != raw.x || safe.y != raw.y) {
                    out.snapped = true;
                    out.point = safe;
                    out.reason = "edge_nudged";
                    return out;
                }
            }
            out.reason = "direct_clickable";
            return out;
        }
    }

    struct Scored {
        const TapSnapCandidate* candidate = nullptr;
        long long dist_sq = 0;
        long long area = 0;
    };

    const long long max_dist_sq = static_cast<long long>(policy.radius_px) * static_cast<long long>(policy.radius_px);
    std::vector<Scored> scored;
    scored.reserve(nearby.size());

    for (const auto& c : nearby) {
        if (!c.enabled || c.offscreen || c.password || c.kind != TapTargetKind::Clickable)
            continue;
        if (!c.rect.valid())
            continue;
        const long long area = c.rect.area();
        if (policy.max_control_area > 0 && area > policy.max_control_area)
            continue;
        const long long dsq = distance_sq_to_rect(raw, c.rect);
        if (dsq > max_dist_sq)
            continue;
        // Deduplicate identical bounding rects (ring probes often hit the same control twice).
        bool duplicate = false;
        for (auto& existing : scored) {
            if (existing.candidate->rect == c.rect) {
                // Keep the version with clickable_point or non-empty label if better.
                if ((!existing.candidate->clickable_point && c.clickable_point)
                    || (existing.candidate->label.empty() && !c.label.empty())) {
                    existing.candidate = &c;
                }
                duplicate = true;
                break;
            }
        }
        if (!duplicate)
            scored.push_back(Scored{&c, dsq, area});
    }

    if (scored.empty())
        return out;

    std::sort(scored.begin(), scored.end(), [](const Scored& a, const Scored& b) {
        if (a.dist_sq != b.dist_sq)
            return a.dist_sq < b.dist_sq;
        return a.area < b.area;
    });

    const auto& best = scored[0];
    if (scored.size() >= 2 && policy.ambiguity_margin_px > 0) {
        const double d0 = std::sqrt(static_cast<double>(best.dist_sq));
        const double d1 = std::sqrt(static_cast<double>(scored[1].dist_sq));
        // If two distinct controls are nearly equidistant from a tap that missed both,
        // avoid guessing the wrong neighbor (e.g. gap between Save and Delete).
        if (d0 > 2.0 && (d1 - d0) <= static_cast<double>(policy.ambiguity_margin_px)) {
            out.reason = "ambiguous";
            return out;
        }
    }

    out.snapped = true;
    out.point = safe_target_point(*best.candidate);
    out.rect = best.candidate->rect;
    out.role = best.candidate->role;
    out.label = best.candidate->label;
    out.reason = "snapped_nearby";
    return out;
}

} // namespace pm::video
