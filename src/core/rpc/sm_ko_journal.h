// Copyright 2026 LimoMada3DS contributors
// Licensed under GPLv3 or any later version
#pragma once

#include <array>
#include <chrono>
#include <deque>
#include <optional>
#include <span>
#include "common/common_types.h"
#include "core/rpc/packet.h"

namespace Kernel { class Process; }
namespace Core { class System; }

namespace Core::RPC {

// PokeMada protocol 26, passive mode (v2). Only Poll accesses emulated memory.
// RPCServer serializes polling and cursor reads for the lifetime of this process.
class SmKoJournal {
public:
    SmKoJournal(System& system, u64 epoch);
    ~SmKoJournal();
    void Poll(Kernel::Process& process);
    void ExcludePause();
    void Reply(Packet& packet, u64 after) const;

private:
    enum class Kind : u32 { Cursor, Enter, Exit, Faint, Gap, Recovery, Invalidated };
    using Pk7 = std::array<u8, 232>;
    using SpecimenIdentity = std::array<u16, 6>;

    struct BattleSlot {
        u32 source{};
        u16 species{}, maximum{}, hp{}, item{};
    };
    struct FieldSlot {
        Pk7 pk7{};
        // These words in encrypted block A are immutable for a specimen.
        SpecimenIdentity identity{};
        u16 hp{}, maximum{}, item{};
    };
    struct PassiveSlot {
        BattleSlot object;
        Pk7 pk7{};
        std::optional<u16> party_slot;
    };
    struct Event {
        Kind kind{};
        u64 order{}, battle{};
        u16 slot{}, hp{}, maximum{}, item{};
        Pk7 pk7{};
    };

    struct BattleTiming {
        std::optional<std::chrono::steady_clock::time_point> previous;
        std::chrono::microseconds measured{}, maximum{};
        u64 intervals{}, gaps_100ms{}, gaps_250ms{}, pauses{};
    };

    Event& Append(Kind kind, u64 battle);
    bool ObserveField(Kernel::Process& process);
    void ObservePassiveBattle(Kernel::Process& process);
    BattleSlot ReadBattleSlot(Kernel::Process& process, u16 slot) const;
    PassiveSlot ReadPassiveSlot(Kernel::Process& process, u16 slot) const;
    static SpecimenIdentity Identity(const Pk7& pk7, const std::array<u16, 13>& block);
    void AuditPassive(const Event& event, const char* kind, u16 before, u16 after) const;
    void LeaveBattle();
    void ReadScene(Kernel::Process& process);
    void LoseCoverage();
    void SampleBattleTiming();
    void FinishBattleTiming(bool complete);

    System& system;
    std::deque<Event> events;
    std::array<PassiveSlot, 6> last_passive{};
    std::array<std::optional<Event>, 6> passive_faints{};
    std::array<std::optional<FieldSlot>, 6> last_field{};
    std::chrono::steady_clock::time_point scene_after{}, revision_after{};
    u64 epoch{}, newest{}, battle{};
    s64 last_ticks{};
    u32 code{}, preparing_code{};
    BattleTiming battle_timing;
    bool timing_audit{}, passive_battle_mapped{};
    bool ready{}, field{}, disabled{}, coverage_lost{}, waiting_digest_logged{};
};

} // namespace Core::RPC
