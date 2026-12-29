// Copyright 2026 LimoMada3DS contributors
// Licensed under GPLv2 or any later version

#include <algorithm>
#include <cstring>
#include "core/arm/cpu_write_trace.h"
#include "core/arm/sm_store_receipt.h"
#include "core/hle/kernel/process.h"
#include "core/memory.h"

namespace Core {
namespace {

consteval CroSha256 Digest(const char (&hex)[65]) {
    const auto nibble = [](char ch) { return ch <= '9' ? ch - '0' : ch - 'a' + 10; };
    CroSha256 result{};
    for (std::size_t i = 0; i < result.size(); ++i) {
        result[i] = static_cast<u8>(nibble(hex[2 * i]) * 16 + nibble(hex[2 * i + 1]));
    }
    return result;
}

constexpr u64 Program = 0x0004000000175e00;
constexpr auto MainText = Digest("77babbaa56a48eb9cb36ae313698073a3619822f6f688cebb1ba75e7b0ed9f74");
constexpr auto CroFile = Digest("d1bbea341a2525e424ea7a1263f84af0a2695997e877284d59dda1d36f50cd8b");
constexpr auto DamageText = Digest("6a76faa2e1d008a321f9b85d498c79fcbb5b3d3c0d7537a97597cdc020160a54");
constexpr auto InitText = Digest("3c01f197423019fd50771c8e14450a570ac7eba5619583964c341c9d42791599");

constexpr VAddr FirstBattleHp = 0x30002778;
constexpr u32 BattleRecordStride = 816;
constexpr u32 TracedPartySlots = 6;
constexpr u32 ObjectSpeciesOffset = 12;
constexpr u32 ObjectMaxHpOffset = 14;
constexpr u32 ObjectHpOffset = 16;
constexpr u32 ObjectItemOffset = 18;
constexpr u32 ObjectSlotOffset = 25;
constexpr u32 SourcePk7Offset = 0x40;

u16 Word(std::span<const u8> bytes, std::size_t offset) {
    return static_cast<u16>(u16{bytes[offset]} | (u16{bytes[offset + 1]} << 8));
}

u32 Dword(std::span<const u8> bytes, std::size_t offset) {
    return u32{Word(bytes, offset)} | (u32{Word(bytes, offset + 2)} << 16);
}

std::optional<SmStoreKind> Classify(const CroRevision& revision, VAddr pc, u64 value) {
    if (revision.file_size != 1'273'856 || revision.code_size != 1'014'724 ||
        revision.file_sha256 != CroFile || pc < revision.code_address ||
        pc - revision.code_address >= revision.code_size) {
        return std::nullopt;
    }
    const u32 offset = pc - revision.code_address;
    if (revision.code_sha256 == InitText && offset == 0x603a4) {
        return SmStoreKind::InitializeHp;
    }
    if (revision.code_sha256 == DamageText) {
        if (offset == 0x8e57c) {
            return SmStoreKind::DamageHp;
        }
        if (offset == 0x8e588 && value == 0) {
            return SmStoreKind::ZeroHp;
        }
    }
    return std::nullopt;
}

bool ReadMappedHeap(const Kernel::VMManager& vm, const Memory::PageTable& page_table, VAddr address,
                    std::span<u8> bytes, std::array<const u8*, 2>& backing_pages,
                    std::size_t prefix = 0) {
    if (vm.page_table.get() != &page_table || address < Memory::NEW_LINEAR_HEAP_VADDR ||
        u64{address} + prefix + bytes.size() > Memory::NEW_LINEAR_HEAP_VADDR_END) {
        return false;
    }
    const auto& pointers = vm.page_table->GetPointerArray();
    std::size_t page_count = 0;
    while (!bytes.empty()) {
        const auto iter = vm.FindVMA(address);
        if (iter == vm.vma_map.end()) {
            return false;
        }
        const auto& area = iter->second;
        if (area.type != Kernel::VMAType::BackingMemory ||
            area.permissions != Kernel::VMAPermission::ReadWrite ||
            (area.meminfo_state != Kernel::MemoryState::Continuous &&
             area.meminfo_state != Kernel::MemoryState::Private)) {
            return false;
        }
        const VAddr page = address & ~Memory::LIME3DS_PAGE_MASK;
        const auto index = page >> Memory::LIME3DS_PAGE_BITS;
        const auto offset = address - area.base;
        const auto length = std::min<std::size_t>(
            prefix + bytes.size(), Memory::LIME3DS_PAGE_SIZE - (address - page));
        const auto* backing = area.backing_memory.GetPtr();
        if (!backing || page < area.base || page_count == backing_pages.size() ||
            u64{offset} + length > std::min<std::size_t>(area.size, area.backing_memory.GetSize()) ||
            page_table.attributes[index] != Memory::PageType::Memory ||
            pointers[index] != backing + (page - area.base)) {
            return false;
        }
        backing_pages[page_count++] = pointers[index];
        const auto skipped = std::min(prefix, length);
        const auto copied = length - skipped;
        if (copied != 0) {
            std::memcpy(bytes.data(), backing + offset + skipped, copied);
        }
        bytes = bytes.subspan(copied);
        prefix -= skipped;
        address += static_cast<u32>(length);
    }
    return true;
}

void DecodeStablePk7(SmStoreReceipt& receipt) {
    // Only block A is needed for identity. The checksum sums every decrypted word, so
    // the remaining blocks need not be reordered or interpreted.
    constexpr std::array<u8, 24> BlockA{0, 0, 0, 0, 0, 0, 1, 1, 2, 3, 2, 3,
                                        1, 1, 2, 3, 2, 3, 1, 1, 2, 3, 2, 3};
    const auto& raw = receipt.raw_pk7;
    const u32 ec = Dword(raw, 0);
    const auto shuffle = ((ec >> 13) & 31) % BlockA.size();
    const std::size_t block_offset = 8 + BlockA[shuffle] * 56;
    u16 computed_checksum = 0;
    u16 species = 0;
    u16 tid = 0;
    u16 sid = 0;
    u32 pid = 0;
    u32 seed = ec;
    for (std::size_t offset = 8; offset < raw.size(); offset += 2) {
        seed = seed * 0x41c64e6d + 0x6073;
        const u16 decoded = static_cast<u16>(Word(raw, offset) ^ (seed >> 16));
        computed_checksum = static_cast<u16>(computed_checksum + decoded);
        if (offset == block_offset) {
            species = decoded;
        } else if (offset == block_offset + 4) {
            tid = decoded;
        } else if (offset == block_offset + 6) {
            sid = decoded;
        } else if (offset == block_offset + 16) {
            pid = decoded;
        } else if (offset == block_offset + 18) {
            pid |= u32{decoded} << 16;
        }
    }
    receipt.checksum = Word(raw, 6);
    if (computed_checksum == receipt.checksum) {
        receipt.flags |= SmPk7ChecksumValid;
        if ((receipt.flags & SmSpeciesStable) && species != 0 && species == receipt.object_species) {
            receipt.flags |= SmIdentityDecoded;
            receipt.ec = ec;
            receipt.pid = pid;
            receipt.tid = tid;
            receipt.sid = sid;
        }
    }
}

} // namespace

bool IsSmTraceRuntime(u64 program_id, const CroSha256& text_sha256) {
    return program_id == Program && text_sha256 == MainText;
}

std::optional<SmStoreReceiptCapture> SmStoreReceiptCapture::Begin(
    const Kernel::Process& process, const Memory::PageTable& page_table,
    const CpuWriteContext& context, const CroRevision& revision, VAddr address, VAddr field,
    u16 width, u64 value) {
    if ((context.flags & 15) != (1 | 4 | 8) || context.program_id != Program ||
        context.process != process.process_id || !process.codeset ||
        process.codeset->program_id != context.program_id ||
        process.vm_manager.page_table.get() != &page_table || revision.process != context.process ||
        revision.program_id != context.program_id || address != field || width != sizeof(u16) ||
        value > 0xffff || field < FirstBattleHp ||
        (field - FirstBattleHp) % BattleRecordStride != 0 ||
        (field - FirstBattleHp) / BattleRecordStride >= TracedPartySlots) {
        return std::nullopt;
    }
    const auto kind = Classify(revision, context.pc, value);
    if (!kind) {
        return std::nullopt;
    }
    return SmStoreReceiptCapture{process, page_table, field - ObjectHpOffset,
                                 static_cast<u16>(value), *kind};
}

SmStoreReceiptCapture::SmStoreReceiptCapture(const Kernel::Process& process,
                                             const Memory::PageTable& page_table,
                                             VAddr object_address, u16 value, SmStoreKind kind)
    : process(process), page_table(page_table), object_address(object_address), value(value),
      kind(kind), before(Sample()) {}

SmStoreReceiptCapture::Snapshot SmStoreReceiptCapture::Sample() const {
    Snapshot sample{};
    sample.object_read = ReadMappedHeap(process.vm_manager, page_table, object_address,
                                        sample.object, sample.object_pages);
    if (!sample.object_read) {
        return sample;
    }
    const VAddr source = Dword(sample.object, 0);
    const u64 pk7 = u64{source} + SourcePk7Offset;
    if ((source & 3) != 0 || source < Memory::NEW_LINEAR_HEAP_VADDR ||
        pk7 + sample.pk7.size() > Memory::NEW_LINEAR_HEAP_VADDR_END ||
        (source < u64{object_address} + sample.object.size() &&
         pk7 + sample.pk7.size() > object_address)) {
        return sample;
    }
    sample.pk7_address = static_cast<VAddr>(pk7);
    sample.pk7_read = ReadMappedHeap(process.vm_manager, page_table, source, sample.pk7,
                                     sample.source_pages, SourcePk7Offset);
    return sample;
}

SmStoreReceipt SmStoreReceiptCapture::Finish(u16 hp_before, u16 hp_after) const {
    SmStoreReceipt receipt{};
    receipt.object_address = object_address;
    receipt.stored_value = value;
    receipt.store_kind = kind;
    if (value != hp_after) {
        return receipt;
    }
    receipt.flags = SmOperandVerified;
    const auto after = Sample();
    if (!before.object_read || !after.object_read || before.object_pages != after.object_pages ||
        Dword(before.object, 0) != Dword(after.object, 0) ||
        Word(before.object, ObjectHpOffset) != hp_before ||
        Word(after.object, ObjectHpOffset) != hp_after) {
        return receipt;
    }
    receipt.flags |= SmObjectStable;
    receipt.source_address = Dword(after.object, 0);

    const auto stable_word = [&](std::size_t offset, u32 flag, u16& out) {
        const u16 word = Word(after.object, offset);
        if (Word(before.object, offset) == word) {
            receipt.flags |= flag;
            out = word;
        }
    };
    stable_word(ObjectSpeciesOffset, SmSpeciesStable, receipt.object_species);
    stable_word(ObjectMaxHpOffset, SmMaxHpStable, receipt.object_max_hp);
    if (before.object[ObjectSlotOffset] == after.object[ObjectSlotOffset]) {
        receipt.flags |= SmSlotStable;
        receipt.slot = after.object[ObjectSlotOffset];
    }
    if (kind != SmStoreKind::InitializeHp) {
        stable_word(ObjectItemOffset, SmHeldItemStable, receipt.held_item);
    }
    if (before.pk7_read && after.pk7_read && before.pk7_address == after.pk7_address &&
        before.source_pages == after.source_pages && before.pk7 == after.pk7) {
        receipt.flags |= SmRawPk7Stable;
        receipt.pk7_address = after.pk7_address;
        receipt.raw_pk7 = after.pk7;
        DecodeStablePk7(receipt);
    }
    return receipt;
}

} // namespace Core
