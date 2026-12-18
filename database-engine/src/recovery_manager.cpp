#include "nexus/recovery_manager.hpp"

#include "nexus/file_header.hpp"
#include "nexus/slotted_page.hpp"
#include "nexus/storage_types.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <set>
#include <span>
#include <unordered_set>
#include <vector>

#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

namespace nexus {

namespace {

int seek_64(std::FILE* file, std::int64_t offset, int origin) noexcept {
#ifdef _WIN32
    return _fseeki64(file, offset, origin);
#else
    return fseeko(file, static_cast<off_t>(offset), origin);
#endif
}

bool commit_file(std::FILE* file) noexcept {
    if (std::fflush(file) != 0) {
        return false;
    }
#ifdef _WIN32
    return _commit(_fileno(file)) == 0;
#else
    return fsync(fileno(file)) == 0;
#endif
}

enum class RecoveryTxnOutcome {
    Active,
    Committed,
    Aborted,
};

struct RecoveryTxnState {
    RecoveryTxnOutcome outcome{RecoveryTxnOutcome::Active};
    Lsn last_lsn{0};
};

[[nodiscard]] Result<std::FILE*> open_rw_binary(const std::filesystem::path& path) {
    if (!std::filesystem::exists(path)) {
        return make_error(ErrorCode::FileNotFound,
                          "Collection file referenced by WAL does not exist", path.string());
    }
#if defined(_WIN32)
    std::FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"rb+") != 0 || f == nullptr) {
        return make_error(ErrorCode::IoError, "Failed to open collection file during recovery",
                          path.string());
    }
#else
    std::FILE* f = std::fopen(path.c_str(), "rb+");
    if (f == nullptr) {
        return make_error(ErrorCode::IoError, "Failed to open collection file during recovery",
                          path.string());
    }
#endif
    return f;
}

[[nodiscard]] Status write_full_page(std::FILE* file, PageId page_id,
                                     std::span<const std::uint8_t> page_bytes,
                                     const std::filesystem::path& path) {
    if (page_bytes.size() != kPageSize) {
        return make_error(ErrorCode::WalError, "WAL page image size is not kPageSize");
    }
    if (page_id >
        static_cast<std::uint64_t>((std::numeric_limits<std::int64_t>::max)()) / kPageSize) {
        return make_error(ErrorCode::InvalidPageId, "Page offset overflow during recovery");
    }
    const std::int64_t offset = static_cast<std::int64_t>(page_id * kPageSize);
    if (seek_64(file, offset, SEEK_SET) != 0) {
        return make_error(ErrorCode::IoError, "Seek failed during recovery write", path.string());
    }
    std::clearerr(file);
    if (std::fwrite(page_bytes.data(), 1, kPageSize, file) != kPageSize || std::ferror(file) != 0) {
        return make_error(ErrorCode::IoError, "Write failed during recovery", path.string());
    }
    if (std::fflush(file) != 0) {
        return make_error(ErrorCode::IoError, "Flush failed during recovery", path.string());
    }
    return Status::success();
}

[[nodiscard]] Result<bool> read_full_page_if_present(std::FILE* file, std::uint64_t file_size,
                                                     PageId page_id,
                                                     std::array<std::uint8_t, kPageSize>& out) {
    const std::uint64_t needed = (page_id + 1ULL) * static_cast<std::uint64_t>(kPageSize);
    if (file_size < needed) {
        return false;
    }
    const std::int64_t offset = static_cast<std::int64_t>(page_id * kPageSize);
    if (seek_64(file, offset, SEEK_SET) != 0) {
        return make_error(ErrorCode::IoError, "Seek failed during recovery read");
    }
    std::clearerr(file);
    if (std::fread(out.data(), 1, kPageSize, file) != kPageSize || std::ferror(file) != 0) {
        return make_error(ErrorCode::IoError, "Read failed during recovery");
    }
    return true;
}

}  // namespace

Result<RecoveryReport> RecoveryManager::recover(
    const std::filesystem::path& wal_path,
    const std::unordered_map<std::uint64_t, std::filesystem::path>& collection_paths,
    CrashPoint crash_point) {
    RecoveryReport report{};
    if (!std::filesystem::exists(wal_path)) {
        return report;
    }
    report.wal_existed = true;

    auto scan_res = WalManager::scan_file(wal_path);
    if (!scan_res.ok()) {
        return scan_res.error();
    }
    WalScanResult scan = std::move(scan_res.value());
    report.truncated_tail = scan.truncated_tail;
    report.records_scanned = scan.records.size();
    report.max_lsn = scan.max_lsn;
    report.next_txn_id = scan.max_txn_id + 1ULL;

    if (scan.truncated_tail) {
        const Status trunc_st = WalManager::truncate_tail(wal_path, scan.valid_bytes);
        if (!trunc_st.ok()) {
            return trunc_st.error();
        }
    }

    if (scan.records.empty()) {
        return report;
    }

    // 1. Analysis: classify every transaction as Committed, Aborted, or Active.
    std::unordered_map<TxnId, RecoveryTxnState> txn_states;
    std::vector<TxnId> txn_order;
    for (const WalRecord& rec : scan.records) {
        if (rec.type == WalRecordType::Checkpoint || rec.txn_id == 0) {
            continue;
        }
        auto [it, inserted] = txn_states.emplace(rec.txn_id, RecoveryTxnState{});
        if (inserted) {
            txn_order.push_back(rec.txn_id);
        }
        it->second.last_lsn = (std::max)(it->second.last_lsn, rec.lsn);
        if (rec.type == WalRecordType::Commit) {
            it->second.outcome = RecoveryTxnOutcome::Committed;
        } else if (rec.type == WalRecordType::Abort) {
            it->second.outcome = RecoveryTxnOutcome::Aborted;
        }
    }

    std::vector<TxnId> active_txns;
    for (const TxnId tid : txn_order) {
        const RecoveryTxnOutcome outcome = txn_states[tid].outcome;
        if (outcome == RecoveryTxnOutcome::Committed) {
            ++report.committed_txns;
        } else if (outcome == RecoveryTxnOutcome::Aborted) {
            ++report.aborted_txns;
        } else {
            ++report.recovered_active_txns;
            active_txns.push_back(tid);
        }
    }

    std::set<std::filesystem::path> modified_files;

    // 2. Redo phase: replay committed PageWrites in ascending LSN order.
    for (const WalRecord& rec : scan.records) {
        if (rec.type != WalRecordType::PageWrite) {
            continue;
        }
        const auto st_it = txn_states.find(rec.txn_id);
        if (st_it == txn_states.end() || st_it->second.outcome != RecoveryTxnOutcome::Committed) {
            continue;
        }
        const auto path_it = collection_paths.find(rec.collection_id);
        if (path_it == collection_paths.end()) {
            return make_error(ErrorCode::WalError,
                              "Committed WAL record references unknown collection_id",
                              std::to_string(rec.collection_id));
        }
        if (rec.after_image.size() != kPageSize) {
            return make_error(ErrorCode::CorruptWal,
                              "PageWrite WAL record missing full 4096-byte after-image");
        }

        const std::filesystem::path& col_path = path_it->second;
        auto file_res = open_rw_binary(col_path);
        if (!file_res.ok()) {
            return file_res.error();
        }
        std::FILE* f = file_res.value();

        std::error_code ec;
        const std::uint64_t fsize = std::filesystem::file_size(col_path, ec);
        if (ec) {
            std::fclose(f);
            return make_error(ErrorCode::IoError, "Failed to query collection size", ec.message());
        }

        std::array<std::uint8_t, kPageSize> disk_page{};
        auto read_res = read_full_page_if_present(f, fsize, rec.page_id, disk_page);
        if (!read_res.ok()) {
            std::fclose(f);
            return read_res.error();
        }
        const bool present_on_disk = read_res.value();

        bool should_apply = !present_on_disk;
        if (!should_apply) {
            if (rec.page_id == 0) {
                should_apply =
                    !std::equal(disk_page.begin(), disk_page.end(), rec.after_image.begin());
            } else {
                auto hdr_res = PageHeader::decode(disk_page);
                if (!hdr_res.ok() || hdr_res.value().lsn < rec.lsn) {
                    should_apply = true;
                }
            }
        }

        if (should_apply) {
            const Status wr_st = write_full_page(f, rec.page_id, rec.after_image, col_path);
            if (!wr_st.ok()) {
                std::fclose(f);
                return wr_st.error();
            }
            ++report.redo_pages_applied;
            modified_files.insert(col_path);
        }

        if (!commit_file(f)) {
            std::fclose(f);
            return make_error(ErrorCode::IoError, "Failed to sync collection file after redo",
                              col_path.string());
        }
        std::fclose(f);
    }

    // 3. Undo phase: roll back incomplete (Active) transactions in reverse LSN order.
    if (!active_txns.empty()) {
        std::unordered_set<TxnId> active_set(active_txns.begin(), active_txns.end());
        for (auto it = scan.records.rbegin(); it != scan.records.rend(); ++it) {
            const WalRecord& rec = *it;
            if (rec.type != WalRecordType::PageWrite || !active_set.contains(rec.txn_id)) {
                continue;
            }
            const auto path_it = collection_paths.find(rec.collection_id);
            if (path_it == collection_paths.end()) {
                return make_error(ErrorCode::WalError,
                                  "Active WAL record references unknown collection_id",
                                  std::to_string(rec.collection_id));
            }
            const std::filesystem::path& col_path = path_it->second;

            if (rec.before_image.empty()) {
                // This page was appended by the loser transaction: truncate file back if present.
                if (rec.page_id == 0) {
                    return make_error(ErrorCode::CorruptWal,
                                      "Invalid empty before-image for Page 0");
                }
                std::error_code ec;
                const std::uint64_t fsize = std::filesystem::file_size(col_path, ec);
                if (ec) {
                    return make_error(ErrorCode::IoError, "Failed to stat file during undo",
                                      ec.message());
                }
                const std::uint64_t target_size =
                    static_cast<std::uint64_t>(rec.page_id) * kPageSize;
                if (fsize > target_size) {
                    std::filesystem::resize_file(col_path, target_size, ec);
                    if (ec) {
                        return make_error(ErrorCode::IoError,
                                          "Failed to truncate newly appended page during undo",
                                          ec.message());
                    }
                    ++report.undo_pages_applied;
                    modified_files.insert(col_path);
                }
                continue;
            }

            if (rec.before_image.size() != kPageSize) {
                return make_error(ErrorCode::CorruptWal,
                                  "WAL undo before-image is not kPageSize bytes");
            }
            auto file_res = open_rw_binary(col_path);
            if (!file_res.ok()) {
                return file_res.error();
            }
            std::FILE* f = file_res.value();
            const Status wr_st = write_full_page(f, rec.page_id, rec.before_image, col_path);
            const bool synced = wr_st.ok() && commit_file(f);
            std::fclose(f);
            if (!wr_st.ok()) {
                return wr_st.error();
            }
            if (!synced) {
                return make_error(ErrorCode::IoError, "Failed to sync collection after undo",
                                  col_path.string());
            }
            ++report.undo_pages_applied;
            modified_files.insert(col_path);
        }
    }

    // Ensure every modified file has synced data pages before writing Abort records to WAL.
    for (const auto& col_path : modified_files) {
        if (!std::filesystem::exists(col_path)) {
            continue;
        }
        auto file_res = open_rw_binary(col_path);
        if (!file_res.ok()) {
            return file_res.error();
        }
        const bool synced = commit_file(file_res.value());
        std::fclose(file_res.value());
        if (!synced) {
            return make_error(ErrorCode::IoError, "Failed to sync collection after recovery",
                              col_path.string());
        }
    }

    if (crash_point == CrashPoint::DuringRecoveryAfterUndoBeforeFinish &&
        (!active_txns.empty() || report.redo_pages_applied > 0)) {
        std::_Exit(99);
    }

    if (!active_txns.empty()) {
        auto wal_res = WalManager::open_or_create(wal_path, scan.max_lsn);
        if (!wal_res.ok()) {
            return wal_res.error();
        }
        WalManager wal = std::move(wal_res.value());
        for (const TxnId tid : active_txns) {
            auto ab_lsn = wal.append_abort(tid, txn_states[tid].last_lsn);
            if (!ab_lsn.ok()) {
                return ab_lsn.error();
            }
        }
        const Status fl = wal.flush();
        if (!fl.ok()) {
            return fl.error();
        }
        report.max_lsn = wal.last_assigned_lsn();
        const Status cl = wal.close();
        if (!cl.ok()) {
            return cl.error();
        }
    }

    return report;
}

}  // namespace nexus
