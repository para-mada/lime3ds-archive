// Copyright 2026 LimoMada3DS contributors
// Licensed under GPLv2 or any later version
#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <functional>
#include <span>
#include <string>
#include "common/common_types.h"

namespace Core::RPC::SmPc {

enum class SaveResult : u32 {
    Ok = 0,
    Busy = 5,
    Uncertain = 6,
    SaveUnavailable = 7,
    NoWitness = 8,
};

enum class SaveOperation {
    Remove,
    CheckRemoval,
    Insert,
    CheckInsertion,
};

using BoxSlot = std::span<const u8, 232>;
using TransferId = std::span<const u8, 16>;

SaveResult PersistBoxChange(const std::string& directory, SaveOperation operation, std::size_t slot,
                           BoxSlot pokemon, BoxSlot current, BoxSlot replacement,
                           std::chrono::steady_clock::time_point deadline,
                           const std::function<bool(BoxSlot)>& write_and_verify_ram);

SaveResult ReserveTransfer(const std::string& directory, SaveOperation operation, TransferId id,
                           std::size_t slot, BoxSlot pokemon, BoxSlot current, BoxSlot replacement);

struct TransferReply {
    SaveResult status;
    u32 slot{};
};

TransferReply ResumeTransfer(const std::string& directory, SaveOperation operation, TransferId id,
                             BoxSlot pokemon, std::span<const u8> live_boxes,
                             std::chrono::steady_clock::time_point deadline,
                             const std::function<bool(std::size_t)>& safe_slot,
                             const std::function<bool(std::size_t, BoxSlot)>& write_and_verify_ram);

enum class ReviveResult : u32 {
    Ok = 0,
    WaitForField = 1,
    Ineligible = 2,
    Busy = 5,
    Uncertain = 6,
};

using SpecimenIdentity = std::array<u8, 12>;
ReviveResult PersistPartyRevival(const std::string& directory, TransferId id,
                                const SpecimenIdentity& specimen, bool field_ready,
                                std::chrono::steady_clock::time_point deadline,
                                const std::function<ReviveResult(bool)>& write_or_restore_ram);

} // namespace Core::RPC::SmPc
