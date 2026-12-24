#pragma once

#include "pm/video/frame_source.hpp"
#include "pm/video/screen.hpp"

#include <string>

namespace pm::video {

/// Live screen/window frames: WGC when the spec allows it, GDI otherwise.
FrameSourcePtr make_screen_frame_source(const std::string& input_spec, ScreenSpec spec);

} // namespace pm::video
