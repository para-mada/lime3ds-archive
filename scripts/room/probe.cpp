#include <enet/enet.h>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

static void append32(std::vector<std::uint8_t>& out, std::uint32_t value) {
    for (int shift = 24; shift >= 0; shift -= 8) out.push_back((value >> shift) & 255);
}
static void appendString(std::vector<std::uint8_t>& out, const std::string& value) {
    append32(out, static_cast<std::uint32_t>(value.size()));
    out.insert(out.end(), value.begin(), value.end());
}
int main(int argc, char** argv) {
    if (enet_initialize() != 0) return 1;
    auto* client = enet_host_create(nullptr, 1, 1, 0, 0);
    if (!client) return 2;
    ENetAddress address{};
    const char* hostname = argc > 1 ? argv[1] : "masters.paramada.net";
    if (enet_address_set_host(&address, hostname) != 0) return 3;
    address.port = 24872;
    auto* peer = enet_host_connect(client, &address, 1, 0);
    if (!peer) return 4;
    const auto started = enet_time_get();
    bool joined = false;
    while (enet_time_get() - started < 20000) {
        ENetEvent event{};
        if (enet_host_service(client, &event, 1000) <= 0) continue;
        if (event.type == ENET_EVENT_TYPE_CONNECT) {
            std::puts("UDP_ENET_CONNECTED");
            std::vector<std::uint8_t> packet{1}; // IdJoinRequest
            appendString(packet, "MastersProbe");
            appendString(packet, "masters-connectivity-probe-" + std::to_string(started));
            packet.insert(packet.end(), 6, 0xff); // request an assigned MAC
            append32(packet, 5); // LimoMada network protocol
            appendString(packet, ""); // no room password
            appendString(packet, ""); // direct connection, no lobby token
            enet_peer_send(peer, 0, enet_packet_create(packet.data(), packet.size(), ENET_PACKET_FLAG_RELIABLE));
            enet_host_flush(client);
        } else if (event.type == ENET_EVENT_TYPE_RECEIVE) {
            const auto id = event.packet->dataLength ? event.packet->data[0] : 0;
            std::printf("ROOM_MESSAGE=%u\n", id);
            enet_packet_destroy(event.packet);
            if (id == 2 || id == 24) { joined = true; break; }
        } else if (event.type == ENET_EVENT_TYPE_DISCONNECT) {
            break;
        }
    }
    enet_peer_disconnect(peer, 0);
    ENetEvent event{};
    while (enet_host_service(client, &event, 300) > 0) {
        if (event.type == ENET_EVENT_TYPE_RECEIVE) enet_packet_destroy(event.packet);
        if (event.type == ENET_EVENT_TYPE_DISCONNECT) break;
    }
    enet_host_destroy(client);
    enet_deinitialize();
    std::puts(joined ? "ROOM_JOIN_OK" : "ROOM_JOIN_FAILED");
    return joined ? 0 : 5;
}
