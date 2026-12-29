// Copyright 2026 LimoMada3DS contributors
// Licensed under GPLv2 or any later version
#pragma once

#include <array>
#include <atomic>
#include <charconv>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>
#include "common/common_types.h"
#include "core/arm/cro_trace.h"
#include "core/arm/sm_store_receipt.h"

namespace Core {

struct CpuWriteContext {
    u32 pc = 0;
    u32 process = 0;
    u32 thread = 0;
    u16 flags = 0; // 1 exact PC; 2 Thumb; 4 page-table attribution; 8 ordinary CPU store.
    u64 program_id = 0; // Kept internally; RPC verifies against its bound manifest.
};

// Diagnostic CPU observations only. Virtual addresses do not prove process ownership,
// battle membership or a committed faint. Never use this stream as a death producer.
class CpuWriteTrace {
public:
    static constexpr std::size_t Capacity = 1024;
    static constexpr std::size_t ObservationCapacity = 2048;
    static constexpr std::size_t MaxFields = 24;
    struct Event {
        u64 sequence;
        u32 core;
        u32 write_address;
        u32 field_address;
        u16 width;
        u16 before;
        u16 after;
        CpuWriteContext context;
        CroTrace::Revision cro_revision;
        u32 cro_code_offset = 0;
        std::shared_ptr<const SmStoreReceipt> sm_receipt;
    };
    struct Page {
        u64 epoch;
        u64 epoch_base;
        u64 oldest;
        u64 newest;
        bool enabled;
        std::vector<Event> events;
    };
    struct Observation {
        u64 order{};
        std::variant<Event, CroBoundary> data = CroBoundary{};
    };
    struct ObservationPage {
        u64 epoch;
        u64 epoch_base;
        u64 oldest;
        u64 newest;
        bool enabled;
        bool sm_receipts_enabled;
        std::vector<Observation> observations;
    };

    explicit CpuWriteTrace(std::vector<u32> fields = {}, bool sm_receipts_requested = false,
                           bool require_runtime_match = false)
        : fields(std::move(fields)), sm_receipts_requested(sm_receipts_requested),
          require_runtime_match(require_runtime_match), enabled(!require_runtime_match && !this->fields.empty()),
          epoch(this->fields.empty() ? 0 : InitialEpoch()) {
        if (this->fields.size() > MaxFields) throw std::invalid_argument("Too many trace fields");
        cro.SetEpoch(epoch);
        if (!this->fields.empty()) {
            observations.reset(new (std::nothrow) Observation[ObservationCapacity]{});
        }
    }
    static CpuWriteTrace& Instance();
    // Comma-separated hexadecimal addresses of 16-bit fields, with optional 0x prefix.
    // Invalid/duplicate/overlapping fields reject the entire configuration.
    static std::optional<std::vector<u32>> ParseFields(std::string_view input);
    bool Enabled() const { return enabled.load(std::memory_order_relaxed); }
    bool ObservationsRequireLoopback() const { return require_runtime_match; }
    u64 NewEpoch();
    Page Read(u64 after, std::size_t limit) const;
    ObservationPage ReadObservations(u64 after, std::size_t limit) const;
    void BindRuntimeIdentity(u64 epoch, u64 program_id, const CroSha256& text_sha256);
    CroTrace::Mutation BeginCroMutation(u32 process, u64 program_id,
                                       const std::shared_ptr<Memory::PageTable>& page_table,
                                       std::optional<CroOperation> operation = {},
                                       VAddr module_address = 0) {
        return cro.Begin(Enabled(), process, program_id, page_table, operation, module_address);
    }
    CroTrace::Revision ReadCroRevision(u64 requested_epoch, u64 revision_id) const;
    std::span<const u32> Fields() const { return fields; }
    bool Watches(u32 address, u16 width) const {
        if (!Enabled()) return false;
        for (const auto field : fields)
            if (static_cast<u64>(address) < static_cast<u64>(field) + 2 &&
                static_cast<u64>(field) < static_cast<u64>(address) + width) return true;
        return false;
    }

    template <typename Read16, typename Write>
    bool Observe(u32 core, u32 address, u16 width, Read16 read, Write write,
                 CpuWriteContext context = {}, const Memory::PageTable* page_table = nullptr,
                 std::optional<u64> stored_value = {}, const Kernel::Process* process = nullptr) {
        std::array<u32, MaxFields> affected{};
        std::size_t count = 0;
        for (const auto field : fields) {
            if (static_cast<u64>(address) < static_cast<u64>(field) + 2 &&
                static_cast<u64>(field) < static_cast<u64>(address) + width) {
                affected[count++] = field;
            }
        }
        if (count == 0) return write();
        // Serialize observed CPU stores across cores, including pre/post sampling.
        // HLE, DMA, interpreter and direct host pointers are NOT covered by this lock.
        std::scoped_lock lock{mutex};
        std::array<u16, MaxFields> before{};
        for (std::size_t i = 0; i < count; ++i) before[i] = read(affected[i]);
        CroTrace::Revision revision;
        bool locate_cro = page_table && (context.flags & (1 | 4 | 8)) == (1 | 4 | 8);
        if (sm_runtime_bound && locate_cro && count == 1 && process && stored_value) {
            revision = cro.Find(context.process, context.program_id, page_table, context.pc);
            locate_cro = false;
        }
        const auto receipt_capture = revision
            ? SmStoreReceiptCapture::Begin(*process, *page_table, context, *revision, address,
                                           affected[0], width, *stored_value)
            : std::nullopt;
        const bool succeeded = write();
        if (succeeded) {
            for (std::size_t i = 0; i < count; ++i) {
                const auto after = read(affected[i]);
                if (before[i] != after) {
                    if (locate_cro) {
                        revision = cro.Find(context.process, context.program_id, page_table,
                                            context.pc);
                        locate_cro = false;
                    }
                    const auto sequence = ++newest;
                    Event event{
                        sequence, core, address, affected[i], width, before[i], after, context,
                        revision, revision ? context.pc - revision->code_address : 0,
                        FinishSmReceipt(receipt_capture, before[i], after)};
                    events[(sequence - 1) % Capacity] = event;
                    AppendObservation(std::move(event));
                    if (oldest == 0) oldest = sequence;
                    else if (newest - oldest >= Capacity) oldest = newest - Capacity + 1;
                }
            }
        }
        return succeeded;
    }

private:
    static u64 InitialEpoch();
    static u64 RecordCroBoundary(void* trace, CroBoundary boundary) noexcept;
    u64 AppendObservation(std::variant<Event, CroBoundary> record) noexcept;
    static std::shared_ptr<const SmStoreReceipt> FinishSmReceipt(
        const std::optional<SmStoreReceiptCapture>& capture, u16 before, u16 after) noexcept;
    const std::vector<u32> fields;
    const bool sm_receipts_requested;
    const bool require_runtime_match;
    std::atomic_bool enabled;
    mutable std::mutex mutex;
    CroTrace cro{mutex, this, &RecordCroBoundary};
    std::array<Event, Capacity> events{};
    std::unique_ptr<Observation[]> observations;
    bool sm_runtime_bound = false;
    u64 observation_epoch_base = 0;
    u64 observation_oldest = 0;
    u64 observation_newest = 0;
    u64 epoch = 0;
    u64 epoch_base = 0;
    u64 oldest = 0;
    u64 newest = 0;
};
} // namespace Core
