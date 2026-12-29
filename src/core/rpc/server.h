// Copyright 2018 Citra Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

#include <memory>
#include "core/rpc/rpc_server.h"

namespace Core {
class System;
}

namespace Core::RPC {

class UDPServer;
class Packet;

class Server {
public:
    explicit Server(Core::System& system_);
    ~Server();

    void NewRequestCallback(std::unique_ptr<Packet> new_request);
    void ProcessSmPcRequest() { rpc_server.ProcessSmPcRequest(); }
    bool SmCoachTurnRequested() const { return rpc_server.SmCoachTurnRequested(); }
    void ObserveSmCoachTurn(u32 frame) { rpc_server.ObserveSmCoachTurn(frame); }
    SmSceneSnapshot ObserveSmScene(bool inspect_party_menu) {
        return rpc_server.ObserveSmScene(inspect_party_menu);
    }
    void PublishRuntimeInfo(u64 program_id, u32 text_address, std::span<const u8> text) {
        rpc_server.PublishRuntimeInfo(program_id, text_address, text);
    }

private:
    RPCServer rpc_server;
    std::unique_ptr<UDPServer> udp_server;
};

} // namespace Core::RPC
