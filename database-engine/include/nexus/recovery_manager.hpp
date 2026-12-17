#pragma once

#include "nexus/error.hpp"
#include "nexus/storage_types.hpp"
#include "nexus/wal.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <unordered_map>

namespace nexus {

struct RecoveryReport {
    bool wal_existed{false};
    bool truncated_tail{false};
    std::size_t records_scanned{0};
    std::size_t committed_txns{0};
    std::size_t aborted_txns{0};
    std::size_t recovered_active_txns{0};
    std::size_t redo_pages_applied{0};
    std::size_t undo_pages_applied{0};
    Lsn max_lsn{0};
    TxnId next_txn_id{1};
};

/// Single-writer ARIES-style Redo/Undo crash recovery coordinator.
class RecoveryManager {
public:
    /// Replays committed WAL page writes and undoes incomplete transactions against `.nxdb` files.
    ///
    /// Must be invoked BEFORE opening collection files so page counts and file sizes agree.
    [[nodiscard]] static Result<RecoveryReport> recover(
        const std::filesystem::path& wal_path,
        const std::unordered_map<std::uint64_t, std::filesystem::path>& collection_paths,
        CrashPoint crash_point = CrashPoint::None);
};

}  // namespace nexus
