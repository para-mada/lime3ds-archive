// Copyright 2026 LimoMada3DS contributors
// Licensed under GPLv2 or any later version

#pragma once

#include <optional>
#include "core/rpc/sm_pc_save.h"
#include "core/rpc/sm_scene.h"

namespace Core::RPC {

std::optional<SmPc::SpecimenIdentity> ReadPk7Identity(SmPc::BoxSlot pokemon);
u16 SmPartyStatCipher(SmPc::BoxSlot pokemon, std::size_t word_offset);
SmPc::ReviveResult ReviveSmPartyPokemon(System& system, SmTitle title, SmPc::TransferId id,
                                       SmPc::BoxSlot pokemon,
                                       std::chrono::steady_clock::time_point deadline);

} // namespace Core::RPC
