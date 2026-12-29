// Copyright 2026 LimoMada3DS contributors
// Licensed under GPLv2 or any later version
// Intentionally compiled without MadaLime's PCH: MCL owns its assertion macros here.
#include "core/arm/dynarmic/cpu_write_location.h"
#include <dynarmic/frontend/A32/a32_location_descriptor.h>

namespace Core {
CpuWriteLocation DecodeCpuWriteLocation(std::uint64_t descriptor) {
    const Dynarmic::A32::LocationDescriptor location{Dynarmic::IR::LocationDescriptor{descriptor}};
    return {location.PC(), location.TFlag()};
}
} // namespace Core
