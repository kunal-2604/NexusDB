#include "nexus/document_manager.hpp"

#include "disk_collection_state.hpp"
#include "nexus/serializer.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdlib>

namespace nexus {

namespace {

class AutoTxnScope {
public:
    AutoTxnScope() = default;
    AutoTxnScope(const AutoTxnScope&) = delete;
    AutoTxnScope& operator=(const AutoTxnScope&) = delete;
    AutoTxnScope(AutoTxnScope&& other) noexcept
        : runtime_(std::move(other.runtime_)),
          collection_(other.collection_),
          txn_id_(other.txn_id_),
          owns_txn_(other.owns_txn_),
          finished_(other.finished_) {
        other.owns_txn_ = false;
        other.finished_ = true;
    }

    ~AutoTxnScope() {
        rollback_best_effort();
    }

    [[nodiscard]] static Result<AutoTxnScope> enter(Collection& col,
                                                    std::shared_ptr<WalRuntime> runtime) {
        AutoTxnScope scope;
        scope.collection_ = &col;
        if (runtime != nullptr && runtime->enabled && !runtime->txn.has_active_transaction()) {
            scope.runtime_ = std::move(runtime);
            auto tid_res = scope.runtime_->txn.begin();
            if (!tid_res.ok()) {
                return tid_res.error();
            }
            scope.txn_id_ = tid_res.value();
            scope.owns_txn_ = true;
        }
        return scope;
    }

    [[nodiscard]] Status commit() {
        if (!owns_txn_) {
            finished_ = true;
            return Status::success();
        }
        if (runtime_->crash_point == CrashPoint::AfterDataPageWriteBeforeCommit) {
            (void)collection_->flush();
            std::_Exit(99);
        }
        const Status st = runtime_->txn.commit(txn_id_);
        if (!st.ok()) {
            return st;
        }
        finished_ = true;
        if (runtime_->crash_point == CrashPoint::AfterCommitRecordFlushBeforeDataFlush) {
            std::_Exit(99);
        }
        return Status::success();
    }

private:
    void rollback_best_effort() {
        if (owns_txn_ && !finished_ && runtime_ != nullptr &&
            runtime_->txn.has_active_transaction()) {
            auto undo_res = runtime_->txn.take_undo_for_abort(txn_id_);
            if (undo_res.ok()) {
                (void)collection_->rollback_pages_and_reload(undo_res.value());
                (void)runtime_->txn.finalize_abort(txn_id_);
            }
            finished_ = true;
        }
    }

    std::shared_ptr<WalRuntime> runtime_;
    Collection* collection_{nullptr};
    TxnId txn_id_{0};
    bool owns_txn_{false};
    bool finished_{false};
};

RecordId make_mem_rid(std::uint64_t seq) noexcept {
    return RecordId{
        1ULL + (seq >> 16U),
        static_cast<SlotId>(seq & 0xFFFFU),
        1U,
    };
}

std::uint64_t mem_seq_from_rid(const RecordId& rid) noexcept {
    return ((rid.page_id - 1ULL) << 16U) | static_cast<std::uint64_t>(rid.slot_id);
}

Status ensure_disk_open(const DiskCollectionState* disk) {
    if (disk == nullptr || !disk->open || !disk->file_manager.is_open()) {
        return make_error(ErrorCode::DatabaseClosed, "Persistent collection is closed");
    }
    return Status::success();
}

}  // namespace

Result<DocumentId> DocumentManager::insert(Collection& collection, nlohmann::json body) {
    if (!body.is_object()) {
        return make_error(ErrorCode::InvalidDocument, "Document root must be a JSON object");
    }

    if (body.contains("_id")) {
        auto doc = Document::create(std::move(body));
        if (!doc.ok()) {
            return doc.error();
        }
        return insert(collection, std::move(doc.value()));
    }

    for (std::size_t attempt = 0; attempt < kMaxIdGenerationAttempts; ++attempt) {
        DocumentId candidate = DocumentId::generate();
        if (!collection.contains(candidate)) {
            auto doc = Document::create_with_id(std::move(candidate), std::move(body));
            if (!doc.ok()) {
                return doc.error();
            }
            return insert(collection, std::move(doc.value()));
        }
    }

    return make_error(ErrorCode::InternalError,
                      "Failed to generate unique document _id after bounded retries");
}

Result<DocumentId> DocumentManager::insert(Collection& collection, Document document) {
    const DocumentId id = document.id();

    if (collection.disk_ == nullptr) {
        if (collection.documents_.contains(id)) {
            return make_error(ErrorCode::DuplicateDocumentId,
                              "Document with the given '_id' already exists in collection",
                              id.value());
        }
        const Status idx_valid = collection.mem_indexes_->validate_insert(document.json());
        if (!idx_valid.ok()) {
            return idx_valid.error();
        }
        auto val_res = collection.schema_registry_.check_write(document.json());
        if (!val_res.ok()) {
            return val_res.error();
        }
        collection.last_validation_report_ = val_res.value();

        const std::uint64_t seq = collection.next_mem_seq_++;
        const RecordId mem_rid = make_mem_rid(seq);
        const Status pk_st = collection.mem_indexes_->primary().insert_doc_id(id, mem_rid);
        if (!pk_st.ok()) {
            return pk_st.error();
        }
        const Status sec_st = collection.mem_indexes_->on_insert(document.json(), mem_rid);
        if (!sec_st.ok()) {
            (void)collection.mem_indexes_->primary().remove_doc_id(id);
            return sec_st.error();
        }
        collection.mem_seq_to_id_.emplace(seq, id);
        collection.mem_id_to_rid_.emplace(id, mem_rid);
        collection.schema_registry_.observe_insert(document.json());
        collection.documents_.emplace(id, std::move(document));
        return id;
    }

    const Status open_st = ensure_disk_open(collection.disk_.get());
    if (!open_st.ok()) {
        return open_st.error();
    }
    if (collection.disk_->index_manager.primary().contains(id)) {
        return make_error(ErrorCode::DuplicateDocumentId,
                          "Document with the given '_id' already exists in collection", id.value());
    }

    const Status idx_valid = collection.disk_->index_manager.validate_insert(document.json());
    if (!idx_valid.ok()) {
        return idx_valid.error();
    }
    auto val_res = collection.schema_registry_.check_write(document.json());
    if (!val_res.ok()) {
        return val_res.error();
    }
    collection.last_validation_report_ = val_res.value();

    auto bytes_res = Serializer::serialize(document);
    if (!bytes_res.ok()) {
        return bytes_res.error();
    }

    auto txn_res = AutoTxnScope::enter(collection, collection.disk_->wal_runtime);
    if (!txn_res.ok()) {
        return txn_res.error();
    }
    AutoTxnScope txn_scope = std::move(txn_res.value());

    auto rid_res = collection.disk_->record_manager.insert_record(bytes_res.value());
    if (!rid_res.ok()) {
        return rid_res.error();
    }
    const RecordId rid = rid_res.value();

    const Status pk_st = collection.disk_->index_manager.primary().insert_doc_id(id, rid);
    if (!pk_st.ok()) {
        (void)collection.disk_->record_manager.delete_record(rid);
        return pk_st.error();
    }

    const Status sec_st = collection.disk_->index_manager.on_insert(document.json(), rid);
    if (!sec_st.ok()) {
        (void)collection.disk_->index_manager.primary().remove_doc_id(id);
        (void)collection.disk_->record_manager.delete_record(rid);
        return sec_st.error();
    }

    const Status cm = txn_scope.commit();
    if (!cm.ok()) {
        return cm.error();
    }
    collection.schema_registry_.observe_insert(document.json());
    return id;
}

Result<Document> DocumentManager::find_by_id(const Collection& collection, const DocumentId& id) {
    if (collection.disk_ == nullptr) {
        const auto it = collection.documents_.find(id);
        if (it == collection.documents_.end()) {
            return make_error(ErrorCode::DocumentNotFound, "Document not found", id.value());
        }
        return it->second;
    }

    const Status open_st = ensure_disk_open(collection.disk_.get());
    if (!open_st.ok()) {
        return open_st.error();
    }

    const auto rid_opt = collection.disk_->index_manager.primary().find_rid(id);
    if (!rid_opt.has_value()) {
        return make_error(ErrorCode::DocumentNotFound, "Document not found", id.value());
    }

    auto raw_res = collection.disk_->record_manager.fetch_record(*rid_opt);
    if (!raw_res.ok()) {
        return raw_res.error();
    }
    auto doc_res = Serializer::deserialize(raw_res.value());
    if (!doc_res.ok()) {
        return doc_res.error();
    }
    if (doc_res.value().id() != id) {
        return make_error(ErrorCode::CorruptRecord,
                          "Stored document _id disagrees with primary lookup map", id.value());
    }
    return doc_res.value();
}

Status DocumentManager::update_by_id(Collection& collection, const DocumentId& id,
                                     const DocumentUpdate& update) {
    if (collection.disk_ == nullptr) {
        const auto it = collection.documents_.find(id);
        if (it == collection.documents_.end()) {
            return make_error(ErrorCode::DocumentNotFound, "Document not found", id.value());
        }
        Document updated = it->second;
        const Status apply_st = updated.apply_update(update);
        if (!apply_st.ok()) {
            return apply_st.error();
        }
        auto val_res = collection.schema_registry_.check_write(updated.json());
        if (!val_res.ok()) {
            return val_res.error();
        }
        collection.last_validation_report_ = val_res.value();

        const RecordId mem_rid = collection.mem_id_to_rid_.at(id);
        const Status sec_st = collection.mem_indexes_->on_update(
            it->second.json(), mem_rid, updated.json(), mem_rid);
        if (!sec_st.ok()) {
            return sec_st.error();
        }
        collection.schema_registry_.observe_update(it->second.json(), updated.json());
        it->second = std::move(updated);
        return Status::success();
    }

    const Status open_st = ensure_disk_open(collection.disk_.get());
    if (!open_st.ok()) {
        return open_st.error();
    }

    const auto old_rid_opt = collection.disk_->index_manager.primary().find_rid(id);
    if (!old_rid_opt.has_value()) {
        return make_error(ErrorCode::DocumentNotFound, "Document not found", id.value());
    }
    const RecordId old_rid = *old_rid_opt;

    auto raw_res = collection.disk_->record_manager.fetch_record(old_rid);
    if (!raw_res.ok()) {
        return raw_res.error();
    }
    auto doc_res = Serializer::deserialize(raw_res.value());
    if (!doc_res.ok()) {
        return doc_res.error();
    }
    if (doc_res.value().id() != id) {
        return make_error(ErrorCode::CorruptRecord,
                          "Stored document _id disagrees with primary lookup map", id.value());
    }

    const Document old_doc = doc_res.value();
    Document updated = std::move(doc_res.value());
    const Status apply_st = updated.apply_update(update);
    if (!apply_st.ok()) {
        return apply_st.error();
    }

    // Validate new secondary index keys before writing to disk.
    for (const auto& meta : collection.disk_->index_manager.secondary_metadata()) {
        auto key_opt = IndexKey::extract_from_document(updated.json(), meta.field_path);
        if (!key_opt.has_value()) {
            continue;
        }
        if (!key_opt->ok()) {
            return key_opt->error();
        }
        if (meta.unique) {
            auto idx_res = collection.disk_->index_manager.get_index(meta.name);
            if (idx_res.ok()) {
                for (const RecordId& found_rid : idx_res.value()->find_eq(key_opt->value())) {
                    if (found_rid != old_rid) {
                        return make_error(ErrorCode::DuplicateKey,
                                          "Duplicate key in unique index", meta.name);
                    }
                }
            }
        }
    }

    auto val_res = collection.schema_registry_.check_write(updated.json());
    if (!val_res.ok()) {
        return val_res.error();
    }
    collection.last_validation_report_ = val_res.value();

    auto new_bytes = Serializer::serialize(updated);
    if (!new_bytes.ok()) {
        return new_bytes.error();
    }

    auto txn_res = AutoTxnScope::enter(collection, collection.disk_->wal_runtime);
    if (!txn_res.ok()) {
        return txn_res.error();
    }
    AutoTxnScope txn_scope = std::move(txn_res.value());

    auto new_rid_res = collection.disk_->record_manager.replace_record(old_rid, new_bytes.value());
    if (!new_rid_res.ok()) {
        return new_rid_res.error();
    }
    const RecordId new_rid = new_rid_res.value();

    const Status pk_st = collection.disk_->index_manager.primary().update_doc_id(id, new_rid);
    if (!pk_st.ok()) {
        return pk_st.error();
    }
    const Status idx_st =
        collection.disk_->index_manager.on_update(old_doc.json(), old_rid, updated.json(), new_rid);
    if (!idx_st.ok()) {
        return idx_st.error();
    }
    const Status cm = txn_scope.commit();
    if (!cm.ok()) {
        return cm.error();
    }
    collection.schema_registry_.observe_update(old_doc.json(), updated.json());
    return Status::success();
}

Status DocumentManager::update_by_id(Collection& collection, const DocumentId& id,
                                     const nlohmann::json& patch) {
    DocumentUpdate update;
    update.set_fields = patch;
    return update_by_id(collection, id, update);
}

Status DocumentManager::delete_by_id(Collection& collection, const DocumentId& id) {
    if (collection.disk_ == nullptr) {
        const auto it = collection.documents_.find(id);
        if (it == collection.documents_.end()) {
            return make_error(ErrorCode::DocumentNotFound, "Document not found", id.value());
        }
        const auto rid_it = collection.mem_id_to_rid_.find(id);
        if (rid_it != collection.mem_id_to_rid_.end()) {
            collection.mem_indexes_->on_delete(it->second.json(), rid_it->second);
            (void)collection.mem_indexes_->primary().remove_doc_id(id);
            collection.mem_seq_to_id_.erase(mem_seq_from_rid(rid_it->second));
            collection.mem_id_to_rid_.erase(rid_it);
        }
        const nlohmann::json deleted_json = it->second.json();
        collection.documents_.erase(it);
        collection.last_validation_report_.reset();
        collection.schema_registry_.observe_delete(deleted_json);
        return Status::success();
    }

    const Status open_st = ensure_disk_open(collection.disk_.get());
    if (!open_st.ok()) {
        return open_st.error();
    }

    const auto rid_opt = collection.disk_->index_manager.primary().find_rid(id);
    if (!rid_opt.has_value()) {
        return make_error(ErrorCode::DocumentNotFound, "Document not found", id.value());
    }
    const RecordId rid = *rid_opt;

    auto raw_res = collection.disk_->record_manager.fetch_record(rid);
    if (!raw_res.ok()) {
        return raw_res.error();
    }
    auto doc_res = Serializer::deserialize(raw_res.value());
    if (!doc_res.ok()) {
        return doc_res.error();
    }

    auto txn_res = AutoTxnScope::enter(collection, collection.disk_->wal_runtime);
    if (!txn_res.ok()) {
        return txn_res.error();
    }
    AutoTxnScope txn_scope = std::move(txn_res.value());

    const Status del_st = collection.disk_->record_manager.delete_record(rid);
    if (!del_st.ok()) {
        return del_st.error();
    }
    (void)collection.disk_->index_manager.primary().remove_doc_id(id);
    collection.disk_->index_manager.on_delete(doc_res.value().json(), rid);
    const Status cm = txn_scope.commit();
    if (!cm.ok()) {
        return cm.error();
    }
    collection.last_validation_report_.reset();
    collection.schema_registry_.observe_delete(doc_res.value().json());
    return Status::success();
}

}  // namespace nexus
