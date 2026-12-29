// Copyright 2026 LimoMada3DS contributors
// Licensed under GPLv2 or any later version
#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <thread>
#include "common/logging/backend.h"
#include "core/hle/service/nwm/nwm_uds.h"
#include "core/hle/service/nwm/uds_beacon.h"
#include "core/hle/service/nwm/uds_connection.h"
#include "network/network.h"

using namespace Network;
using namespace std::chrono_literals;
namespace uds = Service::NWM;
using Type = WifiPacket::PacketType;

namespace {
struct PairTest {
    Room room;
    std::array<RoomMember, 4> clients;
    std::array<MacAddress, 4> macs{};
    // Lime's NWM supplies the session on each outgoing frame.
    std::array<WifiPacketSessionId, 4> sessions{};
    std::mutex mutex;
    std::condition_variable changed;
    std::array<std::vector<WifiPacket>, 4> received;
    std::array<unsigned, 4> fences{};

    ~PairTest() {
        for (auto& client : clients) {
            if (client.IsConnected())
                client.Leave();
        }
        if (room.GetState() == Room::State::Open)
            room.Destroy();
    }
    void Start() {
        constexpr u16 port = 46294;
        if (!room.Create("Pairs QA", "", "127.0.0.1", port, "", 4, "", "", 0,
                         std::make_unique<VerifyUser::NullBackend>()))
            throw std::runtime_error("private room failed to open");
        for (size_t i = 0; i < clients.size(); ++i) {
            auto& client = clients[i];
            client.BindOnWifiPacketReceived([this, i](const WifiPacket& frame) {
                std::lock_guard lock(mutex);
                received[i].push_back(frame);
                changed.notify_all();
            });
            client.BindOnChatMessageRecieved([this, i](const ChatEntry& entry) {
                if (entry.message != "fence")
                    return;
                std::lock_guard lock(mutex);
                ++fences[i];
                changed.notify_all();
            });
            const auto name = "Tester" + std::to_string(i);
            client.Join(name, name, "127.0.0.1", port);
            const auto until = std::chrono::steady_clock::now() + 5s;
            while (client.GetState() == RoomMember::State::Joining &&
                   std::chrono::steady_clock::now() < until)
                std::this_thread::sleep_for(5ms);
            if (client.GetState() != RoomMember::State::Joined)
                throw std::runtime_error("join failed");
            macs[i] = client.GetMacAddress();
        }
    }
    void Send(size_t i, Type type, MacAddress dest, std::vector<u8> data, u8 channel = 11) {
        clients[i].SendWifiPacket({type, std::move(data), macs[i], dest, channel, sessions[i]});
    }
    void Beacon(size_t host, u32 generation) {
        uds::NetworkInfo info{};
        info.host_mac_address = macs[host];
        info.channel = 11;
        info.oui_value = uds::NintendoOUI;
        info.oui_type = static_cast<u8>(uds::NintendoTagId::NetworkInfo);
        info.wlan_comm_id = 0x11223344;
        info.id = 7;
        info.network_id = generation;
        info.max_nodes = 2;
        info.application_data_size = 12;
        sessions[host] = {macs[host], 0x11223344, 7, generation};
        Send(host, Type::Beacon, BroadcastMac, uds::GenerateBeaconFrame(info, uds::NodeList(2)));
    }
    void Join(size_t guest, size_t host) {
        sessions[guest] = sessions[host];
        Send(guest, Type::Authentication, macs[host],
             uds::GenerateAuthenticationFrame(uds::AuthenticationSeq::SEQ1));
    }
    // Chat and WiFi travel on the same reliable ordered ENet channel. Once every recipient
    // has seen every other sender's fence there can be no earlier undelivered data.
    void Check(std::array<size_t, 4> expected, const char* phase, bool check_partner = true) {
        for (auto& client : clients)
            client.SendChatMessage("fence");
        std::unique_lock lock(mutex);
        if (!changed.wait_for(lock, 8s, [&] {
                return std::ranges::all_of(fences, [](auto n) { return n == 3; });
            }))
            throw std::runtime_error(std::string(phase) + ": delivery barrier timed out");
        for (size_t i = 0; i < clients.size(); ++i) {
            if (received[i].size() != expected[i])
                throw std::runtime_error(std::string(phase) + ": client " + std::to_string(i) +
                                         " received " + std::to_string(received[i].size()));
            for (const auto& frame : received[i]) {
                if (check_partner && frame.transmitter_address != macs[i ^ 1])
                    throw std::runtime_error("crossed pairs");
            }
            received[i].clear();
        }
        fences.fill(0);
        std::cout << phase << " OK\n";
    }
    void Exercise() {
        Start();
        Beacon(0, 14);
        Beacon(2, 14); // Same channel, game, ID and generation, different hosts.
        Check({1, 2, 1, 2}, "global discovery", false);
        Join(1, 0);
        Join(3, 2);
        Check({1, 0, 1, 0}, "both pairs authenticate");
        for (u8 i = 0; i < 4; ++i) {
            for (u8 n = 0; n < 32; ++n) {
                Send(i, Type::Data, BroadcastMac, {i, n});
                Send(i, Type::Data, macs[i ^ 1], {i, n});
            }
            Send(i, Type::Data, macs[i ^ 2], {i});
            Send(i, Type::Data, BroadcastMac, {i}, 6);
        }
        Check({64, 64, 64, 64}, "256 data frames and zero foreign deliveries");
        Beacon(0, 15);
        Check({0, 1, 1, 1}, "new host generation", false);
        Send(1, Type::Data, BroadcastMac, {1});
        Send(0, Type::Data, BroadcastMac, {0});
        Send(2, Type::Data, BroadcastMac, {2});
        Check({0, 0, 0, 1}, "stale generation isolated");
        Join(1, 0);
        Check({1, 0, 0, 0}, "rejoin");
        Send(1, Type::Deauthentication, macs[0], {});
        Check({1, 0, 0, 0}, "manual disconnect");
        Send(0, Type::Data, BroadcastMac, {0});
        Send(1, Type::Data, BroadcastMac, {1});
        Send(3, Type::Data, BroadcastMac, {3});
        Check({0, 0, 1, 0}, "remaining pair stays connected");
    }
};
} // namespace

int main() {
    Common::Log::DisableLoggingInTests();
    if (!Network::Init())
        return 1;
    int result = 0;
    try {
        PairTest test;
        test.Exercise();
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        result = 1;
    }
    Network::Shutdown();
    return result;
}
