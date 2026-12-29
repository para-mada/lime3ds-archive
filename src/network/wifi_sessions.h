// Copyright 2026 LimoMada3DS contributors
// Licensed under GPLv2 or later
#pragma once

#include <algorithm>
#include <map>
#include <optional>
#include <span>
#include "network/room_member.h"

namespace Network {

// UDS puts its network descriptor in an 802.11 vendor information element.
// A client selects one advertised host when it transmits open-system authentication SEQ1.
class WifiSessions {
public:
    static bool IsJoin(const WifiPacket& frame) {
        static constexpr std::array<u8, 6> request{0, 0, 1, 0, 0, 0};
        return frame.type == WifiPacket::PacketType::Authentication &&
               std::ranges::equal(frame.data, request);
    }

    static std::optional<WifiPacketSessionId> Beacon(const WifiPacket& frame) {
        std::span<const u8> body{frame.data};
        if (body.size() < 12)
            return {};
        body = body.subspan(12);
        while (body.size() >= 2) {
            const u8 tag = body[0], length = body[1];
            body = body.subspan(2);
            if (length > body.size())
                return {};
            const auto data = body.first(length);
            if (tag == 221 && length >= 52 && data[0] == 0 && data[1] == 0x1f && data[2] == 0x32 &&
                data[3] == 21 && length == 52 + data[51]) {
                auto word = [&](size_t at) {
                    return u32{data[at]} << 24 | u32{data[at + 1]} << 16 | u32{data[at + 2]} << 8 |
                           data[at + 3];
                };
                return WifiPacketSessionId{frame.transmitter_address, word(4), data[8], word(12)};
            }
            body = body.subspan(length);
        }
        return {};
    }
};
} // namespace Network
