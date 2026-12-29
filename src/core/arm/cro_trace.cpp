// Copyright 2026 LimoMada3DS contributors
// Licensed under GPLv2 or any later version

#include <algorithm>
#include <cstddef>
#include <limits>
#include "core/arm/cro_trace.h"

namespace Core {

CroTrace::Mutation::Mutation(CroTrace& trace, u32 process, u64 program_id,
                             const std::shared_ptr<Memory::PageTable>& page_table,
                             std::optional<CroOperation> operation, VAddr module_address)
    : trace(&trace), serial(trace.mutation_mutex), process(process), program_id(program_id),
      operation(operation), module_address(module_address), page_table(page_table) {
    std::scoped_lock lock{trace.journal_mutex};
    epoch = trace.epoch;
    if (!page_table) {
        // The loader can access both the supplied and running process when these differ.
        trace.active.fill({});
        failed = true;
    } else {
        for (auto& entry : trace.active) {
            if (!entry.revision) {
                continue;
            }
            const auto table = entry.page_table.lock();
            if (!table) {
                entry = {};
            } else if (table == page_table && entry.revision->process == process &&
                       entry.revision->program_id == program_id) {
                if (!failed) {
                    try {
                        previous.push_back(entry.revision);
                    } catch (...) {
                        failed = true;
                    }
                }
                entry = {};
            }
        }
    }
    const auto target = std::ranges::find(previous, module_address, [](const auto& revision) {
        return revision->module_address;
    });
    operation_id = Record(CroBoundaryPhase::Begin, CroBoundaryResult::Unknown,
                          CroBoundaryCatalog::Unknown, CroBoundaryChange::None,
                          target == previous.end() ? Revision{} : *target);
}

CroTrace::Mutation::~Mutation() {
    Finish(CroBoundaryResult::Unknown);
}

u64 CroTrace::Mutation::Record(CroBoundaryPhase phase, CroBoundaryResult result,
                               CroBoundaryCatalog catalog, CroBoundaryChange change,
                               Revision before, Revision after) const {
    if (!operation || (phase != CroBoundaryPhase::Begin && operation_id == 0)) {
        return 0;
    }
    return trace->record_boundary(trace->recorder,
                                  {operation_id, program_id, process, module_address, *operation,
                                   phase, result, catalog, change, std::move(before), std::move(after)});
}

void CroTrace::Mutation::Stage(Revision revision) {
    if (pending.size() == Capacity) {
        failed = true;
        return;
    }
    pending.push_back(std::move(revision));
}

void CroTrace::Mutation::StageNew(CroRevision revision) {
    if (trace->next_revision == std::numeric_limits<u64>::max()) {
        failed = true;
        return;
    }
    revision.revision_id = ++trace->next_revision;
    Stage(std::make_shared<const CroRevision>(revision));
}

void CroTrace::Mutation::Revalidate(const Revision& revision, const CroSha256& code_sha256) {
    if (!*this) {
        return;
    }
    if (revision->code_sha256 == code_sha256) {
        Stage(revision);
    } else {
        auto updated = *revision;
        updated.code_sha256 = code_sha256;
        StageNew(updated);
    }
}

void CroTrace::Mutation::Add(CroRevision loaded) {
    constexpr u64 address_space_size = u64{1} << 32;
    const u64 module = loaded.module_address;
    const u64 code_end = u64{loaded.code_address} + loaded.code_size;
    if (!*this || !loaded.code_size || loaded.code_address < module ||
        code_end > module + std::min(loaded.file_size, loaded.mapped_size) ||
        module + std::max(loaded.mapped_size, loaded.file_size) > address_space_size ||
        u64{loaded.source_address} + std::max(loaded.mapped_size, loaded.file_size) >
            address_space_size) {
        return;
    }
    if (trace->next_instance == std::numeric_limits<u64>::max()) {
        failed = true;
        return;
    }
    loaded.epoch = epoch;
    loaded.instance_id = ++trace->next_instance;
    loaded.process = process;
    loaded.program_id = program_id;
    StageNew(loaded);
}

void CroTrace::Mutation::RecordChanges(CroBoundaryResult result, bool published) {
    if (!operation_id) {
        return;
    }

    const auto target_before =
        std::ranges::find(previous, module_address, [](const auto& revision) {
            return revision->module_address;
        });
    const auto target_after = std::ranges::find(pending, module_address, [](const auto& revision) {
        return revision->module_address;
    });
    const auto replacement = [&](const Revision& revision) {
        return std::ranges::find(pending, revision->instance_id, [](const auto& candidate) {
            return candidate->instance_id;
        });
    };
    const auto explicitly_unloaded = [&](const Revision& revision) {
        return result == CroBoundaryResult::Success && operation == CroOperation::Unload &&
               revision->module_address == module_address;
    };
    const bool complete = published &&
                          (operation != CroOperation::Load || target_after != pending.end()) &&
                          std::ranges::all_of(previous, [&](const auto& revision) {
                              return replacement(revision) != pending.end() ||
                                     explicitly_unloaded(revision);
                          });
    const auto catalog = complete ? CroBoundaryCatalog::Published : CroBoundaryCatalog::Unknown;

    for (const auto& revision : previous) {
        const auto after = published ? replacement(revision) : pending.end();
        if (after == pending.end()) {
            const auto change = explicitly_unloaded(revision) ? CroBoundaryChange::Removed
                                                              : CroBoundaryChange::Withdrawn;
            Record(CroBoundaryPhase::Change, result, catalog, change, revision);
        } else if (*after != revision) {
            Record(CroBoundaryPhase::Change, result, catalog, CroBoundaryChange::Revised,
                   revision, *after);
        }
    }
    if (published) {
        for (const auto& revision : pending) {
            const auto before = std::ranges::find(previous, revision->instance_id,
                                                  [](const auto& candidate) {
                                                      return candidate->instance_id;
                                                  });
            if (before == previous.end()) {
                Record(CroBoundaryPhase::Change, result, catalog, CroBoundaryChange::Loaded,
                       {}, revision);
            }
        }
    }
    Record(CroBoundaryPhase::End, result, catalog, CroBoundaryChange::None,
           target_before == previous.end() ? Revision{} : *target_before,
           !published || target_after == pending.end() ? Revision{} : *target_after);
}

void CroTrace::Mutation::Complete(CroBoundaryResult result, bool publish) noexcept {
    if (!trace) {
        return;
    }
    try {
        std::scoped_lock lock{trace->journal_mutex};
        if (epoch == trace->epoch) {
            const auto table = page_table.lock();
            const bool published = publish && !failed && table &&
                std::ranges::count_if(trace->active, [](const auto& entry) {
                return !entry.revision || entry.page_table.expired();
            }) >= static_cast<std::ptrdiff_t>(pending.size());
            RecordChanges(result, published);
            if (published) {
                auto next = pending.begin();
                for (auto& entry : trace->active) {
                    if (next == pending.end()) {
                        break;
                    }
                    if (!entry.revision || entry.page_table.expired()) {
                        entry = {table, std::move(*next++)};
                    }
                }
            }
        }
    } catch (...) {
        // Diagnostics cannot override a loader response.
    }
    trace = nullptr;
    serial.unlock();
}

void CroTrace::Mutation::Commit() noexcept {
    Complete(CroBoundaryResult::Success, true);
}

void CroTrace::Mutation::Finish(CroBoundaryResult result) noexcept {
    Complete(result, false);
}

CroTrace::Mutation CroTrace::Begin(bool enabled, u32 process, u64 program_id,
                                   const std::shared_ptr<Memory::PageTable>& page_table,
                                   std::optional<CroOperation> operation, VAddr module_address) {
    if (!enabled) {
        return {};
    }
    try {
        return Mutation{*this, process, program_id, page_table, operation, module_address};
    } catch (...) {
        return {};
    }
}

void CroTrace::SetEpoch(u64 new_epoch) {
    epoch = new_epoch;
    active.fill({});
}

CroTrace::Revision CroTrace::Find(u32 process, u64 program_id, const Memory::PageTable* page_table,
                                  VAddr pc) const {
    if (!page_table) {
        return {};
    }
    Revision found;
    for (const auto& entry : active) {
        const auto& rev = entry.revision;
        if (rev && rev->process == process && rev->program_id == program_id &&
            pc >= rev->code_address && pc - rev->code_address < rev->code_size &&
            entry.page_table.lock().get() == page_table) {
            if (found) {
                return {};
            }
            found = rev;
        }
    }
    return found;
}

CroTrace::Revision CroTrace::Read(u64 revision_id) const {
    for (const auto& entry : active) {
        if (entry.revision && entry.revision->revision_id == revision_id &&
            !entry.page_table.expired()) {
            return entry.revision;
        }
    }
    return {};
}

} // namespace Core
