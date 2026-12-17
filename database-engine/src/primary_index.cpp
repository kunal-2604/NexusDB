#include "nexus/primary_index.hpp"

#include <algorithm>

namespace nexus {

PrimaryIndex::PrimaryIndex()
    : metadata_{"_id_pk", "_id", IndexType::Primary, true} {}

Status PrimaryIndex::insert(const IndexKey& key, const RecordId& rid) {
    if (key.type() != IndexValueType::String || key.encoded_bytes().empty()) {
        return make_error(ErrorCode::UnsupportedIndexKeyType,
                          "Primary _id index requires string keys");
    }
    const std::string raw(key.encoded_bytes().begin() + 1, key.encoded_bytes().end());
    auto id_res = DocumentId::from_string(raw);
    if (!id_res.ok()) {
        return id_res.error();
    }
    return insert_doc_id(id_res.value(), rid);
}

Status PrimaryIndex::remove(const IndexKey& key, const RecordId& rid) {
    if (key.type() != IndexValueType::String || key.encoded_bytes().empty()) {
        return make_error(ErrorCode::UnsupportedIndexKeyType,
                          "Primary _id index requires string keys");
    }
    const std::string raw(key.encoded_bytes().begin() + 1, key.encoded_bytes().end());
    auto id_res = DocumentId::from_string(raw);
    if (!id_res.ok()) {
        return id_res.error();
    }
    const auto it = map_.find(id_res.value());
    if (it == map_.end() || it->second != rid) {
        return make_error(ErrorCode::RecordNotFound, "Primary index entry not found");
    }
    map_.erase(it);
    return Status::success();
}

std::vector<RecordId> PrimaryIndex::find_eq(const IndexKey& key) const {
    if (key.type() != IndexValueType::String || key.encoded_bytes().empty()) {
        return {};
    }
    const std::string raw(key.encoded_bytes().begin() + 1, key.encoded_bytes().end());
    auto id_res = DocumentId::from_string(raw);
    if (!id_res.ok()) {
        return {};
    }
    const auto rid = find_rid(id_res.value());
    if (!rid.has_value()) {
        return {};
    }
    return {*rid};
}

Result<std::vector<RecordId>> PrimaryIndex::range_scan(
    const std::optional<IndexKey>& /*min_key*/, bool /*min_inclusive*/,
    const std::optional<IndexKey>& /*max_key*/, bool /*max_inclusive*/) const {
    return make_error(ErrorCode::InvalidArgument,
                      "Primary hash index does not support ordered range scans");
}

std::vector<std::pair<IndexKey, RecordId>> PrimaryIndex::all_entries() const {
    std::vector<std::pair<IndexKey, RecordId>> out;
    out.reserve(map_.size());
    for (const auto& [doc_id, rid] : map_) {
        out.emplace_back(IndexKey::from_string(doc_id.view()), rid);
    }
    return out;
}

void PrimaryIndex::clear() {
    map_.clear();
}

IndexStats PrimaryIndex::stats() const {
    return IndexStats{
        .key_count = map_.size(),
        .entry_count = map_.size(),
        .height = 0,
        .node_count = map_.bucket_count(),
    };
}

Status PrimaryIndex::insert_doc_id(const DocumentId& id, const RecordId& rid) {
    if (map_.contains(id)) {
        return make_error(ErrorCode::DuplicateDocumentId,
                          "Document with the given '_id' already exists in collection", id.value());
    }
    map_.emplace(id, rid);
    return Status::success();
}

Status PrimaryIndex::update_doc_id(const DocumentId& id, const RecordId& new_rid) {
    const auto it = map_.find(id);
    if (it == map_.end()) {
        return make_error(ErrorCode::DocumentNotFound, "Document not found in primary index",
                          id.value());
    }
    it->second = new_rid;
    return Status::success();
}

Status PrimaryIndex::remove_doc_id(const DocumentId& id) {
    if (map_.erase(id) == 0) {
        return make_error(ErrorCode::DocumentNotFound, "Document not found in primary index",
                          id.value());
    }
    return Status::success();
}

std::optional<RecordId> PrimaryIndex::find_rid(const DocumentId& id) const {
    const auto it = map_.find(id);
    if (it == map_.end()) {
        return std::nullopt;
    }
    return it->second;
}

bool PrimaryIndex::contains(const DocumentId& id) const {
    return map_.contains(id);
}

std::vector<DocumentId> PrimaryIndex::list_doc_ids() const {
    std::vector<DocumentId> ids;
    ids.reserve(map_.size());
    for (const auto& [doc_id, rid] : map_) {
        (void)rid;
        ids.push_back(doc_id);
    }
    std::sort(ids.begin(), ids.end());
    return ids;
}

}  // namespace nexus
