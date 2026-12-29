// Copyright 2026 LimoMada3DS contributors
// Licensed under GPLv2 or any later version

#include <algorithm>
#include "core/rpc/sm_party_revive.h"
#include "core/rpc/sm_pc_slot.h"
#include "core/hle/service/fs/archive.h"

namespace Core::RPC {

namespace {
using SmPc::PcSlotDetail::ReadMapped;
using SmPc::PcSlotDetail::ValidPk7;
using SmPc::PcSlotDetail::Word;
using SmPc::ReviveResult;

constexpr VAddr PartyAddress = 0x34195e10;
constexpr VAddr PartyStride = 484;
constexpr VAddr StatsOffset = 344;
constexpr VAddr HpOffset = 8;
constexpr std::size_t PartyCount = 6;

u32 AdvanceCipher(u32 seed) {
    return seed * 0x41c64e6d + 0x6073;
}
} // namespace

std::optional<SmPc::SpecimenIdentity> ReadPk7Identity(SmPc::BoxSlot pokemon) {
    if (!ValidPk7(pokemon)) return std::nullopt;
    constexpr std::array<u8, 24> block_a{0, 0, 0, 0, 0, 0, 1, 1, 2, 3, 2, 3,
                                         1, 1, 2, 3, 2, 3, 1, 1, 2, 3, 2, 3};
    u32 seed = u32{Word(pokemon, 0)} | u32{Word(pokemon, 2)} << 16;
    const std::size_t block_start = 8 + 56 * block_a[((seed >> 13) & 31) % 24];
    SmPc::SpecimenIdentity result{};
    std::copy_n(pokemon.begin(), 4, result.begin());
    for (std::size_t offset = 8; offset <= block_start + 0x12; offset += 2) {
        seed = AdvanceCipher(seed);
        if (offset == block_start + 4 || offset == block_start + 6 ||
            offset == block_start + 0x10 || offset == block_start + 0x12) {
            const std::size_t destination = offset < block_start + 0x10
                ? offset - block_start : offset - block_start - 8;
            const u16 value = Word(pokemon, offset) ^ static_cast<u16>(seed >> 16);
            result[destination] = static_cast<u8>(value);
            result[destination + 1] = static_cast<u8>(value >> 8);
        }
    }
    return result;
}

u16 SmPartyStatCipher(SmPc::BoxSlot pokemon, std::size_t word_offset) {
    u32 seed = u32{Word(pokemon, 0)} | u32{Word(pokemon, 2)} << 16;
    for (std::size_t i = 0; i <= word_offset; i += 2) seed = AdvanceCipher(seed);
    return static_cast<u16>(seed >> 16);
}

ReviveResult ReviveSmPartyPokemon(System& system, SmTitle title, SmPc::TransferId id,
                                 SmPc::BoxSlot pokemon,
                                 std::chrono::steady_clock::time_point deadline) {
    if (title == SmTitle::Unknown || !system.IsPoweredOn()) return ReviveResult::WaitForField;
    if (title != SmTitle::Moon) return ReviveResult::Ineligible;
    const auto identity = ReadPk7Identity(pokemon);
    if (!identity || std::ranges::all_of(id, [](u8 byte) { return byte == 0; }))
        return ReviveResult::Ineligible;

    const auto process = system.Kernel().GetCurrentProcess();
    std::string evidence;
    const bool field_ready = process && InspectSmScene(system, title, false).scene == SmScene::Field &&
        SmPc::PcSlotDetail::CheckModules(system, *process, evidence) == SmPc::PcSlotProbeResult::Ok;

    const auto apply = [&](bool restore) -> ReviveResult {
        VAddr match{};
        for (std::size_t slot = 0; slot < PartyCount; ++slot) {
            std::array<u8, SmPc::BoxSlot::extent> stored{};
            const auto address = PartyAddress + static_cast<VAddr>(slot) * PartyStride;
            if (!ReadMapped(system, *process, address, stored.data(), stored.size()))
                return ReviveResult::WaitForField;
            if (ReadPk7Identity(stored) != identity) continue;
            if (match || !std::ranges::equal(stored, pokemon)) return ReviveResult::Ineligible;
            match = address;
        }
        if (!match) return ReviveResult::Ineligible;
        const auto address = match + StatsOffset + HpOffset;
        const auto area = process->vm_manager.FindVMA(address);
        if (area == process->vm_manager.vma_map.end() ||
            area->second.permissions != Kernel::VMAPermission::ReadWrite)
            return ReviveResult::WaitForField;
        std::array<u8, 4> stats{};
        if (!ReadMapped(system, *process, address, stats.data(), stats.size()))
            return ReviveResult::WaitForField;
        const u16 key = SmPartyStatCipher(pokemon, HpOffset);
        const u16 max_hp = Word(stats, 2) ^ SmPartyStatCipher(pokemon, HpOffset + 2);
        const u16 previous_hp = restore ? 1 : 0;
        if (!max_hp || max_hp > 714 || (Word(stats, 0) ^ key) != previous_hp)
            return ReviveResult::Ineligible;
        const u16 updated = key ^ (previous_hp ^ 1);
        const std::array<u8, 2> bytes{static_cast<u8>(updated), static_cast<u8>(updated >> 8)};
        system.Memory().WriteBlock(address, bytes.data(), bytes.size());
        std::array<u8, 2> readback{};
        if (!ReadMapped(system, *process, address, readback.data(), readback.size()) || bytes != readback)
            return ReviveResult::Uncertain;
        return ReviveResult::Ok;
    };
    return SmPc::PersistPartyRevival(system.ArchiveManager().GetLocalSaveDataPath(static_cast<u64>(title)),
                                     id, *identity, field_ready, deadline, apply);
}

} // namespace Core::RPC
