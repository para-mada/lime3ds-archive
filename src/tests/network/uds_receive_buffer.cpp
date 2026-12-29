// Copyright 2026 Lime3DS Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <vector>
#include <catch2/catch_test_macros.hpp>
#include "core/hle/service/nwm/uds_receive_buffer.h"

TEST_CASE("UDS receive overload stays bounded and preserves pending packets",
          "[network][performance]") {
    Service::NWM::UDSReceiveBuffer buffer{100};
    const std::vector<u8> first(60, 1);
    const std::vector<u8> second(40, 2);
    const std::vector<u8> oversized(101, 3);
    REQUIRE_FALSE(buffer.Push(oversized));
    REQUIRE_FALSE(buffer.Push({}));
    REQUIRE(buffer.Empty());
    REQUIRE(buffer.Push(first));
    REQUIRE(buffer.Push(second));
    REQUIRE(buffer.SizeBytes() == 100);

    // A peer may keep sending while the receiving game is paused.
    std::size_t accepted = 0;
    for (std::size_t i = 0; i < 100000; ++i) {
        accepted += buffer.Push(second);
    }
    REQUIRE(accepted == 0);
    REQUIRE(buffer.SizeBytes() == 100);
    REQUIRE(buffer.Front() == first);
    buffer.Pop();
    REQUIRE(buffer.SizeBytes() == 40);
    REQUIRE(buffer.Push(first));
    REQUIRE(buffer.Front() == second);
    buffer.Pop();
    REQUIRE(buffer.Front() == first);
    buffer.Pop();
    REQUIRE(buffer.Empty());
    REQUIRE(buffer.SizeBytes() == 0);

    // Rebinding replaces the buffer and must release old queued data and accounting.
    REQUIRE(buffer.Push(first));
    buffer = Service::NWM::UDSReceiveBuffer{40};
    REQUIRE(buffer.Empty());
    REQUIRE(buffer.SizeBytes() == 0);
    REQUIRE_FALSE(buffer.Push(first));
    REQUIRE(buffer.Push(second));
}
