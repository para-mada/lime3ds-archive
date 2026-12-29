// Copyright 2026 LimoMada3DS contributors
// Licensed under GPLv2 or any later version
#pragma once
#include <cstdint>

namespace Core {
struct CpuWriteLocation {
    std::uint32_t pc;
    bool thumb;
};
CpuWriteLocation DecodeCpuWriteLocation(std::uint64_t descriptor);
} // namespace Core
