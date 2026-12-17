#include "nexus/document_manager.hpp"

#include "disk_collection_state.hpp"
#include "nexus/serializer.hpp"
#include "nexus/slotted_page.hpp"

namespace nexus {

namespace {

bool collection_contains_id(const Collection& collection, const DocumentId& id) {
    return collection.contains(id);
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
        if (!collection_contains_id(collection, candidate)) {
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
        collection.documents_.emplace(id, std::move(document));
        return id;
    }

    const Status open_st = ensure_disk_open(collection.disk_.get());
    if (!open_st.ok()) {
        return open_st.error();
    }
    if (collection.disk_->id_to_rid.contains(id)) {
        return make_error(ErrorCode::DuplicateDocumentId,
                          "Document with the given '_id' already exists in collection", id.value());
    }

    auto bytes_res = Serializer::serialize(document);
    if (!bytes_res.ok()) {
        return bytes_res.error();
    }
    auto rid_res = collection.disk_->record_manager.insert_record(bytes_res.value());
    if (!rid_res.ok()) {
        return rid_res.error();
    }
    collection.disk_->id_to_rid.emplace(id, rid_res.value());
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

    const auto it = collection.disk_->id_to_rid.find(id);
    if (it == collection.disk_->id_to_rid.end()) {
        return make_error(ErrorCode::DocumentNotFound, "Document not found", id.value());
    }

    auto raw_res = collection.disk_->record_manager.fetch_record(it->second);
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
        return it->second.apply_update(update);
    }

    const Status open_st = ensure_disk_open(collection.disk_.get());
    if (!open_st.ok()) {
        return open_st.error();
    }

    const auto it = collection.disk_->id_to_rid.find(id);
    if (it == collection.disk_->id_to_rid.end()) {
        return make_error(ErrorCode::DocumentNotFound, "Document not found", id.value());
    }
    const RecordId old_rid = it->second;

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

    Document updated = std::move(doc_res.value());
    const Status apply_st = updated.apply_update(update);
    if (!apply_st.ok()) {
        return apply_st.error();
    }

    auto new_bytes = Serializer::serialize(updated);
    if (!new_bytes.ok()) {
        return new_bytes.error();
    }

    auto new_rid = collection.disk_->record_manager.replace_record(old_rid, new_bytes.value());
    if (!new_rid.ok()) {
        return new_rid.error();
    }
    it->second = new_rid.value();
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
        const auto erased = collection.documents_.erase(id);
        if (erased == 0) {
            return make_error(ErrorCode::DocumentNotFound, "Document not found", id.value());
        }
        return Status::success();
    }

    const Status open_st = ensure_disk_open(collection.disk_.get());
    if (!open_st.ok()) {
        return open_st.error();
    }

    const auto it = collection.disk_->id_to_rid.find(id);
    if (it == collection.disk_->id_to_rid.end()) {
        return make_error(ErrorCode::DocumentNotFound, "Document not found", id.value());
    }
    const Status del_st = collection.disk_->record_manager.delete_record(it->second);
    if (!del_st.ok()) {
        return del_st.error();
    }
    collection.disk_->id_to_rid.erase(it);
    return Status::success();
}

}  // namespace nexus
