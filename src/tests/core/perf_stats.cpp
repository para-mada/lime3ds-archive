// Copyright 2026 Lime3DS Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <chrono>
#include <memory>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include "core/core_timing.h"
#include "core/perf_stats.h"

using namespace std::chrono_literals;

TEST_CASE("Live frame timing survives a full diagnostic history", "[core][performance]") {
    auto stats = std::make_unique<Core::PerfStats>(0);
    auto now = Core::PerfStats::Clock::now();
    const auto frame = [&](auto duration) {
        stats->BeginSystemFrame(now);
        now += duration;
        stats->EndSystemFrame(now);
    };

    REQUIRE(stats->GetStableFrameTimeScale() == 1.0);
    REQUIRE(stats->GetLastStats().emulation_speed == 0.0);

    // Startup previously read before perf_history.begin() for the first 49 frames.
    frame(5ms);
    REQUIRE(stats->GetStableFrameTimeScale() == Catch::Approx(0.005 * SCREEN_REFRESH_RATE));
    frame(15ms);
    REQUIRE(stats->GetStableFrameTimeScale() == Catch::Approx(0.010 * SCREEN_REFRESH_RATE));

    for (std::size_t i = 0; i < 216000; ++i) {
        frame(5ms);
    }
    REQUIRE(stats->GetStableFrameTimeScale() == Catch::Approx(0.005 * SCREEN_REFRESH_RATE));

    // Change speed after more than an hour of emulated frames. Only the latest 50 count.
    for (std::size_t i = 0; i < 50; ++i) {
        frame(20ms);
    }
    REQUIRE(stats->GetStableFrameTimeScale() == Catch::Approx(0.020 * SCREEN_REFRESH_RATE));
    for (std::size_t i = 0; i < 50; ++i) {
        frame(2ms);
    }
    REQUIRE(stats->GetStableFrameTimeScale() == Catch::Approx(0.002 * SCREEN_REFRESH_RATE));
}
