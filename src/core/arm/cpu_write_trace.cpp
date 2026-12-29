// Copyright 2026 LimoMada3DS contributors
// Licensed under GPLv2 or any later version
#include <algorithm>
#include <cstdlib>
#include <chrono>
#include <limits>
#include <random>
#include "common/logging/log.h"
#include "core/arm/cpu_write_trace.h"

namespace Core {
u64 CpuWriteTrace::InitialEpoch() {
    // Diagnostic session token; not a trusted battle epoch or authorization proof.
    try {
        std::random_device random;
        return ((static_cast<u64>(random()) << 32) | random()) & 0x7fffffffffffffffULL;
    } catch (...) {
        return static_cast<u64>(std::chrono::steady_clock::now().time_since_epoch().count()) &
               0x7fffffffffffffffULL;
    }
}

std::optional<std::vector<u32>> CpuWriteTrace::ParseFields(std::string_view input) {
    if (input.empty()) return std::vector<u32>{};
    std::vector<u32> result;
    while (!input.empty()) {
        const auto separator = input.find(',');
        auto token = input.substr(0, separator);
        if (token.starts_with("0x") || token.starts_with("0X")) token.remove_prefix(2);
        u32 address{};
        const auto parsed = std::from_chars(token.data(), token.data() + token.size(), address, 16);
        if (token.empty() || parsed.ec != std::errc{} || parsed.ptr != token.data() + token.size() ||
            address > 0xfffffffeU || result.size() == MaxFields) return std::nullopt;
        for (const auto other : result) {
            if (static_cast<u64>(address) < static_cast<u64>(other) + 2 &&
                static_cast<u64>(other) < static_cast<u64>(address) + 2) return std::nullopt;
        }
        result.push_back(address);
        if (separator == std::string_view::npos) break;
        input.remove_prefix(separator + 1);
        if (input.empty()) return std::nullopt;
    }
    return result;
}

CpuWriteTrace& CpuWriteTrace::Instance() {
#ifdef MADALIME_TRACE_LOCATION_CALLBACKS
    // NCCH publishes its verified runtime identity before the process starts.
    // Keep the JIT fast path for all other titles and explicit diagnostic configurations.
    static const bool automatic = !std::getenv("MADALIME_TRACE_CPU_FIELDS");
#else
    static constexpr bool automatic = false;
#endif
    static CpuWriteTrace instance{[] {
        if (automatic) {
            return std::vector<u32>{0x30002778, 0x30002aa8, 0x30002dd8, 0x30003108, 0x30003438,
                0x30003768, 0x30e93f98, 0x30e93fa0, 0x30e98fc8, 0x30e98fd0, 0x30e9dff8,
                0x30e9e000, 0x30ea3028, 0x30ea3030, 0x34195f70, 0x34196154, 0x34196338,
                0x3419651c, 0x34196700, 0x341968e4};
        }
        const auto* value = std::getenv("MADALIME_TRACE_CPU_FIELDS");
        auto parsed = ParseFields(value ? value : "");
        if (!parsed) {
            LOG_ERROR(Core, "CPU write trace configuration rejected; diagnostic disabled");
            return std::vector<u32>{};
        }
        if (!parsed->empty()) LOG_WARNING(Core, "Diagnostic CPU write trace enabled; JIT memory fast path disabled. Not a battle observer.");
        return *parsed;
    }(), [] {
#ifdef MADALIME_TRACE_LOCATION_CALLBACKS
        const auto* enabled = std::getenv("MADALIME_TRACE_SM_RECEIPTS");
        return automatic || (enabled && std::string_view{enabled} == "1");
#else
        return false;
#endif
    }(), automatic};
    return instance;
}

u64 CpuWriteTrace::NewEpoch() {
    std::scoped_lock lock{mutex};
    ++epoch;
    cro.SetEpoch(epoch);
    events.fill({});
    if (observations) {
        std::fill_n(observations.get(), ObservationCapacity, Observation{});
    }
    sm_runtime_bound = false;
    if (require_runtime_match) enabled.store(false, std::memory_order_relaxed);
    observation_epoch_base = observation_newest;
    observation_oldest = 0;
    epoch_base = newest;
    oldest = 0; // The process-wide sequence deliberately never rewinds on load/reset.
    return epoch;
}

CpuWriteTrace::Page CpuWriteTrace::Read(u64 after, std::size_t limit) const {
    std::scoped_lock lock{mutex};
    Page result{epoch, epoch_base, oldest, newest, Enabled(), {}};
    if (oldest == 0 || after >= newest) return result;
    const auto first = std::max(oldest, after + 1);
    for (auto sequence = first; sequence <= newest && result.events.size() < limit; ++sequence)
        result.events.push_back(events[(sequence - 1) % Capacity]);
    return result;
}

void CpuWriteTrace::BindRuntimeIdentity(u64 published_epoch, u64 program_id,
                                        const CroSha256& text_sha256) {
    std::scoped_lock lock{mutex};
    if (published_epoch == epoch) {
        sm_runtime_bound = observations && sm_receipts_requested &&
                           IsSmTraceRuntime(program_id, text_sha256);
        if (require_runtime_match) enabled.store(sm_runtime_bound, std::memory_order_relaxed);
    }
}

CpuWriteTrace::ObservationPage CpuWriteTrace::ReadObservations(u64 after, std::size_t limit) const {
    std::scoped_lock lock{mutex};
    ObservationPage result{epoch, observation_epoch_base, observation_oldest, observation_newest,
                           Enabled() && static_cast<bool>(observations), sm_runtime_bound, {}};
    if (observation_oldest == 0 || after >= observation_newest || limit == 0) {
        return result;
    }
    for (auto order = std::max(observation_oldest, after + 1);; ++order) {
        result.observations.push_back(observations[(order - 1) % ObservationCapacity]);
        if (order == observation_newest || result.observations.size() >= limit) {
            return result;
        }
    }
}

u64 CpuWriteTrace::RecordCroBoundary(void* recorder, CroBoundary boundary) noexcept {
    auto& trace = *static_cast<CpuWriteTrace*>(recorder);
    if (boundary.phase == CroBoundaryPhase::Begin) {
        boundary.operation_id = trace.observation_newest + 1;
    }
    return trace.AppendObservation(std::move(boundary));
}

u64 CpuWriteTrace::AppendObservation(std::variant<Event, CroBoundary> record) noexcept {
    if (!observations || observation_newest == std::numeric_limits<u64>::max()) {
        return 0;
    }
    const u64 order = ++observation_newest;
    observations[(order - 1) % ObservationCapacity] = {order, std::move(record)};
    if (observation_oldest == 0) {
        observation_oldest = order;
    } else if (order - observation_oldest >= ObservationCapacity) {
        observation_oldest = order - ObservationCapacity + 1;
    }
    return order;
}

std::shared_ptr<const SmStoreReceipt> CpuWriteTrace::FinishSmReceipt(
    const std::optional<SmStoreReceiptCapture>& capture, u16 before, u16 after) noexcept {
    if (capture) {
        try {
            return std::make_shared<const SmStoreReceipt>(capture->Finish(before, after));
        } catch (...) {
            // A failed snapshot leaves the ordinary CPU event available.
        }
    }
    return {};
}

CroTrace::Revision CpuWriteTrace::ReadCroRevision(u64 requested_epoch, u64 revision_id) const {
    std::scoped_lock lock{mutex};
    if (requested_epoch != epoch || revision_id == 0) {
        return {};
    }
    if (auto revision = cro.Read(revision_id)) {
        return revision;
    }
    for (const auto& event : events) {
        if (event.cro_revision && event.cro_revision->revision_id == revision_id) {
            return event.cro_revision;
        }
    }
    if (observations) {
        for (const auto& observation : std::span{observations.get(), ObservationCapacity}) {
            if (const auto* boundary = std::get_if<CroBoundary>(&observation.data)) {
                if (boundary->before && boundary->before->revision_id == revision_id) {
                    return boundary->before;
                }
                if (boundary->after && boundary->after->revision_id == revision_id) {
                    return boundary->after;
                }
            } else if (const auto& revision = std::get<Event>(observation.data).cro_revision;
                       revision && revision->revision_id == revision_id) {
                return revision;
            }
        }
    }
    return {};
}
} // namespace Core
