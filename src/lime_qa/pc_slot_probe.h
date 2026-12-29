// Copyright 2026 LimoMada3DS contributors
// Licensed under GPLv2 or any later version
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <span>
#include <string>
#include <vector>
#include "common/common_types.h"
#include "core/core.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/kernel/process.h"
#include "core/memory.h"
#include "core/rpc/sm_pc_slot.h"

namespace LimeQA {

constexpr std::size_t PcSlotSize = 232;
constexpr std::size_t PcBoxesSize = 0x36600;
struct PcSlotProbeRequest {
    u32 base{};
    std::array<u8, PcBoxesSize> expected{};
    std::array<u8, PcSlotSize> pk7{};
};
using Core::RPC::SmPc::PcSlotProbeResult;
namespace PcSlotDetail = Core::RPC::SmPc::PcSlotDetail;


// Caller must invoke on the emulation thread between RunLoop calls,
// with all guest execution stopped. This local QA operation is deliberately not an RPC.
inline PcSlotProbeResult ProbePcSlot(Core::System& system, const PcSlotProbeRequest& request,
                                     std::string& evidence) {
    if (!system.IsPoweredOn()) return PcSlotProbeResult::InvalidRuntime;
    const auto process = system.Kernel().GetCurrentProcess();
    if (!process || !process->codeset ||
        (process->codeset->program_id != 0x0004000000164800ULL &&
         process->codeset->program_id != 0x0004000000175e00ULL)) {
        return PcSlotProbeResult::InvalidRuntime;
    }
    if (request.base != 0x330d9838) return PcSlotProbeResult::InvalidAddress;
    const u64 end = u64{request.base} + PcBoxesSize;
    const bool old_linear = request.base >= Memory::LINEAR_HEAP_VADDR &&
                            end <= Memory::LINEAR_HEAP_VADDR_END;
    const bool new_linear = request.base >= Memory::NEW_LINEAR_HEAP_VADDR &&
                            end <= Memory::NEW_LINEAR_HEAP_VADDR_END;
    if (!old_linear && !new_linear) return PcSlotProbeResult::InvalidAddress;
    const auto& vm = process->vm_manager;
    if (!vm.page_table || system.Memory().GetCurrentPageTable() != vm.page_table)
        return PcSlotProbeResult::InvalidMapping;
    const auto& pointers = vm.page_table->GetPointerArray();
    for (u64 address = request.base; address < end;) {
        const auto vaddr = static_cast<VAddr>(address);
        const auto iter = vm.FindVMA(vaddr);
        if (iter == vm.vma_map.end()) return PcSlotProbeResult::InvalidMapping;
        const auto& area = iter->second;
        const VAddr page = vaddr & ~Memory::LIME3DS_PAGE_MASK;
        const auto index = page >> Memory::LIME3DS_PAGE_BITS;
        const auto length = std::min<u64>(end - address, Memory::LIME3DS_PAGE_SIZE - (vaddr - page));
        const auto offset = vaddr - area.base;
        const auto* backing = area.backing_memory.GetPtr();
        if (area.type != Kernel::VMAType::BackingMemory ||
            area.permissions != Kernel::VMAPermission::ReadWrite ||
            (area.meminfo_state != Kernel::MemoryState::Continuous &&
             area.meminfo_state != Kernel::MemoryState::Private) || !backing || page < area.base ||
            u64{offset} + length > std::min<std::size_t>(area.size, area.backing_memory.GetSize()) ||
            vm.page_table->attributes[index] != Memory::PageType::Memory ||
            pointers[index] != backing + (page - area.base))
            return PcSlotProbeResult::InvalidMapping;
        address += length;
    }
    if (!PcSlotDetail::ValidPk7(request.pk7)) return PcSlotProbeResult::InvalidPk7;
    const std::span<const u8> expected{request.expected};
    if (!PcSlotDetail::Empty(expected.first(PcSlotSize))) return PcSlotProbeResult::InvalidExpected;
    unsigned occupied = 0;
    std::array<std::size_t, 3> witness_offsets{};
    for (std::size_t offset = PcSlotSize; offset < expected.size(); offset += PcSlotSize) {
        const auto slot = expected.subspan(offset, PcSlotSize);
        if (occupied < witness_offsets.size() && PcSlotDetail::ValidPk7(slot)) {
            bool distinct = true;
            for (unsigned i = 0; i < occupied; ++i) {
                if (std::equal(slot.begin(), slot.end(), expected.begin() + witness_offsets[i]))
                    distinct = false;
            }
            if (distinct) witness_offsets[occupied++] = offset;
        }
    }
    if (occupied < 3) return PcSlotProbeResult::InvalidExpected;
    std::vector<u8> actual(PcBoxesSize);
    system.Memory().ReadBlock(request.base, actual.data(), actual.size());
    if (!std::equal(actual.begin(), actual.end(), expected.begin())) return PcSlotProbeResult::Mismatch;
    const auto state = PcSlotDetail::CheckModules(system, *process, evidence);
    if (state != PcSlotProbeResult::Ok) return state;
    system.Memory().WriteBlock(request.base, request.pk7.data(), request.pk7.size());
    std::array<u8, PcSlotSize> readback{};
    system.Memory().ReadBlock(request.base, readback.data(), readback.size());
    return readback == request.pk7 ? PcSlotProbeResult::Ok : PcSlotProbeResult::ReadbackMismatch;
}
inline PcSlotProbeResult ProbePcSlot(Core::System& system, const PcSlotProbeRequest& request) {
    std::string evidence;
    return ProbePcSlot(system, request, evidence);
}
} // namespace LimeQA
