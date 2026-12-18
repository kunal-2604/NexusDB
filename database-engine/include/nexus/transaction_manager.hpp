#pragma once

#include "nexus/error.hpp"
#include "nexus/storage_types.hpp"
#include "nexus/wal.hpp"

#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace nexus {

enum class TxnState {
    Active,
    Committed,
    Aborted,
};

struct TxnUndoPage {
    std::uint64_t collection_id{0};
    PageId page_id{0};
    std::vector<std::uint8_t> before_image;  // Empty if page was newly appended by this txn.
};

struct ActiveTransaction {
    TxnId txn_id{0};
    TxnState state{TxnState::Active};
    Lsn last_lsn{0};
    std::vector<TxnUndoPage> undo_log;
};

/// Single-writer transaction coordinator backed by `WalManager`.
class TransactionManager {
public:
    TransactionManager() = default;
    explicit TransactionManager(WalManager* wal, TxnId initial_next_txn_id = 1) noexcept
        : wal_(wal), next_txn_id_(initial_next_txn_id) {}

    void set_wal(WalManager* wal, TxnId next_txn_id) noexcept {
        wal_ = wal;
        next_txn_id_ = next_txn_id;
    }

    [[nodiscard]] Result<TxnId> begin();
    [[nodiscard]] Result<Lsn> log_page_write(TxnId txn_id, std::uint64_t collection_id,
                                             PageId page_id,
                                             std::span<const std::uint8_t> before_image,
                                             std::span<const std::uint8_t> after_image,
                                             Lsn preassigned_lsn = 0);
    [[nodiscard]] Status commit(TxnId txn_id);
    [[nodiscard]] Result<std::vector<TxnUndoPage>> abort(TxnId txn_id);
    [[nodiscard]] Result<std::vector<TxnUndoPage>> take_undo_for_abort(TxnId txn_id);
    [[nodiscard]] Status finalize_abort(TxnId txn_id);

    [[nodiscard]] bool has_active_transaction() const noexcept {
        return active_.has_value();
    }

    [[nodiscard]] std::optional<TxnId> active_txn_id() const noexcept {
        return active_.has_value() ? std::optional<TxnId>(active_->txn_id) : std::nullopt;
    }

    [[nodiscard]] TxnId next_txn_id() const noexcept {
        return next_txn_id_;
    }

private:
    WalManager* wal_{nullptr};
    TxnId next_txn_id_{1};
    std::optional<ActiveTransaction> active_;
};

/// Shared runtime WAL/Transaction handle attached across Database, Collections, and storage layers.
struct WalRuntime {
    std::optional<WalManager> wal;
    TransactionManager txn;
    CrashPoint crash_point{CrashPoint::None};
    bool enabled{false};
};

}  // namespace nexus
