// Copyright 2026 LimoMada3DS contributors
// Licensed under GPLv2 or any later version

#include <algorithm>
#include <cstring>
#include <catch2/catch_test_macros.hpp>
#include "core/arm/cpu_write_trace.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/hle/kernel/process.h"
#include "core/hle/service/ldr_ro/cro_helper.h"
#include "core/memory.h"

namespace {
constexpr u32 Process = 11;
constexpr u64 Program = 0x0004000000175e00;
constexpr VAddr Module = 0x700000;
constexpr VAddr Code = Module + 0x180;
constexpr u32 CodeSize = 0x300;

Core::CroRevision Image(VAddr module = Module, u8 code_hash_byte = 1) {
    Core::CroRevision image{};
    image.source_address = module + 0x1000000;
    image.module_address = module;
    image.file_size = 0x800;
    image.mapped_size = 0x1000;
    image.code_address = module + 0x180;
    image.code_size = CodeSize;
    image.file_sha256[0] = 42;
    image.code_sha256[0] = code_hash_byte;
    return image;
}

struct Journal {
    Core::CpuWriteTrace trace{{0x1000}};
    std::shared_ptr<Memory::PageTable> table = std::make_shared<Memory::PageTable>();
    u16 value = 0;

    void Store(VAddr pc, const Memory::PageTable* page_table, u32 process = Process,
               u64 program = Program, u16 flags = 1 | 4 | 8) {
        trace.Observe(0, 0x1000, 2, [&](u32) { return value; }, [&] { ++value; return true; },
                      Core::CpuWriteContext{pc, process, 1, flags, program}, page_table);
    }

    Core::CpuWriteTrace::Event Write(VAddr pc, const Memory::PageTable* page_table,
                                     u32 process = Process, u64 program = Program,
                                     u16 flags = 1 | 4 | 8) {
        const auto cursor = trace.Read(0, 0).newest;
        Store(pc, page_table, process, program, flags);
        const auto page = trace.Read(cursor, 1);
        REQUIRE(page.events.size() == 1);
        return page.events.front();
    }
};
} // namespace

TEST_CASE("CRO writes retain their original instance across unload and same-address reload",
          "[cro-trace]") {
    Journal journal;
    {
        auto loading = journal.trace.BeginCroMutation(Process, Program, journal.table);
        CHECK(loading.Previous().empty());
        loading.Add(Image());
        loading.Commit();
    }
    const auto first = journal.Write(Code + 4, journal.table.get());
    REQUIRE(first.cro_revision);
    CHECK(first.cro_code_offset == 4);
    {
        auto unloading = journal.trace.BeginCroMutation(Process, Program, journal.table);
        REQUIRE(unloading.Previous().size() == 1);
        CHECK_FALSE(journal.Write(Code, journal.table.get()).cro_revision);
        unloading.Commit();
    }
    CHECK_FALSE(journal.Write(Code, journal.table.get()).cro_revision);
    {
        auto loading = journal.trace.BeginCroMutation(Process, Program, journal.table);
        loading.Add(Image(Module, 2));
        loading.Commit();
    }
    const auto second = journal.Write(Code + 4, journal.table.get());
    REQUIRE(second.cro_revision);
    CHECK(second.cro_revision->instance_id != first.cro_revision->instance_id);
    CHECK(second.cro_revision->revision_id != first.cro_revision->revision_id);
    CHECK(second.cro_revision->code_sha256[0] == 2);
    const auto prior = journal.trace.ReadCroRevision(first.cro_revision->epoch,
                                                     first.cro_revision->revision_id);
    REQUIRE(prior == first.cro_revision);
    CHECK(prior->code_sha256[0] == 1);
    CHECK(prior->file_sha256 == second.cro_revision->file_sha256);
}

TEST_CASE("CRO relink advances revisions without a store and an abandoned mutation withdraws its catalog",
          "[cro-trace]") {
    Journal journal;
    constexpr VAddr LinkedModule = Module + 0x2000;
    constexpr VAddr LinkedCode = Code + 0x2000;
    {
        auto loading = journal.trace.BeginCroMutation(Process, Program, journal.table);
        loading.Add(Image());
        loading.Add(Image(LinkedModule, 2));
        loading.Commit();
    }
    const auto stable = journal.Write(Code, journal.table.get()).cro_revision;
    const auto before = journal.Write(LinkedCode, journal.table.get()).cro_revision;
    REQUIRE(stable);
    REQUIRE(before);
    u64 intermediate_id = 0;
    for (const u8 byte : {u8{3}, u8{2}}) {
        auto linking = journal.trace.BeginCroMutation(Process, Program, journal.table);
        REQUIRE(linking.Previous().size() == 2);
        for (const auto& revision : linking.Previous()) {
            auto digest = revision->code_sha256;
            if (revision->module_address == LinkedModule) {
                if (byte == 2) {
                    CHECK(digest[0] == 3);
                    intermediate_id = revision->revision_id;
                }
                digest[0] = byte;
            }
            linking.Revalidate(revision, digest);
        }
        linking.Commit();
    }
    const auto after = journal.Write(LinkedCode, journal.table.get()).cro_revision;
    REQUIRE(after);
    CHECK(after->instance_id == before->instance_id);
    CHECK(after->code_sha256 == before->code_sha256);
    CHECK(after->file_sha256 == before->file_sha256);
    CHECK(before->revision_id < intermediate_id);
    CHECK(intermediate_id < after->revision_id);
    CHECK_FALSE(journal.trace.ReadCroRevision(after->epoch, intermediate_id));
    CHECK(journal.Write(Code, journal.table.get()).cro_revision == stable);

    const auto other_table = std::make_shared<Memory::PageTable>();
    {
        auto loading = journal.trace.BeginCroMutation(Process + 1, Program, other_table);
        loading.Add(Image());
        loading.Commit();
    }
    {
        auto failing = journal.trace.BeginCroMutation(Process, Program, journal.table);
        REQUIRE(failing.Previous().size() == 2);
        // Model an early loader return after a relocation but before successful completion.
        failing.Revalidate(failing.Previous().front(), {});
        CHECK_FALSE(journal.Write(Code, journal.table.get()).cro_revision);
        CHECK(journal.Write(Code, other_table.get(), Process + 1).cro_revision);
    }
    CHECK_FALSE(journal.Write(LinkedCode, journal.table.get()).cro_revision);
    CHECK(journal.Write(Code, other_table.get(), Process + 1).cro_revision);
    CHECK(journal.trace.ReadCroRevision(before->epoch, before->revision_id) == before);
}

TEST_CASE("CRO writes require verified scope and unique exact executable bounds", "[cro-trace]") {
    Journal journal;
    const auto other_table = std::make_shared<Memory::PageTable>();
    {
        auto loading = journal.trace.BeginCroMutation(Process, Program, journal.table);
        loading.Add(Image());
        auto invalid = Image();
        invalid.module_address = 0xfffff800;
        invalid.source_address = 0x100000;
        invalid.code_address = 0xfffff980;
        loading.Add(invalid); // The mapping would wrap the 32-bit address space.
        invalid = Image(Module + 0x1000);
        invalid.code_size = invalid.file_size;
        loading.Add(invalid); // Code would extend past the end of the file.
        loading.Commit();
    }
    CHECK_FALSE(journal.Write(Code - 1, journal.table.get()).cro_revision);
    CHECK(journal.Write(Code, journal.table.get()).cro_revision);
    CHECK(journal.Write(Code + CodeSize - 1, journal.table.get()).cro_revision);
    CHECK_FALSE(journal.Write(Code + CodeSize, journal.table.get()).cro_revision);
    CHECK_FALSE(journal.Write(0xfffff980, journal.table.get()).cro_revision);
    CHECK_FALSE(journal.Write(Code + 0x1000, journal.table.get()).cro_revision);
    CHECK_FALSE(journal.Write(Code, nullptr).cro_revision);
    CHECK_FALSE(journal.Write(Code, other_table.get()).cro_revision);
    CHECK_FALSE(journal.Write(Code, journal.table.get(), Process + 1).cro_revision);
    CHECK_FALSE(journal.Write(Code, journal.table.get(), Process, Program + 1).cro_revision);
    CHECK_FALSE(journal.Write(Code, journal.table.get(), Process, Program, 4 | 8).cro_revision);
    CHECK_FALSE(journal.Write(Code, journal.table.get(), Process, Program, 1 | 8).cro_revision);
    CHECK_FALSE(journal.Write(Code, journal.table.get(), Process, Program, 1 | 4).cro_revision);
    {
        auto loading = journal.trace.BeginCroMutation(Process, Program, journal.table);
        REQUIRE(loading.Previous().size() == 1);
        loading.Revalidate(loading.Previous().front(), loading.Previous().front()->code_sha256);
        loading.Add(Image(Module + 0x80, 2));
        loading.Commit();
    }
    CHECK(journal.Write(Code, journal.table.get()).cro_revision);
    CHECK_FALSE(journal.Write(Code + 0x80, journal.table.get()).cro_revision);
    CHECK(journal.Write(Code + CodeSize, journal.table.get()).cro_revision);
}

TEST_CASE("CRO revision retention follows the ring and its epoch", "[cro-trace]") {
    Journal journal;
    {
        auto loading = journal.trace.BeginCroMutation(Process, Program, journal.table);
        loading.Add(Image());
        loading.Commit();
    }
    const auto prior = journal.Write(Code, journal.table.get()).cro_revision;
    REQUIRE(prior);
    {
        auto unloading = journal.trace.BeginCroMutation(Process, Program, journal.table);
        unloading.Commit();
    }
    for (std::size_t i = 0; i < Core::CpuWriteTrace::Capacity - 1; ++i) {
        journal.Store(Code, journal.table.get());
    }
    CHECK(journal.trace.ReadCroRevision(prior->epoch, prior->revision_id) == prior);
    journal.Store(Code, journal.table.get());
    CHECK(journal.trace.Read(0, 0).oldest == 2);
    const auto retained = journal.trace.ReadObservations(0, 1);
    REQUIRE(retained.observations.size() == 1);
    CHECK(retained.oldest == 1);
    CHECK(std::get<Core::CpuWriteTrace::Event>(retained.observations.front().data).cro_revision ==
          prior);
    CHECK(journal.trace.ReadCroRevision(prior->epoch, prior->revision_id) == prior);
    for (std::size_t i = Core::CpuWriteTrace::Capacity;
         i < Core::CpuWriteTrace::ObservationCapacity; ++i) {
        journal.Store(Code, journal.table.get());
    }
    CHECK(journal.trace.ReadObservations(0, 0).oldest == 2);
    CHECK_FALSE(journal.trace.ReadCroRevision(prior->epoch, prior->revision_id));

    u64 new_epoch = 0;
    {
        auto loading = journal.trace.BeginCroMutation(Process, Program, journal.table);
        loading.Add(Image());
        new_epoch = journal.trace.NewEpoch();
        loading.Commit();
    }
    CHECK(new_epoch != prior->epoch);
    CHECK_FALSE(journal.trace.ReadCroRevision(prior->epoch, prior->revision_id));
    CHECK_FALSE(journal.Write(Code, journal.table.get()).cro_revision);
}

TEST_CASE("CRO catalog overflow leaves attribution unavailable", "[cro-trace]") {
    Journal journal;
    {
        auto loading = journal.trace.BeginCroMutation(Process, Program, journal.table);
        for (std::size_t i = 0; i <= Core::CroTrace::Capacity; ++i) {
            loading.Add(Image(Module + static_cast<u32>(i) * 0x1000));
        }
        loading.Commit();
    }
    CHECK_FALSE(journal.Write(Code, journal.table.get()).cro_revision);
}

TEST_CASE("CRO boundaries and CPU changes share a replay order without changing CPU sequences",
          "[cro-trace][observation-trace]") {
    using namespace Core;
    Journal journal;
    constexpr VAddr LinkedModule = Module + 0x2000;
    {
        auto loading = journal.trace.BeginCroMutation(Process, Program, journal.table,
                                                      CroOperation::Load, Module);
        loading.Add(Image());
        loading.Commit();
    }
    {
        auto loading = journal.trace.BeginCroMutation(Process, Program, journal.table,
                                                      CroOperation::Load, LinkedModule);
        for (const auto& revision : loading.Previous()) {
            loading.Revalidate(revision, revision->code_sha256);
        }
        loading.Add(Image(LinkedModule));
        loading.Commit();
    }
    CHECK(journal.Write(Code, journal.table.get()).sequence == 1);
    u64 intermediate_id = 0;
    for (const u8 hash : {u8{2}, u8{3}}) {
        auto linking = journal.trace.BeginCroMutation(Process, Program, journal.table,
                                                      CroOperation::Link, Module);
        REQUIRE(linking.Previous().size() == 2);
        for (const auto& revision : linking.Previous()) {
            auto digest = revision->code_sha256;
            if (revision->module_address == LinkedModule) {
                if (hash == 3) {
                    intermediate_id = revision->revision_id;
                }
                digest[0] = hash;
            }
            linking.Revalidate(revision, digest);
        }
        linking.Commit();
    }
    CHECK(journal.Write(Code, journal.table.get()).sequence == 2);

    const auto page = journal.trace.ReadObservations(0, 30);
    REQUIRE(page.observations.size() == 14);
    CHECK(page.oldest == 1);
    CHECK(page.newest == page.observations.size());
    CHECK(std::get<CpuWriteTrace::Event>(page.observations[6].data).sequence == 1);
    CHECK(std::get<CpuWriteTrace::Event>(page.observations[13].data).sequence == 2);
    for (const std::size_t begin_index : {0, 3, 7, 10}) {
        const auto& begin_observation = page.observations[begin_index];
        const auto& begin = std::get<CroBoundary>(begin_observation.data);
        const auto& change = std::get<CroBoundary>(page.observations[begin_index + 1].data);
        const auto& end = std::get<CroBoundary>(page.observations[begin_index + 2].data);
        CHECK(begin.operation_id == begin_observation.order);
        CHECK(change.operation_id == begin.operation_id);
        CHECK(end.operation_id == begin.operation_id);
        CHECK(begin.phase == CroBoundaryPhase::Begin);
        CHECK(change.phase == CroBoundaryPhase::Change);
        CHECK(end.phase == CroBoundaryPhase::End);
        CHECK(end.catalog == CroBoundaryCatalog::Published);
        CHECK(end.result == CroBoundaryResult::Success);
    }
    const auto& changed = std::get<CroBoundary>(page.observations[8].data);
    REQUIRE(changed.before);
    REQUIRE(changed.after);
    CHECK(changed.module_address == Module);
    CHECK(changed.change == CroBoundaryChange::Revised);
    CHECK(changed.before->module_address == LinkedModule);
    CHECK(changed.after->revision_id == intermediate_id);
    CHECK(journal.trace.ReadCroRevision(page.epoch, intermediate_id) == changed.after);
    const auto replay = journal.trace.ReadObservations(page.observations[7].order, 2);
    REQUIRE(replay.observations.size() == 2);
    CHECK(replay.observations[0].order == page.observations[8].order);
    CHECK(replay.observations[1].order == page.observations[9].order);
    CHECK(replay.newest == page.newest);
}

TEST_CASE("CRO boundary failure, unload and abandoned publication remain distinct",
          "[cro-trace][observation-trace]") {
    using namespace Core;
    Journal journal;
    const auto load = [&] {
        auto loading = journal.trace.BeginCroMutation(Process, Program, journal.table,
                                                      CroOperation::Load, Module);
        loading.Add(Image());
        loading.Commit();
    };
    load();
    {
        auto unlinking = journal.trace.BeginCroMutation(Process, Program, journal.table,
                                                        CroOperation::Unlink, Module);
        const auto event = journal.Write(Code, journal.table.get());
        CHECK_FALSE(event.cro_revision);
        unlinking.Finish(CroBoundaryResult::Failure);
    }
    load();
    {
        auto unloading = journal.trace.BeginCroMutation(Process, Program, journal.table,
                                                         CroOperation::Unload, Module);
        unloading.Commit();
    }
    {
        auto abandoned = journal.trace.BeginCroMutation(Process, Program, journal.table,
                                                         CroOperation::Load, Module);
        abandoned.Add(Image());
    }
    const auto page = journal.trace.ReadObservations(0, 30);
    REQUIRE(page.observations.size() == 15);
    const auto& withdrawn = std::get<CroBoundary>(page.observations[5].data);
    CHECK(withdrawn.change == CroBoundaryChange::Withdrawn);
    CHECK(withdrawn.before);
    CHECK_FALSE(withdrawn.after);
    const auto& failed = std::get<CroBoundary>(page.observations[6].data);
    CHECK(failed.phase == CroBoundaryPhase::End);
    CHECK(failed.result == CroBoundaryResult::Failure);
    CHECK(failed.catalog == CroBoundaryCatalog::Unknown);
    const auto& removed = std::get<CroBoundary>(page.observations[11].data);
    CHECK(removed.change == CroBoundaryChange::Removed);
    REQUIRE(removed.before);
    CHECK_FALSE(removed.after);
    CHECK(journal.trace.ReadCroRevision(page.epoch, removed.before->revision_id) == removed.before);
    const auto& unknown = std::get<CroBoundary>(page.observations[14].data);
    CHECK(unknown.result == CroBoundaryResult::Unknown);
    CHECK(unknown.phase == CroBoundaryPhase::End);
}

TEST_CASE("Observation replay exposes overflow and epoch reset independently of CPU retention",
          "[cro-trace][observation-trace]") {
    using namespace Core;
    Journal journal;
    {
        auto loading = journal.trace.BeginCroMutation(Process, Program, journal.table,
                                                      CroOperation::Load, Module);
        loading.Add(Image());
        loading.Commit();
    }
    const auto loaded = journal.trace.ReadObservations(0, 3);
    REQUIRE(loaded.observations.size() == 3);
    const auto revision = std::get<CroBoundary>(loaded.observations[1].data).after;
    REQUIRE(revision);
    {
        auto unloading = journal.trace.BeginCroMutation(Process, Program, journal.table,
                                                         CroOperation::Unload, Module);
        unloading.Commit();
    }
    for (std::size_t i = 0; i < CpuWriteTrace::ObservationCapacity / 2 + 1; ++i) {
        auto linking = journal.trace.BeginCroMutation(Process, Program, journal.table,
                                                      CroOperation::Link, Module);
        linking.Commit();
    }
    CHECK_FALSE(journal.trace.ReadCroRevision(loaded.epoch, revision->revision_id));
    CHECK(journal.trace.Read(0, 1).events.empty());
    const auto page = journal.trace.ReadObservations(0, CpuWriteTrace::ObservationCapacity + 1);
    REQUIRE(page.observations.size() == CpuWriteTrace::ObservationCapacity);
    CHECK(page.oldest == 9);
    CHECK(page.observations.front().order == page.oldest);
    CHECK(page.observations.back().order == page.newest);
    CHECK(journal.trace.ReadObservations(page.newest, 5).observations.empty());
    {
        auto abandoned = journal.trace.BeginCroMutation(Process, Program, journal.table,
                                                         CroOperation::Load, Module);
        const u64 epoch = journal.trace.NewEpoch();
        abandoned.Commit(); // A completion from the old epoch cannot cross the reset.
        const auto reset = journal.trace.ReadObservations(0, 5);
        CHECK(reset.epoch == epoch);
        CHECK(reset.epoch_base == page.newest + 1);
        CHECK(reset.observations.empty());
    }
    CHECK(journal.Write(Code, journal.table.get()).sequence == 1);
    const auto reset = journal.trace.ReadObservations(0, 5);
    REQUIRE(reset.observations.size() == 1);
    CHECK(reset.observations.front().order == reset.epoch_base + 1);
}

TEST_CASE("CRO file and executable snapshots hash exact bytes on the owning mapping",
          "[cro-trace][memory]") {
    constexpr VAddr Source = 0x8000000;
    constexpr u32 MapSize = 2 * Memory::LIME3DS_PAGE_SIZE;
    constexpr u32 FileSize = 0x1234;
    constexpr u32 TableOffset = 0x180;
    constexpr u32 TextOffset = 0x11f0;
    constexpr Core::CroSha256 file_digest{
        0x91, 0xef, 0x51, 0xb3, 0xd9, 0x81, 0x6f, 0x44, 0xcb, 0xa6, 0x93, 0x1c, 0x5b, 0x79, 0x3f,
        0xe6, 0x66, 0xf3, 0xc4, 0x99, 0x46, 0x64, 0x97, 0x17, 0xe2, 0xec, 0x0c, 0xb2, 0x3a, 0x3d,
        0x5f, 0x93};
    constexpr Core::CroSha256 code_digest{
        0xba, 0x78, 0x16, 0xbf, 0x8f, 0x01, 0xcf, 0xea, 0x41, 0x41, 0x40, 0xde, 0x5d, 0xae, 0x22,
        0x23, 0xb0, 0x03, 0x61, 0xa3, 0x96, 0x17, 0x7a, 0x9c, 0xb4, 0x10, 0xff, 0x61, 0xf2, 0x00,
        0x15, 0xad};

    Core::Timing timing(1, 100);
    Core::System system;
    Memory::MemorySystem memory{system};
    Kernel::KernelSystem kernel(
        memory, timing, [] {}, Kernel::MemoryMode::Prod, 1,
        Kernel::New3dsHwCapabilities{false, false, Kernel::New3dsMemoryMode::Legacy});
    Kernel::Process process(kernel);
    MemoryRef first{std::make_shared<BufferMem>(Memory::LIME3DS_PAGE_SIZE)};
    MemoryRef second{std::make_shared<BufferMem>(Memory::LIME3DS_PAGE_SIZE)};
    std::fill_n(first.GetPtr(), first.GetSize(), 0xa5);
    std::fill_n(second.GetPtr(), second.GetSize(), 0xa5);
    auto write32 = [&](u32 offset, u32 value) {
        const u32_le le = value;
        std::memcpy(first.GetPtr() + offset, &le, sizeof(le));
    };
    write32(0x90, FileSize);
    REQUIRE(process.vm_manager.MapBackingMemory(Source, first, Memory::LIME3DS_PAGE_SIZE,
                                                 Kernel::MemoryState::Private).Succeeded());
    REQUIRE(process.vm_manager.MapBackingMemory(Source + Memory::LIME3DS_PAGE_SIZE, second,
                                                 Memory::LIME3DS_PAGE_SIZE,
                                                 Kernel::MemoryState::Private).Succeeded());
    REQUIRE(process.vm_manager.ReprotectRange(Source, MapSize,
                                               Kernel::VMAPermission::ReadWrite).IsSuccess());
    REQUIRE(process.Map(Module, Source, MapSize, Kernel::VMAPermission::Read, true).IsSuccess());

    Service::LDR::CROHelper cro(Module, process, system);
    auto input = cro.ReadTraceInput(Source, MapSize);
    REQUIRE(input);
    CHECK(input->file_size == FileSize);
    CHECK(input->file_sha256 == file_digest);
    CHECK_FALSE(cro.ReadTraceInput(Source, FileSize - 1));
    CHECK_FALSE(cro.ReadTraceInput(Source + Memory::LIME3DS_PAGE_SIZE, MapSize));

    // Build the post-rebase header and its first code segment in the shared backing.
    write32(0x80, 0x304f5243);
    write32(0x98, MapSize);
    write32(0xc8, Module + TableOffset);
    write32(0xcc, 1);
    write32(TableOffset, Module + TextOffset);
    write32(TableOffset + 4, 3);
    write32(TableOffset + 8, 0);
    std::memcpy(second.GetPtr() + (TextOffset - Memory::LIME3DS_PAGE_SIZE), "abc", 3);
    CHECK_FALSE(cro.ReadTraceCode(*input));
    REQUIRE(process.vm_manager.ReprotectRange(Module + Memory::LIME3DS_PAGE_SIZE,
                                               Memory::LIME3DS_PAGE_SIZE,
                                               Kernel::VMAPermission::ReadExecute).IsSuccess());
    REQUIRE(cro.ReadTraceCode(*input));
    CHECK(input->code_address == Module + TextOffset);
    CHECK(input->code_size == 3);
    CHECK(input->code_sha256 == code_digest);
    CHECK(input->file_sha256 == file_digest);

    SECTION("changing an executable byte changes the effective hash only") {
        second.GetPtr()[TextOffset - Memory::LIME3DS_PAGE_SIZE] = 'z';
        REQUIRE(cro.ReadTraceCode(*input));
        CHECK(input->code_sha256 != code_digest);
        CHECK(input->file_sha256 == file_digest);
    }
    SECTION("a segment beyond the file is rejected even in RX padding") {
        write32(TableOffset, Module + FileSize);
        CHECK_FALSE(cro.ReadTraceCode(*input));
    }
    SECTION("overflowing segment table and code ranges are rejected") {
        write32(0xcc, 0xffffffff);
        CHECK_FALSE(cro.ReadTraceCode(*input));
        write32(0xcc, 1);
        write32(TableOffset + 4, 0xffffffff);
        CHECK_FALSE(cro.ReadTraceCode(*input));
    }
    SECTION("losing a source alias invalidates the snapshot") {
        REQUIRE(process.vm_manager.UnmapRange(Source, MapSize).IsSuccess());
        CHECK_FALSE(cro.ReadTraceCode(*input));
    }
    SECTION("untrusted module name bytes cannot substitute for executable memory") {
        constexpr char name[] = "Battle.cro";
        write32(0xc0, Module + 0x150);
        write32(0xc4, sizeof(name));
        std::memcpy(first.GetPtr() + 0x150, name, sizeof(name));
        write32(TableOffset + 4, 0);
        CHECK_FALSE(cro.ReadTraceCode(*input));
    }
}
