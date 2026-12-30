#include "pm/video/stream_session.hpp"

#include "pm/video/control_coords.hpp"
#include "pm/video/stream_scale.hpp"
#include "stream_session_target.hpp"

#include "pm/video/capture.hpp"
#include "pm/video/hooks.hpp"
#if defined(_WIN32) && defined(PM_VIDEO_RECORD_ENGINES) && PM_VIDEO_RECORD_ENGINES
#include "pm/video/frame_source.hpp"
#endif
#include "pm/video/streaming/session.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <utility>

namespace pm::video {
namespace {

std::string capture_input_for(const std::string& input, bool include_cursor)
{
#if defined(_WIN32) && defined(PM_VIDEO_RECORD_ENGINES) && PM_VIDEO_RECORD_ENGINES
    if (!include_cursor && is_screen_input_spec(input) && input.find("cursor=") == std::string::npos)
        return input + ":cursor=0";
#else
    (void)include_cursor;
#endif
    return input;
}

class CaptureHandle {
public:
    using Callback = std::function<void(const VideoFrame&)>;

    void start(const std::string& input, int fps, Callback cb)
    {
        seed_desc_ = input;
#if defined(_WIN32) && defined(PM_VIDEO_RECORD_ENGINES) && PM_VIDEO_RECORD_ENGINES
        src_ = make_frame_source(input);
        src_->start(0, 0, fps, std::move(cb));
#else
        vin_.start(input, 0, 0, fps, std::move(cb));
#endif
    }

    void stop()
    {
#if defined(_WIN32) && defined(PM_VIDEO_RECORD_ENGINES) && PM_VIDEO_RECORD_ENGINES
        if (src_)
            src_->stop();
#else
        vin_.stop();
#endif
    }

    std::string description() const
    {
#if defined(_WIN32) && defined(PM_VIDEO_RECORD_ENGINES) && PM_VIDEO_RECORD_ENGINES
        std::string d = src_ ? src_->description() : std::string{};
        return d.empty() ? seed_desc_ : d;
#else
        std::string d = vin_.opened_device_name();
        return d.empty() ? seed_desc_ : d;
#endif
    }

private:
    std::string seed_desc_;
#if defined(_WIN32) && defined(PM_VIDEO_RECORD_ENGINES) && PM_VIDEO_RECORD_ENGINES
    FrameSourcePtr src_;
#else
    VideoInput vin_;
#endif
};

} // namespace

#if !(defined(_WIN32) && defined(PM_VIDEO_RECORD_ENGINES) && PM_VIDEO_RECORD_ENGINES)
bool stream_refresh_target(StreamTarget&)
{
    return false;
}

nlohmann::json screens_windows_json_impl()
{
    return {{"monitors", nlohmann::json::array()}, {"windows", nlohmann::json::array()}};
}
#endif

nlohmann::json capture_cameras_json()
{
    nlohmann::json cams = nlohmann::json::array();
    for (const auto& dev : enumerate_capture_devices()) {
        const std::string spec = !dev.id.empty() ? dev.id : dev.name;
        if (spec.empty())
            continue;
        cams.push_back({
            {"name", dev.name},
            {"id", dev.id},
            {"spec", spec},
            {"isDefault", dev.is_default},
            {"is_default", dev.is_default},
        });
    }
    return cams;
}

nlohmann::json screens_windows_json()
{
    return screens_windows_json_impl();
}

nlohmann::json stream_sources_json()
{
    nlohmann::json out = screens_windows_json();
    out["cameras"] = capture_cameras_json();
    out["ok"] = true;
    return out;
}

struct StreamSession::Impl {
    mutable std::mutex life_mu;
    StreamSessionConfig cfg;
    bool started = false;

    std::mutex capture_mu;
    std::unique_ptr<CaptureHandle> source;

    mutable std::mutex control_mu;
    long long control_count = 0;
    nlohmann::json last_control;

    mutable std::mutex media_mu;
    std::condition_variable media_cv;
    std::shared_ptr<const StreamJpeg> latest_jpeg;
    long long frame_count = 0;
    std::atomic<int> jpeg_quality{85};
    std::atomic<int> target_fps{30};
    std::atomic<int> budget_kbps{8000};
    std::atomic<bool> adaptive_scale{true};
    std::atomic<int> current_rung{-1};
    std::atomic<int> viewer_count{0};
    bool explicit_bitrate = false;
    std::string source_description;
    std::atomic<bool> running{false};
    std::atomic<long long> media_generation{0};

    mutable std::mutex scale_mu;
    StreamScaleState scale_state;
    StreamScaleReason last_scale_reason = StreamScaleReason::Hold;
    long long last_measured_bps = 0;
    long long last_budget_bps = 0;
    double last_capture_fps = 0.0;
    double last_delivered_fps = 0.0;
    long long last_window_skipped = 0;
    long long total_skipped_frames = 0;
    long long last_max_write_us = 0;
    std::chrono::steady_clock::time_point window_start = std::chrono::steady_clock::now();
    long long win_cap_frames = 0;
    long long win_cap_bytes = 0;
    long long win_cap_encode_us = 0;
    long long win_viewer_frames = 0;
    long long win_viewer_bytes = 0;
    long long win_viewer_max_write_us = 0;
    long long win_viewer_skipped = 0;

    mutable std::mutex target_mu;
    StreamTarget target;

    mutable std::mutex signal_mu;
    std::condition_variable signal_cv;
    long long signal_count = 0;
    std::deque<nlohmann::json> signal_messages;

    int compute_budget_kbps(int bitrate, int quality, int fps, bool is_explicit) const noexcept
    {
        if (is_explicit && bitrate > 0)
            return bitrate;
        return quality_default_bitrate_kbps(quality, fps);
    }

    void reset_scale_window_locked(int initial_rung)
    {
        scale_state = StreamScaleState{};
        scale_state.rung = initial_rung >= 0 ? clamp_stream_scale_rung(initial_rung) : 0;
        last_scale_reason = adaptive_scale.load(std::memory_order_relaxed)
            ? StreamScaleReason::Hold
            : StreamScaleReason::Disabled;
        last_measured_bps = 0;
        last_budget_bps = (static_cast<long long>(budget_kbps.load(std::memory_order_relaxed)) * 1000LL) / 8LL;
        last_capture_fps = 0.0;
        last_delivered_fps = 0.0;
        last_window_skipped = 0;
        last_max_write_us = 0;
        window_start = std::chrono::steady_clock::now();
        win_cap_frames = 0;
        win_cap_bytes = 0;
        win_cap_encode_us = 0;
        win_viewer_frames = 0;
        win_viewer_bytes = 0;
        win_viewer_max_write_us = 0;
        win_viewer_skipped = 0;
    }

    void record_capture_sample(StreamSize source_size,
                               std::size_t jpeg_bytes,
                               long long encode_us,
                               std::chrono::steady_clock::time_point now)
    {
        std::lock_guard<std::mutex> lk(scale_mu);
        ++win_cap_frames;
        win_cap_bytes += static_cast<long long>(jpeg_bytes);
        win_cap_encode_us += std::max(0LL, encode_us);

        const long long elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            now - window_start).count();
        if (elapsed_ms < 1000)
            return;

        const double seconds = static_cast<double>(elapsed_ms) / 1000.0;
        const double cap_fps = seconds > 0.0 ? static_cast<double>(win_cap_frames) / seconds : 0.0;
        const bool has_viewer = viewer_count.load(std::memory_order_relaxed) > 0 || win_viewer_frames > 0;
        const double del_fps = (has_viewer && seconds > 0.0)
            ? static_cast<double>(win_viewer_frames) / seconds
            : cap_fps;
        const long long mean_bytes = win_cap_frames > 0 ? (win_cap_bytes / win_cap_frames) : 0LL;
        const long long mean_encode = win_cap_frames > 0 ? (win_cap_encode_us / win_cap_frames) : 0LL;

        StreamScalePolicy policy;
        policy.adaptive = adaptive_scale.load(std::memory_order_relaxed);

        long long effective_skipped = win_viewer_skipped;
        if (has_viewer && win_viewer_frames == 0 && win_cap_frames > 1)
            effective_skipped = std::max(effective_skipped, win_cap_frames - 1);

        StreamScaleWindow win;
        win.source = source_size;
        win.target_fps = target_fps.load(std::memory_order_relaxed);
        win.mjpeg_quality = jpeg_quality.load(std::memory_order_relaxed);
        win.budget_kbps = budget_kbps.load(std::memory_order_relaxed);
        win.window_ms = elapsed_ms;
        win.mean_jpeg_bytes = mean_bytes;
        win.delivered_fps = del_fps;
        win.max_write_us = win_viewer_max_write_us;
        win.mean_encode_us = mean_encode;
        win.skipped_frames = effective_skipped;
        win.has_viewer = has_viewer;

        const int live_rung = current_rung.load(std::memory_order_relaxed);
        if (live_rung >= 0)
            scale_state.rung = clamp_stream_scale_rung(live_rung);

        const StreamScaleDecision decision = plan_stream_scale(scale_state, win, policy);
        scale_state = decision.next_state;
        last_scale_reason = decision.reason;
        last_measured_bps = decision.measured_bytes_per_sec;
        last_budget_bps = decision.budget_bytes_per_sec;
        last_capture_fps = cap_fps;
        last_delivered_fps = del_fps;
        last_window_skipped = win_viewer_skipped;
        last_max_write_us = win_viewer_max_write_us;
        current_rung.store(scale_state.rung, std::memory_order_relaxed);

        window_start = now;
        win_cap_frames = 0;
        win_cap_bytes = 0;
        win_cap_encode_us = 0;
        win_viewer_frames = 0;
        win_viewer_bytes = 0;
        win_viewer_max_write_us = 0;
        win_viewer_skipped = 0;
    }

    void resolve_target(const std::string& input)
    {
        {
            std::lock_guard<std::mutex> lk(target_mu);
            target = StreamTarget{};
            target.input = input;
        }
        refresh_target_locked();
    }

    bool refresh_target_locked()
    {
        StreamTarget copy;
        {
            std::lock_guard<std::mutex> lk(target_mu);
            copy = target;
        }
        if (copy.input.empty())
            return false;
        if (!stream_refresh_target(copy))
            return false;
        std::lock_guard<std::mutex> lk(target_mu);
        if (target.input == copy.input)
            target = copy;
        return true;
    }

    void start_capture(const std::string& input,
                       int fps,
                       int quality,
                       bool adaptive,
                       int requested_rung)
    {
#if defined(_WIN32)
        ensure_com_initialized();
#endif
        const std::string capture_input = capture_input_for(input, cfg.include_cursor);
        const int seeded_rung = requested_rung >= 0
            ? clamp_stream_scale_rung(requested_rung)
            : (adaptive ? -1 : 0);

        struct Startup {
            std::atomic<long long> sequence{0};
            std::atomic<bool> committed{false};
            std::shared_ptr<const StreamJpeg> pending;
            std::vector<std::uint8_t> scale_buf;
            int seed_rung = -1;
            bool seed_adaptive = true;
        };
        auto startup = std::make_shared<Startup>();
        startup->seed_rung = seeded_rung;
        startup->seed_adaptive = adaptive;

        auto next = std::make_unique<CaptureHandle>();
        const long long previous = media_generation.fetch_add(1, std::memory_order_acq_rel);
        const long long generation = previous + 1;
        std::string description;
        try {
            next->start(capture_input, fps, [this, quality, generation, startup](const VideoFrame& frame) {
                if (media_generation.load(std::memory_order_acquire) != generation)
                    return;
                using Clock = std::chrono::steady_clock;
                using Us = std::chrono::microseconds;
                const auto sequence = startup->sequence.fetch_add(1, std::memory_order_relaxed) + 1;
                const bool committed = startup->committed.load(std::memory_order_acquire);
                const int q = committed
                    ? jpeg_quality.load(std::memory_order_relaxed)
                    : quality;

                const StreamSize src_size{frame.width, frame.height};
                int rung = committed
                    ? current_rung.load(std::memory_order_relaxed)
                    : startup->seed_rung;
                if (rung < 0) {
                    const bool is_adaptive = committed
                        ? adaptive_scale.load(std::memory_order_relaxed)
                        : startup->seed_adaptive;
                    rung = is_adaptive ? default_stream_scale_rung(src_size, q) : 0;
                    if (committed) {
                        current_rung.store(rung, std::memory_order_relaxed);
                        std::lock_guard<std::mutex> lk(scale_mu);
                        scale_state.rung = rung;
                    } else {
                        startup->seed_rung = rung;
                    }
                }
                rung = clamp_stream_scale_rung(rung);
                const StreamSize enc_size = stream_scale_size(src_size, rung);

                const auto entry = Clock::now();
                std::vector<uint8_t> jpeg;
                int out_w = frame.width;
                int out_h = frame.height;
                if (enc_size.width > 0 && enc_size.height > 0
                    && (enc_size.width != frame.width || enc_size.height != frame.height)
                    && downsample_bgr24_area(frame, enc_size.width, enc_size.height, startup->scale_buf)) {
                    VideoFrame scaled;
                    scaled.width = enc_size.width;
                    scaled.height = enc_size.height;
                    scaled.stride = enc_size.width * 3;
                    scaled.format = frame.format;
                    scaled.timestamp_ms = frame.timestamp_ms;
                    scaled.data.swap(startup->scale_buf);
                    jpeg = encode_jpeg(scaled, q);
                    startup->scale_buf.swap(scaled.data);
                    out_w = enc_size.width;
                    out_h = enc_size.height;
                } else {
                    jpeg = encode_jpeg(frame, q);
                }
                const auto done = Clock::now();
                const auto elapsed_us = std::chrono::duration_cast<Us>(done - entry).count();
                if (jpeg.empty())
                    return;

                const std::size_t jpeg_size = jpeg.size();
                auto image = std::make_shared<StreamJpeg>();
                image->bytes = std::move(jpeg);
                image->width = out_w;
                image->height = out_h;
                image->source_width = frame.width;
                image->source_height = frame.height;
                image->scale_rung = rung;
                image->callback_us = std::chrono::duration_cast<Us>(entry.time_since_epoch()).count();
                image->encode_us = elapsed_us;
                image->sequence = sequence;
                image->generation = generation;
                {
                    std::lock_guard<std::mutex> lk(media_mu);
                    if (media_generation.load(std::memory_order_acquire) != generation)
                        return;
                    const bool live = startup->committed.load(std::memory_order_acquire);
                    auto& slot = live ? latest_jpeg : startup->pending;
                    if (slot && slot->sequence >= sequence)
                        return;
                    slot = std::move(image);
                    if (!live)
                        return;
                    ++frame_count;
                }
                media_cv.notify_all();
                record_capture_sample(src_size, jpeg_size, elapsed_us, done);
            });
            description = next->description();
            if (description.empty())
                description = input;
        } catch (...) {
            long long expected = generation;
            media_generation.compare_exchange_strong(
                expected, previous, std::memory_order_acq_rel, std::memory_order_acquire);
            next->stop();
            throw;
        }

        std::unique_ptr<CaptureHandle> old;
        {
            std::lock_guard<std::mutex> lk(capture_mu);
            old = std::move(source);
            source = std::move(next);
        }
        const int committed_rung = startup->seed_rung;
        current_rung.store(committed_rung, std::memory_order_relaxed);
        {
            std::lock_guard<std::mutex> lk(scale_mu);
            reset_scale_window_locked(committed_rung);
        }
        {
            std::lock_guard<std::mutex> lk(media_mu);
            latest_jpeg = std::move(startup->pending);
            if (latest_jpeg)
                ++frame_count;
            source_description = std::move(description);
            jpeg_quality.store(quality, std::memory_order_relaxed);
            startup->committed.store(true, std::memory_order_release);
        }
        media_cv.notify_all();
        if (old)
            old->stop();
        resolve_target(input);
    }

    void stop_capture()
    {
        running.store(false);
        media_generation.fetch_add(1, std::memory_order_acq_rel);
        media_cv.notify_all();
        signal_cv.notify_all();
        {
            std::lock_guard<std::mutex> lk(media_mu);
            latest_jpeg.reset();
        }
        std::unique_ptr<CaptureHandle> old;
        {
            std::lock_guard<std::mutex> lk(capture_mu);
            old = std::move(source);
        }
        if (old)
            old->stop();
        started = false;
        {
            std::lock_guard<std::mutex> lk(media_mu);
            latest_jpeg.reset();
        }
    }
};

StreamSession::StreamSession(StreamSessionConfig cfg)
    : impl_(std::make_unique<Impl>())
{
    if (cfg.input.empty())
        cfg.input = "screen:0";
    if (cfg.encoder.empty())
        cfg.encoder = "auto";
    cfg.fps = std::clamp(cfg.fps, 1, 240);
    cfg.mjpeg_quality = std::clamp(cfg.mjpeg_quality, 1, 100);
    if (cfg.bitrate_kbps < 1)
        cfg.bitrate_kbps = 8000;
    if (cfg.scale_rung >= 0)
        cfg.scale_rung = clamp_stream_scale_rung(cfg.scale_rung);
    else
        cfg.scale_rung = -1;

    impl_->explicit_bitrate = (cfg.bitrate_kbps != 8000);
    impl_->cfg = std::move(cfg);
    impl_->jpeg_quality.store(impl_->cfg.mjpeg_quality, std::memory_order_relaxed);
    impl_->target_fps.store(impl_->cfg.fps, std::memory_order_relaxed);
    impl_->adaptive_scale.store(impl_->cfg.adaptive_scale, std::memory_order_relaxed);
    impl_->budget_kbps.store(
        impl_->compute_budget_kbps(
            impl_->cfg.bitrate_kbps, impl_->cfg.mjpeg_quality, impl_->cfg.fps, impl_->explicit_bitrate),
        std::memory_order_relaxed);
    impl_->current_rung.store(
        impl_->cfg.scale_rung >= 0 ? impl_->cfg.scale_rung : (impl_->cfg.adaptive_scale ? -1 : 0),
        std::memory_order_relaxed);
}

StreamSession::~StreamSession()
{
    stop();
}

StreamStartResult StreamSession::start(const StreamCaptureUpdate& update)
{
    StreamStartResult out;
    std::lock_guard<std::mutex> lk(impl_->life_mu);
    auto& cfg = impl_->cfg;

    const std::string input = update.input ? *update.input : cfg.input;
    const int fps = update.fps ? *update.fps : cfg.fps;
    const int quality = update.mjpeg_quality ? *update.mjpeg_quality : cfg.mjpeg_quality;
    const int bitrate = update.bitrate_kbps ? *update.bitrate_kbps : cfg.bitrate_kbps;
    const bool cursor = update.include_cursor ? *update.include_cursor : cfg.include_cursor;
    const std::string encoder = update.encoder ? *update.encoder : cfg.encoder;
    const bool adaptive = update.adaptive_scale ? *update.adaptive_scale : cfg.adaptive_scale;
    const int scale_rung = update.scale_rung ? *update.scale_rung : cfg.scale_rung;

    if (input.empty() || input.size() > 1024) {
        out.error = "invalid input";
        return out;
    }
    if (fps < 1 || fps > 240) {
        out.error = "fps must be 1-240";
        return out;
    }
    if (quality < 1 || quality > 100) {
        out.error = "mjpegQuality must be 1-100";
        return out;
    }
    if (bitrate < 1) {
        out.error = "bitrateKbps must be positive";
        return out;
    }
    if (encoder != "auto" && encoder != "mf" && encoder != "nvenc" && encoder != "software") {
        out.error = "encoder must be auto, mf, nvenc, or software";
        return out;
    }
    if (scale_rung < -1 || scale_rung > kStreamScaleMaxRung) {
        out.error = "scaleRung must be -1..4";
        return out;
    }

    const bool next_explicit_bitrate = impl_->explicit_bitrate || update.bitrate_kbps.has_value();
    const bool was = impl_->started;
    const bool restart = !was || input != cfg.input || fps != cfg.fps || cursor != cfg.include_cursor;
    const bool same_meta = quality == cfg.mjpeg_quality && bitrate == cfg.bitrate_kbps &&
                           encoder == cfg.encoder && adaptive == cfg.adaptive_scale &&
                           scale_rung == cfg.scale_rung &&
                           next_explicit_bitrate == impl_->explicit_bitrate;
    if (was && !restart && same_meta) {
        out.ok = true;
        out.already = true;
        return out;
    }

    impl_->explicit_bitrate = next_explicit_bitrate;
    impl_->jpeg_quality.store(quality, std::memory_order_relaxed);
    impl_->target_fps.store(fps, std::memory_order_relaxed);
    impl_->adaptive_scale.store(adaptive, std::memory_order_relaxed);
    impl_->budget_kbps.store(
        impl_->compute_budget_kbps(bitrate, quality, fps, impl_->explicit_bitrate),
        std::memory_order_relaxed);

    cfg.include_cursor = cursor;
    if (restart) {
        try {
            if (!was)
                impl_->running.store(true);
            impl_->start_capture(input, fps, quality, adaptive, scale_rung);
        } catch (const std::exception& ex) {
            if (!was)
                impl_->running.store(false);
            out.error = ex.what();
            return out;
        }
    } else if (update.scale_rung.has_value()
               || update.adaptive_scale.has_value()
               || (quality != cfg.mjpeg_quality && scale_rung < 0 && adaptive)) {
        const int live_rung = scale_rung >= 0 ? scale_rung : (adaptive ? -1 : 0);
        impl_->current_rung.store(live_rung, std::memory_order_relaxed);
        std::lock_guard<std::mutex> slk(impl_->scale_mu);
        impl_->reset_scale_window_locked(live_rung);
    }

    cfg.input = input;
    cfg.fps = fps;
    cfg.mjpeg_quality = quality;
    cfg.bitrate_kbps = bitrate;
    cfg.encoder = encoder;
    cfg.adaptive_scale = adaptive;
    cfg.scale_rung = scale_rung;
    impl_->started = true;
    impl_->running.store(true);
    out.ok = true;
    out.switched = was && restart;
    return out;
}

void StreamSession::stop()
{
    if (!impl_)
        return;
    std::lock_guard<std::mutex> lk(impl_->life_mu);
    impl_->stop_capture();
}

bool StreamSession::running() const
{
    return impl_ && impl_->running.load();
}

StreamSessionConfig StreamSession::config() const
{
    std::lock_guard<std::mutex> lk(impl_->life_mu);
    return impl_->cfg;
}

bool StreamSession::set_input(const std::string& input, std::string& err, bool& switched)
{
    switched = false;
    if (input.empty() || input.size() > 1024) {
        err = input.empty() ? "missing input" : "invalid input";
        return false;
    }
    std::lock_guard<std::mutex> lk(impl_->life_mu);
    if (!impl_->started) {
        impl_->cfg.input = input;
        return true;
    }
    try {
        impl_->start_capture(input, impl_->cfg.fps, impl_->cfg.mjpeg_quality,
                             impl_->cfg.adaptive_scale, impl_->cfg.scale_rung);
    } catch (const std::exception& ex) {
        err = ex.what();
        return false;
    }
    impl_->cfg.input = input;
    switched = true;
    return true;
}

std::shared_ptr<const StreamJpeg> StreamSession::latest() const
{
    std::lock_guard<std::mutex> lk(impl_->media_mu);
    return impl_->latest_jpeg;
}

bool StreamSession::wait_latest(std::shared_ptr<const StreamJpeg>& out, int wait_ms)
{
    std::unique_lock<std::mutex> lk(impl_->media_mu);
    impl_->media_cv.wait_for(lk, std::chrono::milliseconds(wait_ms), [&] {
        return impl_->latest_jpeg || !impl_->running.load();
    });
    out = impl_->latest_jpeg;
    return static_cast<bool>(out);
}

StreamFrameWait StreamSession::wait_frame(long long last_frame, int wait_ms)
{
    StreamFrameWait out;
    std::unique_lock<std::mutex> lk(impl_->media_mu);
    impl_->media_cv.wait_for(lk, std::chrono::milliseconds(wait_ms), [&] {
        return !impl_->running.load()
            || (impl_->latest_jpeg && impl_->frame_count > last_frame);
    });
    out.running = impl_->running.load();
    if (out.running && impl_->frame_count > last_frame && impl_->latest_jpeg) {
        out.frame_count = impl_->frame_count;
        out.jpeg = impl_->latest_jpeg;
    } else {
        out.frame_count = last_frame;
    }
    return out;
}

std::string StreamSession::active_input() const
{
    {
        std::lock_guard<std::mutex> lk(impl_->target_mu);
        if (!impl_->target.input.empty())
            return impl_->target.input;
    }
    std::lock_guard<std::mutex> lk(impl_->life_mu);
    return impl_->cfg.input;
}

nlohmann::json StreamSession::media_json(const std::string& mjpeg_path,
                                         const std::string& snapshot_path) const
{
    const auto cfg = config();
    nlohmann::json media = {
        {"transport", "mjpeg"},
        {"ok", false},
        {"endpoint", mjpeg_path},
        {"snapshot", snapshot_path},
        {"webrtcTrack", streaming::make_media_track_status_json(cfg.encoder, false, false)},
        {"frames", 0},
        {"width", 0},
        {"height", 0},
    };
    {
        std::lock_guard<std::mutex> lk(impl_->media_mu);
        const auto& image = impl_->latest_jpeg;
        media["ok"] = static_cast<bool>(image);
        media["frames"] = impl_->frame_count;
        media["width"] = image ? image->width : 0;
        media["height"] = image ? image->height : 0;
        media["encodeWidth"] = image ? image->width : 0;
        media["encodeHeight"] = image ? image->height : 0;
        media["sourceWidth"] = image ? image->source_width : 0;
        media["sourceHeight"] = image ? image->source_height : 0;
        media["scaleRung"] = image
            ? image->scale_rung
            : std::max(0, impl_->current_rung.load(std::memory_order_relaxed));
        if (image) {
            media["jpegBytes"] = image->bytes.size();
            media["callbackUs"] = image->callback_us;
            media["encodeUs"] = image->encode_us;
            media["sequence"] = image->sequence;
            media["generation"] = image->generation;
        }
        if (!impl_->source_description.empty()) {
            media["source"] = impl_->source_description;
            if (impl_->source_description.find("[wgc]") != std::string::npos)
                media["captureMode"] = "wgc";
            else if (impl_->source_description.find("[gdi]") != std::string::npos)
                media["captureMode"] = "gdi";
        }
    }
    {
        std::lock_guard<std::mutex> lk(impl_->scale_mu);
        media["scaleAdaptive"] = impl_->adaptive_scale.load(std::memory_order_relaxed);
        media["scaleReason"] = stream_scale_reason_name(impl_->last_scale_reason);
        media["budgetKbps"] = impl_->budget_kbps.load(std::memory_order_relaxed);
        media["measuredBytesPerSec"] = impl_->last_measured_bps;
        media["captureFps"] = impl_->last_capture_fps;
        media["deliveredFps"] = impl_->last_delivered_fps;
        media["skippedFrames"] = impl_->last_window_skipped;
        media["totalSkippedFrames"] = impl_->total_skipped_frames;
        media["lastWriteUs"] = impl_->last_max_write_us;
    }
    return media;
}

nlohmann::json StreamSession::target_json() const
{
    nlohmann::json target = {{"ok", false}};
    std::lock_guard<std::mutex> lk(impl_->target_mu);
    target["ok"] = impl_->target.has_rect;
    if (impl_->target.has_rect) {
        target["x"] = impl_->target.l;
        target["y"] = impl_->target.t;
        target["w"] = impl_->target.w;
        target["h"] = impl_->target.h;
        if (impl_->target.hwnd != 0)
            target["hwnd"] = impl_->target.hwnd;
    }
    return target;
}

nlohmann::json StreamSession::control_json() const
{
    nlohmann::json control = {
        {"transport", "http"},
        {"count", 0},
        {"last", nullptr},
    };
    std::lock_guard<std::mutex> lk(impl_->control_mu);
    control["count"] = impl_->control_count;
    control["last"] = impl_->last_control.is_null() ? nlohmann::json(nullptr) : impl_->last_control;
    return control;
}

nlohmann::json StreamSession::signaling_json(const std::string& signal_path) const
{
    nlohmann::json signaling = {
        {"transport", "http"},
        {"endpoint", signal_path},
        {"messages", 0},
        {"schema", {"offer", "answer", "candidate", "bye", "agentEvent", "control"}},
    };
    std::lock_guard<std::mutex> lk(impl_->signal_mu);
    signaling["messages"] = impl_->signal_count;
    return signaling;
}

bool StreamSession::map_point(double nx, double ny, int& x, int& y)
{
    impl_->refresh_target_locked();
    std::string target_desc;
    {
        std::lock_guard<std::mutex> lk(impl_->target_mu);
        if (!impl_->target.has_rect)
            return false;
        const auto mapped = map_normalized_point(
            ControlRect{impl_->target.l, impl_->target.t, impl_->target.w, impl_->target.h},
            nx, ny);
        if (!mapped)
            return false;
        x = mapped->x;
        y = mapped->y;
        std::ostringstream oss;
        oss << "target.ok=1 rect=" << impl_->target.l << "," << impl_->target.t
            << "," << impl_->target.w << "x" << impl_->target.h
            << " hwnd=" << impl_->target.hwnd;
        target_desc = oss.str();
    }
    log_info("[video-stream/control] map point nx=" + std::to_string(nx)
             + " ny=" + std::to_string(ny)
             + " -> x=" + std::to_string(x)
             + " y=" + std::to_string(y)
             + " " + target_desc);
    return true;
}

std::optional<ControlRect> StreamSession::target_rect() const
{
    impl_->refresh_target_locked();
    std::lock_guard<std::mutex> lk(impl_->target_mu);
    if (!impl_->target.has_rect)
        return std::nullopt;
    return ControlRect{impl_->target.l, impl_->target.t, impl_->target.w, impl_->target.h};
}

std::uintptr_t StreamSession::target_hwnd() const
{
    impl_->refresh_target_locked();
    std::lock_guard<std::mutex> lk(impl_->target_mu);
    return impl_->target.hwnd;
}

bool StreamSession::refresh_target()
{
    return impl_->refresh_target_locked();
}

void StreamSession::note_control(nlohmann::json body)
{
    std::lock_guard<std::mutex> lk(impl_->control_mu);
    ++impl_->control_count;
    impl_->last_control = std::move(body);
}

void StreamSession::note_viewer_delivery(const StreamViewerDelivery& sample)
{
    std::lock_guard<std::mutex> lk(impl_->scale_mu);
    ++impl_->win_viewer_frames;
    impl_->win_viewer_bytes += static_cast<long long>(sample.bytes);
    if (sample.write_us > impl_->win_viewer_max_write_us)
        impl_->win_viewer_max_write_us = sample.write_us;
    if (sample.skipped_frames > 0) {
        impl_->win_viewer_skipped += sample.skipped_frames;
        impl_->total_skipped_frames += sample.skipped_frames;
    }
}

void StreamSession::set_viewer_count(int count)
{
    impl_->viewer_count.store(std::max(0, count), std::memory_order_relaxed);
}

long long StreamSession::push_signal(nlohmann::json stored)
{
    long long id = 0;
    {
        std::lock_guard<std::mutex> lk(impl_->signal_mu);
        id = ++impl_->signal_count;
        stored["id"] = id;
        impl_->signal_messages.push_back(std::move(stored));
        while (impl_->signal_messages.size() > 256)
            impl_->signal_messages.pop_front();
    }
    impl_->signal_cv.notify_all();
    return id;
}

nlohmann::json StreamSession::wait_signals(long long since, int wait_ms)
{
    nlohmann::json messages = nlohmann::json::array();
    long long latest = 0;
    {
        std::unique_lock<std::mutex> lk(impl_->signal_mu);
        if (wait_ms > 0) {
            impl_->signal_cv.wait_for(lk, std::chrono::milliseconds(wait_ms), [&] {
                return impl_->signal_count > since || !impl_->running.load();
            });
        }
        latest = impl_->signal_count;
        for (const auto& msg : impl_->signal_messages) {
            if (msg.value("id", 0LL) > since)
                messages.push_back(msg);
        }
    }
    return {{"ok", true}, {"latest", latest}, {"messages", std::move(messages)}};
}

} // namespace pm::video
