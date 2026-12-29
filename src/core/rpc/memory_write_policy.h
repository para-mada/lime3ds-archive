// Copyright 2026 Lime3DS Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

#include "core/memory.h"

namespace Core::RPC {

// All ends are exclusive. Check the entire request using widened arithmetic.
constexpr bool CanWriteMemory(u32 address, u32 size) {
    if (size == 0) {
        return false;
    }
    const u64 end = static_cast<u64>(address) + size;
    const auto within = [address, end](u32 begin, u32 limit) {
        return address >= begin && end <= limit;
    };
    return within(Memory::PROCESS_IMAGE_VADDR, Memory::PROCESS_IMAGE_VADDR_END) ||
           within(Memory::HEAP_VADDR, Memory::HEAP_VADDR_END) ||
           within(Memory::N3DS_EXTRA_RAM_VADDR, Memory::N3DS_EXTRA_RAM_VADDR_END) ||
           // Researched Sun/Moon runtime allocations; do not enable the whole linear heap.
           within(0x34195E10, 0x341968F2) || // Party
           within(0x330D5934, 0x330D6714);   // Bag (0xDE0 bytes)
}

} // namespace Core::RPC
