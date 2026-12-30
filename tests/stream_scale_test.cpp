#include "pm/video/capture.hpp"
#include "pm/video/stream_scale.hpp"

#include <cmath>
#include <cstdint>
#include <iostream>
#include <vector>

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

using namespace pm::video;

bool parse_jpeg_sof(const std::vector<std::uint8_t>& jpeg, int& w, int& h)
{
    if (jpeg.size() < 4 || jpeg[0] != 0xFF || jpeg[1] != 0xD8)
        return false;
    std::size_t i = 2;
    while (i + 4 <= jpeg.size()) {
        while (i < jpeg.size() && jpeg[i] != 0xFF)
            ++i;
        while (i < jpeg.size() && jpeg[i] == 0xFF)
            ++i;
        if (i >= jpeg.size())
            return false;
        const std::uint8_t marker = jpeg[i++];
        if (marker == 0xD9 || marker == 0xDA)
            return false;
        if (i + 2 > jpeg.size())
            return false;
        const std::size_t len = (static_cast<std::size_t>(jpeg[i]) << 8) | jpeg[i + 1];
        if (len < 2 || i + len > jpeg.size())
            return false;
        const bool is_sof = (marker >= 0xC0 && marker <= 0xC3)
                         || (marker >= 0xC5 && marker <= 0xC7)
                         || (marker >= 0xC9 && marker <= 0xCB)
                         || (marker >= 0xCD && marker <= 0xCF);
        if (is_sof && len >= 7) {
            h = (static_cast<int>(jpeg[i + 3]) << 8) | jpeg[i + 4];
            w = (static_cast<int>(jpeg[i + 5]) << 8) | jpeg[i + 6];
            return true;
        }
        i += len;
    }
    return false;
}

VideoFrame make_solid_frame(int w, int h, int extra_pad, std::uint8_t b, std::uint8_t g, std::uint8_t r)
{
    VideoFrame f;
    f.width = w;
    f.height = h;
    f.stride = w * 3 + extra_pad;
    f.format = PixelFormat::BGR24;
    f.data.assign(static_cast<std::size_t>(f.stride) * static_cast<std::size_t>(h), 0xCC);
    for (int y = 0; y < h; ++y) {
        std::uint8_t* row = f.data.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(f.stride);
        for (int x = 0; x < w; ++x) {
            row[x * 3 + 0] = b;
            row[x * 3 + 1] = g;
            row[x * 3 + 2] = r;
        }
    }
    return f;
}

// High-frequency synthetic desktop-like frame: checkerboard tiles + colored bars + fine grid.
VideoFrame make_textured_frame(int w, int h)
{
    VideoFrame f;
    f.width = w;
    f.height = h;
    f.stride = w * 3;
    f.format = PixelFormat::BGR24;
    f.data.resize(static_cast<std::size_t>(f.stride) * static_cast<std::size_t>(h));
    for (int y = 0; y < h; ++y) {
        std::uint8_t* row = f.data.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(f.stride);
        for (int x = 0; x < w; ++x) {
            const bool fine_check = (((x >> 2) ^ (y >> 2)) & 1) != 0;
            const bool grid = (x % 32 == 0) || (y % 24 == 0);
            const std::uint8_t grad_x = static_cast<std::uint8_t>((x * 255) / std::max(1, w - 1));
            const std::uint8_t grad_y = static_cast<std::uint8_t>((y * 255) / std::max(1, h - 1));
            std::uint8_t b = fine_check ? static_cast<std::uint8_t>(40 + (grad_x / 2)) : static_cast<std::uint8_t>(180 - (grad_y / 3));
            std::uint8_t g = fine_check ? static_cast<std::uint8_t>(200 - (grad_x / 3)) : static_cast<std::uint8_t>(60 + (grad_y / 2));
            std::uint8_t r = static_cast<std::uint8_t>((grad_x ^ grad_y) & 0xFF);
            if (grid) {
                b = 250;
                g = 250;
                r = 250;
            }
            row[x * 3 + 0] = b;
            row[x * 3 + 1] = g;
            row[x * 3 + 2] = r;
        }
    }
    return f;
}

void test_ladder()
{
    // 1920x1080 exact ladder from docs/llm/video-live-next.md.
    CHECK((stream_scale_size({1920, 1080}, 0) == StreamSize{1920, 1080}));
    CHECK((stream_scale_size({1920, 1080}, 1) == StreamSize{1440, 810}));
    CHECK((stream_scale_size({1920, 1080}, 2) == StreamSize{960, 540}));
    CHECK((stream_scale_size({1920, 1080}, 3) == StreamSize{720, 404}));
    CHECK((stream_scale_size({1920, 1080}, 4) == StreamSize{480, 270}));

    // Clamping rungs outside [0, 4].
    CHECK((stream_scale_size({1920, 1080}, -3) == StreamSize{1920, 1080}));
    CHECK((stream_scale_size({1920, 1080}, 99) == StreamSize{480, 270}));

    // 1280x720 stays even and hits floor cleanly at 320x180.
    CHECK((stream_scale_size({1280, 720}, 0) == StreamSize{1280, 720}));
    CHECK((stream_scale_size({1280, 720}, 2) == StreamSize{640, 360}));
    CHECK((stream_scale_size({1280, 720}, 4) == StreamSize{320, 180}));

    // Odd sources stay even and never exceed source.
    const StreamSize odd0 = stream_scale_size({1921, 1081}, 0);
    CHECK(odd0.width == 1920 && odd0.height == 1080);
    for (int r = 0; r <= kStreamScaleMaxRung; ++r) {
        const StreamSize s = stream_scale_size({1921, 1081}, r);
        CHECK((s.width & 1) == 0 && (s.height & 1) == 0);
        CHECK(s.width <= 1921 && s.height <= 1081);
        const double src_aspect = 1921.0 / 1081.0;
        const double enc_aspect = static_cast<double>(s.width) / static_cast<double>(s.height);
        CHECK(std::abs(src_aspect - enc_aspect) < 0.03);
    }

    // Portrait preserves aspect and floors long edge at 320.
    const StreamSize port4 = stream_scale_size({1080, 1920}, 4);
    CHECK(port4 == (StreamSize{270, 480}));

    // Small source already below floor never shrinks below source (only even-rounds).
    CHECK((stream_scale_size({300, 200}, 0) == StreamSize{300, 200}));
    CHECK((stream_scale_size({300, 200}, 4) == StreamSize{300, 200}));
    CHECK((stream_scale_size({301, 201}, 4) == StreamSize{300, 200}));

    // Edge sizes: 1x1 and invalid.
    CHECK((stream_scale_size({1, 1}, 0) == StreamSize{1, 1}));
    CHECK((stream_scale_size({1, 1}, 4) == StreamSize{1, 1}));
    CHECK((stream_scale_size({0, 1080}, 0) == StreamSize{0, 0}));
    CHECK((stream_scale_size({1920, -1}, 2) == StreamSize{0, 0}));

    // Default start rung: High starts native even above 1280px; Low/Medium start at rung 2.
    CHECK(default_stream_scale_rung({1920, 1080}, 70) == 2);
    CHECK(default_stream_scale_rung({1281, 720}, 70) == 2);
    CHECK(default_stream_scale_rung({1920, 1080}, 85) == 0);
    CHECK(default_stream_scale_rung({1280, 720}, 70) == 0);
    CHECK(default_stream_scale_rung({800, 600}, 70) == 0);

    // Default bitrate budgets: High is congestion-only (0); Low/Medium scale with FPS.
    CHECK(quality_default_bitrate_kbps(85, 15) == 0);
    CHECK(quality_default_bitrate_kbps(85, 24) == 0);
    CHECK(quality_default_bitrate_kbps(70, 15) == 6000);
    CHECK(quality_default_bitrate_kbps(70, 24) > quality_default_bitrate_kbps(70, 15));
    CHECK(quality_default_bitrate_kbps(40, 15) == 2000);
    CHECK(quality_default_bitrate_kbps(40, 24) > quality_default_bitrate_kbps(40, 15));
}

void test_area_downsample()
{
    // Solid color with padded source stride stays exact across all rungs.
    const VideoFrame solid = make_solid_frame(640, 360, 16, 37, 149, 211);
    std::vector<std::uint8_t> out;
    for (int r = 0; r <= kStreamScaleMaxRung; ++r) {
        const StreamSize sz = stream_scale_size({solid.width, solid.height}, r);
        CHECK(downsample_bgr24_area(solid, sz.width, sz.height, out));
        CHECK(out.size() == static_cast<std::size_t>(sz.width) * static_cast<std::size_t>(sz.height) * 3u);
        for (std::size_t i = 0; i < out.size(); i += 3) {
            if (out[i] != 37 || out[i + 1] != 149 || out[i + 2] != 211) {
                CHECK(false);
                break;
            }
        }
    }

    // Odd-half HWND sizes (776x826 -> 388x412, 572x826 -> 428x620) stay solid-exact.
    for (const StreamSize src_sz : {StreamSize{776, 826}, StreamSize{572, 826}}) {
        const VideoFrame hwnd = make_solid_frame(src_sz.width, src_sz.height, 4, 29, 173, 241);
        for (int r : {1, 2, 3, 4}) {
            const StreamSize dst_sz = stream_scale_size(src_sz, r);
            CHECK(downsample_bgr24_area(hwnd, dst_sz.width, dst_sz.height, out));
            for (std::size_t i = 0; i < out.size(); i += 3) {
                if (out[i] != 29 || out[i + 1] != 173 || out[i + 2] != 241) {
                    CHECK(false);
                    break;
                }
            }
        }
    }

    // 1px black/white checkerboard downsampled 2x2 averages to mid-gray (128).
    VideoFrame checker;
    checker.width = 64;
    checker.height = 64;
    checker.stride = 64 * 3;
    checker.format = PixelFormat::BGR24;
    checker.data.resize(static_cast<std::size_t>(checker.stride) * 64u);
    for (int y = 0; y < 64; ++y) {
        for (int x = 0; x < 64; ++x) {
            const std::uint8_t v = ((x ^ y) & 1) ? 255 : 0;
            const std::size_t off = (static_cast<std::size_t>(y) * 64u + static_cast<std::size_t>(x)) * 3u;
            checker.data[off] = v;
            checker.data[off + 1] = v;
            checker.data[off + 2] = v;
        }
    }
    CHECK(downsample_bgr24_area(checker, 32, 32, out));
    CHECK(out.size() == 32u * 32u * 3u);
    for (std::uint8_t v : out) {
        if (v != 128) {
            CHECK(false);
            break;
        }
    }

    // Buffer reuse: same destination size keeps data pointer when capacity matches.
    const std::uint8_t* ptr_before = out.data();
    CHECK(downsample_bgr24_area(checker, 32, 32, out));
    CHECK(out.data() == ptr_before);

    // Rejects upscaling and invalid inputs.
    CHECK(!downsample_bgr24_area(checker, 128, 64, out));
    CHECK(out.empty());
    CHECK(!downsample_bgr24_area(checker, 0, 32, out));
}

void test_jpeg_bytes_drop_per_rung()
{
    ensure_com_initialized();
    const VideoFrame src = make_textured_frame(1920, 1080);
    std::vector<std::uint8_t> scaled_buf;

    for (int quality : {40, 70, 85}) {
        std::size_t prev_bytes = 0;
        for (int rung = 0; rung <= kStreamScaleMaxRung; ++rung) {
            const StreamSize sz = stream_scale_size({src.width, src.height}, rung);
            std::vector<std::uint8_t> jpeg;
            if (sz.width == src.width && sz.height == src.height) {
                jpeg = encode_jpeg(src, quality);
            } else {
                CHECK(downsample_bgr24_area(src, sz.width, sz.height, scaled_buf));
                VideoFrame scaled;
                scaled.width = sz.width;
                scaled.height = sz.height;
                scaled.stride = sz.width * 3;
                scaled.format = PixelFormat::BGR24;
                scaled.data.swap(scaled_buf);
                jpeg = encode_jpeg(scaled, quality);
                scaled_buf.swap(scaled.data);
            }
            CHECK(!jpeg.empty());
            int sof_w = 0, sof_h = 0;
            CHECK(parse_jpeg_sof(jpeg, sof_w, sof_h));
            CHECK(sof_w == sz.width && sof_h == sz.height);
            if (rung > 0) {
                CHECK(jpeg.size() < prev_bytes);
            }
            prev_bytes = jpeg.size();
        }
    }
}

void test_planner()
{
    const StreamScalePolicy policy;
    StreamScaleState st{.rung = 0, .held_ms = 0, .quiet_windows = 0};

    // Short window (< min_hold_ms) must NOT step down yet.
    auto d = plan_stream_scale(st, {
        .source = {1920, 1080},
        .target_fps = 15,
        .mjpeg_quality = 70,
        .budget_kbps = 4000, // 500 KB/s
        .window_ms = 400,
        .mean_jpeg_bytes = 120000, // 1.8 MB/s -> way over budget
        .delivered_fps = 15.0,
    }, policy);
    CHECK(!d.changed);
    CHECK(d.next_state.rung == 0);
    CHECK(d.reason == StreamScaleReason::OverBudget);

    // Completing the 1s dwell steps down exactly ONE rung.
    d = plan_stream_scale(d.next_state, {
        .source = {1920, 1080},
        .target_fps = 15,
        .mjpeg_quality = 70,
        .budget_kbps = 4000,
        .window_ms = 600,
        .mean_jpeg_bytes = 120000,
        .delivered_fps = 15.0,
    }, policy);
    CHECK(d.changed);
    CHECK(d.next_state.rung == 1);
    CHECK((d.encode_size == StreamSize{1440, 810}));
    CHECK(d.reason == StreamScaleReason::OverBudget);

    // Slow socket steps down even if measured bytes/sec is under budget.
    d = plan_stream_scale(d.next_state, {
        .source = {1920, 1080},
        .target_fps = 15, // frame interval = 66,666 us; 80% = 53,333 us
        .mjpeg_quality = 70,
        .budget_kbps = 8000,
        .window_ms = 1000,
        .mean_jpeg_bytes = 10000,
        .delivered_fps = 10.0,
        .max_write_us = 60000,
        .has_viewer = true,
    }, policy);
    CHECK(d.changed);
    CHECK(d.next_state.rung == 2);
    CHECK(d.reason == StreamScaleReason::SlowSocket);

    // Skipped frames step down even if write_us wasn't reported.
    d = plan_stream_scale(d.next_state, {
        .source = {1920, 1080},
        .target_fps = 15,
        .mjpeg_quality = 70,
        .budget_kbps = 8000,
        .window_ms = 1000,
        .mean_jpeg_bytes = 10000,
        .delivered_fps = 8.0,
        .skipped_frames = 4,
        .has_viewer = true,
    }, policy);
    CHECK(d.changed);
    CHECK(d.next_state.rung == 3);
    CHECK(d.reason == StreamScaleReason::SkippedFrames);

    // Step down to floor (rung 4), then floor sticks.
    d = plan_stream_scale(d.next_state, {
        .source = {1920, 1080},
        .target_fps = 15,
        .mjpeg_quality = 70,
        .budget_kbps = 1000,
        .window_ms = 1000,
        .mean_jpeg_bytes = 50000,
        .delivered_fps = 15.0,
    }, policy);
    CHECK(d.changed && d.next_state.rung == 4);
    d = plan_stream_scale(d.next_state, {
        .source = {1920, 1080},
        .target_fps = 15,
        .mjpeg_quality = 70,
        .budget_kbps = 1000,
        .window_ms = 1000,
        .mean_jpeg_bytes = 50000,
        .delivered_fps = 15.0,
    }, policy);
    CHECK(!d.changed && d.next_state.rung == 4);

    // Deadband (65% of budget) holds without oscillating back up and immediately overshooting.
    d = plan_stream_scale(d.next_state, {
        .source = {1920, 1080},
        .target_fps = 15,
        .mjpeg_quality = 70,
        .budget_kbps = 4000, // 500 KB/s; 65% = 325 KB/s -> ~21666 B/frame
        .window_ms = 1000,
        .mean_jpeg_bytes = 21666,
        .delivered_fps = 15.0,
    }, policy);
    CHECK(!d.changed && d.next_state.rung == 4 && d.reason == StreamScaleReason::Hold);
    CHECK(d.next_state.quiet_windows == 0);

    // Quiet under-45% requires step_up_windows (3) consecutive windows before stepping up.
    StreamScaleWindow quiet_win{
        .source = {1920, 1080},
        .target_fps = 15,
        .mjpeg_quality = 70,
        .budget_kbps = 4000, // 500 KB/s; 45% = 225 KB/s
        .window_ms = 1000,
        .mean_jpeg_bytes = 10000, // 150 KB/s = 30%
        .delivered_fps = 15.0,
        .has_viewer = true,
    };
    d = plan_stream_scale(d.next_state, quiet_win, policy);
    CHECK(!d.changed && d.next_state.rung == 4 && d.next_state.quiet_windows == 1);
    d = plan_stream_scale(d.next_state, quiet_win, policy);
    CHECK(!d.changed && d.next_state.rung == 4 && d.next_state.quiet_windows == 2);
    d = plan_stream_scale(d.next_state, quiet_win, policy);
    CHECK(d.changed && d.next_state.rung == 3 && d.reason == StreamScaleReason::QuietStepUp);

    // High quality (q85, default budget=0) stays at native rung 0 on a fast link even at high MB/s,
    // steps down under SlowSocket congestion, and recovers to rung 0 when the link quiets down.
    StreamScaleState high_st{.rung = 0, .held_ms = 0, .quiet_windows = 0};
    auto hd = plan_stream_scale(high_st, {
        .source = {776, 826},
        .target_fps = 24,
        .mjpeg_quality = 85,
        .budget_kbps = -1,
        .window_ms = 1000,
        .mean_jpeg_bytes = 80000, // 1.92 MB/s (~15.4 Mbps)
        .delivered_fps = 24.0,
        .max_write_us = 200,
        .mean_encode_us = 1500,
        .has_viewer = true,
    }, policy);
    CHECK(!hd.changed && hd.next_state.rung == 0 && hd.budget_bytes_per_sec == 0);
    hd = plan_stream_scale(hd.next_state, {
        .source = {776, 826},
        .target_fps = 24, // frame interval = 41,666 us; 80% = 33,333 us
        .mjpeg_quality = 85,
        .budget_kbps = -1,
        .window_ms = 1000,
        .mean_jpeg_bytes = 80000,
        .delivered_fps = 12.0,
        .max_write_us = 40000,
        .has_viewer = true,
    }, policy);
    CHECK(hd.changed && hd.next_state.rung == 1 && hd.reason == StreamScaleReason::SlowSocket);
    StreamScaleWindow high_quiet{
        .source = {776, 826},
        .target_fps = 24,
        .mjpeg_quality = 85,
        .budget_kbps = -1,
        .window_ms = 1000,
        .mean_jpeg_bytes = 60000,
        .delivered_fps = 24.0,
        .max_write_us = 200,
        .mean_encode_us = 1500,
        .has_viewer = true,
    };
    hd = plan_stream_scale(hd.next_state, high_quiet, policy);
    CHECK(!hd.changed && hd.next_state.rung == 1);
    hd = plan_stream_scale(hd.next_state, high_quiet, policy);
    CHECK(!hd.changed && hd.next_state.rung == 1);
    hd = plan_stream_scale(hd.next_state, high_quiet, policy);
    CHECK(hd.changed && hd.next_state.rung == 0 && hd.reason == StreamScaleReason::QuietStepUp);

    // Ceiling (rung 0) sticks on quiet windows.
    d = plan_stream_scale({.rung = 0, .held_ms = 5000, .quiet_windows = 5}, quiet_win, policy);
    CHECK(!d.changed && d.next_state.rung == 0);

    // Small source already at floor never changes rung.
    d = plan_stream_scale({.rung = 0, .held_ms = 2000, .quiet_windows = 0}, {
        .source = {300, 200},
        .target_fps = 15,
        .mjpeg_quality = 70,
        .budget_kbps = 100,
        .window_ms = 1000,
        .mean_jpeg_bytes = 20000,
        .delivered_fps = 15.0,
    }, policy);
    CHECK(!d.changed && d.next_state.rung == 0);

    // Disabled policy holds rung.
    StreamScalePolicy off_policy = policy;
    off_policy.adaptive = false;
    d = plan_stream_scale({.rung = 1, .held_ms = 5000, .quiet_windows = 0}, {
        .source = {1920, 1080},
        .target_fps = 15,
        .mjpeg_quality = 70,
        .budget_kbps = 100,
        .window_ms = 1000,
        .mean_jpeg_bytes = 200000,
        .delivered_fps = 15.0,
    }, off_policy);
    CHECK(!d.changed && d.next_state.rung == 1 && d.reason == StreamScaleReason::Disabled);
}

} // namespace

int main()
{
    test_ladder();
    test_area_downsample();
    test_jpeg_bytes_drop_per_rung();
    test_planner();

    if (g_failures > 0) {
        std::cerr << g_failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "ok: pm-video-stream-scale-test (ladder + area downsample + jpeg bytes + planner)\n";
    return 0;
}
