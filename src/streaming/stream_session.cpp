#include "pm/video/stream_session.hpp"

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
    std::string source_description;
    std::atomic<bool> running{false};
    std::atomic<long long> media_generation{0};

    mutable std::mutex target_mu;
    StreamTarget target;

    mutable std::mutex signal_mu;
    std::condition_variable signal_cv;
    long long signal_count = 0;
    std::deque<nlohmann::json> signal_messages;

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

    void start_capture(const std::string& input, int fps, int quality)
    {
#if defined(_WIN32)
        ensure_com_initialized();
#endif
        const std::string capture_input = capture_input_for(input, cfg.include_cursor);

        struct Startup {
            std::atomic<long long> sequence{0};
            std::atomic<bool> committed{false};
            std::shared_ptr<const StreamJpeg> pending;
        };
        auto startup = std::make_shared<Startup>();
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
                const int q = startup->committed.load(std::memory_order_acquire)
                    ? jpeg_quality.load(std::memory_order_relaxed)
                    : quality;
                const auto entry = Clock::now();
                auto jpeg = encode_jpeg(frame, q);
                const auto elapsed = Clock::now() - entry;
                if (jpeg.empty())
                    return;
                auto image = std::make_shared<StreamJpeg>();
                image->bytes = std::move(jpeg);
                image->width = frame.width;
                image->height = frame.height;
                image->callback_us = std::chrono::duration_cast<Us>(entry.time_since_epoch()).count();
                image->encode_us = std::chrono::duration_cast<Us>(elapsed).count();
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
    impl_->cfg = std::move(cfg);
    impl_->jpeg_quality.store(impl_->cfg.mjpeg_quality, std::memory_order_relaxed);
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

    const bool was = impl_->started;
    const bool restart = !was || input != cfg.input || fps != cfg.fps || cursor != cfg.include_cursor;
    const bool same_meta = quality == cfg.mjpeg_quality && bitrate == cfg.bitrate_kbps &&
                           encoder == cfg.encoder;
    if (was && !restart && same_meta) {
        out.ok = true;
        out.already = true;
        return out;
    }

    cfg.include_cursor = cursor;
    if (restart) {
        try {
            if (!was)
                impl_->running.store(true);
            impl_->start_capture(input, fps, quality);
        } catch (const std::exception& ex) {
            if (!was)
                impl_->running.store(false);
            out.error = ex.what();
            return out;
        }
    }

    cfg.input = input;
    cfg.fps = fps;
    impl_->jpeg_quality.store(quality, std::memory_order_relaxed);
    cfg.mjpeg_quality = quality;
    cfg.bitrate_kbps = bitrate;
    cfg.encoder = encoder;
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
        impl_->start_capture(input, impl_->cfg.fps, impl_->cfg.mjpeg_quality);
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
    std::lock_guard<std::mutex> lk(impl_->media_mu);
    const auto& image = impl_->latest_jpeg;
    media["ok"] = static_cast<bool>(image);
    media["frames"] = impl_->frame_count;
    media["width"] = image ? image->width : 0;
    media["height"] = image ? image->height : 0;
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
        if (!impl_->target.has_rect || impl_->target.w <= 0 || impl_->target.h <= 0)
            return false;
        nx = std::clamp(nx, 0.0, 1.0);
        ny = std::clamp(ny, 0.0, 1.0);
        x = impl_->target.l + static_cast<int>(std::llround(nx * static_cast<double>(impl_->target.w - 1)));
        y = impl_->target.t + static_cast<int>(std::llround(ny * static_cast<double>(impl_->target.h - 1)));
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
