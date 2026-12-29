#include <array>
#include <chrono>
#include <cstring>
#include <future>
#include <cstdlib>
#include <fstream>
#include <string_view>
#include <thread>
#include <catch2/catch_test_macros.hpp>
#include "core/core.h"
#include "core/core_timing.h"
#include "core/hle/kernel/process.h"
#include "core/arm/cpu_write_trace.h"
#include "core/rpc/packet.h"
#include "core/rpc/rpc_server.h"
#include "core/rpc/sm_pc_slot.h"
#include "core/memory.h"

namespace {
std::vector<u8> QueryWithData(Core::RPC::RPCServer& server, Core::RPC::PacketType type,
                            std::vector<u8> request) {
    auto promise = std::make_shared<std::promise<std::vector<u8>>>();
    auto response = promise->get_future();
    server.QueueRequest(std::make_unique<Core::RPC::Packet>(
        Core::RPC::PacketHeader{1, 1, type, static_cast<u32>(request.size())}, request.data(),
        [promise](Core::RPC::Packet& packet) {
            const auto bytes = packet.GetPacketData().first(packet.GetPacketDataSize());
            promise->set_value(std::vector<u8>(bytes.begin(), bytes.end()));
        }));
    REQUIRE(response.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
    return response.get();
}
std::vector<u8> Query(Core::RPC::RPCServer& server, Core::RPC::PacketType type) {
    return QueryWithData(server, type, std::vector<u8>(8));
}
std::vector<u8> RevisionRequest(u64 epoch, u64 revision) {
    std::vector<u8> data(16);
    std::memcpy(data.data(), &epoch, 8);
    std::memcpy(data.data() + 8, &revision, 8);
    return data;
}
template <typename T>
T Field(const std::vector<u8>& bytes, std::size_t offset) {
    T result{};
    REQUIRE(offset + sizeof(T) <= bytes.size());
    std::memcpy(&result, bytes.data() + offset, sizeof(T));
    return result;
}
}

TEST_CASE("RPC diagnostic queries read published metadata without a running game", "[rpc-diagnostics]") {
    Core::System system;
    Core::RPC::RPCServer server{system};
    CHECK(Query(server, Core::RPC::PacketType::QueryRuntimeInfo).empty());
    CHECK(Query(server, Core::RPC::PacketType::QueryTraceManifest).empty());
    CHECK(Query(server, Core::RPC::PacketType::QueryCpuWriteTraceV2).empty());
    CHECK(Query(server, Core::RPC::PacketType::QueryCpuWriteTraceV3).empty());
    CHECK(Query(server, Core::RPC::PacketType::QueryObservations).empty());
    CHECK(QueryWithData(server, Core::RPC::PacketType::QueryCroRevision, RevisionRequest(1, 1)).empty());
    CHECK(QueryWithData(server, Core::RPC::PacketType::QuerySmCoachTurn, {}).empty());
    CHECK(Query(server, Core::RPC::PacketType::QuerySmCoachTurn).empty());
    const std::array<u8, 3> text{'a', 'b', 'c'};
    server.PublishRuntimeInfo(0x0004000000175e00ULL, 0x100000, text);
    const auto info = Query(server, Core::RPC::PacketType::QueryRuntimeInfo);
    REQUIRE(info.size() == 56);
    CHECK(Field<u32>(info, 0) == 1);
    CHECK(Field<u32>(info, 4) == 1);
    CHECK(Field<u64>(info, 8) == 0x0004000000175e00ULL);
    CHECK(Field<u32>(info, 16) == 0x100000);
    CHECK(Field<u32>(info, 20) == 3);
    const std::array<u8, 32> sha256abc{
        0xba, 0x78, 0x16, 0xbf, 0x8f, 0x01, 0xcf, 0xea,
        0x41, 0x41, 0x40, 0xde, 0x5d, 0xae, 0x22, 0x23,
        0xb0, 0x03, 0x61, 0xa3, 0x96, 0x17, 0x7a, 0x9c,
        0xb4, 0x10, 0xff, 0x61, 0xf2, 0x00, 0x15, 0xad};
    CHECK(std::equal(sha256abc.begin(), sha256abc.end(), info.begin() + 24));
    CHECK(QueryWithData(server, Core::RPC::PacketType::QuerySmCoachTurn, {}).empty());
    const auto trace = Query(server, Core::RPC::PacketType::QueryCpuWriteTrace);
    REQUIRE(trace.size() >= 40);
    CHECK(trace.size() <= 1000);
    CHECK(Field<u32>(trace, 0) == 1);
    CHECK((Field<u32>(trace, 4) & 1) == 1); // Always explicitly diagnostic.
    CHECK(Field<u32>(trace, 36) == 0);
    const auto manifest = Query(server, Core::RPC::PacketType::QueryTraceManifest);
    REQUIRE(manifest.size() >= 84);
    CHECK(Field<u32>(manifest, 0) == 1);
    CHECK(Field<u64>(manifest, 32) == 0x0004000000175e00ULL);
    CHECK(Field<u32>(manifest, 80) == Core::CpuWriteTrace::Instance().Fields().size());
    const auto v2 = Query(server, Core::RPC::PacketType::QueryCpuWriteTraceV2);
    REQUIRE(v2.size() >= 48);
    CHECK(v2.size() <= 1008);
    CHECK(Field<u32>(v2, 0) == 2);
    CHECK(Field<u64>(v2, 8) == Field<u64>(manifest, 8));
    CHECK(Field<u64>(v2, 16) == Field<u64>(manifest, 16));
    const auto v3 = Query(server, Core::RPC::PacketType::QueryCpuWriteTraceV3);
    REQUIRE(v3.size() >= 48);
    CHECK(v3.size() <= 1000);
    CHECK(Field<u32>(v3, 0) == 3);
    CHECK((Field<u32>(v3, 4) & 8) != 0);
    CHECK(Field<u64>(v3, 8) == Field<u64>(manifest, 8));
}

TEST_CASE("SM Coach retains only new complete local selections", "[rpc-coach-turn]") {
    Core::RPC::SmCoachTurnTracker tracker;
    Core::RPC::SmCoachTurnSample sample{};
    sample.selector = 0x30040000;
    sample.battle_mode = 1;
    sample.actor_count = 2;
    sample.actor_index = 2;
    sample.callback_offset = 0x3818;
    sample.payload_count = 2;
    sample.action_payload = true;
    sample.action_kinds.emplace();
    CHECK_FALSE(tracker.Observe(sample)); // Already active at subscription.
    CHECK_FALSE(tracker.Observe(sample));

    sample.callback_offset = 0x27ec;
    sample.action_payload = false;
    sample.actor_index = 0;
    CHECK_FALSE(tracker.Observe(sample));
    sample.actor_index = 1;
    CHECK_FALSE(tracker.Observe(sample)); // First actor selected.
    sample.actor_index = 0;
    CHECK_FALSE(tracker.Observe(sample)); // Cancellation revisits the first actor.
    sample.actor_index = 1;
    CHECK_FALSE(tracker.Observe(sample));
    sample.callback_offset = 0x5a58;
    CHECK_FALSE(tracker.Observe(sample));
    sample.actor_index = 2;
    sample.callback_offset = 0x3818;
    sample.action_payload = true;
    CHECK(tracker.Observe(sample));
    CHECK_FALSE(tracker.Observe(sample)); // The live payload spans several frames.
    sample.action_payload = false;
    CHECK_FALSE(tracker.Observe(sample)); // Callback and count outlive the payload.

    sample.actor_index = 0;
    sample.callback_offset = 0x27ec;
    CHECK_FALSE(tracker.Observe(sample));
    CHECK_FALSE(tracker.Observe(std::nullopt));
    sample.actor_index = 2;
    sample.callback_offset = 0x3818;
    sample.action_payload = true;
    CHECK_FALSE(tracker.Observe(sample)); // An invalid sample cannot arm a live payload.
}

TEST_CASE("SM PC empty slots allow only known residual metadata", "[rpc-sm-pc]") {
    std::array<u8, 232> plain{};
    const auto encrypt = [&]() {
        auto slot = plain;
        u16 checksum = 0;
        u32 seed = 0;
        for (std::size_t offset = 8; offset < slot.size(); offset += 2) {
            const u16 value = u16{plain[offset]} | (u16{plain[offset + 1]} << 8);
            checksum = static_cast<u16>(checksum + value);
            seed = seed * 0x41c64e6d + 0x6073;
            const u16 encrypted = value ^ static_cast<u16>(seed >> 16);
            slot[offset] = static_cast<u8>(encrypted);
            slot[offset + 1] = static_cast<u8>(encrypted >> 8);
        }
        slot[6] = static_cast<u8>(checksum);
        slot[7] = static_cast<u8>(checksum >> 8);
        return slot;
    };
    CHECK(Core::RPC::SmPc::PcSlotDetail::Empty(plain));
    CHECK(Core::RPC::SmPc::PcSlotDetail::Empty(encrypt()));
    plain[0x40] = 'A';
    plain[0x79] = 'B';
    plain[0x93] = 7;
    plain[0xe3] = 1;
    auto slot = encrypt();
    CHECK(Core::RPC::SmPc::PcSlotDetail::Empty(slot));
    slot[6] ^= 1;
    CHECK_FALSE(Core::RPC::SmPc::PcSlotDetail::Empty(slot));
    plain[0x58] = 1;
    CHECK_FALSE(Core::RPC::SmPc::PcSlotDetail::Empty(encrypt()));
    plain[0x58] = 0;
    plain[8] = 1;
    CHECK_FALSE(Core::RPC::SmPc::PcSlotDetail::Empty(encrypt()));
}

TEST_CASE("SM PC insertion expires while emulation is stopped", "[rpc-sm-pc]") {
    Core::System system;
    Core::RPC::RPCServer server{system};
    const auto result = QueryWithData(server, Core::RPC::PacketType::InsertSmPc,
                                      std::vector<u8>(268));
    REQUIRE(result.size() == 4);
    CHECK(Field<u32>(result, 0) == 5);
    // A later emulation step must not find a pending request.
    server.ProcessSmPcRequest();
    CHECK(Query(server, Core::RPC::PacketType::QueryRuntimeInfo).empty());
}

TEST_CASE("SM PC insertion expires from packet arrival while queued", "[rpc-sm-pc]") {
    Core::System system;
    Core::RPC::RPCServer server{system};
    std::vector<u8> body(268);
    auto promise = std::make_shared<std::promise<std::vector<u8>>>();
    auto response = promise->get_future();
    auto packet = std::make_unique<Core::RPC::Packet>(
        Core::RPC::PacketHeader{1, 1, Core::RPC::PacketType::InsertSmPc, 268}, body.data(),
        [promise](Core::RPC::Packet& result) {
            auto bytes = result.GetPacketData().first(result.GetPacketDataSize());
            promise->set_value(std::vector<u8>(bytes.begin(), bytes.end()));
        });
    std::this_thread::sleep_for(std::chrono::milliseconds(550));
    const auto queued_at = std::chrono::steady_clock::now();
    server.QueueRequest(std::move(packet));
    REQUIRE(response.wait_for(std::chrono::milliseconds(400)) == std::future_status::ready);
    const auto result = response.get();
    REQUIRE(result.size() == 4);
    CHECK(Field<u32>(result, 0) == 5);
    CHECK(std::chrono::steady_clock::now() - queued_at < std::chrono::milliseconds(400));
    server.ProcessSmPcRequest();
}

TEST_CASE("SM party revival schedules a UUID payload on the emulation thread", "[rpc-sm-revive]") {
    Core::System system;
    Core::RPC::RPCServer server{system};
    std::jthread emulation_steps{[&](std::stop_token stop) {
        while (!stop.stop_requested()) {
            server.ProcessSmPcRequest();
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }};
    std::vector<u8> request(248);
    request[0] = 0x8a;
    request[4] = 0x17;
    const auto result = QueryWithData(server, Core::RPC::PacketType::ReviveSmPartyPokemon, request);
    REQUIRE(result.size() == sizeof(u32));
    CHECK(Field<u32>(result, 0) == 1); // No game available yet.
    request.pop_back();
    CHECK(QueryWithData(server, Core::RPC::PacketType::ReviveSmPartyPokemon, request).empty());
}

#ifdef MADALIME_TRACE_LOCATION_CALLBACKS
TEST_CASE("SM observations automatically bind only to verified Luna", "[rpc-sm-auto-observations]") {
    auto& journal = Core::CpuWriteTrace::Instance();
    if (std::getenv("MADALIME_TRACE_CPU_FIELDS") || std::getenv("MADALIME_TRACE_SM_RECEIPTS"))
        SKIP("Run without diagnostic environment overrides to exercise normal LimoMada");
    constexpr Core::CroSha256 luna_text{
        0x77, 0xba, 0xbb, 0xaa, 0x56, 0xa4, 0x8e, 0xb9, 0xcb, 0x36, 0xae, 0x31, 0x36, 0x98, 0x07, 0x3a,
        0x36, 0x19, 0x82, 0x2f, 0x6f, 0x68, 0x8c, 0xeb, 0xb1, 0xba, 0x75, 0xe7, 0xb0, 0xed, 0x9f, 0x74};
    const auto epoch = journal.NewEpoch();
    REQUIRE(journal.ObservationsRequireLoopback());
    CHECK_FALSE(journal.Enabled());
    CHECK_FALSE(journal.ReadObservations(0, 1).sm_receipts_enabled);
    journal.BindRuntimeIdentity(epoch, 0x0004000000175e00ULL, luna_text);
    CHECK(journal.Enabled());
    CHECK(journal.Watches(0x30002778, sizeof(u16)));
    CHECK(journal.ReadObservations(0, 1).sm_receipts_enabled);
    journal.BindRuntimeIdentity(epoch, 0x0004000000164800ULL, luna_text);
    CHECK_FALSE(journal.Enabled());
    CHECK_FALSE(journal.ReadObservations(0, 1).sm_receipts_enabled);
    journal.BindRuntimeIdentity(epoch, 0x0004000000175e00ULL, {});
    CHECK_FALSE(journal.Enabled());
    journal.BindRuntimeIdentity(epoch, 0x0004000000175e00ULL, luna_text);
    REQUIRE(journal.Enabled());
    REQUIRE(journal.NewEpoch() != epoch);
    journal.BindRuntimeIdentity(epoch, 0x0004000000175e00ULL, luna_text);
    CHECK_FALSE(journal.Enabled());
    CHECK_FALSE(journal.ReadObservations(0, 1).sm_receipts_enabled);
}

TEST_CASE("RPC V2 keeps ordinary PC provenance and isolates foreign processes", "[rpc-diagnostics][precise-trace]") {
    auto& journal = Core::CpuWriteTrace::Instance();
    if (journal.Fields().size() != 1 || journal.Fields()[0] != 0x1000)
        SKIP("Run with MADALIME_TRACE_CPU_FIELDS=1000 to test nonempty RPC provenance");
    Core::System system;
    Core::RPC::RPCServer server{system};
    const std::array<u8, 3> text{'a', 'b', 'c'};
    server.PublishRuntimeInfo(0x0004000000175e00ULL, 0x100000, text);
    u16 value = 0;
    for (u32 i = 0; i < 30; ++i) {
        Core::CpuWriteContext context;
        context.pc = 0x100000 + i * 4;
        context.process = 7;
        context.thread = 11;
        context.flags = 1 | 4 | 8;
        context.program_id = i == 0 ? 99 : 0x0004000000175e00ULL;
        journal.Observe(0, 0x1000, 2, [&](u32) { return value; }, [&] { ++value; return true; }, context);
    }
    const auto manifest = Query(server, Core::RPC::PacketType::QueryTraceManifest);
    REQUIRE(manifest.size() == 88);
    CHECK(Field<u32>(manifest, 84) == 0x1000);
    const auto bytes = Query(server, Core::RPC::PacketType::QueryCpuWriteTraceV2);
    REQUIRE(bytes.size() == 1008);
    CHECK(Field<u32>(bytes, 40) == 24);
    CHECK(Field<u64>(bytes, 8) == Field<u64>(manifest, 8));
    CHECK(Field<u16>(bytes, 48 + 26) == (1 | 8));
    CHECK(Field<u32>(bytes, 48 + 28) == 0x100000);
    CHECK(Field<u32>(bytes, 48 + 32) == 0);
    CHECK(Field<u32>(bytes, 48 + 36) == 0);
    CHECK(Field<u16>(bytes, 48 + 40 + 26) == (1 | 4 | 8));
    CHECK(Field<u32>(bytes, 48 + 40 + 32) == 7);
    CHECK(Field<u32>(bytes, 48 + 40 + 36) == 11);
    const auto legacy = Query(server, Core::RPC::PacketType::QueryCpuWriteTrace);
    CHECK(legacy.size() == 1000);
    CHECK(Field<u32>(legacy, 0) == 1);
    CHECK(Field<u32>(legacy, 4) == 3); // V1 does not advertise V2 capability bits.
    const auto v3 = Query(server, Core::RPC::PacketType::QueryCpuWriteTraceV3);
    REQUIRE(v3.size() == 1000);
    CHECK(Field<u32>(v3, 40) == 17);
    CHECK(Field<u64>(v3, 48 + 40) == 0);
    CHECK(Field<u32>(v3, 48 + 52) == 0);
}
#endif

TEST_CASE("RPC CRO metadata remains bound to retained stores after unload", "[rpc-diagnostics][cro-trace]") {
#ifndef MADALIME_TRACE_LOCATION_CALLBACKS
    SKIP("Precise store attribution requires the optional A32/x64 callback build");
#endif
    auto& journal = Core::CpuWriteTrace::Instance();
    if (journal.Fields().size() != 1 || journal.Fields()[0] != 0x1000)
        SKIP("Run with MADALIME_TRACE_CPU_FIELDS=1000 for CRO RPC integration");
    Core::System system;
    Core::RPC::RPCServer server{system};
    const std::array<u8, 3> text{'a', 'b', 'c'};
    constexpr u64 program = 0x0004000000175e00ULL;
    server.PublishRuntimeInfo(program, 0x100000, text);
    auto table = std::make_shared<Memory::PageTable>();
    Core::CroRevision loaded;
    loaded.source_address = 0x200000;
    loaded.module_address = 0x500000;
    loaded.file_size = 0x4000;
    loaded.mapped_size = 0x4000;
    loaded.code_address = 0x501000;
    loaded.code_size = 0x1000;
    loaded.file_sha256.fill(0xab);
    loaded.code_sha256.fill(0xcd);
    {
        auto mutation = journal.BeginCroMutation(7, program, table);
        REQUIRE(static_cast<bool>(mutation));
        mutation.Add(loaded);
        mutation.Commit();
    }
    Core::CpuWriteContext context;
    context.pc = 0x501020;
    context.process = 7;
    context.thread = 11;
    context.flags = 1 | 4 | 8;
    context.program_id = program;
    const auto before_sequence = journal.Read(0, 0).newest;
    u16 hp = 20;
    journal.Observe(0, 0x1000, 2, [&](u32) { return hp; }, [&] { hp = 0; return true; }, context, table.get());
    const auto page = journal.Read(before_sequence, 1);
    REQUIRE(page.events.size() == 1);
    const auto revision = page.events[0].cro_revision;
    REQUIRE(revision);
    {
        auto unload = journal.BeginCroMutation(7, program, table);
        unload.Commit();
    }
    const auto bytes = QueryWithData(server, Core::RPC::PacketType::QueryCroRevision,
                                    RevisionRequest(page.epoch, revision->revision_id));
    REQUIRE(bytes.size() == 128);
    CHECK(Field<u32>(bytes, 0) == 1);
    CHECK(Field<u32>(bytes, 4) == 1);
    CHECK(Field<u64>(bytes, 8) == page.epoch);
    CHECK(Field<u64>(bytes, 16) == revision->revision_id);
    CHECK(Field<u64>(bytes, 24) == revision->instance_id);
    CHECK(Field<u64>(bytes, 32) == program);
    CHECK(Field<u32>(bytes, 40) == 7);
    CHECK(Field<u32>(bytes, 56) == 0x501000);
    CHECK(bytes[64] == 0xab);
    CHECK(bytes[96] == 0xcd);
    const auto v3 = QueryWithData(server, Core::RPC::PacketType::QueryCpuWriteTraceV3,
                                std::vector<u8>(reinterpret_cast<const u8*>(&before_sequence),
                                                reinterpret_cast<const u8*>(&before_sequence) + 8));
    REQUIRE(v3.size() == 104);
    CHECK(Field<u64>(v3, 48 + 40) == revision->revision_id);
    CHECK(Field<u32>(v3, 48 + 48) == 0x20);
    CHECK(Field<u32>(v3, 48 + 52) == 1);
    CHECK(QueryWithData(server, Core::RPC::PacketType::QueryCroRevision,
                        RevisionRequest(page.epoch + 1, revision->revision_id)).empty());
    CHECK(Query(server, Core::RPC::PacketType::QueryCroRevision).empty()); // Requires all 16 request bytes.
}


TEST_CASE("RPC orders CRO boundaries independently from the compatible CPU sequence", "[rpc-diagnostics][observations]") {
    auto& journal = Core::CpuWriteTrace::Instance();
    if (journal.Fields().size() != 1 || journal.Fields()[0] != 0x1000)
        SKIP("Run with MADALIME_TRACE_CPU_FIELDS=1000 for the ordered wire fixture");
    Core::System system;
    Core::RPC::RPCServer server{system};
    const std::array<u8, 3> text{'a', 'b', 'c'};
    constexpr u64 program = 0x0004000000175e00ULL;
    server.PublishRuntimeInfo(program, 0x100000, text);
    const auto initial = Query(server, Core::RPC::PacketType::QueryObservations);
    REQUIRE(initial.size() == 48);
    CHECK(Field<u32>(initial, 0) == 1);
    CHECK((Field<u32>(initial, 4) & 8) == 0); // abc is not a supported SM text image.
    const auto base = Field<u64>(initial, 16);
    const auto epoch = Field<u64>(initial, 8);
    auto table = std::make_shared<Memory::PageTable>();
    Core::CroRevision image{};
    image.source_address = 0x200000; image.module_address = 0x500000;
    image.file_size = 0x4000; image.mapped_size = 0x4000;
    image.code_address = 0x501000; image.code_size = 0x1000;
    {
        auto load = journal.BeginCroMutation(7, program, table, Core::CroOperation::Load, 0x500000);
        load.Add(image); load.Commit();
    }
    u16 value = 0;
    for (u32 i = 0; i < 13; ++i) {
        Core::CpuWriteContext context{0, 7, 1, 4, program};
        journal.Observe(0, 0x1000, 2, [&](u32) { return value; }, [&] { ++value; return true; },
                        context, table.get());
    }
    {
        auto unload = journal.BeginCroMutation(7, program, table, Core::CroOperation::Unload, 0x500000);
        unload.Commit();
    }
    u64 cursor = base;
    u64 loaded_revision = 0;
    u32 cpu_count = 0, boundary_count = 0, pages = 0;
    for (;;) {
        std::vector<u8> request(8);
        std::memcpy(request.data(), &cursor, 8);
        auto page = QueryWithData(server, Core::RPC::PacketType::QueryObservations, request);
        REQUIRE(page.size() >= 48);
        REQUIRE(page.size() <= 1024);
        CHECK(Field<u64>(page, 8) == epoch);
        CHECK(Field<u64>(page, 16) == base);
        const auto count = Field<u32>(page, 40);
        CHECK(count <= 12);
        std::size_t offset = 48;
        for (u32 i = 0; i < count; ++i) {
            REQUIRE(offset + 80 <= page.size());
            CHECK(Field<u64>(page, offset) == ++cursor);
            const auto kind = Field<u32>(page, offset + 8);
            const auto size = Field<u32>(page, offset + 12);
            CHECK(size == 80);
            if (kind == 1) {
                ++cpu_count;
                CHECK(Field<u32>(page, offset + 16 + 12) == 0x1000);
                CHECK(Field<u32>(page, offset + 72) == 0);
            } else {
                CHECK(kind == 2);
                ++boundary_count;
                if (Field<u32>(page, offset + 44) == 2 && Field<u32>(page, offset + 56) == 1)
                    loaded_revision = Field<u64>(page, offset + 72);
            }
            offset += size;
        }
        CHECK(offset == page.size());
        ++pages;
        if (cursor == Field<u64>(page, 32)) break;
        REQUIRE(count != 0);
    }
    CHECK(pages == 2);
    CHECK(cpu_count == 13);
    CHECK(boundary_count == 6);
    REQUIRE(loaded_revision != 0);
    const auto metadata = QueryWithData(server, Core::RPC::PacketType::QueryCroRevision,
                                        RevisionRequest(epoch, loaded_revision));
    REQUIRE(metadata.size() == 128); // Retained in immutable observations after Unload.
    CHECK(Field<u64>(metadata, 16) == loaded_revision);
    CHECK(QueryWithData(server, Core::RPC::PacketType::QueryObservations, std::vector<u8>(7)).empty());
    CHECK(QueryWithData(server, Core::RPC::PacketType::QueryObservations, std::vector<u8>(16)).empty());
    Core::RPC::RPCServer new_epoch_server{system};
    CHECK(Query(server, Core::RPC::PacketType::QueryObservations).empty());
}


#ifdef MADALIME_TRACE_LOCATION_CALLBACKS
TEST_CASE("RPC packs actual SM receipt bytes within the diagnostic UDP budget", "[rpc-diagnostics][sm-rpc]") {
    auto& journal = Core::CpuWriteTrace::Instance();
    constexpr VAddr hp_address = 0x30002778;
    if (journal.Fields().size() != 1 || journal.Fields()[0] != hp_address)
        SKIP("Run with MADALIME_TRACE_CPU_FIELDS=30002778 and MADALIME_TRACE_SM_RECEIPTS=1");
    constexpr u64 program = 0x0004000000175e00ULL;
    const auto digest = [](std::string_view hex) {
        Core::CroSha256 result{};
        const auto nibble = [](char c) { return c <= '9' ? c - '0' : c - 'a' + 10; };
        for (std::size_t i = 0; i < result.size(); ++i)
            result[i] = static_cast<u8>((nibble(hex[2 * i]) << 4) | nibble(hex[2 * i + 1]));
        return result;
    };
    Core::Timing timing{1, 100};
    Core::System system;
    Memory::MemorySystem memory{system};
    Kernel::KernelSystem kernel{
        memory, timing, [] {}, Kernel::MemoryMode::Prod, 1,
        Kernel::New3dsHwCapabilities{false, false, Kernel::New3dsMemoryMode::Legacy}};
    auto process = kernel.CreateProcess(kernel.CreateCodeSet("Synthetic RPC SM fixture", program));
    MemoryRef object{std::make_shared<BufferMem>(Memory::LIME3DS_PAGE_SIZE)};
    MemoryRef source{std::make_shared<BufferMem>(Memory::LIME3DS_PAGE_SIZE)};
    REQUIRE(process->vm_manager.MapBackingMemory(0x30002000, object, Memory::LIME3DS_PAGE_SIZE,
                                                Kernel::MemoryState::Continuous).Succeeded());
    REQUIRE(process->vm_manager.MapBackingMemory(0x3002e000, source, Memory::LIME3DS_PAGE_SIZE,
                                                Kernel::MemoryState::Continuous).Succeeded());
    const auto put16 = [](u8* bytes, u16 value) { std::memcpy(bytes, &value, sizeof(value)); };
    const auto put32 = [](u8* bytes, u32 value) { std::memcpy(bytes, &value, sizeof(value)); };
    auto* battle = object.GetPtr() + (hp_address - 16 - 0x30002000);
    put32(battle, 0x3002e030);
    put16(battle + 12, 147); put16(battle + 14, 20); put16(battle + 18, 576);
    battle[25] = 0;
    auto* raw = source.GetPtr() + 0x30 + 0x40;
    constexpr u32 ec = 0x12352210;
    constexpr u32 pid = 0x87654321;
    put32(raw, ec);
    // Independently encoded block-A-last vector (shuffle9), all other words zero.
    put16(raw + 176, 147); put16(raw + 180, 123); put16(raw + 182, 456);
    put32(raw + 192, pid);
    put16(raw + 6, static_cast<u16>(147 + 123 + 456 + u16(pid) + (pid >> 16)));
    u32 seed = ec;
    for (std::size_t i = 8; i < 232; i += 2) {
        seed = seed * 0x41c64e6d + 0x6073;
        raw[i] ^= static_cast<u8>(seed >> 16); raw[i + 1] ^= static_cast<u8>(seed >> 24);
    }
    Core::RPC::RPCServer server{system};
    const std::array<u8, 3> text{'a', 'b', 'c'};
    server.PublishRuntimeInfo(program, 0x100000, text);
    const u64 epoch = journal.Read(0, 0).epoch;
    // Synthetic binding injection: no ROM or private player data enters this test.
    journal.BindRuntimeIdentity(epoch, program,
        digest("77babbaa56a48eb9cb36ae313698073a3619822f6f688cebb1ba75e7b0ed9f74"));
    REQUIRE(journal.ReadObservations(0, 0).sm_receipts_enabled);
    Core::CroRevision image{};
    image.source_address = 0x8009000; image.module_address = 0x6ac000;
    image.file_size = 1273856; image.mapped_size = 1273856;
    image.code_address = 0x6ac180; image.code_size = 1014724;
    image.file_sha256 = digest("d1bbea341a2525e424ea7a1263f84af0a2695997e877284d59dda1d36f50cd8b");
    image.code_sha256 = digest("6a76faa2e1d008a321f9b85d498c79fcbb5b3d3c0d7537a97597cdc020160a54");
    auto table = process->vm_manager.page_table;
    {
        auto load = journal.BeginCroMutation(process->process_id, program, table,
                                             Core::CroOperation::Load, image.module_address);
        load.Add(image); load.Commit();
    }
    Core::CpuWriteContext context{0x73a708, process->process_id, 1, 13, program};
    for (int i = 0; i < 3; ++i) {
        put16(battle + 16, 4);
        journal.Observe(0, hp_address, 2,
                        [&](u32) { u16 v{}; std::memcpy(&v, battle + 16, 2); return v; },
                        [&] { put16(battle + 16, 0); return true; }, context, table.get(),
                        u64{0}, process.get());
    }
    const auto first = Query(server, Core::RPC::PacketType::QueryObservations);
    REQUIRE(first.size() == 992);
    CHECK((Field<u32>(first, 4) & 8) != 0);
    REQUIRE(Field<u32>(first, 40) == 5);
    std::size_t offset = 48;
    u64 cursor = 0;
    u32 receipts = 0;
    for (u32 i = 0; i < 5; ++i) {
        cursor = Field<u64>(first, offset);
        const auto size = Field<u32>(first, offset + 12);
        if (Field<u32>(first, offset + 8) == 1) {
            ++receipts;
            REQUIRE(size == 352);
            CHECK(Field<u32>(first, offset + 72) == 272);
            CHECK(Field<u32>(first, offset + 80) == 511);
            CHECK(Field<u32>(first, offset + 80 + 4) == hp_address - 16);
            CHECK(Field<u16>(first, offset + 80 + 22) == 576);
            CHECK(Field<u32>(first, offset + 80 + 28) == ec);
            CHECK(Field<u32>(first, offset + 80 + 32) == pid);
            CHECK(std::equal(raw, raw + 232, first.begin() + offset + 80 + 40));
        }
        offset += size;
    }
    CHECK(receipts == 2);
    CHECK(offset == first.size());
    std::vector<u8> request(8); std::memcpy(request.data(), &cursor, 8);
    const auto second = QueryWithData(server, Core::RPC::PacketType::QueryObservations, request);
    REQUIRE(second.size() == 400);
    CHECK(Field<u32>(second, 40) == 1);
    CHECK(Field<u64>(second, 48) == cursor + 1);
    CHECK(Field<u32>(second, 60) == 352);
    if (const auto path = std::getenv("MADALIME_QA_OBSERVATION_FIXTURE")) {
        std::ofstream output(path, std::ios::binary | std::ios::trunc);
        REQUIRE(output.good());
        output.write(reinterpret_cast<const char*>(first.data()), first.size());
        REQUIRE(output.good());
    }
}
#endif

TEST_CASE("KO journal rejects inactive, malformed and unverified sessions", "[rpc-ko]") {
    using Type = Core::RPC::PacketType;
    Core::System system;
    Core::RPC::RPCServer server{system};
    static_assert(static_cast<u32>(Type::QuerySmVerifiedKo) == 26);
    CHECK(Query(server, Type::QuerySmVerifiedKo).empty());
    CHECK(QueryWithData(server, Type::QuerySmVerifiedKo, {}).empty());
    CHECK(QueryWithData(server, Type::QuerySmVerifiedKo, std::vector<u8>(9)).empty());
    const std::array<u8, 3> text{'a', 'b', 'c'};
    server.PublishRuntimeInfo(0x0004000000175e00ULL, 0x100000, text);
    server.ProcessSmPcRequest();
    CHECK(Query(server, Type::QuerySmVerifiedKo).empty());
}

TEST_CASE("Stopped SM PC request expires within the client deadline", "[rpc-pc-deadline]") {
    using namespace std::chrono_literals;
    std::promise<u32> reply;
    Core::System system;
    Core::RPC::RPCServer server{system};
    std::vector<u8> body(268);
    auto response = reply.get_future();
    const auto start = std::chrono::steady_clock::now();
    auto packet = std::make_unique<Core::RPC::Packet>(
        Core::RPC::PacketHeader{1, 1, Core::RPC::PacketType::InsertSmPc, 268}, body.data(),
        [&reply](Core::RPC::Packet& result) {
            u32 code{};
            if (result.GetPacketDataSize() == sizeof(code))
                std::memcpy(&code, result.GetPacketData().data(), sizeof(code));
            reply.set_value(code);
        });
    std::this_thread::sleep_for(550ms);
    server.QueueRequest(std::move(packet));
    REQUIRE(response.wait_until(start + 3s) == std::future_status::ready);
    CHECK(response.get() == 5);
    CHECK(std::chrono::steady_clock::now() - start >= 2s);
    server.ProcessSmPcRequest();
}
