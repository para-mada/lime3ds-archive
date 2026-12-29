// Copyright 2026 LimoMada3DS contributors
// Licensed under GPLv2 or any later version
#pragma once

#include <array>
#include <optional>
#include "common/common_types.h"
#include "core/arm/cro_trace.h"

namespace Kernel {
class Process;
}

namespace Core {

struct CpuWriteContext;

enum class SmStoreKind : u8 { InitializeHp = 1, DamageHp = 2, ZeroHp = 3 };

enum SmReceiptFlag : u32 {
    SmOperandVerified = 1 << 0,
    SmObjectStable = 1 << 1,
    SmRawPk7Stable = 1 << 2,
    SmPk7ChecksumValid = 1 << 3,
    SmIdentityDecoded = 1 << 4,
    SmHeldItemStable = 1 << 5,
    SmSpeciesStable = 1 << 6,
    SmMaxHpStable = 1 << 7,
    SmSlotStable = 1 << 8,
};

// Local evidence bracketing one store. Identity fields describe the sampled PK7 only.
struct SmStoreReceipt {
    static constexpr std::size_t Pk7Size = 232;

    u32 flags{};
    VAddr object_address{};
    VAddr source_address{};
    VAddr pk7_address{};
    u16 stored_value{};
    u16 object_species{};
    u16 object_max_hp{};
    u16 held_item{};
    u16 checksum{};
    u8 slot{};
    SmStoreKind store_kind{};
    u32 ec{};
    u32 pid{};
    u16 tid{};
    u16 sid{};
    std::array<u8, Pk7Size> raw_pk7{};
};

bool IsSmTraceRuntime(u64 program_id, const CroSha256& text_sha256);

class SmStoreReceiptCapture {
public:
    static std::optional<SmStoreReceiptCapture> Begin(const Kernel::Process& process,
                                                     const Memory::PageTable& page_table,
                                                     const CpuWriteContext& context,
                                                     const CroRevision& revision, VAddr address,
                                                     VAddr field, u16 width, u64 value);
    SmStoreReceipt Finish(u16 hp_before, u16 hp_after) const;

private:
    struct Snapshot {
        // Each small read spans at most two pages. Backing addresses stay local to capture.
        std::array<const u8*, 2> object_pages{};
        std::array<const u8*, 2> source_pages{};
        std::array<u8, 26> object{};
        std::array<u8, SmStoreReceipt::Pk7Size> pk7{};
        VAddr pk7_address{};
        bool object_read{};
        bool pk7_read{};
    };

    SmStoreReceiptCapture(const Kernel::Process& process, const Memory::PageTable& page_table,
                          VAddr object_address, u16 value, SmStoreKind kind);
    Snapshot Sample() const;

    const Kernel::Process& process;
    const Memory::PageTable& page_table;
    VAddr object_address;
    u16 value;
    SmStoreKind kind;
    Snapshot before;
};

} // namespace Core
