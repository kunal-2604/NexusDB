#pragma once

#include "nexus/error.hpp"
#include "nexus/storage_types.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <span>
#include <vector>

namespace nexus {

using TxnId = std::uint64_t;

inline constexpr std::array<std::uint8_t, 8> kWalMagic = {
    'N', 'X', 'W', 'A', 'L', 'v', '1', '\0',
};
inline constexpr std::array<std::uint8_t, 4> kWalRecordMagic = {
    'N', 'X', 'W', 'R',
};
inline constexpr std::uint16_t kWalFormatVersion = 1;
inline constexpr std::size_t kWalHeaderSize = 32;
inline constexpr std::size_t kWalRecordHeaderSize = 40;
inline constexpr std::size_t kWalRecordCrcSize = 4;

enum class WalRecordType : std::uint16_t {
    Begin = 1,
    PageWrite = 2,
    Commit = 3,
    Abort = 4,
    Checkpoint = 5,
};

/// Controlled process-termination crash points for fault-injection testing.
enum class CrashPoint {
    None = 0,
    AfterWalPageWriteBeforeDataFlush = 1,
    AfterDataPageWriteBeforeCommit = 2,
    AfterCommitRecordFlushBeforeDataFlush = 3,
    DuringCheckpointBeforeWalReplace = 4,
    DuringRecoveryAfterUndoBeforeFinish = 5,
};

struct WalHeader {
    std::uint16_t format_version{kWalFormatVersion};
    std::uint16_t header_length{static_cast<std::uint16_t>(kWalHeaderSize)};
    std::uint32_t flags{0};
    Lsn checkpoint_lsn{0};
    std::uint32_t header_checksum{0};

    [[nodiscard]] std::array<std::uint8_t, kWalHeaderSize> encode() const noexcept;
    [[nodiscard]] static Result<WalHeader> decode(std::span<const std::uint8_t> src);
};

struct WalRecord {
    WalRecordType type{WalRecordType::Begin};
    Lsn lsn{0};
    Lsn prev_lsn{0};
    TxnId txn_id{0};
    std::uint64_t collection_id{0};
    PageId page_id{0};
    std::vector<std::uint8_t> before_image;
    std::vector<std::uint8_t> after_image;
    Lsn checkpoint_lsn{0};

    [[nodiscard]] std::vector<std::uint8_t> encode() const;
};

struct WalScanResult {
    WalHeader header{};
    std::vector<WalRecord> records;
    std::size_t valid_bytes{kWalHeaderSize};
    bool truncated_tail{false};
    Lsn max_lsn{0};
    TxnId max_txn_id{0};
};

/// Write-Ahead Log manager handling framed CRC-32 records, OS sync, and safe checkpoints.
class WalManager {
public:
    ~WalManager();
    WalManager(const WalManager&) = delete;
    WalManager& operator=(const WalManager&) = delete;
    WalManager(WalManager&& other) noexcept;
    WalManager& operator=(WalManager&& other) noexcept;

    [[nodiscard]] static Result<WalManager> open_or_create(const std::filesystem::path& wal_path,
                                                            Lsn initial_lsn = 0);
    [[nodiscard]] static Result<WalScanResult> scan_file(const std::filesystem::path& wal_path);
    [[nodiscard]] static Status truncate_tail(const std::filesystem::path& wal_path,
                                              std::size_t valid_bytes);

    [[nodiscard]] Result<Lsn> append_begin(TxnId txn_id);
    [[nodiscard]] Result<Lsn> append_page_write(TxnId txn_id, Lsn prev_lsn,
                                                std::uint64_t collection_id, PageId page_id,
                                                std::span<const std::uint8_t> before_image,
                                                std::span<const std::uint8_t> after_image);
    [[nodiscard]] Result<Lsn> append_page_write_with_lsn(Lsn explicit_lsn, TxnId txn_id, Lsn prev_lsn,
                                                         std::uint64_t collection_id, PageId page_id,
                                                         std::span<const std::uint8_t> before_image,
                                                         std::span<const std::uint8_t> after_image);
    [[nodiscard]] Result<Lsn> append_commit(TxnId txn_id, Lsn prev_lsn);
    [[nodiscard]] Result<Lsn> append_abort(TxnId txn_id, Lsn prev_lsn);

    /// Flushes and OS-syncs buffered WAL bytes; updates `flushed_lsn()`.
    [[nodiscard]] Status flush();

    /// Ensures `flushed_lsn() >= target_lsn` (write-ahead rule).
    [[nodiscard]] Status flush_up_to(Lsn target_lsn);

    /// Atomically replaces the WAL with a clean checkpoint header + Checkpoint record.
    [[nodiscard]] Status reset_with_checkpoint(Lsn checkpoint_lsn, CrashPoint crash_point = CrashPoint::None);

    [[nodiscard]] Status close();

    [[nodiscard]] Lsn reserve_next_lsn() noexcept {
        return ++next_lsn_;
    }

    [[nodiscard]] Lsn last_assigned_lsn() const noexcept {
        return next_lsn_;
    }

    [[nodiscard]] Lsn flushed_lsn() const noexcept {
        return flushed_lsn_;
    }

    [[nodiscard]] const std::filesystem::path& path() const noexcept {
        return path_;
    }

private:
    WalManager() = default;

    [[nodiscard]] Result<Lsn> append_record_internal(const WalRecord& rec);

    std::FILE* file_{nullptr};
    std::filesystem::path path_;
    Lsn next_lsn_{0};
    Lsn buffered_lsn_{0};
    Lsn flushed_lsn_{0};
};

}  // namespace nexus
