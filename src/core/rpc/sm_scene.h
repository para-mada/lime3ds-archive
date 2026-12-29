// Copyright 2026 LimoMada3DS contributors
// Licensed under GPLv2 or any later version
#pragma once

#include <array>
#include <optional>
#include <span>
#include "common/common_types.h"

namespace Core {
class System;
}

namespace Core::RPC {

enum class SmScene : u32 { Unknown, Field, Battle };
enum class SmPartyMenu : u32 { Unknown, Closed, Transition, Ready };
enum class SmTitle : u64 { Unknown, Sun = 0x0004000000164800ULL, Moon = 0x0004000000175e00ULL };

struct SmSceneSnapshot {
    SmScene scene = SmScene::Unknown;
    SmPartyMenu menu = SmPartyMenu::Unknown;
};

SmTitle IdentifySmTitle(std::span<const u8, 56> identity);
SmSceneSnapshot InspectSmScene(System& system, SmTitle title, bool inspect_party_menu);

struct SmLocation {
    u16 zone;
    u16 place_label;
};

std::optional<SmLocation> InspectSmLocation(System& system, SmTitle title);

// Verified local battle selection fields, also exposed by lime-qa frame plans.
struct SmCoachTurnSample {
    static constexpr std::size_t MaxActionWords = 10;

    VAddr adapter{};
    VAddr selector{};
    VAddr owner{};
    VAddr frame{};
    u32 callback_offset{};
    u32 callback_state{};
    u32 payload_type{};
    u8 actor_index{};
    u8 actor_floor{};
    u8 actor_count{};
    u8 player_id{};
    u8 battle_mode{};
    u8 payload_count{};
    bool action_payload{};
    std::optional<std::array<u8, MaxActionWords>> action_kinds;
    std::optional<u8> frame_phase;
    std::optional<u8> core_phase;
    std::optional<u8> menu_result;
};

std::optional<SmCoachTurnSample> InspectSmCoachTurn(System& system, VAddr previous_adapter,
                                                    bool find_adapter = true);

class SmCoachTurnTracker {
public:
    bool Observe(const std::optional<SmCoachTurnSample>& sample);

private:
    VAddr selector{};
    bool selecting{};
};

} // namespace Core::RPC
