// Copyright 2018 Citra Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

#include <array>
#include <chrono>
#include <functional>
#include <span>
#include "common/common_types.h"

namespace Core::RPC {

enum class PacketType : u32 {
    Undefined = 0,
    ReadMemory = 1,
    WriteMemory = 2,
    // Address/length request, one-byte reply: 1 allowed, 0 denied. Never writes memory.
    QueryWritePermission = 3,
    // Read-only loader identity. Empty response until a supported loader publishes it.
    QueryRuntimeInfo = 4,
    QueryCpuWriteTrace = 5,
    QueryTraceManifest = 6,
    QueryCpuWriteTraceV2 = 7,
    QueryCpuWriteTraceV3 = 8,
    QueryCroRevision = 9,
    QueryObservations = 10,
    InsertSmPc = 11,
    RemoveSmPc = 12,
    CheckSmPcRemoval = 13,
    RemoveSmPcPersisted = 14,
    CheckSmPcPersistedRemoval = 15,
    InsertSmPcPersisted = 16,
    CheckSmPcPersistedInsertion = 17,
    ReserveSmPcInsert = 18,
    ReserveSmPcRemoval = 19,
    ResumeSmPcInsert = 20,
    ResumeSmPcRemoval = 21,
    QuerySmScene = 22,
    ReviveSmPartyPokemon = 23,
    // Empty request. Verified Luna sessions return an epoch and cumulative turn confirmations.
    QuerySmCoachTurn = 24,
    // Empty local request. Returns the current overworld zone and place label when known.
    QuerySmLocation = 25,
    QuerySmVerifiedKo = 26,
};

constexpr bool IsSmPcTransfer(PacketType type) {
    return type >= PacketType::ReserveSmPcInsert && type <= PacketType::ResumeSmPcRemoval;
}

struct PacketHeader {
    u32 version;
    u32 id;
    PacketType packet_type;
    u32 packet_size;
};

constexpr u32 CURRENT_VERSION = 1;
constexpr u32 MIN_PACKET_SIZE = sizeof(PacketHeader);
// Keep replies large enough for efficient memory dumps while remaining below the
// usual Ethernet UDP payload limit (1040 bytes including PacketHeader).
constexpr u32 MAX_PACKET_DATA_SIZE = 1024;
constexpr u32 MAX_PACKET_SIZE = MIN_PACKET_SIZE + MAX_PACKET_DATA_SIZE;
constexpr u32 MAX_READ_SIZE = MAX_PACKET_DATA_SIZE;
// Expanding read replies must not silently expand the remote write limit.
constexpr u32 MAX_WRITE_SIZE = 24;

class Packet {
public:
    explicit Packet(const PacketHeader& header, u8* data,
                    std::function<void(Packet&)> send_reply_callback);
    ~Packet();

    u32 GetVersion() const {
        return header.version;
    }

    u32 GetId() const {
        return header.id;
    }

    PacketType GetPacketType() const {
        return header.packet_type;
    }

    u32 GetPacketDataSize() const {
        return header.packet_size;
    }

    std::chrono::steady_clock::time_point ReceivedAt() const { return received_at; }

    const PacketHeader& GetHeader() const {
        return header;
    }

    std::span<u8, MAX_PACKET_DATA_SIZE> GetPacketData() {
        return packet_data;
    }

    void SetPacketDataSize(u32 size) {
        header.packet_size = size;
    }

    void SendReply() {
        send_reply_callback(*this);
    }

private:
    void HandleReadMemory(u32 address, u32 data_size);
    void HandleWriteMemory(u32 address, std::span<const u8> data);

    const std::chrono::steady_clock::time_point received_at = std::chrono::steady_clock::now();
    struct PacketHeader header;
    std::array<u8, MAX_PACKET_DATA_SIZE> packet_data;

    std::function<void(Packet&)> send_reply_callback;
};

} // namespace Core::RPC
