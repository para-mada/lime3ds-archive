// Copyright 2026 Lime3DS Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <array>
#include <cmath>
#include <limits>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include "audio_core/hle/audio_timing.h"

TEST_CASE("Realtime audio handles unlimited and low speed limits", "[audio_core][performance]") {
    using AudioCore::HLE::GetAudioTimeScale;
    REQUIRE(GetAudioTimeScale(0.25, 0.0) == Catch::Approx(0.25));
    REQUIRE(GetAudioTimeScale(0.1, 400.0) == Catch::Approx(0.25));
    REQUIRE(GetAudioTimeScale(0.5, 100.0) == Catch::Approx(1.0));
    REQUIRE(GetAudioTimeScale(20.0, 5.0) == Catch::Approx(3.0));

    constexpr std::array limits{0.0, 5.0, 25.0, 100.0, 200.0, 400.0, 1000.0};
    constexpr std::array scales{0.0, -1.0, 0.00001, 0.25, 1.0, 20.0,
                                std::numeric_limits<double>::infinity(),
                                std::numeric_limits<double>::quiet_NaN()};
    for (const double limit : limits) {
        for (const double scale : scales) {
            CAPTURE(limit, scale);
            const double result = GetAudioTimeScale(scale, limit);
            REQUIRE(std::isfinite(result));
            REQUIRE(result > 0.0);
            REQUIRE(result <= 3.0);
        }
    }
}
