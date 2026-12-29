// Copyright 2026 Lime3DS Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <catch2/catch_test_macros.hpp>
#include "core/rpc/memory_write_policy.h"

TEST_CASE("RPC permits the Sun/Moon bag without opening the linear heap", "[rpc]") {
    using Core::RPC::CanWriteMemory;
    REQUIRE(CanWriteMemory(0x330D5934, 0xDE0));
    REQUIRE(CanWriteMemory(0x330D5938, 4)); // Pending Master Ball delivery
    REQUIRE(CanWriteMemory(0x330D6710, 4));
    REQUIRE_FALSE(CanWriteMemory(0x330D5933, 4));
    REQUIRE_FALSE(CanWriteMemory(0x330D6711, 4));
    REQUIRE_FALSE(CanWriteMemory(0x330D6714, 1));
    REQUIRE_FALSE(CanWriteMemory(0x330D5934, 0));
    REQUIRE_FALSE(CanWriteMemory(0x330D5934, 0xFFFFFFFF));
    REQUIRE_FALSE(CanWriteMemory(0x33000000, 4));
    REQUIRE_FALSE(CanWriteMemory(0xFFFFFFFE, 4));
}

TEST_CASE("RPC preserves party and generic writes within their complete ranges", "[rpc]") {
    using Core::RPC::CanWriteMemory;
    REQUIRE(CanWriteMemory(0x34195E10, 24));
    REQUIRE(CanWriteMemory(0x341968EE, 4));
    REQUIRE_FALSE(CanWriteMemory(0x341968F1, 4));
    REQUIRE(CanWriteMemory(Memory::HEAP_VADDR, 24));
    REQUIRE_FALSE(CanWriteMemory(Memory::HEAP_VADDR_END - 1, 4));
    REQUIRE_FALSE(CanWriteMemory(Memory::PROCESS_IMAGE_VADDR_END, 1));
    REQUIRE_FALSE(CanWriteMemory(Memory::N3DS_EXTRA_RAM_VADDR_END - 1, 4));
}
