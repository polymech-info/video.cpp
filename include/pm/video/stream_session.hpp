#pragma once

#include "pm/video/control_coords.hpp"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace pm::video {

// Immutable after publication. Shared by snapshot, MJPEG viewers, and status.
struct StreamJpeg {
    std::vector<unsigned char> bytes;
    int width = 0;
    int height = 0;
    int source_width = 0;
    int source_height = 0;
    int scale_rung = 0;
    long long callback_us = 0;
    long long encode_us = 0;
    long long sequence = 0;
    long long generation = 0;
};

struct StreamSessionConfig {
    std::string input = "screen:0";
    int         fps = 30;
    int         mjpeg_quality = 85;
    bool        include_cursor = true;
    int         bitrate_kbps = 8000;
    std::string encoder = "auto";
    bool        adaptive_scale = true;
    int         scale_rung = -1; // -1 = auto
};

struct StreamCaptureUpdate {
    std::optional<std::string> input;
    std::optional<int>         fps;
    std::optional<int>         bitrate_kbps;
    std::optional<int>         mjpeg_quality;
    std::optional<bool>        include_cursor;
    std::optional<std::string> encoder;
    std::optional<bool>        adaptive_scale;
    std::optional<int>         scale_rung;
};

struct StreamViewerDelivery {
    std::size_t bytes = 0;
    long long   write_us = 0;
    long long   skipped_frames = 0;
};

struct StreamStartResult {
    bool        ok = false;
    bool        already = false;
    bool        switched = false;
    std::string error;
};

struct StreamFrameWait {
    std::shared_ptr<const StreamJpeg> jpeg;
    long long frame_count = 0;
    bool running = false;
};

/// Capture + JPEG slot + source listing + pointer mapping. No HTTP.
class StreamSession {
public:
    explicit StreamSession(StreamSessionConfig cfg);
    ~StreamSession();

    StreamSession(const StreamSession&) = delete;
    StreamSession& operator=(const StreamSession&) = delete;

    StreamStartResult start(const StreamCaptureUpdate& update = {});
    void stop();
    bool running() const;

    StreamSessionConfig config() const;
    bool set_input(const std::string& input, std::string& err, bool& switched);

    std::shared_ptr<const StreamJpeg> latest() const;
    bool wait_latest(std::shared_ptr<const StreamJpeg>& out, int wait_ms);
    StreamFrameWait wait_frame(long long last_frame, int wait_ms);

    std::string active_input() const;
    nlohmann::json media_json(const std::string& mjpeg_path,
                              const std::string& snapshot_path) const;
    nlohmann::json target_json() const;
    nlohmann::json control_json() const;
    nlohmann::json signaling_json(const std::string& signal_path) const;

    bool map_point(double nx, double ny, int& x, int& y);
    std::optional<ControlRect> target_rect() const;
    std::uintptr_t target_hwnd() const;
    bool refresh_target();

    void note_control(nlohmann::json body);
    void note_viewer_delivery(const StreamViewerDelivery& sample);
    void set_viewer_count(int count);
    long long push_signal(nlohmann::json stored);
    nlohmann::json wait_signals(long long since, int wait_ms);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

nlohmann::json capture_cameras_json();
nlohmann::json screens_windows_json();
nlohmann::json stream_sources_json();

} // namespace pm::video
