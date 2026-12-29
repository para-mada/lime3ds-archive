// Copyright 2026 LimoMada3DS contributors
// Licensed under GPLv2 or any later version
#pragma once

#include <array>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <vector>
#include "common/common_types.h"

namespace Memory {
struct PageTable;
}

namespace Core {

using CroSha256 = std::array<u8, 32>;

struct CroRevision {
    u64 epoch{};
    u64 revision_id{};
    u64 instance_id{};
    u64 program_id{};
    u32 process{};
    VAddr source_address{};
    VAddr module_address{};
    u32 file_size{};
    VAddr code_address{};
    u32 code_size{};
    CroSha256 file_sha256{};
    CroSha256 code_sha256{};
    u32 mapped_size{};
};

enum class CroOperation : u32 { Initialize = 1, Load, Unload, Link, Unlink, Shutdown };
enum class CroBoundaryPhase : u32 { Begin = 1, Change, End };
enum class CroBoundaryResult : u32 { Unknown, Success, Failure };
enum class CroBoundaryCatalog : u32 { Unknown, Published };
enum class CroBoundaryChange : u32 { None, Loaded, Revised, Removed, Withdrawn };

struct CroBoundary {
    u64 operation_id{};
    u64 program_id{};
    u32 process{};
    VAddr module_address{};
    CroOperation operation{};
    CroBoundaryPhase phase{};
    CroBoundaryResult result{};
    CroBoundaryCatalog catalog{};
    CroBoundaryChange change{};
    std::shared_ptr<const CroRevision> before;
    std::shared_ptr<const CroRevision> after;
};

// The journal mutex orders publication, lookup at a store, and epoch changes.
class CroTrace {
public:
    static constexpr std::size_t Capacity = 128;
    using Revision = std::shared_ptr<const CroRevision>;

    using RecordBoundary = u64 (*)(void*, CroBoundary) noexcept;

    CroTrace(std::mutex& journal_mutex, void* recorder, RecordBoundary record_boundary)
        : journal_mutex(journal_mutex), recorder(recorder), record_boundary(record_boundary) {}

    class Mutation {
    public:
        Mutation(const Mutation&) = delete;
        Mutation& operator=(const Mutation&) = delete;
        ~Mutation();

        // A mutation withdraws the process's old catalog before the loader writes to it.
        // Abandoning it after a partial failure leaves that catalog unavailable.
        std::span<const Revision> Previous() const {
            return previous;
        }
        explicit operator bool() const {
            return trace && !failed;
        }
        void Revalidate(const Revision& revision, const CroSha256& code_sha256);
        void Add(CroRevision loaded);
        void Commit() noexcept;
        void Finish(CroBoundaryResult result) noexcept;

    private:
        friend class CroTrace;
        Mutation() = default;
        Mutation(CroTrace& trace, u32 process, u64 program_id,
                 const std::shared_ptr<Memory::PageTable>& page_table,
                 std::optional<CroOperation> operation, VAddr module_address);
        void Stage(Revision revision);
        void StageNew(CroRevision revision);
        void Complete(CroBoundaryResult result, bool publish) noexcept;
        void RecordChanges(CroBoundaryResult result, bool published);
        u64 Record(CroBoundaryPhase phase, CroBoundaryResult result, CroBoundaryCatalog catalog,
                   CroBoundaryChange change = CroBoundaryChange::None, Revision before = {},
                   Revision after = {}) const;

        CroTrace* trace{};
        std::unique_lock<std::mutex> serial;
        u64 epoch{};
        u32 process{};
        u64 program_id{};
        std::optional<CroOperation> operation;
        VAddr module_address{};
        u64 operation_id{};
        std::weak_ptr<Memory::PageTable> page_table;
        std::vector<Revision> previous;
        std::vector<Revision> pending;
        bool failed{};
    };

    Mutation Begin(bool enabled, u32 process, u64 program_id,
                   const std::shared_ptr<Memory::PageTable>& page_table,
                   std::optional<CroOperation> operation, VAddr module_address);

    // Called under the journal mutex.
    void SetEpoch(u64 epoch);
    Revision Find(u32 process, u64 program_id, const Memory::PageTable* page_table, VAddr pc) const;
    Revision Read(u64 revision_id) const;

private:
    struct Active {
        std::weak_ptr<Memory::PageTable> page_table;
        Revision revision;
    };
    std::mutex& journal_mutex;
    void* recorder;
    RecordBoundary record_boundary;
    std::mutex mutation_mutex;
    std::array<Active, Capacity> active{};
    u64 epoch{};
    u64 next_instance{};
    u64 next_revision{};
};

} // namespace Core
