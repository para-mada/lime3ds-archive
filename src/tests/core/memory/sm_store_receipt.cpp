// Copyright 2026 LimoMada3DS contributors
// Licensed under GPLv2 or any later version

#include <algorithm>
#include <cstring>
#include <string_view>
#include <catch2/catch_test_macros.hpp>
#include "core/arm/cpu_write_trace.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/hle/kernel/process.h"

namespace {

constexpr u64 Program = 0x0004000000175e00;
constexpr VAddr Module = 0x6ac000;
constexpr VAddr Code = 0x6ac180;
constexpr VAddr BattlePage = 0x30002000;
constexpr VAddr BattleHp = 0x30002778;
constexpr VAddr Object = BattleHp - 16;
constexpr VAddr SourcePage = 0x3002d000;
constexpr VAddr Source = 0x3002df80;
constexpr VAddr OtherSource = 0x3002ee00;
constexpr u32 InitOffset = 0x603a4;
constexpr u32 DamageOffset = 0x8e57c;
constexpr u32 ZeroOffset = 0x8e588;

Core::CroSha256 Digest(std::string_view hex) {
    Core::CroSha256 result;
    for (std::size_t i = 0; i < result.size(); ++i) {
        const auto hi = hex[i * 2];
        const auto lo = hex[i * 2 + 1];
        result[i] = static_cast<u8>((hi <= '9' ? hi - '0' : hi - 'a' + 10) * 16 +
                                    (lo <= '9' ? lo - '0' : lo - 'a' + 10));
    }
    return result;
}

const auto MainText = Digest("77babbaa56a48eb9cb36ae313698073a3619822f6f688cebb1ba75e7b0ed9f74");
const auto CroFile = Digest("d1bbea341a2525e424ea7a1263f84af0a2695997e877284d59dda1d36f50cd8b");
const auto DamageText = Digest("6a76faa2e1d008a321f9b85d498c79fcbb5b3d3c0d7537a97597cdc020160a54");
const auto InitText = Digest("3c01f197423019fd50771c8e14450a570ac7eba5619583964c341c9d42791599");

void Set16(u8* bytes, u16 value) {
    bytes[0] = static_cast<u8>(value);
    bytes[1] = static_cast<u8>(value >> 8);
}

void Set32(u8* bytes, u32 value) {
    Set16(bytes, static_cast<u16>(value));
    Set16(bytes + 2, static_cast<u16>(value >> 16));
}

std::array<u8, 232> EncryptedPk7(u16 species, bool zero_identity = false, u32 pid = 0x87654321) {
    std::array<u8, 232> raw{};
    // Shuffle 9 stores block A in the final physical block. A zero EC uses block zero.
    const u32 ec = zero_identity ? 0 : 0x12352210;
    REQUIRE((zero_identity || (((ec >> 13) & 31) % 24) == 9));
    const std::size_t block = zero_identity ? 8 : 176;
    const u16 tid = zero_identity ? 0 : 123;
    const u16 sid = zero_identity ? 0 : 456;
    if (zero_identity) {
        pid = 0;
    }
    Set32(raw.data(), ec);
    Set16(raw.data() + block, species);
    Set16(raw.data() + block + 4, tid);
    Set16(raw.data() + block + 6, sid);
    Set32(raw.data() + block + 16, pid);
    // A separate block has a nonzero word, so checksum validation must decrypt all blocks.
    Set16(raw.data() + (zero_identity ? 176 : 8), 13);
    Set16(raw.data() + 6, static_cast<u16>(species + tid + sid + u16(pid) + (pid >> 16) + 13));
    u32 seed = ec;
    for (std::size_t i = 8; i < raw.size(); i += 2) {
        seed = (seed * 0x41c64e6d) + 0x6073;
        raw[i] ^= static_cast<u8>(seed >> 16);
        raw[i + 1] ^= static_cast<u8>(seed >> 24);
    }
    return raw;
}

struct Fixture {
    Core::Timing timing{1, 100};
    Core::System system;
    Memory::MemorySystem memory{system};
    Kernel::KernelSystem kernel{
        memory, timing, [] {}, Kernel::MemoryMode::Prod, 1,
        Kernel::New3dsHwCapabilities{false, false, Kernel::New3dsMemoryMode::Legacy}};
    std::shared_ptr<Kernel::Process> process =
        kernel.CreateProcess(kernel.CreateCodeSet("Synthetic SM fixture", Program));
    Core::CpuWriteTrace trace{{BattleHp}, true};
    MemoryRef object{std::make_shared<BufferMem>(Memory::LIME3DS_PAGE_SIZE)};
    MemoryRef source{std::make_shared<BufferMem>(2 * Memory::LIME3DS_PAGE_SIZE)};

    Fixture() {
        REQUIRE(process->vm_manager
                    .MapBackingMemory(BattlePage, object, Memory::LIME3DS_PAGE_SIZE,
                                      Kernel::MemoryState::Continuous)
                    .Succeeded());
        REQUIRE(process->vm_manager
                    .MapBackingMemory(SourcePage, source, 2 * Memory::LIME3DS_PAGE_SIZE,
                                      Kernel::MemoryState::Continuous)
                    .Succeeded());
        Set32(Field(0), Source);
        Set16(Field(12), 25);
        Set16(Field(14), 60);
        Set16(Field(16), 40);
        Set16(Field(18), 234);
        *Field(25) = 3;
        SetPk7(Source, EncryptedPk7(25));
        trace.BindRuntimeIdentity(trace.Read(0, 0).epoch, Program, MainText);
        Install(DamageText);
    }

    u8* Field(u32 offset) {
        return object.GetPtr() + (Object - BattlePage + offset);
    }

    u8* Pk7(VAddr address) {
        return source.GetPtr() + (address - SourcePage + 0x40);
    }

    void SetPk7(VAddr address, const std::array<u8, 232>& raw) {
        std::ranges::copy(raw, Pk7(address));
    }

    void Install(const Core::CroSha256& code, const Core::CroSha256& file = CroFile) {
        auto mapping =
            trace.BeginCroMutation(process->process_id, Program, process->vm_manager.page_table);
        Core::CroRevision revision{};
        revision.source_address = 0x08000000;
        revision.module_address = Module;
        revision.code_address = Code;
        revision.file_size = 1'273'856;
        revision.mapped_size = 1'273'856;
        revision.code_size = 1'014'724;
        revision.file_sha256 = file;
        revision.code_sha256 = code;
        mapping.Add(revision);
        mapping.Commit();
    }

    template <typename During>
    Core::CpuWriteTrace::Event StoreWith(u16 hp, During during, u32 offset = DamageOffset,
                                        u16 operand = 0xffff) {
        const auto cursor = trace.Read(0, 0).newest;
        const auto read = [&](u32) {
            return static_cast<u16>(u16{Field(16)[0]} | (u16{Field(16)[1]} << 8));
        };
        const auto table = process->vm_manager.page_table;
        REQUIRE(trace.Observe(
            0, BattleHp, 2, read,
            [&] {
                during();
                Set16(Field(16), hp);
                return true;
            },
            {Code + offset, process->process_id, 1, 13, Program}, table.get(),
            operand == 0xffff ? hp : operand, process.get()));
        const auto page = trace.Read(cursor, 1);
        REQUIRE(page.events.size() == 1);
        return page.events.front();
    }

    Core::CpuWriteTrace::Event Store(u16 hp, u32 offset = DamageOffset) {
        return StoreWith(hp, [] {}, offset);
    }
};

} // namespace

TEST_CASE("SM receipt keeps a locally stable PK7, exact operand and per-field item evidence",
          "[sm-receipt]") {
    Fixture fixture;
    const auto event = fixture.Store(8);
    REQUIRE(event.sm_receipt);
    const auto& receipt = *event.sm_receipt;
    CHECK(receipt.flags == (Core::SmOperandVerified | Core::SmObjectStable | Core::SmRawPk7Stable |
                            Core::SmPk7ChecksumValid | Core::SmIdentityDecoded |
                            Core::SmHeldItemStable | Core::SmSpeciesStable | Core::SmMaxHpStable |
                            Core::SmSlotStable));
    CHECK(receipt.store_kind == Core::SmStoreKind::DamageHp);
    CHECK(receipt.stored_value == 8);
    CHECK(receipt.object_address == Object);
    CHECK(receipt.source_address == Source);
    CHECK(receipt.pk7_address == Source + 0x40);
    CHECK(receipt.object_species == 25);
    CHECK(receipt.object_max_hp == 60);
    CHECK(receipt.held_item == 234);
    CHECK(receipt.slot == 3);
    CHECK(receipt.ec == 0x12352210);
    CHECK(receipt.pid == 0x87654321);
    CHECK(receipt.tid == 123);
    CHECK(receipt.sid == 456);
    CHECK(receipt.raw_pk7 == EncryptedPk7(25));
    const auto zero = fixture.Store(0, ZeroOffset);
    REQUIRE(zero.sm_receipt);
    CHECK(zero.sm_receipt->store_kind == Core::SmStoreKind::ZeroHp);
    CHECK(zero.sm_receipt->held_item == 234);
    const auto page = fixture.trace.ReadObservations(0, 10);
    REQUIRE(page.observations.size() == 2);
    CHECK(std::get<Core::CpuWriteTrace::Event>(page.observations[0].data).sm_receipt ==
          event.sm_receipt);
}

TEST_CASE("SM initial HP captures no item and accepts valid zero identity components", "[sm-receipt]") {
    Fixture fixture;
    fixture.Install(InitText);
    fixture.SetPk7(Source, EncryptedPk7(25, true));
    const auto event = fixture.Store(32, InitOffset);
    REQUIRE(event.sm_receipt);
    CHECK(event.sm_receipt->store_kind == Core::SmStoreKind::InitializeHp);
    CHECK((event.sm_receipt->flags & Core::SmIdentityDecoded) != 0);
    CHECK((event.sm_receipt->flags & Core::SmHeldItemStable) == 0);
    CHECK(event.sm_receipt->ec == 0);
    CHECK(event.sm_receipt->pid == 0);
    CHECK(event.sm_receipt->tid == 0);
    CHECK(event.sm_receipt->sid == 0);
}

TEST_CASE("SM receipt keeps corrupt raw data and withdraws unstable evidence by field",
          "[sm-receipt]") {
    Fixture fixture;
    SECTION("checksum corruption") {
        fixture.Pk7(Source)[13] ^= 1;
        const auto event = fixture.Store(32);
        REQUIRE(event.sm_receipt);
        CHECK(event.sm_receipt->raw_pk7[13] == fixture.Pk7(Source)[13]);
        CHECK((event.sm_receipt->flags & Core::SmRawPk7Stable) != 0);
        CHECK((event.sm_receipt->flags & (Core::SmPk7ChecksumValid | Core::SmIdentityDecoded)) == 0);
    }
    SECTION("PK7 changes at the same location") {
        const auto event = fixture.StoreWith(32, [&] { fixture.Pk7(Source)[11] ^= 1; });
        REQUIRE(event.sm_receipt);
        CHECK((event.sm_receipt->flags & Core::SmObjectStable) != 0);
        CHECK((event.sm_receipt->flags & Core::SmRawPk7Stable) == 0);
    }
    SECTION("held item changes while the identity is stable") {
        const auto event = fixture.StoreWith(32, [&] { Set16(fixture.Field(18), 0); });
        REQUIRE(event.sm_receipt);
        CHECK((event.sm_receipt->flags & Core::SmIdentityDecoded) != 0);
        CHECK((event.sm_receipt->flags & Core::SmHeldItemStable) == 0);
    }
    SECTION("the actual operand disagrees with the postimage") {
        const auto event = fixture.StoreWith(32, [] {}, DamageOffset, 33);
        REQUIRE(event.sm_receipt);
        CHECK(event.sm_receipt->stored_value == 33);
        CHECK(event.sm_receipt->flags == 0);
    }
}

TEST_CASE("SM receipts distinguish invalid source, inconsistent species and a stable source copy",
          "[sm-receipt]") {
    Fixture fixture;
    SECTION("overflow or unmapped source") {
        Set32(fixture.Field(0), 0xfffffffc);
        const auto event = fixture.Store(32);
        REQUIRE(event.sm_receipt);
        CHECK((event.sm_receipt->flags & Core::SmRawPk7Stable) == 0);
    }
    SECTION("the PK7 maps but the source header does not") {
        const VAddr unmapped_source = SourcePage + 0xfc0;
        fixture.SetPk7(unmapped_source, EncryptedPk7(25));
        Set32(fixture.Field(0), unmapped_source);
        REQUIRE(fixture.process->vm_manager
                    .UnmapRange(SourcePage, Memory::LIME3DS_PAGE_SIZE)
                    .IsSuccess());
        const auto event = fixture.Store(32);
        REQUIRE(event.sm_receipt);
        CHECK((event.sm_receipt->flags & Core::SmRawPk7Stable) == 0);
    }
    SECTION("a valid checksum does not link a conflicting species to the object") {
        fixture.SetPk7(Source, EncryptedPk7(26));
        const auto event = fixture.Store(32);
        REQUIRE(event.sm_receipt);
        CHECK((event.sm_receipt->flags & Core::SmPk7ChecksumValid) != 0);
        CHECK((event.sm_receipt->flags & Core::SmIdentityDecoded) == 0);
    }
    SECTION("changing the pointer to identical PK7 bytes invalidates the local object sample") {
        fixture.SetPk7(OtherSource, EncryptedPk7(25));
        const auto event = fixture.StoreWith(32, [&] { Set32(fixture.Field(0), OtherSource); });
        REQUIRE(event.sm_receipt);
        CHECK(event.sm_receipt->flags == Core::SmOperandVerified);
    }
    SECTION("a different coherent source reports its own identity") {
        fixture.SetPk7(OtherSource, EncryptedPk7(25, false, 12345));
        Set32(fixture.Field(0), OtherSource);
        const auto event = fixture.Store(32);
        REQUIRE(event.sm_receipt);
        CHECK(event.sm_receipt->source_address == OtherSource);
        CHECK(event.sm_receipt->pid == 12345);
    }
    SECTION("replacing the object backing with byte-for-byte copies withdraws the sample") {
        const auto event = fixture.StoreWith(32, [&] {
            MemoryRef replacement{std::make_shared<BufferMem>(Memory::LIME3DS_PAGE_SIZE)};
            std::memcpy(replacement.GetPtr(), fixture.object.GetPtr(), replacement.GetSize());
            REQUIRE(fixture.process->vm_manager
                        .UnmapRange(BattlePage, Memory::LIME3DS_PAGE_SIZE)
                        .IsSuccess());
            REQUIRE(fixture.process->vm_manager
                        .MapBackingMemory(BattlePage, replacement, Memory::LIME3DS_PAGE_SIZE,
                                          Kernel::MemoryState::Continuous)
                        .Succeeded());
            fixture.object = replacement;
        });
        REQUIRE(event.sm_receipt);
        CHECK(event.sm_receipt->flags == Core::SmOperandVerified);
    }
}

TEST_CASE("SM receipt profile fails closed across runtime, revision, process and fields",
          "[sm-receipt]") {
    Fixture fixture;
    const auto epoch = fixture.trace.Read(0, 0).epoch;
    SECTION("unexpected CRO input digest") {
        fixture.Install(DamageText, {});
    }
    SECTION("unexpected executable revision") {
        fixture.Install({});
    }
    SECTION("unexpected main text") {
        fixture.trace.BindRuntimeIdentity(epoch, Program, {});
        CHECK_FALSE(fixture.trace.ReadObservations(0, 0).sm_receipts_enabled);
    }
    SECTION("a prior runtime binding cannot authorize a new epoch") {
        fixture.trace.NewEpoch();
        fixture.trace.BindRuntimeIdentity(epoch, Program, MainText);
        fixture.Install(DamageText);
        CHECK_FALSE(fixture.trace.ReadObservations(0, 0).sm_receipts_enabled);
    }
    SECTION("another program's runtime") {
        fixture.trace.BindRuntimeIdentity(epoch, Program + 1, MainText);
    }
    CHECK_FALSE(fixture.Store(32).sm_receipt);
}

TEST_CASE("SM receipt refuses a foreign page table and a nonprofile field", "[sm-receipt]") {
    Fixture fixture;
    const auto foreign = std::make_shared<Memory::PageTable>();
    const Core::CpuWriteContext context{Code + DamageOffset, fixture.process->process_id, 1, 13,
                                       Program};
    REQUIRE_FALSE(Core::SmStoreReceiptCapture::Begin(
        *fixture.process, *foreign, context, Core::CroRevision{}, BattleHp, BattleHp, 2, 32));
    REQUIRE(fixture.trace.Observe(0, BattleHp, 2,
                                  [&](u32) -> u16 { return *fixture.Field(25); },
                                  [&] { *fixture.Field(25) = 0; return true; }, context,
                                  foreign.get(), 32, fixture.process.get()));
    const auto page = fixture.trace.Read(0, 1);
    REQUIRE(page.events.size() == 1);
    CHECK_FALSE(page.events[0].cro_revision);
    CHECK_FALSE(page.events[0].sm_receipt);

    const auto recognized = fixture.Store(32).cro_revision;
    REQUIRE(recognized);
    const auto table = fixture.process->vm_manager.page_table;
    CHECK_FALSE(Core::SmStoreReceiptCapture::Begin(
        *fixture.process, *table, context, *recognized, BattleHp + 2, BattleHp + 2, 2, 32));
    CHECK_FALSE(Core::SmStoreReceiptCapture::Begin(
        *fixture.process, *table, context, *recognized, BattleHp, BattleHp, 4, 32));
    auto foreign_context = context;
    ++foreign_context.process;
    CHECK_FALSE(Core::SmStoreReceiptCapture::Begin(
        *fixture.process, *table, foreign_context, *recognized, BattleHp, BattleHp, 2, 32));
}
