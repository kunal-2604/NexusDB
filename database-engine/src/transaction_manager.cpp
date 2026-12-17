#include "nexus/transaction_manager.hpp"

namespace nexus {

Result<TxnId> TransactionManager::begin() {
    if (wal_ == nullptr) {
        return make_error(ErrorCode::WalError, "WAL is not attached to TransactionManager");
    }
    if (active_.has_value()) {
        return make_error(ErrorCode::TransactionAlreadyActive,
                          "Another write transaction is already active",
                          std::to_string(active_->txn_id));
    }

    const TxnId id = next_txn_id_++;
    auto lsn_res = wal_->append_begin(id);
    if (!lsn_res.ok()) {
        return lsn_res.error();
    }

    ActiveTransaction txn;
    txn.txn_id = id;
    txn.state = TxnState::Active;
    txn.last_lsn = lsn_res.value();
    active_ = std::move(txn);
    return id;
}

Result<Lsn> TransactionManager::log_page_write(TxnId txn_id, std::uint64_t collection_id,
                                               PageId page_id,
                                               std::span<const std::uint8_t> before_image,
                                               std::span<const std::uint8_t> after_image,
                                               Lsn preassigned_lsn) {
    if (wal_ == nullptr) {
        return make_error(ErrorCode::WalError, "WAL is not attached to TransactionManager");
    }
    if (!active_.has_value() || active_->txn_id != txn_id) {
        return make_error(ErrorCode::NoActiveTransaction, "No matching active transaction",
                          std::to_string(txn_id));
    }

    Result<Lsn> lsn_res(0ULL);
    if (preassigned_lsn != 0) {
        lsn_res = wal_->append_page_write_with_lsn(preassigned_lsn, txn_id, active_->last_lsn,
                                                   collection_id, page_id, before_image,
                                                   after_image);
    } else {
        lsn_res = wal_->append_page_write(txn_id, active_->last_lsn, collection_id, page_id,
                                          before_image, after_image);
    }
    if (!lsn_res.ok()) {
        return lsn_res.error();
    }

    active_->last_lsn = lsn_res.value();
    TxnUndoPage undo;
    undo.collection_id = collection_id;
    undo.page_id = page_id;
    undo.before_image.assign(before_image.begin(), before_image.end());
    active_->undo_log.push_back(std::move(undo));
    return lsn_res.value();
}

Status TransactionManager::commit(TxnId txn_id) {
    if (wal_ == nullptr) {
        return make_error(ErrorCode::WalError, "WAL is not attached to TransactionManager");
    }
    if (!active_.has_value() || active_->txn_id != txn_id) {
        return make_error(ErrorCode::NoActiveTransaction, "No matching active transaction",
                          std::to_string(txn_id));
    }

    auto lsn_res = wal_->append_commit(txn_id, active_->last_lsn);
    if (!lsn_res.ok()) {
        return lsn_res.error();
    }

    // Commit durability boundary: WAL Commit record MUST be synced to disk before acknowledging!
    const Status fl = wal_->flush();
    if (!fl.ok()) {
        return fl.error();
    }

    active_.reset();
    return Status::success();
}

Result<std::vector<TxnUndoPage>> TransactionManager::abort(TxnId txn_id) {
    auto undo_res = take_undo_for_abort(txn_id);
    if (!undo_res.ok()) {
        return undo_res.error();
    }
    const Status fin = finalize_abort(txn_id);
    if (!fin.ok()) {
        return fin.error();
    }
    return undo_res;
}

Result<std::vector<TxnUndoPage>> TransactionManager::take_undo_for_abort(TxnId txn_id) {
    if (wal_ == nullptr) {
        return make_error(ErrorCode::WalError, "WAL is not attached to TransactionManager");
    }
    if (!active_.has_value() || active_->txn_id != txn_id) {
        return make_error(ErrorCode::NoActiveTransaction, "No matching active transaction",
                          std::to_string(txn_id));
    }

    std::vector<TxnUndoPage> undo = std::move(active_->undo_log);
    active_->undo_log.clear();
    return undo;
}

Status TransactionManager::finalize_abort(TxnId txn_id) {
    if (wal_ == nullptr) {
        return make_error(ErrorCode::WalError, "WAL is not attached to TransactionManager");
    }
    if (!active_.has_value() || active_->txn_id != txn_id) {
        return make_error(ErrorCode::NoActiveTransaction, "No matching active transaction",
                          std::to_string(txn_id));
    }

    auto lsn_res = wal_->append_abort(txn_id, active_->last_lsn);
    if (!lsn_res.ok()) {
        return lsn_res.error();
    }
    const Status fl = wal_->flush();
    if (!fl.ok()) {
        return fl.error();
    }

    active_.reset();
    return Status::success();
}

}  // namespace nexus
