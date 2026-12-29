// Copyright 2026 Lime3DS Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <catch2/catch_test_macros.hpp>
#include "network/packet.h"
#include "network/room.h"

TEST_CASE("WifiPacketSessionId isolates UDS networks", "[network]") {
    Network::WifiPacketSessionId first{{0x00, 0x1F, 0x32, 0x01, 0x02, 0x03}, 0x12345678,
                                       0x01, 0xABCDEF01};
    Network::WifiPacketSessionId same = first;
    Network::WifiPacketSessionId other_host = first;
    Network::WifiPacketSessionId other_generation = first;

    other_host.host_mac_address[5]++;
    other_generation.network_id++;

    REQUIRE(first == same);
    REQUIRE(first != other_host);
    REQUIRE(first != other_generation);
    REQUIRE_FALSE(first.IsEmpty());
    REQUIRE(Network::WifiPacketSessionId{}.IsEmpty());

    SECTION("wire serialization preserves every identity component") {
        Network::Packet packet;
        Network::WifiPacketSessionId decoded;
        packet << first;
        packet >> decoded;

        REQUIRE(packet);
        REQUIRE(packet.EndOfPacket());
        REQUIRE(decoded == first);
    }

    SECTION("discovery beacons remain visible across sessions") {
        REQUIRE(Network::ShouldRouteWifiPacket(true, first, other_generation));
        REQUIRE(Network::ShouldRouteWifiPacket(true, first, Network::WifiPacketSessionId{}));
    }

    SECTION("control and data frames stay inside their session") {
        REQUIRE(Network::ShouldRouteWifiPacket(false, first, same));
        REQUIRE_FALSE(Network::ShouldRouteWifiPacket(false, first, other_host));
        REQUIRE_FALSE(Network::ShouldRouteWifiPacket(false, first, other_generation));
        REQUIRE_FALSE(
            Network::ShouldRouteWifiPacket(false, first, Network::WifiPacketSessionId{}));
    }
}
