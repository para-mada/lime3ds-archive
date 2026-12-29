// Copyright 2026 LimoMada3DS contributors
// Licensed under GPLv2 or any later version
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <vector>
#include "common/common_types.h"
#include "core/core.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/kernel/process.h"
#include "core/memory.h"

namespace Core::RPC::SmPc {

enum class PcSlotProbeResult {
    Ok, InvalidRuntime, InvalidAddress, InvalidMapping, InvalidExpected, InvalidPk7, Mismatch,
    ReadbackMismatch, PcOpen, Unknown
};

namespace PcSlotDetail {
inline u16 Word(std::span<const u8> bytes, std::size_t offset) {
    return static_cast<u16>(u16{bytes[offset]} | (u16{bytes[offset + 1]} << 8));
}
inline bool ValidPk7(std::span<const u8> raw) {
    constexpr std::array<u8, 24> block_a{0, 0, 0, 0, 0, 0, 1, 1, 2, 3, 2, 3,
                                         1, 1, 2, 3, 2, 3, 1, 1, 2, 3, 2, 3};
    if (Word(raw, 4) != 0) return false;
    const u32 ec = u32{Word(raw, 0)} | (u32{Word(raw, 2)} << 16);
    const std::size_t species_offset = 8 + block_a[((ec >> 13) & 31) % 24] * 56;
    u32 seed = ec;
    u16 checksum = 0;
    u16 species = 0;
    for (std::size_t offset = 8; offset < raw.size(); offset += 2) {
        seed = seed * 0x41c64e6d + 0x6073;
        const auto value = static_cast<u16>(Word(raw, offset) ^ (seed >> 16));
        checksum = static_cast<u16>(checksum + value);
        if (offset == species_offset) species = value;
    }
    return checksum == Word(raw, 6) && species >= 1 && species <= 802;
}
inline bool Empty(std::span<const u8> slot) {
    if (std::all_of(slot.begin(), slot.end(), [](u8 value) { return value == 0; })) return true;
    if (slot.size() != 232 || Word(slot, 0) != 0 || Word(slot, 2) != 0 || Word(slot, 4) != 0)
        return false;
    u32 seed = 0;
    u16 checksum = 0;
    for (std::size_t offset = 8; offset < slot.size(); offset += 2) {
        seed = seed * 0x41c64e6d + 0x6073;
        const u16 value = Word(slot, offset) ^ static_cast<u16>(seed >> 16);
        checksum = static_cast<u16>(checksum + value);
        for (std::size_t byte = 0; byte < 2; ++byte) {
            const auto index = offset + byte;
            const bool preserved_metadata = (index >= 0x40 && index <= 0x57) ||
                (index >= 0x78 && index <= 0x8f) ||
                (index >= 0x93 && index <= 0x95) ||
                (index >= 0xe0 && index <= 0xe3);
            if (!preserved_metadata && ((value >> (byte * 8)) & 0xff) != 0) return false;
        }
    }
    return checksum == Word(slot, 6);
}

// Read only directly backed, readable pages from the current process page table.
inline bool ReadMapped(Core::System& system, Kernel::Process& process, u32 address,
                       void* output, std::size_t size) {
    const auto& vm = process.vm_manager;
    const u64 end = u64{address} + size;
    if (end > (u64{1} << 32)) return false;
    const auto& pointers = vm.page_table->GetPointerArray();
    for (u64 cursor = address; cursor < end;) {
        const auto vaddr = static_cast<VAddr>(cursor);
        const auto iter = vm.FindVMA(vaddr);
        if (iter == vm.vma_map.end()) return false;
        const auto& area = iter->second;
        const auto page = vaddr & ~Memory::LIME3DS_PAGE_MASK;
        const auto index = page >> Memory::LIME3DS_PAGE_BITS;
        const auto length = std::min<u64>(end - cursor, Memory::LIME3DS_PAGE_SIZE - (vaddr - page));
        const auto* backing = area.backing_memory.GetPtr();
        if (area.type != Kernel::VMAType::BackingMemory ||
            !(static_cast<unsigned>(area.permissions) & static_cast<unsigned>(Kernel::VMAPermission::Read)) ||
            !backing || page < area.base || u64{vaddr - area.base} + length >
                std::min<std::size_t>(area.size, area.backing_memory.GetSize()) ||
            vm.page_table->attributes[index] != Memory::PageType::Memory ||
            pointers[index] != backing + (page - area.base)) return false;
        cursor += length;
    }
    system.Memory().ReadBlock(address, output, size);
    return true;
}

inline u32 Dword(const std::array<u8, 0x138>& h, std::size_t offset) {
    return u32{h[offset]} | (u32{h[offset + 1]} << 8) | (u32{h[offset + 2]} << 16) |
           (u32{h[offset + 3]} << 24);
}

struct Module { u32 address, next, previous; std::string name; };
inline std::optional<std::vector<Module>> ReadModules(Core::System& system, Kernel::Process& process,
                                                      std::string& evidence) {
    // The observed CRS anchors both loader lists; unknown roots or layouts fail closed.
    constexpr u32 root = 0x869000;
    std::array<u8, 0x138> header{};
    if (!ReadMapped(system, process, root, header.data(), header.size()) ||
        Dword(header, 0x80) != 0x304f5243 || Dword(header, 0x8c) != 0 ||
        Dword(header, 0x90) != 0x57000 || Dword(header, 0x98) != 0 ||
        Dword(header, 0xc0) != root + 0x180 || Dword(header, 0xc4) != 9) {
        evidence = "invalid-crs"; return std::nullopt;
    }
    std::array<char, 9> root_name{};
    if (!ReadMapped(system, process, root + 0x180, root_name.data(), root_name.size()) ||
        root_name != std::array<char, 9>{'|','s','t','a','t','i','c','|','\0'}) {
        evidence = "invalid-crs-name"; return std::nullopt;
    }
    std::vector<Module> modules;
    u32 address = Dword(header, 0x88);
    u32 expected_previous = 0;
    u32 tail = 0;
    while (address) {
        if (modules.size() >= 64 || (address & Memory::LIME3DS_PAGE_MASK) ||
            address < Memory::PROCESS_IMAGE_VADDR ||
            u64{address} + header.size() > Memory::PROCESS_IMAGE_VADDR_END ||
            !ReadMapped(system, process, address, header.data(), header.size())) {
            evidence = "invalid-list"; return std::nullopt;
        }
        const auto magic = Dword(header, 0x80);
        const auto previous = Dword(header, 0x8c);
        const auto fixed = Dword(header, 0x98);
        const auto file = Dword(header, 0x90);
        const auto name_address = Dword(header, 0xc0);
        const auto name_size = Dword(header, 0xc4);
        if ((magic != 0x44584946 && magic != 0x304f5243) ||
            (!modules.empty() && previous != expected_previous) || !previous ||
            fixed < 0x138 || fixed > file || u64{address} + fixed > Memory::PROCESS_IMAGE_VADDR_END ||
            name_size < 2 || name_size > 64 || name_address < address ||
            u64{name_address} + name_size > u64{address} + fixed) {
            evidence = "invalid-header"; return std::nullopt;
        }
        if (modules.empty()) tail = previous;
        for (const auto& module : modules)
            if (module.address == address) { evidence = "cycle"; return std::nullopt; }
        std::array<char, 64> name{};
        if (!ReadMapped(system, process, name_address, name.data(), name_size) ||
            name[name_size - 1] != '\0' ||
            std::find(name.begin(), name.begin() + name_size - 1, '\0') != name.begin() + name_size - 1) {
            evidence = "invalid-name"; return std::nullopt;
        }
        modules.push_back({address, Dword(header, 0x88), previous,
                           std::string(name.data(), name_size - 1)});
        expected_previous = address;
        address = modules.back().next;
    }
    if (modules.empty() || tail != modules.back().address) {
        evidence = "invalid-tail"; return std::nullopt;
    }
    return modules;
}

inline PcSlotProbeResult CheckModules(Core::System& system, Kernel::Process& process,
                                      std::string& evidence) {
    auto observed = ReadModules(system, process, evidence);
    if (!observed) return PcSlotProbeResult::Unknown;
    const auto& modules = *observed;
    bool box = false;
    for (const auto& m : modules) {
        if (!evidence.empty()) evidence += ',';
        evidence += m.name;
        box |= m.name == "Box";
    }
    if (box) return PcSlotProbeResult::PcOpen;
    const bool common = modules.size() >= 2 && modules[0].name == "FieldRo" &&
                        modules[1].name == "FieldMenu";
    const bool overworld = modules.size() == 2;
    const bool pokemon_center = modules.size() == 3 && modules[2].name == "FieldGimmickPokecen";
    if (!common || (!overworld && !pokemon_center)) return PcSlotProbeResult::Unknown;
    return PcSlotProbeResult::Ok;
}
} // namespace PcSlotDetail

} // namespace Core::RPC::SmPc
