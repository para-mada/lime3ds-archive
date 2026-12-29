// Copyright 2026 LimoMada3DS contributors
// Licensed under GPLv2 or any later version

#include <algorithm>
#include <array>
#include <cstring>
#include <optional>
#include "core/rpc/sm_scene.h"
#include "core/rpc/sm_pc_slot.h"

namespace Core::RPC {

namespace {
using SmPc::PcSlotDetail::ReadMapped;

constexpr std::array guest_heap_ranges{
    std::pair{u32{Memory::HEAP_VADDR}, u32{Memory::HEAP_VADDR_END}},
    std::pair{u32{Memory::LINEAR_HEAP_VADDR}, u32{Memory::LINEAR_HEAP_VADDR_END}},
    std::pair{u32{Memory::NEW_LINEAR_HEAP_VADDR}, u32{Memory::NEW_LINEAR_HEAP_VADDR_END}},
};

std::optional<u32> ReadWord(System& system, Kernel::Process& process, VAddr address) {
    std::array<u8, 4> bytes{};
    if (!ReadMapped(system, process, address, bytes.data(), bytes.size())) return std::nullopt;
    return u32{bytes[0]} | u32{bytes[1]} << 8 | u32{bytes[2]} << 16 | u32{bytes[3]} << 24;
}

std::optional<u8> ReadByte(System& system, Kernel::Process& process, VAddr address) {
    u8 byte{};
    if (!ReadMapped(system, process, address, &byte, sizeof(byte))) return std::nullopt;
    return byte;
}

// Luna's Battle::PokeList setup embeds the application parameters and context in the
// same owner. Only accept a frame still referenced by that owner.
std::optional<SmPartyMenu> InspectPartyFrame(System& system, Kernel::Process& process, VAddr frame) {
    constexpr u32 secondary_vtable = 0x617720;
    constexpr u32 context_offset = 0x148;
    if (ReadWord(system, process, frame + 0x18) != secondary_vtable) return std::nullopt;
    const auto context = ReadWord(system, process, frame + 0x30);
    if (!context || *context < context_offset || *context >= Kernel::VMManager::MAX_ADDRESS - 0x418) {
        return std::nullopt;
    }
    const auto owner = *context - context_offset;
    if (ReadWord(system, process, frame + 0x2c) != owner + 0x130 ||
        ReadWord(system, process, owner + 0x414) != frame ||
        ReadByte(system, process, *context) != 6) return std::nullopt;

    const auto view = ReadWord(system, process, frame + 0x68);
    if (!view || !*view || *view >= Kernel::VMManager::MAX_ADDRESS - 0xa1 ||
        ReadWord(system, process, *view) != 0x617624 ||
        ReadWord(system, process, *view + 0x88) != frame + 0x18) return SmPartyMenu::Transition;
    // The party view reports active at phase 3. IsPause() checks the same view
    // for disabled input. The context's completion flag disarms the selection.
    if (ReadByte(system, process, *view + 0xa0) == 3 &&
        ReadByte(system, process, *view + 0x2d) == 1 &&
        ReadByte(system, process, *context + 0xe4) == 0) return SmPartyMenu::Ready;
    return SmPartyMenu::Transition;
}

SmPartyMenu InspectPartyMenu(System& system, Kernel::Process& process, VAddr module) {
    // Two unrelocated ARM stores in Battle's Luna PokeList constructor/setup.
    if (ReadWord(system, process, module + 0x6299c) != 0xe5805414 ||
        ReadWord(system, process, module + 0x62b60) != 0xe5920414) return SmPartyMenu::Unknown;
    // The list is allocated on a game heap. Searching for its constructor's
    // vtable is confined to mapped, writable guest heap regions and QA requests.
    constexpr std::array<u8, 4> vtable{0xc8, 0x76, 0x61, 0};
    std::optional<SmPartyMenu> result;
    for (const auto& [address, area] : process.vm_manager.vma_map) {
        if (area.type != Kernel::VMAType::BackingMemory ||
            area.permissions != Kernel::VMAPermission::ReadWrite || !area.backing_memory.GetPtr())
            continue;
        for (const auto& [first, last] : guest_heap_ranges) {
            const auto begin = std::max(address, first);
            const auto end = std::min<u64>(u64{address} + std::min<std::size_t>(
                                              area.size, area.backing_memory.GetSize()), last);
            if (u64{begin} + vtable.size() > end) continue;
            const auto* bytes = area.backing_memory.GetPtr() + (begin - address);
            const auto* limit = bytes + (end - begin) - (vtable.size() - 1);
            for (const auto* next = bytes; next < limit;) {
                const auto* match = static_cast<const u8*>(std::memchr(next, vtable[0], limit - next));
                if (!match) break;
                next = match + 1;
                const auto guest = begin + static_cast<u32>(match - bytes);
                if ((guest & 3) != 0 || std::memcmp(match, vtable.data(), vtable.size()) != 0) continue;
                // Recheck the live page table and both owner pointers before using the match.
                if (ReadWord(system, process, guest) != 0x6176c8) continue;
                if (auto menu = InspectPartyFrame(system, process, guest)) {
                    if (result) return SmPartyMenu::Unknown;
                    result = *menu;
                }
            }
        }
    }
    return result.value_or(SmPartyMenu::Closed);
}

bool IsHeapObject(VAddr address, u32 size) {
    return (address & 3) == 0 && std::ranges::any_of(guest_heap_ranges, [&](auto range) {
        return address >= range.first && u64{address} + size <= range.second;
    });
}

std::optional<u8> ReadActorCount(System& system, Kernel::Process& process, VAddr module,
                                VAddr battle, u8 mode, u8 player_id) {
    const auto settings = ReadWord(system, process, battle + 0xc);
    if (!settings || !IsHeapObject(*settings, 0x66)) return std::nullopt;
    const auto rule = ReadByte(system, process, *settings + 0x65);
    if (!rule) return std::nullopt;

    // Battle+0x5d79c counts the positions assigned to the selector's player.
    u32 offset{};
    switch (mode) {
    case 0: offset = 0xfd018; break;
    case 1:
        offset = *rule == 4 ? 0xfd024 : (*rule >= 1 && *rule <= 3 ? 0xfd020 : 0xfd01c);
        break;
    case 2: offset = 0xfd028; break;
    case 3: offset = 0xfd02c; break;
    default: return std::nullopt;
    }
    std::array<u8, 4> players{};
    if (!ReadMapped(system, process, module + offset, players.data(), players.size())) {
        return std::nullopt;
    }
    return static_cast<u8>(std::ranges::count(players, player_id));
}

std::optional<SmCoachTurnSample> InspectCoachAdapter(System& system, Kernel::Process& process,
                                                    VAddr module, VAddr adapter) {
    if (!IsHeapObject(adapter, 0xdc) || ReadWord(system, process, adapter) != module + 0x1042c4)
        return std::nullopt;
    // Constructor and registration at Battle+0x3c294 and +0x88c3c.
    const auto battle = ReadWord(system, process, adapter + 4);
    const auto selector = ReadWord(system, process, adapter + 0xcc);
    if (!battle || !IsHeapObject(*battle, 0xaa0) || !selector || !IsHeapObject(*selector, 0xc0c) ||
        ReadWord(system, process, *battle + 0x10) != adapter ||
        ReadWord(system, process, *selector) != *battle ||
        ReadWord(system, process, *selector + 0xb00) != adapter) return std::nullopt;

    const auto actor = ReadByte(system, process, *selector + 0xaf4);
    const auto floor = ReadByte(system, process, *selector + 0xaf6);
    const auto player = ReadByte(system, process, *selector + 0xa92);
    const auto mode = ReadByte(system, process, *battle + 0xa64);
    const auto callback = ReadWord(system, process, *selector + 0xc00);
    const auto callback_state = ReadWord(system, process, *selector + 0xc08);
    const auto payload = ReadWord(system, process, *selector + 0xab0);
    const auto payload_type = ReadWord(system, process, *selector + 0xab4);
    const auto payload_count = ReadByte(system, process, *selector + 0xabc);
    if (!actor || !floor || !player || !mode || !callback || !callback_state || !payload ||
        !payload_type || !payload_count) return std::nullopt;
    const auto count = ReadActorCount(system, process, module, *battle, *mode, *player);
    if (!count) return std::nullopt;

    SmCoachTurnSample sample{};
    sample.adapter = adapter;
    sample.selector = *selector;
    sample.actor_index = *actor;
    sample.actor_floor = *floor;
    sample.player_id = *player;
    sample.battle_mode = *mode;
    sample.actor_count = *count;
    sample.callback_state = *callback_state;
    if (*callback >= module + 0x180 && *callback < module + 0xf7d44) {
        sample.callback_offset = *callback - module;
    }
    sample.payload_type = *payload_type;
    sample.payload_count = *payload_count;
    sample.action_payload = *payload == *selector + 0xabc && *payload_type == 44;
    if (sample.action_payload && *payload_count > 0 && *payload_count <= sample.MaxActionWords) {
        std::array<u8, SmCoachTurnSample::MaxActionWords * sizeof(u32)> bytes{};
        if (ReadMapped(system, process, *selector + 0xac0, bytes.data(),
                       *payload_count * sizeof(u32))) {
            auto& kinds = sample.action_kinds.emplace();
            // The packed command reader at Battle+0x909e8 uses the low four bits.
            for (std::size_t i = 0; i < *payload_count; ++i) {
                kinds[i] = bytes[i * sizeof(u32)] & 0xf;
            }
        }
    }

    const auto owner = ReadWord(system, process, adapter + 0xd8);
    if (owner && IsHeapObject(*owner, 0x404)) {
        sample.owner = *owner;
        sample.menu_result = ReadByte(system, process, *owner + 0x5c);
        const auto frame = ReadWord(system, process, *owner + 0x400);
        if (frame && IsHeapObject(*frame, 0x2c) &&
            ReadWord(system, process, *frame) == module + 0x104c54 &&
            ReadWord(system, process, *frame + 0x18) == *owner + 0x14) {
            sample.frame = *frame;
            sample.frame_phase = ReadByte(system, process, *frame + 0x28);
            const auto core = ReadWord(system, process, *frame + 0x24);
            if (core && IsHeapObject(*core, 0x11) &&
                ReadWord(system, process, *core + 4) == *owner + 0x14) {
                const auto core_vtable = ReadWord(system, process, *core);
                if (core_vtable == module + 0x104fb8 || core_vtable == module + 0x104f78)
                    sample.core_phase = ReadByte(system, process, *core + 0x10);
            }
        }
    }
    return sample;
}

std::optional<SmCoachTurnSample> FindCoachAdapter(System& system, Kernel::Process& process,
                                                 VAddr module) {
    const auto vtable = module + 0x1042c4;
    std::optional<SmCoachTurnSample> result;
    for (const auto& [address, area] : process.vm_manager.vma_map) {
        if (area.type != Kernel::VMAType::BackingMemory ||
            area.permissions != Kernel::VMAPermission::ReadWrite || !area.backing_memory.GetPtr())
            continue;
        for (const auto& [first, last] : guest_heap_ranges) {
            const auto begin = std::max(address, first);
            const auto end = std::min<u64>(u64{address} + std::min<std::size_t>(
                                              area.size, area.backing_memory.GetSize()), last);
            if (u64{begin} + sizeof(vtable) > end) continue;
            const auto* bytes = area.backing_memory.GetPtr() + (begin - address);
            const auto* limit = bytes + (end - begin) - (sizeof(vtable) - 1);
            for (const u8* next = bytes; next < limit;) {
                const auto* match = static_cast<const u8*>(std::memchr(next, vtable & 0xff, limit - next));
                if (!match) break;
                next = match + 1;
                const auto guest = begin + static_cast<u32>(match - bytes);
                if ((guest & 3) != 0 || match[1] != ((vtable >> 8) & 0xff) ||
                    match[2] != ((vtable >> 16) & 0xff) || match[3] != (vtable >> 24))
                    continue;
                if (auto sample = InspectCoachAdapter(system, process, module, guest)) {
                    if (result) return std::nullopt;
                    result = sample;
                }
            }
        }
    }
    return result;
}
} // namespace

SmTitle IdentifySmTitle(std::span<const u8, 56> identity) {
    constexpr std::array<u8, 32> sun_sha{0x9e, 0x3a, 0x75, 0x2e, 0x3f, 0x2d, 0xd2, 0x8b, 0xb0, 0xed, 0x83, 0x6e, 0x47, 0x33, 0x7e, 0xb5, 0xd3, 0x24, 0xee, 0x51, 0x7a, 0x5d, 0x52, 0x09, 0xf0, 0xb1, 0xe3, 0x3a, 0xcd, 0x40, 0xa1, 0x73};
    constexpr std::array<u8, 32> moon_sha{0x77, 0xba, 0xbb, 0xaa, 0x56, 0xa4, 0x8e, 0xb9, 0xcb, 0x36, 0xae, 0x31, 0x36, 0x98, 0x07, 0x3a, 0x36, 0x19, 0x82, 0x2f, 0x6f, 0x68, 0x8c, 0xeb, 0xb1, 0xba, 0x75, 0xe7, 0xb0, 0xed, 0x9f, 0x74};
    u64 program{};
    u32 address{}, size{};
    std::memcpy(&program, identity.data() + 8, 8);
    std::memcpy(&address, identity.data() + 16, 4);
    std::memcpy(&size, identity.data() + 20, 4);
    if (address != 0x100000 || size != 0x496000) return SmTitle::Unknown;
    const auto title = static_cast<SmTitle>(program);
    const auto sha = identity.subspan<24, 32>();
    if (title == SmTitle::Sun && std::ranges::equal(sha, sun_sha)) return title;
    if (title == SmTitle::Moon && std::ranges::equal(sha, moon_sha)) return title;
    return SmTitle::Unknown;
}

SmSceneSnapshot InspectSmScene(System& system, SmTitle title, bool inspect_party_menu) {
    if (title == SmTitle::Unknown || !system.IsPoweredOn()) return {};
    const auto process = system.Kernel().GetCurrentProcess();
    if (!process || !process->codeset || process->codeset->program_id != static_cast<u64>(title) ||
        !process->vm_manager.page_table ||
        system.Memory().GetCurrentPageTable() != process->vm_manager.page_table) return {};
    std::string failure;
    const auto modules = SmPc::PcSlotDetail::ReadModules(system, *process, failure);
    if (!modules) return {};
    VAddr battle{};
    bool field_ro = false, field_menu = false;
    for (const auto& module : *modules) {
        if (module.name == "Battle") {
            if (battle) return {};
            battle = module.address;
        }
        field_ro |= module.name == "FieldRo";
        field_menu |= module.name == "FieldMenu";
    }
    if (battle && !field_ro && !field_menu) {
        return {SmScene::Battle, inspect_party_menu && title == SmTitle::Moon
                                      ? InspectPartyMenu(system, *process, battle) : SmPartyMenu::Unknown};
    }
    if (!battle && field_ro && field_menu) return {SmScene::Field, SmPartyMenu::Closed};
    return {};
}

std::optional<SmLocation> InspectSmLocation(System& system, SmTitle title) {
    if (InspectSmScene(system, title, false).scene != SmScene::Field) return std::nullopt;
    auto& process = *system.Kernel().GetCurrentProcess();

    // The supported Sol and Luna executables share GameManager's singleton slot.
    // FieldRo reads GameData::GetNowZoneID and resolves the place label through
    // ZoneDataLoader. The current zone can differ from Situation's saved zone.
    constexpr VAddr game_manager_slot = 0x67206c;
    constexpr u32 zone_entry_size = 0x54;
    const auto manager = ReadWord(system, process, game_manager_slot);
    if (!manager || !IsHeapObject(*manager, 0x28)) return std::nullopt;
    const auto game_data = ReadWord(system, process, *manager + 0x24);
    if (!game_data || !IsHeapObject(*game_data, 0x64)) return std::nullopt;
    const auto loader = ReadWord(system, process, *game_data + 0x54);
    if (!loader || !IsHeapObject(*loader, 0x1c)) return std::nullopt;
    const auto table = ReadWord(system, process, *loader + 0x14);
    const auto size = ReadWord(system, process, *loader + 0x18);
    if (!table || !size || *size == 0 || *size > 0x10000 || *size % zone_entry_size != 0 ||
        !IsHeapObject(*table, *size)) return std::nullopt;

    std::array<u8, 2> zone{};
    if (!ReadMapped(system, process, *game_data + 0x62, zone.data(), zone.size())) return std::nullopt;
    const u16 zone_id = static_cast<u16>(zone[0] | u16{zone[1]} << 8);
    if (zone_id >= *size / zone_entry_size) return std::nullopt;
    std::array<u8, 2> label{};
    if (!ReadMapped(system, process, *table + zone_id * zone_entry_size + 0x1c,
                    label.data(), label.size())) return std::nullopt;
    const u16 place_label = static_cast<u16>(label[0] | u16{label[1]} << 8);
    if (!place_label) return std::nullopt;
    return SmLocation{zone_id, place_label};
}

std::optional<SmCoachTurnSample> InspectSmCoachTurn(System& system, VAddr previous_adapter,
                                                    bool find_adapter) {
    if (!system.IsPoweredOn()) return std::nullopt;
    const auto process = system.Kernel().GetCurrentProcess();
    if (!process || !process->codeset || process->codeset->program_id != static_cast<u64>(SmTitle::Moon) ||
        !process->vm_manager.page_table ||
        system.Memory().GetCurrentPageTable() != process->vm_manager.page_table) return std::nullopt;

    std::string evidence;
    const auto modules = SmPc::PcSlotDetail::ReadModules(system, *process, evidence);
    if (!modules) return std::nullopt;
    VAddr battle{};
    for (const auto& module : *modules) {
        if (module.name == "FieldRo" || module.name == "FieldMenu") return std::nullopt;
        if (module.name == "Battle") {
            if (battle) return std::nullopt;
            battle = module.address;
        }
    }
    if (!battle || ReadWord(system, *process, battle + 0x3c2b0) != 0xe58020cc ||
        ReadWord(system, *process, battle + 0x88ca0) != 0xe5801b00 ||
        ReadWord(system, *process, battle + 0x5ab8) != 0xe5c40af4 ||
        ReadWord(system, *process, battle + 0x8ed60) != 0xe5c02abc ||
        ReadWord(system, *process, battle + 0x1042c4) != battle + 0x3c468) return std::nullopt;

    if (auto cached = InspectCoachAdapter(system, *process, battle, previous_adapter)) return cached;
    return find_adapter ? FindCoachAdapter(system, *process, battle) : std::nullopt;
}

bool SmCoachTurnTracker::Observe(const std::optional<SmCoachTurnSample>& sample) {
    if (!sample || sample->selector == 0 || sample->callback_offset == 0 ||
        sample->battle_mode > 1 || sample->player_id >= 4 || sample->actor_count == 0 ||
        sample->actor_count > 2 || sample->actor_index > sample->actor_count) {
        selecting = false;
        selector = 0;
        return false;
    }
    if (sample->selector != selector) {
        selector = sample->selector;
        selecting = false;
    }

    // Both ordinary and alternate paths publish type 44 before entering this callback.
    // The callback remains after consumption, so count only its live command payload.
    if (sample->callback_offset == 0x3818) {
        const bool confirmed = selecting && sample->actor_index == sample->actor_count &&
                               sample->action_payload && sample->action_kinds &&
                               sample->payload_count == sample->actor_count;
        selecting = false;
        return confirmed;
    }
    if (sample->actor_index < sample->actor_count && !sample->action_payload) {
        switch (sample->callback_offset) {
        case 0x27ec: // Action menu, including a return from cancellation.
        case 0x2dac: // Move selection.
        case 0xac10: // Bag selection.
        case 0x2504: // Party selection.
        case 0x5a58: // Advance only after an actor's command has been accepted.
            selecting = true;
            break;
        }
    }
    return false;
}

} // namespace Core::RPC
