// Copyright 2018 Citra Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

#include <atomic>
#include <array>
#include <condition_variable>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <span>
#include "common/polyfill_thread.h"
#include "common/threadsafe_queue.h"
#include "core/rpc/sm_scene.h"

namespace Kernel { class Process; }

namespace Core {
class System;
}

namespace Core::RPC {

class Packet;
class SmKoJournal;
struct PacketHeader;
enum class PacketType : u32;

class RPCServer {
    enum class CoachSubscription { Inactive, NeedsBaseline, Active };

public:
    explicit RPCServer(Core::System& system);
    ~RPCServer();

    void QueueRequest(std::unique_ptr<RPC::Packet> request);
    void ProcessSmPcRequest();
    SmSceneSnapshot ObserveSmScene(bool inspect_party_menu);
    bool SmCoachTurnRequested() const {
        return coach_subscription.load(std::memory_order_relaxed) != CoachSubscription::Inactive;
    }
    void ObserveSmCoachTurn(u32 frame);
    void Stop();
    void PublishRuntimeInfo(u64 program_id, u32 text_address, std::span<const u8> text);

private:
    void HandleReadMemory(Packet& packet, u32 address, u32 data_size);
    void HandleSmPcInsert(Packet& packet);
    void HandleSmCoachTurn(Packet& packet);
    void PollSmKo();
    void HandleSmKo(Packet& packet);
    void HandleRuntimeInfo(Packet& packet);
    void HandleCpuWriteTrace(Packet& packet, u64 after);
    void HandleTraceManifest(Packet& packet);
    void HandleCpuWriteTraceV2(Packet& packet, u64 after);
    void HandleCpuWriteTraceV3(Packet& packet, u64 after);
    void HandleObservations(Packet& packet, u64 after);
    void HandleCroRevision(Packet& packet, u64 epoch, u64 revision_id);
    void HandleWriteMemory(Packet& packet, u32 address, std::span<const u8> data);
    bool ValidatePacket(const PacketHeader& packet_header);
    void HandleSingleRequest(std::unique_ptr<Packet> request);
    void HandleRequestsLoop(std::stop_token stop_token);

private:
    static constexpr std::size_t REQUEST_QUEUE_CAPACITY = 256;

    struct SmPcRequest {
        u32 slot{};
        PacketType type{};
        std::array<u8, 32> expected_sha{};
        std::array<u8, 232> pk7{};
        std::array<u8, 16> transfer_id{};
        std::array<u8, 56> identity{};
        bool identity_available{};
        std::chrono::steady_clock::time_point deadline;
        bool complete{};
        u32 result{5};
        u32 recovered_slot{};
        SmSceneSnapshot scene{};
        std::optional<SmLocation> location;
    };
    std::mutex sm_pc_mutex;
    std::condition_variable sm_pc_cv;
    std::unique_ptr<SmPcRequest> sm_pc_request;

    const u64 coach_epoch;
    std::atomic<CoachSubscription> coach_subscription{CoachSubscription::Inactive};
    std::mutex coach_mutex;
    std::condition_variable coach_cv;
    u64 coach_sequence{};
    std::chrono::steady_clock::time_point coach_lease{};
    bool coach_stopping{};
    // Only accessed on the emulation thread.
    std::optional<u32> coach_last_frame;
    std::optional<u32> coach_last_discovery;
    VAddr coach_adapter{};
    SmCoachTurnTracker coach_turn_tracker;

    std::mutex ko_mutex;
    std::unique_ptr<SmKoJournal> ko_journal;
    std::weak_ptr<Kernel::Process> ko_owner;
    std::atomic<bool> observe_ko{false};

    Core::System& system;
    std::mutex runtime_info_mutex;
    std::array<u8, 56> runtime_info{};
    bool runtime_info_available = false;
    u64 runtime_program_id = 0;
    u64 trace_epoch = 0;
    Common::SPSCQueue<std::unique_ptr<Packet>, true> request_queue;
    std::atomic<std::uint64_t> dropped_request_count{0};
    std::jthread request_handler_thread;
};

} // namespace Core::RPC
