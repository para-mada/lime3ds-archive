#include <array>
#include <thread>
#include <catch2/catch_test_macros.hpp>
#include <dynarmic/interface/A32/a32.h>
#include <dynarmic/interface/exclusive_monitor.h>
#include "core/arm/cpu_write_trace.h"
#ifdef MADALIME_TRACE_LOCATION_CALLBACKS
#include "core/arm/dynarmic/cpu_write_location.h"
#endif

namespace {
class TraceMemory final : public Dynarmic::A32::UserCallbacks {
public:
    explicit TraceMemory(std::vector<u32> fields = {0x1000, 0xffe}) : trace(std::move(fields)) {}
    Core::CpuWriteTrace trace;
    std::array<u8, 0x2000> bytes{};
    std::vector<u32> code{0xe1c100b0, 0xe1c120b0, 0xeafffffe}; // STRH r0,[r1]; STRH r2,[r1]; B .
    u64 ticks = 20;
    bool unexpected = false;
    Dynarmic::A32::Jit* jit = nullptr;
    std::optional<u32> MemoryReadCode(u32 address) override {
        return address / 4 < code.size() ? code[address / 4] : 0xeafffffe;
    }
    u8 MemoryRead8(u32 address) override { return bytes.at(address); }
    u16 MemoryRead16(u32 address) override { return MemoryRead8(address) | (u16{MemoryRead8(address + 1)} << 8); }
    u32 MemoryRead32(u32 address) override { return MemoryRead16(address) | (u32{MemoryRead16(address + 2)} << 16); }
    u64 MemoryRead64(u32 address) override { return MemoryRead32(address) | (u64{MemoryRead32(address + 4)} << 32); }
    void Store(u32 address, u64 value, u16 width, Core::CpuWriteContext context = {}) {
        trace.Observe(0, address, width, [&](u32 field) { return MemoryRead16(field); }, [&] {
            for (u16 i = 0; i < width; ++i) bytes.at(address + i) = static_cast<u8>(value >> (8 * i));
            return true;
        }, context);
    }
    void MemoryWrite8(u32 address, u8 value) override { Store(address, value, 1); }
    void MemoryWrite16(u32 address, u16 value) override { Store(address, value, 2); }
    void MemoryWrite32(u32 address, u32 value) override { Store(address, value, 4); }
    void MemoryWrite64(u32 address, u64 value) override { Store(address, value, 8); }
    bool MemoryWriteExclusive32(u32 address, u32 value, u32 expected) override {
        if (MemoryRead32(address) != expected) return false;
        Store(address, value, 4);
        return true;
    }
#ifdef MADALIME_TRACE_LOCATION_CALLBACKS
    template <typename T>
    static void LocatedWrite(void* self, u32 address, T value, u64 descriptor) {
        const auto location = Core::DecodeCpuWriteLocation(descriptor);
        Core::CpuWriteContext context;
        context.pc = location.pc;
        context.flags = 1 | 8 | (location.thumb ? 2 : 0);
        static_cast<TraceMemory*>(self)->Store(address, value, sizeof(T), context);
    }
    void EnableLocations(Dynarmic::A32::UserConfig& config) {
        config.write_location_callbacks.context = this;
        config.write_location_callbacks.write8 = &LocatedWrite<u8>;
        config.write_location_callbacks.write16 = &LocatedWrite<u16>;
        config.write_location_callbacks.write32 = &LocatedWrite<u32>;
        config.write_location_callbacks.write64 = &LocatedWrite<u64>;
    }
#endif
    void Stop() { unexpected = true; jit->HaltExecution(); }
    void InterpreterFallback(u32, std::size_t) override { Stop(); }
    void CallSVC(u32) override { Stop(); }
    void ExceptionRaised(u32, Dynarmic::A32::Exception) override { Stop(); }
    void AddTicks(u64 used) override { ticks = used >= ticks ? 0 : ticks - used; }
    u64 GetTicksRemaining() override { return ticks; }
};
}

TEST_CASE("CPU trace observes zero and recovery inside one JIT run", "[cpu-write-trace]") {
    TraceMemory memory;
    memory.bytes[0x1000] = 25;
    memory.trace.NewEpoch();
    Dynarmic::A32::UserConfig config;
    config.callbacks = &memory;
    config.page_table = nullptr; // Same diagnostic policy as ARM_Dynarmic::MakeJit.
    Dynarmic::A32::Jit jit{config};
    memory.jit = &jit;
    jit.Regs()[0] = 0;
    jit.Regs()[1] = 0x1000;
    jit.Regs()[2] = 25;
    jit.Run();
    REQUIRE_FALSE(memory.unexpected);
    const auto page = memory.trace.Read(0, 30);
    REQUIRE(page.events.size() == 2);
    CHECK(page.events[0].before == 25);
    CHECK(page.events[0].after == 0);
    CHECK(page.events[1].before == 0);
    CHECK(page.events[1].after == 25);
    CHECK(memory.MemoryRead16(0x1000) == 25);
}

TEST_CASE("CPU trace covers overlapping widths and rejects failed stores", "[cpu-write-trace]") {
    TraceMemory memory;
    SECTION("byte at high half of field") {
        memory.MemoryWrite8(0x1001, 1);
        const auto page = memory.trace.Read(0, 30);
        REQUIRE(page.events.size() == 1);
        CHECK(page.events[0].after == 256);
    }
    SECTION("wide unaligned write crossing a page overlaps two fields") {
        memory.MemoryWrite64(0xffb, 0x0102030405060708ULL);
        const auto page = memory.trace.Read(0, 30);
        REQUIRE(page.events.size() == 2);
        CHECK(memory.MemoryRead16(0xffe) == 0x0405);
        CHECK(memory.MemoryRead16(0x1000) == 0x0203);
    }
    SECTION("failed exclusive comparison produces no event") {
        const bool written = memory.trace.Observe(0, 0x1000, 2,
            [&](u32 address) { return memory.MemoryRead16(address); }, [] { return false; });
        CHECK_FALSE(written);
        CHECK(memory.trace.Read(0, 30).events.empty());
    }
}

TEST_CASE("CPU trace exposes ring loss and resets epochs without rewinding", "[cpu-write-trace]") {
    Core::CpuWriteTrace trace{{0x1000}};
    u16 value = 0;
    for (std::size_t i = 0; i < Core::CpuWriteTrace::Capacity + 5; ++i)
        trace.Observe(0, 0x1000, 2, [&](u32) { return value; }, [&] { ++value; return true; });
    const auto old = trace.Read(0, 30);
    CHECK(old.oldest == 6);
    REQUIRE(old.events.size() == 30);
    CHECK(old.events.front().sequence == 6);
    CHECK(trace.Read(old.newest, 30).events.empty());
    trace.NewEpoch();
    const auto empty = trace.Read(0, 30);
    CHECK(empty.epoch == old.epoch + 1);
    CHECK(empty.oldest == 0);
    CHECK(empty.newest == old.newest);
    CHECK(empty.events.empty());
    trace.Observe(1, 0x1000, 2, [&](u32) { return value; }, [&] { ++value; return true; });
    const auto next = trace.Read(0, 30);
    REQUIRE(next.events.size() == 1);
    CHECK(next.oldest == old.newest + 1);
    CHECK(next.events[0].core == 1);
}

TEST_CASE("CPU trace serializes observed stores across cores", "[cpu-write-trace]") {
    Core::CpuWriteTrace trace{{0x1000}};
    u16 value = 0;
    const auto run = [&](u32 core) {
        for (int i = 0; i < 100; ++i)
            trace.Observe(core, 0x1000, 2, [&](u32) { return value; }, [&] { ++value; return true; });
    };
    std::thread first{run, 0};
    std::thread second{run, 1};
    first.join();
    second.join();
    const auto page = trace.Read(0, 300);
    REQUIRE(page.events.size() == 200);
    CHECK(value == 200);
    for (std::size_t i = 1; i < page.events.size(); ++i)
        CHECK(page.events[i].before == page.events[i - 1].after);
}

TEST_CASE("CPU trace configuration is bounded and explicit", "[cpu-write-trace]") {
    CHECK(Core::CpuWriteTrace::ParseFields("")->empty());
    REQUIRE(Core::CpuWriteTrace::ParseFields("0x1000,fffffffe"));
    for (const auto invalid : {"1000,1000", "1000,1001", "ffffffff", "100000000", "1000,", "xyz", " 1000"})
        CHECK_FALSE(Core::CpuWriteTrace::ParseFields(invalid));
    Core::CpuWriteTrace disabled;
    CHECK_FALSE(disabled.Enabled());
}

#ifdef MADALIME_TRACE_LOCATION_CALLBACKS
TEST_CASE("Precise CPU trace attributes actual ARM and Thumb stores", "[cpu-write-trace][precise-trace]") {
    TraceMemory memory;
    memory.bytes[0x1000] = 25;
    Dynarmic::A32::UserConfig config;
    config.callbacks = &memory;
    config.page_table = nullptr;
    memory.EnableLocations(config);
    bool thumb = false;
    SECTION("ARM stores in one optimized block") {}
    SECTION("Thumb stores in one optimized block") {
        thumb = true;
        memory.code = {0x800a8008, 0xe7fee7fe}; // STRH r0,[r1]; STRH r2,[r1]; B .
    }
    Dynarmic::A32::Jit jit{config};
    memory.jit = &jit;
    jit.SetCpsr(thumb ? 0x20 : 0);
    jit.Regs()[0] = 0;
    jit.Regs()[1] = 0x1000;
    jit.Regs()[2] = 25;
    jit.Run();
    REQUIRE_FALSE(memory.unexpected);
    auto page = memory.trace.Read(0, 30);
    REQUIRE(page.events.size() == 2);
    CHECK(page.events[0].context.pc == 0);
    CHECK(page.events[1].context.pc == (thumb ? 2 : 4));
    for (const auto& event : page.events) {
        CHECK((event.context.flags & 1) == 1);
        CHECK(((event.context.flags & 2) != 0) == thumb);
    }
    jit.ClearCache();
    memory.ticks = 20;
    memory.bytes[0x1000] = 25;
    jit.Regs()[15] = 0;
    jit.Run();
    page = memory.trace.Read(0, 30);
    REQUIRE(page.events.size() == 4);
    CHECK(page.events[2].context.pc == 0);
    CHECK(page.events[3].context.pc == (thumb ? 2 : 4));
}

TEST_CASE("Precise CPU trace respects conditions, multi-stores and endianness", "[cpu-write-trace][precise-trace]") {
    TraceMemory memory{{0x1000, 0x1004}};
    memory.bytes[0x1000] = 25;
    memory.bytes[0x1004] = 25;
    Dynarmic::A32::UserConfig config;
    config.callbacks = &memory;
    memory.EnableLocations(config);
    u32 cpsr = 0;
    enum class Mode { Conditional, Multiple, Endian } mode = Mode::Conditional;
    SECTION("false condition produces no store callback") {
        mode = Mode::Conditional;
        memory.code = {0x11c100b0, 0xe1c120b0, 0xeafffffe};
        cpsr = 1U << 30; // Z set: STRHNE is not executed.
    }
    SECTION("STM stores share the same instruction PC") {
        mode = Mode::Multiple;
        memory.code = {0xe8a10005, 0xeafffffe}; // STMIA r1!,{r0,r2}
    }
    SECTION("big-endian values keep the same store locations") {
        mode = Mode::Endian;
        cpsr = 1U << 9;
    }
    Dynarmic::A32::Jit jit{config};
    memory.jit = &jit;
    jit.SetCpsr(cpsr);
    jit.Regs()[0] = mode == Mode::Endian ? 0x1200 : 0;
    jit.Regs()[1] = 0x1000;
    jit.Regs()[2] = mode == Mode::Endian ? 0x3400 : 7;
    jit.Run();
    REQUIRE_FALSE(memory.unexpected);
    const auto page = memory.trace.Read(0, 30);
    if (mode == Mode::Conditional) {
        REQUIRE(page.events.size() == 1);
        CHECK(page.events[0].context.pc == 4);
    } else {
        REQUIRE(page.events.size() == 2);
        CHECK(page.events[0].context.pc == 0);
        CHECK(page.events[1].context.pc == (mode == Mode::Multiple ? 0 : 4));
        if (mode == Mode::Endian) CHECK(memory.MemoryRead16(0x1000) == 0x34);
    }
}

TEST_CASE("Precise CPU trace covers ordinary widths without attributing exclusives", "[cpu-write-trace][precise-trace]") {
    TraceMemory memory{{0x1000}};
    memory.bytes[0x1000] = 25;
    Dynarmic::A32::UserConfig config;
    Dynarmic::ExclusiveMonitor monitor{1};
    config.global_monitor = &monitor;
    config.callbacks = &memory;
    memory.EnableLocations(config);
    bool exclusive = false;
    SECTION("STRB STRH STR STRD") {
        memory.code = {0xe5c10000, 0xe1c120b0, 0xe5813000, 0xe1c140f0, 0xeafffffe};
    }
    SECTION("LDREX STREX has unknown PC provenance") {
        exclusive = true;
        memory.code = {0xe1910f9f, 0xe1813f92, 0xeafffffe};
    }
    Dynarmic::A32::Jit jit{config};
    memory.jit = &jit;
    jit.Regs()[0] = 1;
    jit.Regs()[1] = 0x1000;
    jit.Regs()[2] = 2;
    jit.Regs()[3] = 3;
    jit.Regs()[4] = 4;
    jit.Regs()[5] = 5;
    jit.Run();
    REQUIRE_FALSE(memory.unexpected);
    const auto page = memory.trace.Read(0, 30);
    if (exclusive) {
        REQUIRE(page.events.size() == 1);
        CHECK((page.events[0].context.flags & 1) == 0);
        CHECK(jit.Regs()[3] == 0);
    } else {
        REQUIRE(page.events.size() == 4);
        for (std::size_t i = 0; i < page.events.size(); ++i) {
            CHECK(page.events[i].context.pc == i * 4);
            CHECK((page.events[i].context.flags & 1) == 1);
        }
        CHECK(page.events[0].width == 1);
        CHECK(page.events[1].width == 2);
        CHECK(page.events[2].width == 4);
        CHECK(page.events[3].width == 8);
    }
}
#endif
