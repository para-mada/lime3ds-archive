// Copyright 2026 Lime3DS Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

#include <algorithm>
#include <cmath>

namespace AudioCore::HLE {

inline double GetAudioTimeScale(double measured_scale, double frame_limit) {
    // Bound both ends so unlimited speed, startup and very low speed limits cannot produce
    // division by zero or an inverted clamp range. The upper bound preserves the DSP's 3x cap.
    constexpr double min_scale = 0.01;
    constexpr double max_scale = 3.0;
    const double lower_bound = frame_limit > 0.0
                                   ? std::clamp(100.0 / frame_limit, min_scale, max_scale)
                                   : min_scale;
    if (!std::isfinite(measured_scale) || measured_scale <= 0.0) {
        measured_scale = 1.0;
    }
    return std::clamp(measured_scale, lower_bound, max_scale);
}

} // namespace AudioCore::HLE
