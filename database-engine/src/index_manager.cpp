#include "nexus/index_manager.hpp"

#include "nexus/catalog_manager.hpp"

#include <utility>

namespace nexus {

namespace {

bool is_valid_segment_char(char ch) noexcept {
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ||
           ch == '_' || ch == '-';
}

}  // namespace

Status IndexManager::validate_index_name(std::string_view name) {
    if (name == "_id_pk") {
        return make_error(ErrorCode::InvalidIndexDefinition,
                          "Index name '_id_pk' is reserved for the primary index");
    }
    return validate_identifier(name, "Index", ErrorCode::InvalidIndexDefinition);
}

Status IndexManager::validate_field_path(std::string_view field_path) {
    if (field_path.empty() || field_path.size() > 128U) {
        return make_error(ErrorCode::InvalidIndexDefinition,
                          "Index field_path must be 1..128 characters");
    }
    if (field_path.front() == '.' || field_path.back() == '.') {
        return make_error(ErrorCode::InvalidIndexDefinition,
                          "Index field_path must not start or end with '.'",
                          std::string(field_path));
    }
    std::size_t start = 0;
    while (start <= field_path.size()) {
        const std::size_t dot = field_path.find('.', start);
        const std::string_view seg = (dot == std::string_view::npos)
                                         ? field_path.substr(start)
                                         : field_path.substr(start, dot - start);
        if (seg.empty()) {
            return make_error(ErrorCode::InvalidIndexDefinition,
                              "Index field_path must not contain empty segments",
                              std::string(field_path));
        }
        for (const char ch : seg) {
            if (!is_valid_segment_char(ch)) {
                return make_error(ErrorCode::InvalidIndexDefinition,
                                  "Index field_path contains invalid character",
                                  std::string(field_path));
            }
        }
        if (dot == std::string_view::npos) {
            break;
        }
        start = dot + 1;
    }
    return Status::success();
}

Status IndexManager::register_secondary_index(IndexMetadata metadata) {
    const Status name_st = validate_index_name(metadata.name);
    if (!name_st.ok()) {
        return name_st.error();
    }
    const Status path_st = validate_field_path(metadata.field_path);
    if (!path_st.ok()) {
        return path_st.error();
    }
    if (metadata.type == IndexType::Primary) {
        return make_error(ErrorCode::InvalidIndexDefinition,
                          "Cannot register a secondary index with IndexType::Primary");
    }
    if (secondary_.find(metadata.name) != secondary_.end()) {
        return make_error(ErrorCode::IndexAlreadyExists, "Index already exists", metadata.name);
    }

    std::unique_ptr<IIndex> idx;
    const std::string key_name = metadata.name;
    if (metadata.type == IndexType::Hash) {
        idx = std::make_unique<HashIndex>(std::move(metadata));
    } else {
        idx = std::make_unique<BPlusTreeIndex>(std::move(metadata));
    }
    secondary_.emplace(key_name, std::move(idx));
    return Status::success();
}

Status IndexManager::drop_secondary_index(std::string_view name) {
    if (name == primary_.metadata().name) {
        return make_error(ErrorCode::InvalidIndexDefinition,
                          "Cannot drop built-in primary '_id_pk' index");
    }
    const auto it = secondary_.find(name);
    if (it == secondary_.end()) {
        return make_error(ErrorCode::IndexNotFound, "Index not found", std::string(name));
    }
    secondary_.erase(it);
    return Status::success();
}

bool IndexManager::has_index(std::string_view name) const {
    return name == primary_.metadata().name || secondary_.find(name) != secondary_.end();
}

Result<const IIndex*> IndexManager::get_index(std::string_view name) const {
    if (name == primary_.metadata().name) {
        return &primary_;
    }
    const auto it = secondary_.find(name);
    if (it == secondary_.end()) {
        return make_error(ErrorCode::IndexNotFound, "Index not found", std::string(name));
    }
    return it->second.get();
}

Result<IIndex*> IndexManager::get_index_mut(std::string_view name) {
    if (name == primary_.metadata().name) {
        return &primary_;
    }
    const auto it = secondary_.find(name);
    if (it == secondary_.end()) {
        return make_error(ErrorCode::IndexNotFound, "Index not found", std::string(name));
    }
    return it->second.get();
}

std::vector<IndexMetadata> IndexManager::list_indexes() const {
    std::vector<IndexMetadata> out;
    out.reserve(1U + secondary_.size());
    out.push_back(primary_.metadata());
    for (const auto& [name, idx] : secondary_) {
        (void)name;
        out.push_back(idx->metadata());
    }
    return out;
}

std::vector<IndexMetadata> IndexManager::secondary_metadata() const {
    std::vector<IndexMetadata> out;
    out.reserve(secondary_.size());
    for (const auto& [name, idx] : secondary_) {
        (void)name;
        out.push_back(idx->metadata());
    }
    return out;
}

Status IndexManager::validate_insert(const nlohmann::json& doc) const {
    for (const auto& [name, idx] : secondary_) {
        (void)name;
        auto key_opt = IndexKey::extract_from_document(doc, idx->metadata().field_path);
        if (!key_opt.has_value()) {
            continue;
        }
        if (!key_opt->ok()) {
            return key_opt->error();
        }
        if (idx->metadata().unique && !idx->find_eq(key_opt->value()).empty()) {
            return make_error(ErrorCode::DuplicateKey, "Duplicate key in unique index",
                              idx->metadata().name);
        }
    }
    return Status::success();
}

Status IndexManager::on_insert(const nlohmann::json& doc, const RecordId& rid) {
    const Status valid = validate_insert(doc);
    if (!valid.ok()) {
        return valid.error();
    }

    std::vector<std::pair<IIndex*, IndexKey>> applied;
    applied.reserve(secondary_.size());
    for (auto& [name, idx] : secondary_) {
        (void)name;
        auto key_opt = IndexKey::extract_from_document(doc, idx->metadata().field_path);
        if (!key_opt.has_value()) {
            continue;
        }
        const Status ins = idx->insert(key_opt->value(), rid);
        if (!ins.ok()) {
            for (auto& [applied_idx, applied_key] : applied) {
                (void)applied_idx->remove(applied_key, rid);
            }
            return ins.error();
        }
        applied.emplace_back(idx.get(), key_opt->value());
    }
    return Status::success();
}

Status IndexManager::on_update(const nlohmann::json& old_doc, const RecordId& old_rid,
                               const nlohmann::json& new_doc, const RecordId& new_rid) {
    // Validate all new secondary keys first before mutating any index.
    struct PlannedChange {
        IIndex* idx;
        std::optional<IndexKey> old_key;
        std::optional<IndexKey> new_key;
    };
    std::vector<PlannedChange> plan;
    plan.reserve(secondary_.size());

    for (auto& [name, idx] : secondary_) {
        (void)name;
        std::optional<IndexKey> old_key;
        if (auto ok_opt = IndexKey::extract_from_document(old_doc, idx->metadata().field_path);
            ok_opt.has_value() && ok_opt->ok()) {
            old_key = ok_opt->value();
        }

        std::optional<IndexKey> new_key;
        if (auto nk_opt = IndexKey::extract_from_document(new_doc, idx->metadata().field_path);
            nk_opt.has_value()) {
            if (!nk_opt->ok()) {
                return nk_opt->error();
            }
            new_key = nk_opt->value();
        }

        if (idx->metadata().unique && new_key.has_value()) {
            const auto existing = idx->find_eq(*new_key);
            for (const RecordId& found_rid : existing) {
                if (found_rid != old_rid) {
                    return make_error(ErrorCode::DuplicateKey, "Duplicate key in unique index",
                                      idx->metadata().name);
                }
            }
        }

        if (old_key != new_key || (new_key.has_value() && old_rid != new_rid)) {
            plan.push_back(PlannedChange{idx.get(), std::move(old_key), std::move(new_key)});
        }
    }

    for (const auto& ch : plan) {
        if (ch.old_key.has_value()) {
            (void)ch.idx->remove(*ch.old_key, old_rid);
        }
        if (ch.new_key.has_value()) {
            const Status st = ch.idx->insert(*ch.new_key, new_rid);
            if (!st.ok()) {
                return st.error();
            }
        }
    }
    return Status::success();
}

void IndexManager::on_delete(const nlohmann::json& doc, const RecordId& rid) {
    for (auto& [name, idx] : secondary_) {
        (void)name;
        auto key_opt = IndexKey::extract_from_document(doc, idx->metadata().field_path);
        if (key_opt.has_value() && key_opt->ok()) {
            (void)idx->remove(key_opt->value(), rid);
        }
    }
}

void IndexManager::clear_all_entries() {
    primary_.clear();
    for (auto& [name, idx] : secondary_) {
        (void)name;
        idx->clear();
    }
}

}  // namespace nexus
