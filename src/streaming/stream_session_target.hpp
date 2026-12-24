#pragma once

#include <nlohmann/json.hpp>

#include <cstdint>
#include <string>

namespace pm::video {

struct StreamTarget {
    std::string input;
    bool has_rect = false;
    int l = 0;
    int t = 0;
    int w = 0;
    int h = 0;
    std::uintptr_t hwnd = 0;
};

bool stream_refresh_target(StreamTarget& target);
nlohmann::json screens_windows_json_impl();

} // namespace pm::video
