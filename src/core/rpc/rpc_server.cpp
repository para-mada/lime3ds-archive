// Copyright 2019 Citra Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <cstring>
#include <limits>
#include <random>
#include <variant>
#include <cryptopp/sha.h>
#include "common/logging/log.h"
#include "common/swap.h"
#include "core/core.h"
#include "core/arm/cpu_write_trace.h"
#include "core/hle/service/fs/archive.h"
#include "core/memory.h"
#include "core/rpc/memory_write_policy.h"
#include "core/rpc/packet.h"
#include "core/rpc/rpc_server.h"
#include "core/rpc/sm_pc_save.h"
#include "core/rpc/sm_party_revive.h"
#include "core/rpc/sm_pc_slot.h"
#include "core/rpc/sm_ko_journal.h"

namespace Core::RPC {

namespace {
// Allow a slow guest frame to finish while staying inside PokeMada's 3-second UDP timeout.
constexpr auto SM_PC_REQUEST_TIMEOUT = std::chrono::seconds{2};
constexpr auto SM_COACH_SUBSCRIPTION_LEASE = std::chrono::seconds{135};

u64 NextCoachEpoch() {
    // Start at an independently seeded value on each emulator launch and advance on reset.
    static std::atomic<u64> next{[] {
        u64 seed = static_cast<u64>(std::chrono::system_clock::now().time_since_epoch().count());
        try {
            std::random_device random;
            seed ^= (u64{random()} << 32) | random();
        } catch (...) {
            // The wall clock still distinguishes process launches without a random device.
        }
        return seed & u64{0x7fffffffffffffff};
    }()};
    return next.fetch_add(1, std::memory_order_relaxed) + 1;
}
}

RPCServer::RPCServer(Core::System& system_) : coach_epoch{NextCoachEpoch()}, system{system_} {
    trace_epoch = CpuWriteTrace::Instance().NewEpoch();
    LOG_INFO(RPC_Server, "Starting RPC server.");
    request_handler_thread =
        std::jthread([this](std::stop_token stop_token) { HandleRequestsLoop(stop_token); });
}

RPCServer::~RPCServer() = default;

void RPCServer::PublishRuntimeInfo(u64 program_id, u32 text_address, std::span<const u8> text) {
    if (text.empty() || text.size() > std::numeric_limits<u32>::max()) {
        return;
    }
    std::array<u8, 56> encoded{};
    const u32 format = 1;
    const u32 flags = 1; // Loader-patched main text, not a validated battle observer.
    const u32 text_size = static_cast<u32>(text.size());
    std::memcpy(encoded.data(), &format, 4);
    std::memcpy(encoded.data() + 4, &flags, 4);
    std::memcpy(encoded.data() + 8, &program_id, 8);
    std::memcpy(encoded.data() + 16, &text_address, 4);
    std::memcpy(encoded.data() + 20, &text_size, 4);
    CryptoPP::SHA256 hash;
    hash.CalculateDigest(encoded.data() + 24, text.data(), text.size());
    std::scoped_lock lock{runtime_info_mutex};
    if (CpuWriteTrace::Instance().Read(0, 0).epoch != trace_epoch) return;
    CroSha256 text_sha{};
    std::memcpy(text_sha.data(), encoded.data() + 24, text_sha.size());
    CpuWriteTrace::Instance().BindRuntimeIdentity(trace_epoch, program_id, text_sha);
    runtime_info = encoded;
    runtime_program_id = program_id;
    runtime_info_available = true;
    std::scoped_lock journal_lock{ko_mutex};
    ko_journal.reset();
    ko_owner.reset();
    observe_ko = IdentifySmTitle(encoded) == SmTitle::Moon;
}

void RPCServer::HandleRuntimeInfo(Packet& packet) {
    // The RPC thread reads only an immutable loader snapshot, never a kernel process list.
    std::scoped_lock lock{runtime_info_mutex};
    if (runtime_info_available) {
        std::memcpy(packet.GetPacketData().data(), runtime_info.data(), runtime_info.size());
        packet.SetPacketDataSize(static_cast<u32>(runtime_info.size()));
    } else {
        packet.SetPacketDataSize(0);
    }
    packet.SendReply();
}

void RPCServer::HandleCpuWriteTrace(Packet& packet, u64 after) {
    const auto page = CpuWriteTrace::Instance().Read(after, 30);
    auto data = packet.GetPacketData();
    std::size_t offset = 0;
    const auto put = [&](auto value) {
        std::memcpy(data.data() + offset, &value, sizeof(value));
        offset += sizeof(value);
    };
    put(u32{1});
    put(u32{page.enabled ? 3U : 1U}); // Diagnostic-only, optional CPU trace enabled.
    put(page.epoch);
    put(page.oldest);
    put(page.newest);
    put(static_cast<u32>(page.events.size()));
    put(u32{0});
    for (const auto& event : page.events) {
        put(event.sequence);
        put(event.core);
        put(event.write_address);
        put(event.field_address);
        put(event.width);
        put(event.before);
        put(event.after);
        put(u16{0});
        put(u32{0});
    }
    packet.SetPacketDataSize(static_cast<u32>(offset));
    packet.SendReply();
}

namespace {
u32 TraceFlags(bool enabled) {
    u32 flags = enabled ? 3U : 1U;
#ifdef MADALIME_TRACE_LOCATION_CALLBACKS
    flags |= 4U; // Compiled A32/x64 ordinary-store location callback capability.
#endif
    return flags;
}
}

void RPCServer::HandleTraceManifest(Packet& packet) {
    // Same lock order as publication; the epoch binds this loader snapshot to the journal.
    std::scoped_lock lock{runtime_info_mutex};
    const auto page = CpuWriteTrace::Instance().Read(0, 0);
    if (!runtime_info_available || page.epoch != trace_epoch) {
        packet.SetPacketDataSize(0);
        packet.SendReply();
        return;
    }
    auto data = packet.GetPacketData();
    std::size_t offset = 0;
    const auto put = [&](auto value) {
        std::memcpy(data.data() + offset, &value, sizeof(value));
        offset += sizeof(value);
    };
    put(u32{1});
    put(TraceFlags(page.enabled));
    put(page.epoch);
    put(page.epoch_base);
    std::memcpy(data.data() + offset, runtime_info.data(), runtime_info.size());
    offset += runtime_info.size();
    const auto fields = CpuWriteTrace::Instance().Fields();
    put(static_cast<u32>(fields.size()));
    for (const auto field : fields) put(field);
    packet.SetPacketDataSize(static_cast<u32>(offset));
    packet.SendReply();
}

void RPCServer::HandleCpuWriteTraceV2(Packet& packet, u64 after) {
    std::scoped_lock lock{runtime_info_mutex};
    const auto page = CpuWriteTrace::Instance().Read(after, 24);
    if (!runtime_info_available || page.epoch != trace_epoch) {
        packet.SetPacketDataSize(0);
        packet.SendReply();
        return;
    }
    auto data = packet.GetPacketData();
    std::size_t offset = 0;
    const auto put = [&](auto value) {
        std::memcpy(data.data() + offset, &value, sizeof(value));
        offset += sizeof(value);
    };
    put(u32{2});
    put(TraceFlags(page.enabled));
    put(page.epoch);
    put(page.epoch_base);
    put(page.oldest);
    put(page.newest);
    put(static_cast<u32>(page.events.size()));
    put(u32{0});
    for (const auto& event : page.events) {
        auto context = event.context;
        if (!(context.flags & 4) || context.program_id != runtime_program_id) {
            context.flags &= ~u16{4};
            context.process = 0;
            context.thread = 0;
        }
        put(event.sequence);
        put(event.core);
        put(event.write_address);
        put(event.field_address);
        put(event.width);
        put(event.before);
        put(event.after);
        put(context.flags);
        put(context.pc);
        put(context.process);
        put(context.thread);
    }
    packet.SetPacketDataSize(static_cast<u32>(offset));
    packet.SendReply();
}

void RPCServer::HandleCpuWriteTraceV3(Packet& packet, u64 after) {
    std::scoped_lock lock{runtime_info_mutex};
    const auto page = CpuWriteTrace::Instance().Read(after, 17);
    if (!runtime_info_available || page.epoch != trace_epoch) {
        packet.SetPacketDataSize(0);
        packet.SendReply();
        return;
    }
    auto data = packet.GetPacketData();
    std::size_t offset = 0;
    const auto put = [&](auto value) {
        std::memcpy(data.data() + offset, &value, sizeof(value));
        offset += sizeof(value);
    };
    put(u32{3});
    put(TraceFlags(page.enabled) | u32{8}); // CRO revision lookup available; no death capability.
    put(page.epoch);
    put(page.epoch_base);
    put(page.oldest);
    put(page.newest);
    put(static_cast<u32>(page.events.size()));
    put(u32{0});
    for (const auto& event : page.events) {
        auto context = event.context;
        if (!(context.flags & 4) || context.program_id != runtime_program_id) {
            context.flags &= ~u16{4};
            context.process = 0;
            context.thread = 0;
        }
        put(event.sequence);
        put(event.core);
        put(event.write_address);
        put(event.field_address);
        put(event.width);
        put(event.before);
        put(event.after);
        put(context.flags);
        put(context.pc);
        put(context.process);
        put(context.thread);
        const auto& cro = event.cro_revision;
        const bool attributed = (context.flags & (1 | 4 | 8)) == (1 | 4 | 8) && cro &&
            cro->epoch == page.epoch && cro->revision_id != 0 &&
            cro->program_id == runtime_program_id && cro->process == context.process &&
            event.cro_code_offset < cro->code_size &&
            static_cast<u64>(cro->code_address) + event.cro_code_offset == context.pc;
        put(attributed ? cro->revision_id : u64{0});
        put(attributed ? event.cro_code_offset : u32{0});
        put(attributed ? u32{1} : u32{0});
    }
    packet.SetPacketDataSize(static_cast<u32>(offset));
    packet.SendReply();
}

void RPCServer::HandleObservations(Packet& packet, u64 after) {
    std::scoped_lock lock{runtime_info_mutex};
    const auto page = CpuWriteTrace::Instance().ReadObservations(after, 12);
    if (!runtime_info_available || page.epoch != trace_epoch) {
        packet.SetPacketDataSize(0);
        packet.SendReply();
        return;
    }
    auto data = packet.GetPacketData();
    std::size_t offset = 0;
    const auto put = [&](auto value) {
        std::memcpy(data.data() + offset, &value, sizeof(value));
        offset += sizeof(value);
    };
    put(u32{1});
    put(TraceFlags(page.enabled) | (page.sm_receipts_enabled ? u32{8} : u32{0}));
    put(page.epoch);
    put(page.epoch_base);
    put(page.oldest);
    put(page.newest);
    put(u32{0}); // Backpatched after variable-size records are packed.
    put(u32{0});
    u32 count = 0;
    for (const auto& observation : page.observations) {
        if (const auto* event = std::get_if<CpuWriteTrace::Event>(&observation.data)) {
            auto context = event->context;
            if (!(context.flags & 4) || context.program_id != runtime_program_id) {
                context.flags &= ~u16{4};
                context.process = 0;
                context.thread = 0;
            }
            const auto& cro = event->cro_revision;
            const bool attributed = (context.flags & (1 | 4 | 8)) == (1 | 4 | 8) && cro &&
                cro->epoch == page.epoch && cro->revision_id &&
                cro->program_id == runtime_program_id && cro->process == context.process &&
                event->cro_code_offset < cro->code_size &&
                static_cast<u64>(cro->code_address) + event->cro_code_offset == context.pc;
            const auto receipt = attributed && page.sm_receipts_enabled ? event->sm_receipt : nullptr;
            const u32 record_size = receipt ? 352 : 80;
            if (offset + record_size > data.size()) break;
            put(observation.order); put(u32{1}); put(record_size);
            put(event->sequence); put(event->core); put(event->write_address); put(event->field_address);
            put(event->width); put(event->before); put(event->after); put(context.flags);
            put(context.pc); put(context.process); put(context.thread);
            put(attributed ? cro->revision_id : u64{0});
            put(attributed ? event->cro_code_offset : u32{0}); put(attributed ? u32{1} : u32{0});
            put(receipt ? u32{272} : u32{0}); put(u32{0});
            if (receipt) {
                put(receipt->flags); put(receipt->object_address); put(receipt->source_address); put(receipt->pk7_address);
                put(receipt->stored_value); put(receipt->object_species); put(receipt->object_max_hp);
                put(receipt->held_item); put(receipt->checksum); put(receipt->slot);
                put(static_cast<u8>(receipt->store_kind)); put(receipt->ec); put(receipt->pid);
                put(receipt->tid); put(receipt->sid);
                std::memcpy(data.data() + offset, receipt->raw_pk7.data(), receipt->raw_pk7.size());
                offset += receipt->raw_pk7.size();
            }
        } else {
            const auto& boundary = std::get<CroBoundary>(observation.data);
            if (offset + 80 > data.size()) break;
            put(observation.order); put(u32{2}); put(u32{80});
            put(boundary.operation_id); put(boundary.program_id); put(boundary.process); put(boundary.module_address);
            put(static_cast<u32>(boundary.operation)); put(static_cast<u32>(boundary.phase));
            put(static_cast<u32>(boundary.result)); put(static_cast<u32>(boundary.catalog));
            put(static_cast<u32>(boundary.change)); put(u32{0});
            put(boundary.before ? boundary.before->revision_id : u64{0});
            put(boundary.after ? boundary.after->revision_id : u64{0});
        }
        ++count;
    }
    std::memcpy(data.data() + 40, &count, sizeof(count));
    packet.SetPacketDataSize(static_cast<u32>(offset));
    packet.SendReply();
}

void RPCServer::HandleCroRevision(Packet& packet, u64 requested_epoch, u64 revision_id) {
    std::scoped_lock lock{runtime_info_mutex};
    auto revision = runtime_info_available && requested_epoch == trace_epoch
        ? CpuWriteTrace::Instance().ReadCroRevision(requested_epoch, revision_id) : nullptr;
    if (!revision || revision->epoch != trace_epoch || revision->program_id != runtime_program_id) {
        packet.SetPacketDataSize(0);
        packet.SendReply();
        return;
    }
    auto data = packet.GetPacketData();
    std::size_t offset = 0;
    const auto put = [&](auto value) {
        std::memcpy(data.data() + offset, &value, sizeof(value));
        offset += sizeof(value);
    };
    put(u32{1});
    put(u32{1}); // Immutable diagnostic snapshot, not authenticated code or a death event.
    put(revision->epoch);
    put(revision->revision_id);
    put(revision->instance_id);
    put(revision->program_id);
    put(revision->process);
    put(revision->source_address);
    put(revision->module_address);
    put(revision->file_size);
    put(revision->code_address);
    put(revision->code_size);
    std::memcpy(data.data() + offset, revision->file_sha256.data(), 32);
    offset += 32;
    std::memcpy(data.data() + offset, revision->code_sha256.data(), 32);
    offset += 32;
    packet.SetPacketDataSize(static_cast<u32>(offset));
    packet.SendReply();
}

void RPCServer::HandleReadMemory(Packet& packet, u32 address, u32 data_size) {
    if (data_size > MAX_READ_SIZE) {
        return;
    }

    // Note: Memory read occurs asynchronously from the state of the emulator
    system.Memory().ReadBlock(address, packet.GetPacketData().data(), data_size);
    packet.SetPacketDataSize(data_size);
    packet.SendReply();
}

void RPCServer::HandleWriteMemory(Packet& packet, u32 address, std::span<const u8> data) {
    const bool allowed = CanWriteMemory(address, static_cast<u32>(data.size()));
    if (allowed) {
        // Note: Memory write occurs asynchronously from the state of the emulator
        system.Memory().WriteBlock(address, data.data(), data.size());
        // If the memory happens to be executable code, make sure the changes become visible

        // Is current core correct here?
        system.InvalidateCacheRange(address, data.size());
    }
    // Older RPC servers returned an empty acknowledgement even when a write was refused.
    packet.GetPacketData()[0] = allowed ? 1 : 0;
    packet.SetPacketDataSize(1);
    packet.SendReply();
}

void RPCServer::Stop() {
    request_handler_thread.request_stop();
    {
        std::scoped_lock lock{coach_mutex};
        coach_stopping = true;
    }
    coach_cv.notify_all();
    if (request_handler_thread.joinable()) request_handler_thread.join();
}

void RPCServer::HandleSmCoachTurn(Packet& packet) {
    bool supported;
    {
        std::scoped_lock lock{runtime_info_mutex};
        supported = runtime_info_available && IdentifySmTitle(runtime_info) == SmTitle::Moon;
    }
    packet.SetPacketDataSize(0);
    if (supported) {
        std::unique_lock lock{coach_mutex};
        if (!coach_stopping) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= coach_lease) {
                coach_subscription.store(CoachSubscription::NeedsBaseline,
                                         std::memory_order_relaxed);
            }
            coach_lease = now + SM_COACH_SUBSCRIPTION_LEASE;
            if (coach_cv.wait_until(lock, packet.ReceivedAt() + SM_PC_REQUEST_TIMEOUT,
                                    [this] {
                                        return coach_stopping ||
                                               coach_subscription.load(std::memory_order_relaxed) ==
                                                   CoachSubscription::Active;
                                    }) &&
                !coach_stopping) {
                const std::array<u64_le, 2> reply{coach_epoch, coach_sequence};
                std::memcpy(packet.GetPacketData().data(), reply.data(), sizeof(reply));
                packet.SetPacketDataSize(sizeof(reply));
            } else {
                coach_subscription.store(CoachSubscription::Inactive, std::memory_order_relaxed);
                coach_lease = {};
            }
        }
    }
    packet.SendReply();
}

void RPCServer::ObserveSmCoachTurn(u32 frame) {
    const auto subscription = coach_subscription.load(std::memory_order_relaxed);
    if (subscription == CoachSubscription::Inactive ||
        (subscription == CoachSubscription::Active && coach_last_frame == frame)) return;
    if (subscription == CoachSubscription::NeedsBaseline) {
        coach_turn_tracker = {};
        coach_last_discovery.reset();
    }
    coach_last_frame = frame;

    // A cached adapter is revalidated every frame. Only rediscover it periodically
    // during battle load or a transition between maps.
    constexpr u32 discovery_interval_frames = 8;
    const bool can_discover = !coach_last_discovery ||
                              frame - *coach_last_discovery >= discovery_interval_frames;
    if (can_discover) coach_last_discovery = frame;
    const auto sample = InspectSmCoachTurn(system, coach_adapter, can_discover);
    if (sample) coach_adapter = sample->adapter;
    const bool confirmed = coach_turn_tracker.Observe(sample);

    std::scoped_lock lock{coach_mutex};
    if (subscription != coach_subscription.load(std::memory_order_relaxed)) return;
    if (std::chrono::steady_clock::now() >= coach_lease) {
        coach_subscription.store(CoachSubscription::Inactive, std::memory_order_relaxed);
        return;
    }
    if (subscription == CoachSubscription::NeedsBaseline) {
        // The initial observation establishes a baseline, including an in-flight pulse.
        coach_subscription.store(CoachSubscription::Active, std::memory_order_relaxed);
        coach_cv.notify_one();
    } else if (confirmed && coach_sequence != std::numeric_limits<u64>::max()) {
        ++coach_sequence;
    }
}

void RPCServer::HandleSmPcInsert(Packet& packet) {
    auto pending = std::make_unique<SmPcRequest>();
    pending->type = packet.GetPacketType();
    const auto data = packet.GetPacketData();
    const bool scene_query = pending->type == PacketType::QuerySmScene;
    const bool location_query = pending->type == PacketType::QuerySmLocation;
    if (pending->type == PacketType::ReviveSmPartyPokemon) {
        std::copy_n(data.data(), pending->transfer_id.size(), pending->transfer_id.begin());
        std::copy_n(data.data() + pending->transfer_id.size(), pending->pk7.size(), pending->pk7.begin());
    } else if (!scene_query && !location_query) {
        std::memcpy(&pending->slot, data.data(), 4);
        std::copy_n(data.data() + 4, 32, pending->expected_sha.begin());
        std::copy_n(data.data() + 36, 232, pending->pk7.begin());
    }
    const bool transfer = IsSmPcTransfer(pending->type);
    if (transfer) std::copy_n(data.data() + 268, 16, pending->transfer_id.begin());
    {
        std::scoped_lock lock{runtime_info_mutex};
        pending->identity = runtime_info;
        pending->identity_available = runtime_info_available;
    }
    pending->deadline = packet.ReceivedAt() + SM_PC_REQUEST_TIMEOUT;
    u32 result = 5;
    u32 recovered_slot = 0;
    SmSceneSnapshot scene{};
    std::optional<SmLocation> location;
    {
        std::unique_lock lock{sm_pc_mutex};
        if (!sm_pc_request) {
            sm_pc_request = std::move(pending);
            sm_pc_cv.wait_until(lock, sm_pc_request->deadline, [this] {
                return sm_pc_request->complete;
            });
            if (sm_pc_request->complete) result = sm_pc_request->result;
            recovered_slot = sm_pc_request->recovered_slot;
            scene = sm_pc_request->scene;
            location = sm_pc_request->location;
            sm_pc_request.reset();
        }
    }
    if (location_query) {
        packet.SetPacketDataSize(0);
        if (location) {
            const std::array<u32_le, 3> reply{1, location->zone, location->place_label};
            std::memcpy(data.data(), reply.data(), sizeof(reply));
            packet.SetPacketDataSize(sizeof(reply));
        }
        packet.SendReply();
        return;
    }
    if (scene_query) {
        const std::array<u32_le, 3> reply{1, static_cast<u32>(scene.scene), static_cast<u32>(scene.menu)};
        std::memcpy(data.data(), reply.data(), sizeof(reply));
        packet.SetPacketDataSize(sizeof(reply));
        packet.SendReply();
        return;
    }
    std::memcpy(data.data(), &result, sizeof(result));
    if (transfer) std::memcpy(data.data() + sizeof(result), &recovered_slot, sizeof(recovered_slot));
    packet.SetPacketDataSize(transfer ? sizeof(result) + sizeof(recovered_slot) : sizeof(result));
    packet.SendReply();
}

SmSceneSnapshot RPCServer::ObserveSmScene(bool inspect_party_menu) {
    SmTitle title;
    {
        std::scoped_lock lock{runtime_info_mutex};
        title = runtime_info_available ? IdentifySmTitle(runtime_info) : SmTitle::Unknown;
    }
    return InspectSmScene(system, title, inspect_party_menu);
}

void RPCServer::PollSmKo() {
    if (!observe_ko.load(std::memory_order_relaxed)) return;
    std::scoped_lock lock{ko_mutex};
    if (!observe_ko) return;
    try {
        auto process = ko_owner.lock();
        if (!process || process != system.Kernel().GetProcessById(process->process_id)) {
            ko_journal.reset();
            process = system.Kernel().GetCurrentProcess();
            if (!process || !process->codeset ||
                process->codeset->program_id != static_cast<u64>(SmTitle::Moon)) return;
            ko_owner = process;
            ko_journal = std::make_unique<SmKoJournal>(system, NextCoachEpoch());
        }
        ko_journal->Poll(*process);
    } catch (const std::exception& ex) {
        LOG_ERROR(RPC_Server, "KO observation stopped: {}", ex.what());
        ko_journal.reset();
        observe_ko = false;
    }
}

void RPCServer::HandleSmKo(Packet& packet) {
    u64_le after{};
    std::memcpy(&after, packet.GetPacketData().data(), sizeof(after));
    packet.SetPacketDataSize(0);
    {
        std::scoped_lock lock{ko_mutex};
        if (ko_journal && !ko_owner.expired()) ko_journal->Reply(packet, after);
    }
    packet.SendReply();
}

void RPCServer::ProcessSmPcRequest() {
    // Called at the existing emulation-thread safe point, even with no pending PC request.
    PollSmKo();
    std::scoped_lock lock{sm_pc_mutex};
    if (!sm_pc_request || sm_pc_request->complete) return;
    auto& request = *sm_pc_request;
    if (std::chrono::steady_clock::now() >= request.deadline) return;
    const auto title = request.identity_available ? IdentifySmTitle(request.identity) : SmTitle::Unknown;
    const auto execute = [&]() -> u32 {
        if (request.type == PacketType::QuerySmScene) {
            request.scene = InspectSmScene(system, title, false);
            return 0;
        }
        if (request.type == PacketType::QuerySmLocation) {
            request.location = InspectSmLocation(system, title);
            return 0;
        }
        if (request.type == PacketType::ReviveSmPartyPokemon) {
            return static_cast<u32>(ReviveSmPartyPokemon(system, title, request.transfer_id,
                                                        request.pk7, request.deadline));
        }
        const auto program_id = static_cast<u64>(title);
        if (title == SmTitle::Unknown || request.slot >= 960 || !system.IsPoweredOn()) return 2;
        const auto process = system.Kernel().GetCurrentProcess();
        if (!process || !process->codeset || process->codeset->program_id != program_id) return 2;
        const auto& vm = process->vm_manager;
        if (!vm.page_table || system.Memory().GetCurrentPageTable() != vm.page_table) return 2;
        constexpr u32 base = 0x330d9838;
        constexpr std::size_t size = 0x36600;
        constexpr std::size_t slot_size = 232;
        const auto& pointers = vm.page_table->GetPointerArray();
        for (u64 address = base; address < u64{base} + size;) {
            const auto vaddr = static_cast<VAddr>(address);
            const auto iter = vm.FindVMA(vaddr);
            if (iter == vm.vma_map.end()) return 2;
            const auto& area = iter->second;
            const VAddr page = vaddr & ~Memory::LIME3DS_PAGE_MASK;
            const auto index = page >> Memory::LIME3DS_PAGE_BITS;
            const auto length = std::min<u64>(u64{base} + size - address,
                                             Memory::LIME3DS_PAGE_SIZE - (vaddr - page));
            const auto* backing = area.backing_memory.GetPtr();
            if (area.type != Kernel::VMAType::BackingMemory ||
                area.permissions != Kernel::VMAPermission::ReadWrite ||
                (area.meminfo_state != Kernel::MemoryState::Continuous &&
                 area.meminfo_state != Kernel::MemoryState::Private) ||
                !backing || page < area.base || u64{vaddr - area.base} + length >
                    std::min<std::size_t>(area.size, area.backing_memory.GetSize()) ||
                vm.page_table->attributes[index] != Memory::PageType::Memory ||
                pointers[index] != backing + (page - area.base)) return 2;
            address += length;
        }
        std::string evidence;
        const auto state = SmPc::PcSlotDetail::CheckModules(system, *process, evidence);
        if (state == SmPc::PcSlotProbeResult::PcOpen) return 1;
        if (state != SmPc::PcSlotProbeResult::Ok) return 2;
        const auto identity = ReadPk7Identity(request.pk7);
        if (!identity) return 4;
        std::vector<u8> boxes(size);
        system.Memory().ReadBlock(base, boxes.data(), boxes.size());
        using SmPc::SaveOperation;
        const bool transfer = IsSmPcTransfer(request.type);
        const bool transfer_insert = request.type == PacketType::ReserveSmPcInsert ||
                                     request.type == PacketType::ResumeSmPcInsert;
        const bool resuming = request.type == PacketType::ResumeSmPcInsert ||
                              request.type == PacketType::ResumeSmPcRemoval;
        const auto slot_status = [&](std::size_t index, bool unique, bool check_teams) -> u32 {
            if (unique) {
                for (std::size_t other = 0; other < boxes.size(); other += slot_size) {
                    if (other == index * slot_size) continue;
                    const SmPc::BoxSlot candidate{boxes.data() + other, slot_size};
                    if (std::equal(candidate.begin(), candidate.begin() + 4, request.pk7.begin()) &&
                        ReadPk7Identity(candidate) == identity) return 3;
                }
            }
            if (!check_teams) return 0;
            // SM stores 36 live box/slot references for battle teams.
            constexpr u32 battle_team_slots = 0x330d9710;
            std::array<u8, 72> teams{};
            if (!SmPc::PcSlotDetail::ReadMapped(system, *process, battle_team_slots, teams.data(), teams.size()))
                return 2;
            for (std::size_t i = 0; i < teams.size(); i += 2) {
                const u16 reference = SmPc::PcSlotDetail::Word(teams, i);
                if (reference == 0xffff) continue;
                const u32 box = reference >> 8;
                const u32 slot = reference & 0xff;
                if (box >= 32 || slot >= 30 || box * 30 + slot == index) return 3;
            }
            return 0;
        };
        const auto write_slot = [&](std::size_t index, SmPc::BoxSlot slot) {
            const auto address = base + static_cast<VAddr>(index * slot_size);
            system.Memory().WriteBlock(address, slot.data(), slot.size());
            std::array<u8, slot_size> readback{};
            system.Memory().ReadBlock(address, readback.data(), readback.size());
            return std::equal(readback.begin(), readback.end(), slot.begin());
        };
        if (resuming) {
            const auto reply = SmPc::ResumeTransfer(
                system.ArchiveManager().GetLocalSaveDataPath(program_id),
                transfer_insert ? SaveOperation::Insert : SaveOperation::Remove,
                request.transfer_id, request.pk7, boxes, request.deadline,
                [&](std::size_t index) { return slot_status(index, true, true) == 0; }, write_slot);
            request.recovered_slot = reply.slot;
            return static_cast<u32>(reply.status);
        }
        std::array<u8, 32> digest{};
        CryptoPP::SHA256 hash;
        hash.CalculateDigest(digest.data(), boxes.data(), boxes.size());
        const auto offset = request.slot * slot_size;
        const SmPc::BoxSlot current{boxes.data() + offset, slot_size};
        const bool inserting = request.type == PacketType::InsertSmPc ||
                               request.type == PacketType::InsertSmPcPersisted || transfer_insert;
        const bool checking_insert = request.type == PacketType::CheckSmPcPersistedInsertion;
        const bool removing = !inserting && !checking_insert;
        if (digest != request.expected_sha ||
            (inserting ? !SmPc::PcSlotDetail::Empty(current)
                       : !std::equal(current.begin(), current.end(), request.pk7.begin()))) return 3;
        const bool persisted_insert = request.type == PacketType::InsertSmPcPersisted;
        const u32 status = slot_status(request.slot, transfer || persisted_insert || checking_insert,
                                       removing || persisted_insert || transfer);
        if (status != 0) return status;
        if (std::chrono::steady_clock::now() >= request.deadline) return 5;
        auto replacement = request.pk7;
        if (removing) {
            replacement.fill(0);
            u32 seed = 0;
            for (std::size_t i = 8; i < replacement.size(); i += 2) {
                seed = seed * 0x41c64e6d + 0x6073;
                replacement[i] = static_cast<u8>(seed >> 16);
                replacement[i + 1] = static_cast<u8>(seed >> 24);
            }
        }
        const auto write_and_verify = [&](SmPc::BoxSlot slot) { return write_slot(request.slot, slot); };
        if (transfer) {
            return static_cast<u32>(SmPc::ReserveTransfer(
                system.ArchiveManager().GetLocalSaveDataPath(program_id),
                inserting ? SaveOperation::Insert : SaveOperation::Remove,
                request.transfer_id, request.slot, request.pk7, current, replacement));
        }
        SaveOperation operation;
        switch (request.type) {
        case PacketType::InsertSmPc:
            return write_and_verify(replacement) ? 0 : 6;
        case PacketType::InsertSmPcPersisted:
            operation = SaveOperation::Insert;
            break;
        case PacketType::CheckSmPcPersistedInsertion:
            operation = SaveOperation::CheckInsertion;
            break;
        case PacketType::CheckSmPcRemoval:
        case PacketType::CheckSmPcPersistedRemoval:
            operation = SaveOperation::CheckRemoval;
            break;
        default:
            operation = SaveOperation::Remove;
            break;
        }
        return static_cast<u32>(SmPc::PersistBoxChange(
            system.ArchiveManager().GetLocalSaveDataPath(program_id), operation, request.slot,
            request.pk7, current, replacement, request.deadline, write_and_verify));
    };
    request.result = execute();
    request.complete = true;
    sm_pc_cv.notify_one();
}

bool RPCServer::ValidatePacket(const PacketHeader& packet_header) {
    if (packet_header.version <= CURRENT_VERSION) {
        if (IsSmPcTransfer(packet_header.packet_type)) return packet_header.packet_size == 284;
        switch (packet_header.packet_type) {
        case PacketType::InsertSmPc:
        case PacketType::InsertSmPcPersisted:
        case PacketType::CheckSmPcPersistedInsertion:
        case PacketType::RemoveSmPc:
        case PacketType::CheckSmPcRemoval:
        case PacketType::RemoveSmPcPersisted:
        case PacketType::CheckSmPcPersistedRemoval:
            return packet_header.packet_size == 268;
        case PacketType::QueryCroRevision:
            return packet_header.packet_size == sizeof(u64) * 2;
        case PacketType::QuerySmVerifiedKo:
        case PacketType::QueryObservations:
            return packet_header.packet_size == sizeof(u64);
        case PacketType::QuerySmScene:
            return packet_header.packet_size == 2 * sizeof(u32);
        case PacketType::QuerySmCoachTurn:
        case PacketType::QuerySmLocation:
            return packet_header.packet_size == 0;
        case PacketType::ReviveSmPartyPokemon:
            return packet_header.packet_size == SmPc::TransferId::extent + SmPc::BoxSlot::extent;
        case PacketType::ReadMemory:
        case PacketType::WriteMemory:
        case PacketType::QueryWritePermission:
        case PacketType::QueryRuntimeInfo:
        case PacketType::QueryCpuWriteTrace:
        case PacketType::QueryTraceManifest:
        case PacketType::QueryCpuWriteTraceV2:
        case PacketType::QueryCpuWriteTraceV3:
            if (packet_header.packet_size >= (sizeof(u32) * 2) &&
                packet_header.packet_size <= MAX_PACKET_DATA_SIZE) {
                return true;
            }
            break;
        default:
            break;
        }
    }
    return false;
}

void RPCServer::HandleSingleRequest(std::unique_ptr<Packet> request_packet) {
    bool success = false;
    const auto packet_data = request_packet->GetPacketData();

    if (ValidatePacket(request_packet->GetHeader())) {
        if (request_packet->GetPacketType() == PacketType::QuerySmVerifiedKo) {
            HandleSmKo(*request_packet);
            return;
        }
        if (request_packet->GetPacketType() == PacketType::QuerySmCoachTurn) {
            HandleSmCoachTurn(*request_packet);
            return;
        }
        u32 address = 0;
        u32 data_size = 0;
        std::memcpy(&address, packet_data.data(), sizeof(address));
        std::memcpy(&data_size, packet_data.data() + sizeof(address), sizeof(data_size));

        switch (request_packet->GetPacketType()) {
        case PacketType::InsertSmPc:
        case PacketType::InsertSmPcPersisted:
        case PacketType::CheckSmPcPersistedInsertion:
        case PacketType::RemoveSmPc:
        case PacketType::CheckSmPcRemoval:
        case PacketType::RemoveSmPcPersisted:
        case PacketType::CheckSmPcPersistedRemoval:
        case PacketType::ReserveSmPcInsert:
        case PacketType::ReserveSmPcRemoval:
        case PacketType::ResumeSmPcInsert:
        case PacketType::ResumeSmPcRemoval:
        case PacketType::ReviveSmPartyPokemon:
        case PacketType::QuerySmLocation:
            HandleSmPcInsert(*request_packet);
            success = true;
            break;
        case PacketType::QuerySmScene:
            if (address == 0 && data_size == 0) {
                HandleSmPcInsert(*request_packet);
                success = true;
            }
            break;
        case PacketType::ReadMemory:
            if (data_size > 0 && data_size <= MAX_READ_SIZE) {
                HandleReadMemory(*request_packet, address, data_size);
                success = true;
            }
            break;
        case PacketType::WriteMemory:
            if (data_size > 0 && data_size <= MAX_WRITE_SIZE &&
                request_packet->GetPacketDataSize() >= sizeof(u32) * 2 + data_size) {
                const auto data = packet_data.subspan(sizeof(u32) * 2, data_size);
                HandleWriteMemory(*request_packet, address, data);
                success = true;
            }
            break;
        case PacketType::QueryWritePermission:
            request_packet->GetPacketData()[0] = CanWriteMemory(address, data_size) ? 1 : 0;
            request_packet->SetPacketDataSize(1);
            request_packet->SendReply();
            success = true;
            break;
        case PacketType::QueryRuntimeInfo:
            HandleRuntimeInfo(*request_packet);
            success = true;
            break;
        case PacketType::QueryCpuWriteTrace: {
            u64 after{};
            std::memcpy(&after, packet_data.data(), sizeof(after));
            HandleCpuWriteTrace(*request_packet, after);
            success = true;
            break;
        }
        case PacketType::QueryTraceManifest:
            HandleTraceManifest(*request_packet);
            success = true;
            break;
        case PacketType::QueryCpuWriteTraceV2: {
            u64 after{};
            std::memcpy(&after, packet_data.data(), sizeof(after));
            HandleCpuWriteTraceV2(*request_packet, after);
            success = true;
            break;
        }
        case PacketType::QueryCpuWriteTraceV3: {
            u64 after{};
            std::memcpy(&after, packet_data.data(), sizeof(after));
            HandleCpuWriteTraceV3(*request_packet, after);
            success = true;
            break;
        }
        case PacketType::QueryObservations: {
            u64 after{};
            std::memcpy(&after, packet_data.data(), sizeof(after));
            HandleObservations(*request_packet, after);
            success = true;
            break;
        }
        case PacketType::QueryCroRevision: {
            u64 requested_epoch{}, revision_id{};
            std::memcpy(&requested_epoch, packet_data.data(), sizeof(requested_epoch));
            std::memcpy(&revision_id, packet_data.data() + sizeof(requested_epoch), sizeof(revision_id));
            HandleCroRevision(*request_packet, requested_epoch, revision_id);
            success = true;
            break;
        }
        default:
            break;
        }
    }

    if (!success) {
        // Send an empty reply, so as not to hang the client
        request_packet->SetPacketDataSize(0);
        request_packet->SendReply();
    }
}

void RPCServer::HandleRequestsLoop(std::stop_token stop_token) {
    std::unique_ptr<RPC::Packet> request_packet;

    LOG_INFO(RPC_Server, "Request handler started.");

    while ((request_packet = request_queue.PopWait(stop_token))) {
        HandleSingleRequest(std::move(request_packet));
    }
}

void RPCServer::QueueRequest(std::unique_ptr<RPC::Packet> request) {
    // UDPServer has one receive chain and request_queue is SPSC, so only this producer can grow
    // the queue. The consumer can only reduce Size() between this check and Push().
    if (request_queue.Size() < REQUEST_QUEUE_CAPACITY) {
        request_queue.Push(std::move(request));
        return;
    }

    const std::uint64_t dropped = dropped_request_count.fetch_add(1, std::memory_order_relaxed) + 1;
    // Log at powers of two to expose sustained overload without turning a UDP flood into a second
    // resource problem. UDP clients already have to tolerate packet loss and retry/time out.
    if ((dropped & (dropped - 1)) == 0) {
        LOG_WARNING(RPC_Server,
                    "RPC request queue full (capacity {}); dropped {} requests in total",
                    REQUEST_QUEUE_CAPACITY, dropped);
    }
}

}; // namespace Core::RPC
