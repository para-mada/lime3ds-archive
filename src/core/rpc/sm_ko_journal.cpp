// Copyright 2026 LimoMada3DS contributors
// Licensed under GPLv3 or any later version

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <stdexcept>
#include <string_view>
#include <vector>
#include <cryptopp/sha.h>
#include "core/rpc/sm_ko_journal.h"
#include "core/rpc/sm_pc_slot.h"
#include "common/logging/log.h"
#include "common/swap.h"
#include <fmt/ranges.h>
#include "core/core_timing.h"

namespace Core::RPC {
namespace {

using SmPc::PcSlotDetail::ReadMapped;
using SmPc::PcSlotDetail::Word;
constexpr u32 BattleObjects = 0x30002768;
constexpr u32 BattleStride = 816;
constexpr u32 PartyRecords = 0x34195e10;
constexpr u32 PartyStride = 484;
constexpr u32 PartyStats = 344;
constexpr std::size_t MaxEvents = 128;

constexpr std::array<u8, 32> BattleSha{
    0x6a, 0x76, 0xfa, 0xa2, 0xe1, 0xd0, 0x08, 0xa3, 0x21, 0xf9, 0xb8, 0x5d, 0x49, 0x8c, 0x79, 0xfc,
    0xbb, 0x5b, 0x3d, 0x3c, 0x0d, 0x75, 0x37, 0xa9, 0x75, 0x97, 0xcd, 0xc0, 0x20, 0x16, 0x0a, 0x54,
};
constexpr std::array<u8, 24> BlockA{0, 0, 0, 0, 0, 0, 1, 1, 2, 3, 2, 3,
                                     1, 1, 2, 3, 2, 3, 1, 1, 2, 3, 2, 3};

u32 Dword(std::span<const u8> bytes, std::size_t at) {
    return u32{Word(bytes, at)} | (u32{Word(bytes, at + 2)} << 16);
}

u32 StepPk7Seed(u32 seed) {
    return seed * 0x41c64e6d + 0x6073;
}

std::array<u16, 13> DecodeIdentityBlock(std::span<const u8> raw) {
    u32 seed = Dword(raw, 0);
    const std::size_t offset = 8 + 56 * BlockA[((seed >> 13) & 31) % 24];
    std::array<u16, 13> block{};
    for (std::size_t at = 8; at < offset + 2 * block.size(); at += 2) {
        seed = StepPk7Seed(seed);
        if (at >= offset) {
            block[(at - offset) / 2] = static_cast<u16>(Word(raw, at) ^ (seed >> 16));
        }
    }
    return block;
}

std::optional<std::array<u8, 32>> BattleRevision(System& system, Kernel::Process& process, u32 code) {
    std::vector<u8> text(1014724);
    if (!ReadMapped(system, process, code, text.data(), text.size())) return std::nullopt;
    std::array<u8, 32> digest{};
    CryptoPP::SHA256().CalculateDigest(digest.data(), text.data(), text.size());
    return digest;
}

} // namespace

SmKoJournal::SmKoJournal(System& system_, u64 session)
    : system(system_), epoch(session) {
    const char* option = std::getenv("LIMOMADA_QA_KO_AUDIT");
    timing_audit = option && std::string_view(option) == "1";
}

SmKoJournal::~SmKoJournal() {
    // The QA probe can close the player as soon as it receives the KO.
    // A partial measurement still excludes everything before synchronization.
    try {
        FinishBattleTiming(false);
    } catch (...) {
        std::fputs("LimoMada timing audit could not be completed\n", stderr);
    }
}

SmKoJournal::Event& SmKoJournal::Append(Kind kind, u64 instance) {
    if (events.size() == MaxEvents) events.pop_front();
    events.push_back({kind, ++newest, instance});
    return events.back();
}

void SmKoJournal::ExcludePause() {
    if (battle_timing.previous) {
        battle_timing.previous.reset();
        ++battle_timing.pauses;
    }
}

void SmKoJournal::SampleBattleTiming() {
    if (!timing_audit || !battle) return;
    const auto now = std::chrono::steady_clock::now();
    if (battle_timing.previous) {
        const auto interval = std::chrono::duration_cast<std::chrono::microseconds>(
            now - *battle_timing.previous);
        battle_timing.measured += interval;
        battle_timing.maximum = std::max(battle_timing.maximum, interval);
        ++battle_timing.intervals;
        if (interval >= std::chrono::milliseconds(100)) ++battle_timing.gaps_100ms;
        if (interval >= std::chrono::milliseconds(250)) ++battle_timing.gaps_250ms;
    }
    battle_timing.previous = now;
}

void SmKoJournal::FinishBattleTiming(bool complete) {
    if (timing_audit && battle_timing.intervals) {
        std::ofstream audit("ko-primary-battle-timing.jsonl", std::ios::app);
        audit << fmt::format(
            R"({{"epoch":{},"battle":{},"mode":"{}","complete":{},"intervals":{},"measuredUs":{},"maxPollGapUs":{},"gapsAtLeast100ms":{},"gapsAtLeast250ms":{},"excludedPauses":{}}})",
            epoch, battle, "passive", complete, battle_timing.intervals,
            battle_timing.measured.count(),
            battle_timing.maximum.count(), battle_timing.gaps_100ms, battle_timing.gaps_250ms,
            battle_timing.pauses)
              << '\n';
        if (!audit) std::fputs("LimoMada timing audit could not be saved\n", stderr);
    }
    battle_timing = {};
}

void SmKoJournal::LoseCoverage() {
    FinishBattleTiming(false);
    // The reserved blessing cannot be assigned to a later fight if we missed this one.
    Append(Kind::Gap, 0);
    battle = 0;
    code = 0;
    preparing_code = 0;
    last_passive = {};
    passive_faints = {};
    passive_battle_mapped = false;
    field = false;
    coverage_lost = true;
}

void SmKoJournal::LeaveBattle() {
    FinishBattleTiming(true);
    Append(Kind::Exit, battle);
    battle = 0;
    code = 0;
    last_passive = {};
    passive_faints = {};
    passive_battle_mapped = false;
    revision_after = {};
    waiting_digest_logged = false;
}

void SmKoJournal::ReadScene(Kernel::Process& process) {
    passive_battle_mapped = false;
    std::string evidence;
    const auto modules = SmPc::PcSlotDetail::ReadModules(system, process, evidence);
    if (!modules) {
        field = false;
        return;
    }
    bool field_ro = false, field_menu = false;
    u32 current_code{};
    for (const auto& module : *modules) {
        field_ro |= module.name == "FieldRo";
        field_menu |= module.name == "FieldMenu";
        if (module.name == "Battle") {
            if (current_code) {
                field = false;
                return;
            }
            current_code = module.address + 0x180;
        }
    }
    field = !current_code && field_ro && field_menu;
    if (field) {
        if (preparing_code) {
            LOG_WARNING(Frontend, "LimoMada KO lost coverage: Battle CRO did not reach the verified revision");
            LoseCoverage();
            return;
        }
        field = ObserveField(process);
        ready |= field;
        return;
    }
    // The module lists temporarily contain both owners during a scene transition.
    if (current_code == 0 || field_ro || field_menu) return;
    if ((battle && current_code != code) || (preparing_code && current_code != preparing_code)) {
        LOG_WARNING(Frontend, "LimoMada KO lost coverage: Battle switched modules without returning to the field");
        LoseCoverage();
        return;
    }
    if (battle) {
        passive_battle_mapped = true;
        return;
    }
    if (!ready) return;
    // The loader makes Battle visible before it finishes mutating the mapped text.
    // Stay with this CRO in this encounter, and advertise only the fully verified revision.
    preparing_code = current_code;
    const auto now = std::chrono::steady_clock::now();
    if (now < revision_after) return;
    revision_after = now + std::chrono::milliseconds(100);
    const auto revision = BattleRevision(system, process, current_code);
    if (!revision || *revision != BattleSha) {
        if (revision && !waiting_digest_logged) {
            LOG_INFO(Frontend, "LimoMada KO waiting on Battle CRO {:08x} revision {:02x}",
                     current_code, fmt::join(*revision, ""));
            waiting_digest_logged = true;
        }
        return;
    }
    LOG_INFO(Frontend, "LimoMada KO verified Battle CRO {:08x} revision {:02x}",
             current_code, fmt::join(*revision, ""));
    preparing_code = 0;
    battle = newest + 1;
    code = current_code;
    passive_battle_mapped = true;
    Append(Kind::Enter, battle);
}

bool SmKoJournal::ObserveField(Kernel::Process& process) {
    std::array<std::optional<FieldSlot>, 6> roster;
    for (u16 slot = 0; slot < roster.size(); ++slot) {
        const auto address = PartyRecords + slot * PartyStride;
        FieldSlot sample;
        if (!ReadMapped(system, process, address, sample.pk7.data(), sample.pk7.size())) return false;
        if (SmPc::PcSlotDetail::Empty(sample.pk7)) continue;
        std::array<u8, 22> stats{};
        if (!SmPc::PcSlotDetail::ValidPk7(sample.pk7) ||
            !ReadMapped(system, process, address + PartyStats, stats.data(), stats.size())) return false;
        const auto block = DecodeIdentityBlock(sample.pk7);
        sample.identity = Identity(sample.pk7, block);
        sample.item = block[1];
        u32 seed = Dword(sample.pk7, 0);
        for (std::size_t at = 0; at <= 10; at += 2) {
            seed = StepPk7Seed(seed);
            if (at == 8) sample.hp = static_cast<u16>(Word(stats, at) ^ (seed >> 16));
            if (at == 10) sample.maximum = static_cast<u16>(Word(stats, at) ^ (seed >> 16));
        }
        if (!sample.maximum || sample.hp > sample.maximum) return false;
        roster[slot] = sample;
    }
    const bool has_members = std::ranges::any_of(roster, [](const auto& member) { return member.has_value(); });
    if (!has_members) return false;
    if (battle) LeaveBattle();
    const auto count = [](const auto& slots, const FieldSlot& candidate) {
        return std::ranges::count_if(slots, [&](const auto& member) {
            return member && member->identity == candidate.identity;
        });
    };
    for (u16 slot = 0; slot < roster.size(); ++slot) {
        const auto& now = roster[slot];
        if (!now || !now->hp || count(roster, *now) != 1 || count(last_field, *now) != 1) continue;
        const auto previous = std::ranges::find_if(last_field, [&](const auto& member) {
            return member && member->identity == now->identity;
        });
        if (previous->value().hp == 0) {
            auto& event = Append(Kind::Recovery, 0);
            event.slot = slot;
            event.hp = now->hp;
            event.maximum = now->maximum;
            event.item = now->item;
            event.pk7 = now->pk7;
        }
    }
    last_field = roster;
    return has_members;
}

SmKoJournal::SpecimenIdentity SmKoJournal::Identity(const Pk7& pk7,
                                                       const std::array<u16, 13>& block) {
    // Encryption constant, trainer IDs and PID from the checksummed PK7 record.
    return {Word(pk7, 0), Word(pk7, 2), block[2], block[3], block[8], block[9]};
}

SmKoJournal::BattleSlot SmKoJournal::ReadBattleSlot(Kernel::Process& process, u16 slot) const {
    const u32 object = BattleObjects + slot * BattleStride;
    std::array<u8, 20> data{};
    if (!ReadMapped(system, process, object, data.data(), data.size())) return {};
    return {Dword(data, 0), Word(data, 12), Word(data, 14), Word(data, 16), Word(data, 18)};
}

SmKoJournal::PassiveSlot SmKoJournal::ReadPassiveSlot(Kernel::Process& process, u16 slot) const {
    PassiveSlot observed;
    observed.object = ReadBattleSlot(process, slot);
    const auto& object = observed.object;
    if (!object.species || !object.maximum || object.hp > object.maximum ||
        object.source < 0x30000000 || object.source > 0x40000000 - 0x40 - observed.pk7.size() ||
        (object.source & 3) ||
        !ReadMapped(system, process, object.source + 0x40, observed.pk7.data(), observed.pk7.size())) {
        return observed;
    }
    const auto& previous = last_passive[slot];
    if (previous.party_slot && previous.object.source == object.source &&
        previous.object.species == object.species && previous.object.maximum == object.maximum &&
        previous.object.item == object.item && previous.pk7 == observed.pk7) {
        observed.party_slot = previous.party_slot;
        return observed;
    }
    if (!SmPc::PcSlotDetail::ValidPk7(observed.pk7)) return observed;
    const auto block = DecodeIdentityBlock(observed.pk7);
    if (block[0] != object.species || block[1] != object.item) return observed;
    const auto identity = Identity(observed.pk7, block);
    for (u16 index = 0; index < last_field.size(); ++index) {
        const auto& member = last_field[index];
        if (!member || member->identity != identity) continue;
        if (observed.party_slot) {
            observed.party_slot.reset();
            return observed;
        }
        observed.party_slot = index;
    }
    return observed;
}

void SmKoJournal::AuditPassive(const Event& event, const char* kind, u16 before, u16 after) const {
    if (!timing_audit) return;
    std::ofstream audit("ko-passive-observations.jsonl", std::ios::app);
    audit << fmt::format(
        R"({{"kind":"{}","epoch":{},"order":{},"battle":{},"slot":{},"before":{},"after":{},"maxHp":{},"item":{},"pk7":"{:02x}","tick":{},"verifiedStore":false}})",
        kind, epoch, event.order, event.battle, event.slot, before, after, event.maximum, event.item,
        fmt::join(event.pk7, ""), last_ticks)
          << '\n';
}

void SmKoJournal::ObservePassiveBattle(Kernel::Process& process) {
    std::array<PassiveSlot, 6> current;
    std::array<unsigned, 6> copies{};
    for (u16 slot = 0; slot < current.size(); ++slot) {
        current[slot] = ReadPassiveSlot(process, slot);
        if (const auto party_slot = current[slot].party_slot) ++copies[*party_slot];
    }
    for (auto& observed : current) {
        if (observed.party_slot && copies[*observed.party_slot] != 1) observed.party_slot.reset();
    }
    // With an independently corroborated positive observation, the earlier
    // zero is obsolete even if the same specimen is now in a different slot.
    for (const auto& observed : current) {
        if (!observed.party_slot || !observed.object.hp) continue;
        auto& pending = passive_faints[*observed.party_slot];
        if (!pending) continue;
        const Event prior = *pending;
        auto& event = Append(Kind::Invalidated, battle);
        event.slot = prior.slot;
        event.hp = observed.object.hp;
        event.maximum = observed.object.maximum;
        event.item = prior.item;
        event.pk7 = prior.pk7;
        AuditPassive(event, "invalidated", 0, event.hp);
        pending.reset();
    }
    std::optional<bool> revision_matches;
    for (u16 slot = 0; slot < current.size(); ++slot) {
        const auto& now = current[slot];
        const auto& previous = last_passive[slot];
        const auto& old = previous.object;
        const auto& object = now.object;
        if (!old.hp || object.hp || !object.source || object.source != old.source ||
            object.species != old.species || object.maximum != old.maximum) continue;
        if (!revision_matches) revision_matches = BattleRevision(system, process, code) == BattleSha;
        const auto party_slot = now.party_slot;
        // An already fainted member from the field is not a new loss covered
        // by this observer, even if it became active while in the battle.
        if (party_slot && !last_field[*party_slot]->hp) continue;
        const bool same = party_slot && previous.party_slot == party_slot &&
                          old.item == object.item && last_field[*party_slot]->item == object.item;
        auto& event = Append(same && *revision_matches ? Kind::Faint : Kind::Gap, battle);
        event.slot = slot;
        event.hp = old.hp;
        event.maximum = object.maximum;
        event.item = object.item;
        if (event.kind == Kind::Faint) {
            event.pk7 = now.pk7;
            passive_faints[*party_slot] = event;
        }
        AuditPassive(event, event.kind == Kind::Faint ? "faint" : "gap", old.hp, 0);
    }
    last_passive = std::move(current);
}


void SmKoJournal::Poll(Kernel::Process& process) {
    if (disabled) return;
    SampleBattleTiming();
    const auto ticks = system.CoreTiming().GetGlobalTicks();
    if (ticks < last_ticks) {
        disabled = true;
        return;
    }
    last_ticks = ticks;
    if (!coverage_lost && system.Memory().GetCurrentPageTable() == process.vm_manager.page_table) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= scene_after) {
            ReadScene(process);
            scene_after = now + std::chrono::milliseconds(24);
        }
        if (battle && passive_battle_mapped) ObservePassiveBattle(process);
    } else if (battle) {
        // A transition must never span an interval when another page table was active.
        last_passive = {};
    }
}

void SmKoJournal::Reply(Packet& packet, u64 after) const {
    if (disabled || !ready) return;

    Event event{};
    if (after == std::numeric_limits<u64>::max() - 1) {
        if (coverage_lost || !field) return;
    } else if (after != std::numeric_limits<u64>::max()) {
        if (after > newest || (!events.empty() && after < events.front().order - 1)) {
            event.kind = Kind::Gap;
        } else if (after < newest) {
            event = events[static_cast<std::size_t>(after + 1 - events.front().order)];
            if (event.kind == Kind::Gap && !event.battle) event.order = 0;
        }
    }
    auto payload = packet.GetPacketData();
    const std::array<u32_le, 2> header{2U, static_cast<u32>(event.kind)};
    const std::array<u64_le, 4> cursor{epoch, newest, event.order, event.battle};
    std::memcpy(payload.data(), header.data(), sizeof(header));
    std::memcpy(payload.data() + sizeof(header), cursor.data(), sizeof(cursor));
    constexpr std::size_t HeaderSize = sizeof(header) + sizeof(cursor);
    packet.SetPacketDataSize(HeaderSize);
    if (event.kind == Kind::Faint || event.kind == Kind::Recovery || event.kind == Kind::Invalidated) {
        const std::array<u16_le, 4> stats{event.slot, event.hp, event.maximum, event.item};
        std::memcpy(payload.data() + HeaderSize, stats.data(), sizeof(stats));
        std::memcpy(payload.data() + HeaderSize + sizeof(stats), event.pk7.data(), event.pk7.size());
        packet.SetPacketDataSize(HeaderSize + sizeof(stats) + event.pk7.size());
    }
}

} // namespace Core::RPC
