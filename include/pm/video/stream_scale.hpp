#pragma once

// Pure adaptive spatial downsampling policy and area downsampler for live
// MJPEG watch streams. No sockets, no clocks, no globals.

#include "pm/video/frame.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <vector>

namespace pm::video {

struct StreamSize {
    int width = 0;
    int height = 0;

    bool operator==(const StreamSize&) const = default;
};

struct StreamScaleStep {
    int num = 1;
    int den = 1;
};

inline constexpr int kStreamScaleRungCount = 5;
inline constexpr int kStreamScaleMaxRung = kStreamScaleRungCount - 1;
inline constexpr int kStreamScaleMinLongEdge = 320;
inline constexpr int kStreamScaleDefaultStartLongEdge = 1280;

inline constexpr std::array<StreamScaleStep, kStreamScaleRungCount> kStreamScaleLadder = {{
    {1, 1},
    {3, 4},
    {1, 2},
    {3, 8},
    {1, 4},
}};

struct StreamScalePolicy {
    int  min_hold_ms         = 1000;
    int  step_up_windows     = 3;
    int  step_up_pct         = 45;
    int  write_pressure_pct  = 80;
    int  encode_pressure_pct = 75;
    int  skip_pressure_count = 2;
    bool adaptive            = true;
};

struct StreamScaleState {
    int       rung          = 0;
    long long held_ms       = 0;
    int       quiet_windows = 0;
};

struct StreamScaleWindow {
    StreamSize source;
    int        target_fps      = 15;
    int        mjpeg_quality   = 70;
    /// `< 0` derives from `quality_default_bitrate_kbps`, `0` = congestion-only (no byte cap),
    /// `> 0` enforces an explicit bitrate ceiling.
    int        budget_kbps     = -1;
    long long  window_ms       = 1000;
    long long  mean_jpeg_bytes = 0;
    double     delivered_fps   = 0.0;
    long long  max_write_us    = 0;
    long long  mean_encode_us  = 0;
    long long  skipped_frames  = 0;
    bool       has_viewer      = false;
};

enum class StreamScaleReason {
    Hold,
    Disabled,
    OverBudget,
    SlowSocket,
    SkippedFrames,
    SlowEncode,
    QuietStepUp,
};

struct StreamScaleDecision {
    StreamScaleState  next_state;
    StreamSize        encode_size;
    StreamScaleReason reason                 = StreamScaleReason::Hold;
    long long         measured_bytes_per_sec = 0;
    long long         budget_bytes_per_sec   = 0;
    bool              changed                = false;
};

[[nodiscard]] inline const char* stream_scale_reason_name(StreamScaleReason reason) noexcept
{
    switch (reason) {
    case StreamScaleReason::Hold:          return "hold";
    case StreamScaleReason::Disabled:      return "disabled";
    case StreamScaleReason::OverBudget:    return "overBudget";
    case StreamScaleReason::SlowSocket:    return "slowSocket";
    case StreamScaleReason::SkippedFrames: return "skippedFrames";
    case StreamScaleReason::SlowEncode:    return "slowEncode";
    case StreamScaleReason::QuietStepUp:   return "quietStepUp";
    }
    return "hold";
}

[[nodiscard]] inline int clamp_stream_scale_rung(int rung) noexcept
{
    return std::clamp(rung, 0, kStreamScaleMaxRung);
}

/// Default bitrate budget for a Watch quality preset and FPS.
/// Returns `0` for High (`>= 78`) so sharp desktop screens stay native on an
/// uncongested LAN and only scale down under real socket/encode pressure.
[[nodiscard]] inline int quality_default_bitrate_kbps(int mjpeg_quality, int target_fps = 15) noexcept
{
    if (mjpeg_quality >= 78)
        return 0;
    const int fps = std::clamp(target_fps, 1, 60);
    if (mjpeg_quality <= 45)
        return std::clamp((2000 * fps + 7) / 15, 1000, 4000);
    return std::clamp((6000 * fps + 7) / 15, 3000, 12000);
}

[[nodiscard]] inline int round_down_even_clamped(int value, int max_even) noexcept
{
    if (max_even <= 1)
        return std::max(0, max_even);
    int v = std::clamp(value, 2, max_even);
    v &= ~1;
    return std::max(2, v);
}

/// Computes the even-aligned encode dimensions for `source` at `rung`.
/// Never exceeds `source`, keeps aspect ratio, and refuses to scale below
/// `kStreamScaleMinLongEdge` (or the source itself if already smaller).
[[nodiscard]] inline StreamSize stream_scale_size(StreamSize source, int rung) noexcept
{
    if (source.width <= 0 || source.height <= 0)
        return {};

    const int even_src_w = source.width >= 2 ? (source.width & ~1) : source.width;
    const int even_src_h = source.height >= 2 ? (source.height & ~1) : source.height;
    const int clamped_rung = clamp_stream_scale_rung(rung);
    if (clamped_rung == 0)
        return {even_src_w, even_src_h};

    const int src_long = std::max(even_src_w, even_src_h);
    if (src_long <= kStreamScaleMinLongEdge)
        return {even_src_w, even_src_h};

    const StreamScaleStep step = kStreamScaleLadder[static_cast<std::size_t>(clamped_rung)];
    long long raw_w = (static_cast<long long>(source.width) * step.num + step.den / 2) / step.den;
    long long raw_h = (static_cast<long long>(source.height) * step.num + step.den / 2) / step.den;

    const long long scaled_long = std::max(raw_w, raw_h);
    if (scaled_long < kStreamScaleMinLongEdge) {
        if (even_src_w >= even_src_h) {
            raw_w = kStreamScaleMinLongEdge;
            raw_h = (static_cast<long long>(kStreamScaleMinLongEdge) * source.height + source.width / 2)
                  / source.width;
        } else {
            raw_h = kStreamScaleMinLongEdge;
            raw_w = (static_cast<long long>(kStreamScaleMinLongEdge) * source.width + source.height / 2)
                  / source.height;
        }
    }

    return {
        round_down_even_clamped(static_cast<int>(raw_w), even_src_w),
        round_down_even_clamped(static_cast<int>(raw_h), even_src_h),
    };
}

/// Default starting rung for a source: native (0) on High quality (`>= 78`) or
/// sources `<= 1280` px; rung 2 (1/2) for larger sources on Low/Medium.
[[nodiscard]] inline int default_stream_scale_rung(StreamSize source, int mjpeg_quality = 70) noexcept
{
    if (source.width <= 0 || source.height <= 0)
        return 0;
    if (mjpeg_quality >= 78)
        return 0;
    const int long_edge = std::max(source.width, source.height);
    if (long_edge > kStreamScaleDefaultStartLongEdge)
        return 2;
    return 0;
}

/// Pure bandwidth + congestion planner. Advances at most one rung per window.
[[nodiscard]] inline StreamScaleDecision plan_stream_scale(
    StreamScaleState current,
    const StreamScaleWindow& window,
    const StreamScalePolicy& policy = {}) noexcept
{
    StreamScaleDecision out;
    current.rung = clamp_stream_scale_rung(current.rung);
    if (current.held_ms < 0)
        current.held_ms = 0;
    if (current.quiet_windows < 0)
        current.quiet_windows = 0;

    const int fps = std::clamp(window.target_fps, 1, 240);
    const int budget_kbps = window.budget_kbps >= 0
        ? window.budget_kbps
        : quality_default_bitrate_kbps(window.mjpeg_quality, fps);
    const long long budget_bps = budget_kbps > 0
        ? (static_cast<long long>(budget_kbps) * 1000LL) / 8LL
        : 0LL;

    const double rate_fps = (window.delivered_fps > 0.0)
        ? window.delivered_fps
        : static_cast<double>(fps);
    const long long measured_bps = (window.mean_jpeg_bytes > 0 && rate_fps > 0.0)
        ? static_cast<long long>(std::llround(static_cast<double>(window.mean_jpeg_bytes) * rate_fps))
        : 0LL;

    out.budget_bytes_per_sec = budget_bps;
    out.measured_bytes_per_sec = measured_bps;
    out.next_state = current;
    out.encode_size = stream_scale_size(window.source, current.rung);

    if (!policy.adaptive) {
        out.reason = StreamScaleReason::Disabled;
        return out;
    }

    const long long dt_ms = std::max(0LL, window.window_ms);
    out.next_state.held_ms += dt_ms;

    if (window.source.width <= 0 || window.source.height <= 0 || window.mean_jpeg_bytes <= 0) {
        out.reason = StreamScaleReason::Hold;
        return out;
    }

    const long long frame_interval_us = 1000000LL / static_cast<long long>(fps);
    const bool slow_socket = window.has_viewer
        && window.max_write_us > 0
        && window.max_write_us * 100LL >= frame_interval_us * static_cast<long long>(policy.write_pressure_pct);
    const bool skipped = window.has_viewer
        && policy.skip_pressure_count > 0
        && window.skipped_frames >= static_cast<long long>(policy.skip_pressure_count);
    const bool over_budget = budget_bps > 0 && measured_bps > budget_bps;
    const bool slow_encode = window.mean_encode_us > 0
        && window.mean_encode_us * 100LL >= frame_interval_us * static_cast<long long>(policy.encode_pressure_pct);

    if (slow_socket || skipped || over_budget || slow_encode) {
        out.next_state.quiet_windows = 0;
        const StreamScaleReason pressure_reason =
            slow_socket ? StreamScaleReason::SlowSocket :
            skipped     ? StreamScaleReason::SkippedFrames :
            over_budget ? StreamScaleReason::OverBudget :
                          StreamScaleReason::SlowEncode;

        if (out.next_state.held_ms >= policy.min_hold_ms && current.rung < kStreamScaleMaxRung) {
            const StreamSize cur_size = stream_scale_size(window.source, current.rung);
            const StreamSize next_size = stream_scale_size(window.source, current.rung + 1);
            if (next_size != cur_size) {
                out.next_state.rung = current.rung + 1;
                out.next_state.held_ms = 0;
                out.encode_size = next_size;
                out.reason = pressure_reason;
                out.changed = true;
                return out;
            }
        }
        out.reason = pressure_reason;
        return out;
    }

    const bool quiet_bandwidth = budget_bps > 0
        ? (measured_bps * 100LL <= budget_bps * static_cast<long long>(policy.step_up_pct))
        : ((!window.has_viewer || window.max_write_us * 100LL <= frame_interval_us * 40LL)
           && window.mean_encode_us * 100LL <= frame_interval_us * 50LL);
    const bool no_skips = !window.has_viewer || window.skipped_frames == 0;

    if (quiet_bandwidth && no_skips) {
        out.next_state.quiet_windows += 1;
        if (out.next_state.held_ms >= policy.min_hold_ms
            && out.next_state.quiet_windows >= std::max(1, policy.step_up_windows)
            && current.rung > 0) {
            const StreamSize cur_size = stream_scale_size(window.source, current.rung);
            const StreamSize prev_size = stream_scale_size(window.source, current.rung - 1);
            out.next_state.rung = current.rung - 1;
            out.next_state.held_ms = 0;
            out.next_state.quiet_windows = 0;
            out.encode_size = prev_size;
            out.reason = StreamScaleReason::QuietStepUp;
            out.changed = (prev_size != cur_size) || (out.next_state.rung != current.rung);
            return out;
        }
    } else {
        out.next_state.quiet_windows = 0;
    }

    out.reason = StreamScaleReason::Hold;
    return out;
}

/// Exact integer separable area downsampler for packed BGR24/RGB24 frames.
/// Output is tightly packed (`dst_w * 3` stride). Reuses `dst_bytes` when the
/// byte count matches. Rejects upscaling (`dst_w > src.width` or `dst_h > src.height`).
bool downsample_bgr24_area(const VideoFrame& src,
                           int dst_w,
                           int dst_h,
                           std::vector<std::uint8_t>& dst_bytes);

} // namespace pm::video
