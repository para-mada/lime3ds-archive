// Copyright 2026 Lime3DS Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

#include <cstddef>
#include <deque>
#include <span>
#include <vector>
#include "common/common_types.h"

namespace Service::NWM {

// Access is protected by NWM_UDS::connection_status_mutex. Charge the complete stored frame
// against the game's receive buffer; reject new frames on overflow without reordering old ones.
class UDSReceiveBuffer {
public:
    explicit UDSReceiveBuffer(std::size_t capacity = 0) : capacity{capacity} {}

    bool Push(std::span<const u8> packet) {
        if (packet.empty() || packet.size() > capacity - queued_bytes) {
            return false;
        }
        packets.emplace_back(packet.begin(), packet.end());
        queued_bytes += packet.size();
        return true;
    }

    bool Empty() const {
        return packets.empty();
    }

    const std::vector<u8>& Front() const {
        return packets.front();
    }

    void Pop() {
        queued_bytes -= packets.front().size();
        packets.pop_front();
    }

    std::size_t SizeBytes() const {
        return queued_bytes;
    }

private:
    std::size_t capacity;
    std::size_t queued_bytes = 0;
    std::deque<std::vector<u8>> packets;
};

} // namespace Service::NWM
