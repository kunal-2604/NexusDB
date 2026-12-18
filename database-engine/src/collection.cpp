#include "nexus/collection.hpp"

#include "disk_collection_state.hpp"
#include "nexus/document_manager.hpp"
#include "nexus/serializer.hpp"
#include "nexus/slotted_page.hpp"

#include <algorithm>
#include <cstddef>
#include <map>
#include <set>
#include <span>
#include <tuple>
#include <unordered_set>

namespace nexus {

namespace {

std::tuple<PageId, SlotId, Generation> rid_tuple(const RecordId& rid) noexcept {
    return {rid.page_id, rid.slot_id, rid.generation};
}

}  // namespace

Collection::Collection(std::uint64_t id, std::string name)
    : metadata_{id, std::move(name)}, mem_indexes_(std::make_unique<IndexManager>()) {}

Collection::~Collection() {
    if (disk_ != nullptr && disk_->open && disk_->file_manager.is_open()) {
        (void)disk_->record_manager.flush();
        (void)disk_->file_manager.close();
        disk_->open = false;
    }
}

Collection::Collection(Collection&&) noexcept = default;
Collection& Collection::operator=(Collection&&) noexcept = default;

Result<std::unique_ptr<Collection>> Collection::create_persistent(
    std::uint64_t id, std::string name, const std::filesystem::path& file_path,
    std::size_t buffer_pool_frames) {
    auto fm_res = FileManager::create(file_path, id);
    if (!fm_res.ok()) {
        return fm_res.error();
    }
    FileManager fm = std::move(fm_res.value());
    auto bp_res = BufferPool::create(fm, buffer_pool_frames);
    if (!bp_res.ok()) {
        return bp_res.error();
    }

    auto col = std::make_unique<Collection>(id, std::move(name));
    col->disk_ =
        std::make_unique<DiskCollectionState>(std::move(fm), std::move(bp_res.value()));
    col->disk_->buffer_pool =
        BufferPool::create(col->disk_->file_manager, buffer_pool_frames).value();
    col->disk_->allocator = PageAllocator(col->disk_->file_manager, col->disk_->buffer_pool);
    col->disk_->record_manager = RecordManager(col->disk_->file_manager, col->disk_->buffer_pool,
                                               col->disk_->allocator);
    return col;
}

Result<std::unique_ptr<Collection>> Collection::open_persistent(
    std::uint64_t id, std::string name, const std::filesystem::path& file_path,
    std::size_t buffer_pool_frames, std::vector<IndexMetadata> initial_indexes,
    std::optional<PersistedSchemaConfig> initial_schema) {
    auto fm_res = FileManager::open(file_path);
    if (!fm_res.ok()) {
        return fm_res.error();
    }
    if (fm_res.value().file_header().collection_id != id) {
        return make_error(ErrorCode::CorruptPage,
                          "Collection file header collection_id disagrees with catalog", name);
    }

    auto col = std::make_unique<Collection>(id, std::move(name));
    FileManager fm = std::move(fm_res.value());
    auto bp_res = BufferPool::create(fm, buffer_pool_frames);
    if (!bp_res.ok()) {
        return bp_res.error();
    }
    col->disk_ =
        std::make_unique<DiskCollectionState>(std::move(fm), std::move(bp_res.value()));
    col->disk_->buffer_pool =
        BufferPool::create(col->disk_->file_manager, buffer_pool_frames).value();
    col->disk_->allocator = PageAllocator(col->disk_->file_manager, col->disk_->buffer_pool);
    col->disk_->record_manager = RecordManager(col->disk_->file_manager, col->disk_->buffer_pool,
                                               col->disk_->allocator);

    for (auto& meta : initial_indexes) {
        const Status reg_st = col->disk_->index_manager.register_secondary_index(std::move(meta));
        if (!reg_st.ok()) {
            return reg_st.error();
        }
    }

    if (initial_schema.has_value()) {
        col->schema_registry_.set_sample_policy(initial_schema->sample_policy);
        const Status sch_st = col->schema_registry_.set_enforced_schema(initial_schema->enforced);
        if (!sch_st.ok()) {
            return sch_st.error();
        }
    }

    const Status rebuild_st = col->rebuild_indexes_from_disk();
    if (!rebuild_st.ok()) {
        return rebuild_st.error();
    }
    if (initial_schema.has_value()) {
        col->schema_registry_.restore_schema_version(initial_schema->schema_version);
    }

    return col;
}

Status Collection::rebuild_indexes_from_disk() {
    if (disk_ == nullptr || !disk_->open || !disk_->file_manager.is_open()) {
        return make_error(ErrorCode::DatabaseClosed, "Persistent collection is closed");
    }

    disk_->index_manager.clear_all_entries();
    std::vector<nlohmann::json> scanned_docs;
    const std::uint64_t total_pages = disk_->file_manager.page_count();
    for (PageId pid = 1; pid < total_pages; ++pid) {
        auto pinned_res = disk_->buffer_pool.fetch_pinned(pid);
        if (!pinned_res.ok()) {
            return pinned_res.error();
        }
        auto page_res = SlottedPage::from_bytes(pinned_res.value().bytes());
        if (!page_res.ok()) {
            return page_res.error();
        }
        const SlottedPage& page = page_res.value();
        if (page.page_type() != PageType::Data) {
            continue;
        }
        for (SlotId slot_id = 0; slot_id < page.slot_count(); ++slot_id) {
            auto slot_res = page.slot_entry(slot_id);
            if (!slot_res.ok()) {
                return slot_res.error();
            }
            const SlotEntry& slot = slot_res.value();
            if (slot.flags != SlotFlags::Live) {
                continue;
            }
            const RecordId rid{pid, slot_id, slot.generation};
            auto view_res = page.fetch_view(rid);
            if (!view_res.ok()) {
                return view_res.error();
            }
            auto doc_res = Serializer::deserialize(view_res.value());
            if (!doc_res.ok()) {
                return doc_res.error();
            }
            const Status pk_st =
                disk_->index_manager.primary().insert_doc_id(doc_res.value().id(), rid);
            if (!pk_st.ok()) {
                return pk_st.error();
            }
            const Status sec_st =
                disk_->index_manager.on_insert(doc_res.value().json(), rid);
            if (!sec_st.ok()) {
                return sec_st.error();
            }
            scanned_docs.push_back(doc_res.value().json());
        }
    }
    schema_registry_.recompute(scanned_docs, 0, true);
    return Status::success();
}

IndexManager& Collection::active_indexes() noexcept {
    return (disk_ != nullptr) ? disk_->index_manager : *mem_indexes_;
}

const IndexManager& Collection::active_indexes() const noexcept {
    return (disk_ != nullptr) ? disk_->index_manager : *mem_indexes_;
}

std::size_t Collection::size() const noexcept {
    if (disk_ != nullptr) {
        return disk_->index_manager.primary().size();
    }
    return documents_.size();
}

bool Collection::empty() const noexcept {
    return size() == 0;
}

bool Collection::contains(const DocumentId& id) const {
    if (disk_ != nullptr) {
        return disk_->index_manager.primary().contains(id);
    }
    return documents_.contains(id);
}

std::vector<DocumentId> Collection::list_ids() const {
    if (disk_ != nullptr) {
        return disk_->index_manager.primary().list_doc_ids();
    }
    std::vector<DocumentId> ids;
    ids.reserve(documents_.size());
    for (const auto& [id, doc] : documents_) {
        (void)doc;
        ids.push_back(id);
    }
    std::sort(ids.begin(), ids.end());
    return ids;
}

std::optional<RecordId> Collection::rid_for(const DocumentId& id) const {
    if (disk_ != nullptr) {
        return disk_->index_manager.primary().find_rid(id);
    }
    const auto it = mem_id_to_rid_.find(id);
    if (it == mem_id_to_rid_.end()) {
        return std::nullopt;
    }
    return it->second;
}

Result<DocumentId> Collection::insert(nlohmann::json body) {
    return DocumentManager::insert(*this, std::move(body));
}

Result<DocumentId> Collection::insert(Document document) {
    return DocumentManager::insert(*this, std::move(document));
}

Result<Document> Collection::find_by_id(const DocumentId& id) const {
    return DocumentManager::find_by_id(*this, id);
}

Status Collection::update_by_id(const DocumentId& id, const DocumentUpdate& update) {
    return DocumentManager::update_by_id(*this, id, update);
}

Status Collection::update_by_id(const DocumentId& id, const nlohmann::json& patch) {
    return DocumentManager::update_by_id(*this, id, patch);
}

Status Collection::delete_by_id(const DocumentId& id) {
    return DocumentManager::delete_by_id(*this, id);
}

Result<Document> Collection::fetch_by_rid(const RecordId& rid) const {
    return fetch_by_rid_internal(rid);
}

std::optional<CollectionStorageStats> Collection::storage_stats() const noexcept {
    if (disk_ == nullptr) {
        return std::nullopt;
    }
    const auto& fm_metrics = disk_->file_manager.metrics();
    const auto& bp_metrics = disk_->buffer_pool.metrics();
    return CollectionStorageStats{
        .page_reads = fm_metrics.page_reads,
        .page_writes = fm_metrics.page_writes,
        .cache_hits = bp_metrics.cache_hits,
        .cache_misses = bp_metrics.cache_misses,
    };
}

Result<Document> Collection::fetch_by_rid_internal(const RecordId& rid) const {
    if (disk_ == nullptr) {
        const std::uint64_t seq =
            ((rid.page_id - 1ULL) << 16U) | static_cast<std::uint64_t>(rid.slot_id);
        const auto id_it = mem_seq_to_id_.find(seq);
        if (id_it == mem_seq_to_id_.end()) {
            return make_error(ErrorCode::RecordNotFound, "In-memory RID not found");
        }
        return documents_.at(id_it->second);
    }
    if (!disk_->open || !disk_->file_manager.is_open()) {
        return make_error(ErrorCode::DatabaseClosed, "Persistent collection is closed");
    }
    auto raw = disk_->record_manager.fetch_record(rid);
    if (!raw.ok()) {
        return raw.error();
    }
    return Serializer::deserialize(raw.value());
}

Result<std::vector<Document>> Collection::scan_all() const {
    std::vector<Document> docs;
    if (disk_ == nullptr) {
        docs.reserve(documents_.size());
        for (const auto& id : list_ids()) {
            docs.push_back(documents_.at(id));
        }
        return docs;
    }
    if (!disk_->open || !disk_->file_manager.is_open()) {
        return make_error(ErrorCode::DatabaseClosed, "Persistent collection is closed");
    }

    const std::uint64_t total_pages = disk_->file_manager.page_count();
    for (PageId pid = 1; pid < total_pages; ++pid) {
        auto pinned_res = disk_->buffer_pool.fetch_pinned(pid);
        if (!pinned_res.ok()) {
            return pinned_res.error();
        }
        auto page_res = SlottedPage::from_bytes(pinned_res.value().bytes());
        if (!page_res.ok()) {
            return page_res.error();
        }
        const SlottedPage& page = page_res.value();
        if (page.page_type() != PageType::Data) {
            continue;
        }
        for (SlotId slot_id = 0; slot_id < page.slot_count(); ++slot_id) {
            auto slot_res = page.slot_entry(slot_id);
            if (!slot_res.ok() || slot_res.value().flags != SlotFlags::Live) {
                continue;
            }
            const RecordId rid{pid, slot_id, slot_res.value().generation};
            auto view_res = page.fetch_view(rid);
            if (!view_res.ok()) {
                return view_res.error();
            }
            auto doc_res = Serializer::deserialize(view_res.value());
            if (!doc_res.ok()) {
                return doc_res.error();
            }
            docs.push_back(std::move(doc_res.value()));
        }
    }
    return docs;
}

Status Collection::create_index(std::string name, std::string field_path, IndexType type,
                                bool unique) {
    if (disk_ != nullptr && (!disk_->open || !disk_->file_manager.is_open())) {
        return make_error(ErrorCode::DatabaseClosed, "Persistent collection is closed");
    }

    IndexMetadata meta{std::move(name), std::move(field_path), type, unique};
    const std::string created_name = meta.name;
    const Status reg_st = active_indexes().register_secondary_index(meta);
    if (!reg_st.ok()) {
        return reg_st.error();
    }

    auto idx_res = active_indexes().get_index_mut(created_name);
    if (!idx_res.ok()) {
        return idx_res.error();
    }
    IIndex* idx = idx_res.value();

    // Backfill index from existing documents.
    for (const auto& [doc_id, rid] : active_indexes().primary().all_entries()) {
        (void)doc_id;
        auto doc_res = fetch_by_rid_internal(rid);
        if (!doc_res.ok()) {
            (void)active_indexes().drop_secondary_index(created_name);
            return doc_res.error();
        }
        auto key_opt = IndexKey::extract_from_document(doc_res.value().json(), meta.field_path);
        if (!key_opt.has_value()) {
            continue;
        }
        if (!key_opt->ok()) {
            (void)active_indexes().drop_secondary_index(created_name);
            return key_opt->error();
        }
        const Status ins_st = idx->insert(key_opt->value(), rid);
        if (!ins_st.ok()) {
            (void)active_indexes().drop_secondary_index(created_name);
            return ins_st.error();
        }
    }

    if (on_metadata_changed_) {
        const Status hook_st = on_metadata_changed_();
        if (!hook_st.ok()) {
            (void)active_indexes().drop_secondary_index(created_name);
            return hook_st.error();
        }
    }
    return Status::success();
}

Status Collection::drop_index(std::string_view name) {
    if (disk_ != nullptr && (!disk_->open || !disk_->file_manager.is_open())) {
        return make_error(ErrorCode::DatabaseClosed, "Persistent collection is closed");
    }
    const Status st = active_indexes().drop_secondary_index(name);
    if (!st.ok()) {
        return st.error();
    }
    if (on_metadata_changed_) {
        return on_metadata_changed_();
    }
    return Status::success();
}

std::vector<IndexMetadata> Collection::list_indexes() const {
    return active_indexes().list_indexes();
}

std::vector<IndexMetadata> Collection::secondary_indexes() const {
    return active_indexes().secondary_metadata();
}

Result<IndexStats> Collection::index_stats(std::string_view index_name) const {
    auto idx_res = active_indexes().get_index(index_name);
    if (!idx_res.ok()) {
        return idx_res.error();
    }
    return idx_res.value()->stats();
}

Result<std::vector<RecordId>> Collection::index_lookup_eq_rids(std::string_view index_name,
                                                               const nlohmann::json& value) const {
    auto idx_res = active_indexes().get_index(index_name);
    if (!idx_res.ok()) {
        return idx_res.error();
    }
    auto key_res = IndexKey::from_json(value);
    if (!key_res.ok()) {
        return key_res.error();
    }
    return idx_res.value()->find_eq(key_res.value());
}

Result<std::vector<RecordId>> Collection::index_range_rids(
    std::string_view index_name, const std::optional<nlohmann::json>& min_val, bool min_inclusive,
    const std::optional<nlohmann::json>& max_val, bool max_inclusive) const {
    auto idx_res = active_indexes().get_index(index_name);
    if (!idx_res.ok()) {
        return idx_res.error();
    }
    std::optional<IndexKey> min_key;
    if (min_val.has_value()) {
        auto k = IndexKey::from_json(*min_val);
        if (!k.ok()) {
            return k.error();
        }
        min_key = std::move(k.value());
    }
    std::optional<IndexKey> max_key;
    if (max_val.has_value()) {
        auto k = IndexKey::from_json(*max_val);
        if (!k.ok()) {
            return k.error();
        }
        max_key = std::move(k.value());
    }
    return idx_res.value()->range_scan(min_key, min_inclusive, max_key, max_inclusive);
}

Result<std::vector<Document>> Collection::find_by_index_eq(std::string_view index_name,
                                                           const nlohmann::json& value) const {
    auto idx_res = active_indexes().get_index(index_name);
    if (!idx_res.ok()) {
        return idx_res.error();
    }
    auto key_res = IndexKey::from_json(value);
    if (!key_res.ok()) {
        return key_res.error();
    }
    const IndexKey target_key = key_res.value();
    const std::string& field_path = idx_res.value()->metadata().field_path;

    std::vector<Document> docs;
    for (const RecordId& rid : idx_res.value()->find_eq(target_key)) {
        auto doc_res = fetch_by_rid_internal(rid);
        if (!doc_res.ok()) {
            return doc_res.error();
        }
        auto extracted = IndexKey::extract_from_document(doc_res.value().json(), field_path);
        if (extracted.has_value() && extracted->ok() && extracted->value() == target_key) {
            docs.push_back(std::move(doc_res.value()));
        }
    }
    return docs;
}

Result<std::vector<Document>> Collection::find_by_index_range(
    std::string_view index_name, const std::optional<nlohmann::json>& min_val, bool min_inclusive,
    const std::optional<nlohmann::json>& max_val, bool max_inclusive) const {
    auto idx_res = active_indexes().get_index(index_name);
    if (!idx_res.ok()) {
        return idx_res.error();
    }
    std::optional<IndexKey> min_key;
    if (min_val.has_value()) {
        auto k = IndexKey::from_json(*min_val);
        if (!k.ok()) {
            return k.error();
        }
        min_key = std::move(k.value());
    }
    std::optional<IndexKey> max_key;
    if (max_val.has_value()) {
        auto k = IndexKey::from_json(*max_val);
        if (!k.ok()) {
            return k.error();
        }
        max_key = std::move(k.value());
    }

    auto rids_res = idx_res.value()->range_scan(min_key, min_inclusive, max_key, max_inclusive);
    if (!rids_res.ok()) {
        return rids_res.error();
    }

    const std::string& field_path = idx_res.value()->metadata().field_path;
    std::vector<Document> docs;
    docs.reserve(rids_res.value().size());
    for (const RecordId& rid : rids_res.value()) {
        auto doc_res = fetch_by_rid_internal(rid);
        if (!doc_res.ok()) {
            return doc_res.error();
        }
        auto extracted = IndexKey::extract_from_document(doc_res.value().json(), field_path);
        if (!extracted.has_value() || !extracted->ok()) {
            continue;
        }
        const IndexKey& actual = extracted->value();
        if (min_key.has_value() && !(min_inclusive ? (actual >= *min_key) : (actual > *min_key))) {
            continue;
        }
        if (max_key.has_value() && !(max_inclusive ? (actual <= *max_key) : (actual < *max_key))) {
            continue;
        }
        docs.push_back(std::move(doc_res.value()));
    }
    return docs;
}

Status Collection::flush() {
    if (disk_ == nullptr) {
        return Status::success();
    }
    if (!disk_->open || !disk_->file_manager.is_open()) {
        return make_error(ErrorCode::DatabaseClosed, "Persistent collection is closed");
    }
    return disk_->record_manager.flush();
}

Status Collection::close() {
    if (disk_ == nullptr || !disk_->open) {
        return Status::success();
    }
    const Status fl = disk_->record_manager.flush();
    const Status cl = disk_->file_manager.close();
    disk_->open = false;
    if (!fl.ok()) {
        return fl.error();
    }
    return cl;
}

Result<ConsistencyReport> Collection::check_consistency() const {
    ConsistencyReport report;
    if (disk_ == nullptr) {
        report.id_map_entries = documents_.size();
        return report;
    }
    if (!disk_->open || !disk_->file_manager.is_open()) {
        return make_error(ErrorCode::DatabaseClosed, "Persistent collection is closed");
    }

    report.id_map_entries = disk_->index_manager.primary().size();
    std::unordered_set<DocumentId> seen_ids;
    seen_ids.reserve(report.id_map_entries);

    const std::uint64_t total_pages = disk_->file_manager.page_count();
    for (PageId pid = 1; pid < total_pages; ++pid) {
        ++report.pages_scanned;
        auto pinned_res = disk_->buffer_pool.fetch_pinned(pid);
        if (!pinned_res.ok()) {
            report.issues.push_back("Failed to fetch page " + std::to_string(pid) + ": " +
                                    pinned_res.error().format());
            continue;
        }
        auto page_res = SlottedPage::from_bytes(pinned_res.value().bytes());
        if (!page_res.ok()) {
            report.issues.push_back("Corrupt page " + std::to_string(pid) + ": " +
                                    page_res.error().format());
            continue;
        }
        const SlottedPage& page = page_res.value();
        if (page.page_type() != PageType::Data) {
            continue;
        }

        for (SlotId slot_id = 0; slot_id < page.slot_count(); ++slot_id) {
            auto slot_res = page.slot_entry(slot_id);
            if (!slot_res.ok()) {
                report.issues.push_back("Invalid slot entry on page " + std::to_string(pid));
                continue;
            }
            const SlotEntry& slot = slot_res.value();
            if (slot.flags != SlotFlags::Live) {
                continue;
            }
            ++report.live_records_on_disk;
            const RecordId rid{pid, slot_id, slot.generation};
            auto view_res = page.fetch_view(rid);
            if (!view_res.ok()) {
                report.issues.push_back("Failed to read live slot on page " + std::to_string(pid));
                continue;
            }
            auto doc_res = Serializer::deserialize(view_res.value());
            if (!doc_res.ok()) {
                report.issues.push_back("Corrupt record at page=" + std::to_string(pid) +
                                        " slot=" + std::to_string(slot_id) + ": " +
                                        doc_res.error().format());
                continue;
            }
            const DocumentId& doc_id = doc_res.value().id();
            if (!seen_ids.insert(doc_id).second) {
                report.issues.push_back("Duplicate document _id on disk: " + doc_id.value());
                continue;
            }
            const auto rid_opt = disk_->index_manager.primary().find_rid(doc_id);
            if (!rid_opt.has_value()) {
                report.issues.push_back("Missing ID map entry for live document: " +
                                        doc_id.value());
            } else if (*rid_opt != rid) {
                report.issues.push_back("RID mismatch in ID map for document: " + doc_id.value());
            }
        }
    }

    for (const auto& doc_id : disk_->index_manager.primary().list_doc_ids()) {
        if (!seen_ids.contains(doc_id)) {
            report.issues.push_back("Dangling ID map entry with no live record on disk: " +
                                    doc_id.value());
        }
    }

    return report;
}

Result<IndexConsistencyReport> Collection::check_index_consistency() const {
    if (disk_ != nullptr && (!disk_->open || !disk_->file_manager.is_open())) {
        return make_error(ErrorCode::DatabaseClosed, "Persistent collection is closed");
    }

    IndexConsistencyReport report;
    const auto indexes = list_indexes();
    report.indexes_checked = indexes.size();

    // Build ground-truth (RecordId, Document) list directly from storage or in-memory store.
    std::vector<std::pair<RecordId, Document>> live_docs;
    if (disk_ == nullptr) {
        for (const auto& [doc_id, doc] : documents_) {
            live_docs.emplace_back(mem_id_to_rid_.at(doc_id), doc);
        }
    } else {
        const std::uint64_t total_pages = disk_->file_manager.page_count();
        for (PageId pid = 1; pid < total_pages; ++pid) {
            auto pinned_res = disk_->buffer_pool.fetch_pinned(pid);
            if (!pinned_res.ok()) {
                report.issues.push_back("Failed to fetch page " + std::to_string(pid));
                continue;
            }
            auto page_res = SlottedPage::from_bytes(pinned_res.value().bytes());
            if (!page_res.ok()) {
                report.issues.push_back("Corrupt page " + std::to_string(pid));
                continue;
            }
            const SlottedPage& page = page_res.value();
            if (page.page_type() != PageType::Data) {
                continue;
            }
            for (SlotId slot_id = 0; slot_id < page.slot_count(); ++slot_id) {
                auto slot_res = page.slot_entry(slot_id);
                if (!slot_res.ok() || slot_res.value().flags != SlotFlags::Live) {
                    continue;
                }
                const RecordId rid{pid, slot_id, slot_res.value().generation};
                auto view_res = page.fetch_view(rid);
                if (!view_res.ok()) {
                    report.issues.push_back("Failed to read live slot");
                    continue;
                }
                auto doc_res = Serializer::deserialize(view_res.value());
                if (!doc_res.ok()) {
                    report.issues.push_back("Corrupt record during index consistency scan");
                    continue;
                }
                live_docs.emplace_back(rid, std::move(doc_res.value()));
            }
        }
    }
    report.records_scanned = live_docs.size();

    using EntryKey = std::tuple<std::vector<std::uint8_t>, PageId, SlotId, Generation>;
    for (const auto& meta : indexes) {
        auto idx_res = active_indexes().get_index(meta.name);
        if (!idx_res.ok()) {
            report.issues.push_back("Missing index in IndexManager: " + meta.name);
            continue;
        }
        const IIndex* idx = idx_res.value();

        if (meta.type == IndexType::BPlusTree) {
            const auto* bpt = dynamic_cast<const BPlusTreeIndex*>(idx);
            if (bpt != nullptr) {
                const Status tree_st = bpt->validate_tree();
                if (!tree_st.ok()) {
                    report.issues.push_back("B+ tree validation failed for '" + meta.name +
                                            "': " + tree_st.error().format());
                }
            }
        }

        std::set<EntryKey> expected;
        for (const auto& [rid, doc] : live_docs) {
            auto key_opt = IndexKey::extract_from_document(doc.json(), meta.field_path);
            if (!key_opt.has_value()) {
                continue;
            }
            if (!key_opt->ok()) {
                report.issues.push_back("Unindexable field value in live record for index '" +
                                        meta.name + "'");
                continue;
            }
            const auto [p, s, g] = rid_tuple(rid);
            expected.emplace(key_opt->value().encoded_bytes(), p, s, g);
        }

        std::set<EntryKey> actual;
        for (const auto& [key, rid] : idx->all_entries()) {
            const auto [p, s, g] = rid_tuple(rid);
            actual.emplace(key.encoded_bytes(), p, s, g);
        }

        for (const auto& item : expected) {
            if (!actual.contains(item)) {
                report.issues.push_back("Index '" + meta.name + "' is missing expected entry");
            }
        }
        for (const auto& item : actual) {
            if (!expected.contains(item)) {
                report.issues.push_back("Index '" + meta.name + "' contains stale/extra entry");
            }
        }
    }

    return report;
}

void Collection::set_metadata_change_hook(std::function<Status()> hook) {
    on_metadata_changed_ = std::move(hook);
}

void Collection::attach_wal(std::shared_ptr<WalRuntime> runtime) noexcept {
    if (disk_ == nullptr) {
        return;
    }
    disk_->wal_runtime = runtime;
    disk_->buffer_pool.set_wal(runtime);
    disk_->allocator.attach_wal(runtime, metadata_.id);
    disk_->record_manager.attach_wal(runtime, metadata_.id);
}

Status Collection::rollback_pages_and_reload(const std::vector<TxnUndoPage>& undo_pages) {
    if (disk_ == nullptr || !disk_->open || !disk_->file_manager.is_open()) {
        return make_error(ErrorCode::DatabaseClosed, "Persistent collection is closed");
    }

    bool any_modified = false;
    bool need_truncate = false;
    for (auto it = undo_pages.rbegin(); it != undo_pages.rend(); ++it) {
        if (it->collection_id != metadata_.id) {
            continue;
        }
        any_modified = true;
        if (it->before_image.empty()) {
            if (it->page_id == 0) {
                return make_error(ErrorCode::WalError, "Invalid empty before-image for Page 0");
            }
            disk_->buffer_pool.discard_page(it->page_id);
            need_truncate = true;
            continue;
        }
        if (it->before_image.size() != kPageSize) {
            return make_error(ErrorCode::WalError, "Undo before-image size is not kPageSize");
        }
        std::span<const std::uint8_t, kPageSize> img(it->before_image.data(), kPageSize);
        if (it->page_id == 0) {
            auto hdr_res = FileHeader::decode(img);
            if (!hdr_res.ok()) {
                return hdr_res.error();
            }
            const Status wr = disk_->file_manager.write_file_header(hdr_res.value());
            if (!wr.ok()) {
                return wr.error();
            }
        } else {
            const Status ow = disk_->buffer_pool.overwrite_page_for_undo(it->page_id, img);
            if (!ow.ok()) {
                return ow.error();
            }
        }
    }

    if (!any_modified) {
        return Status::success();
    }
    if (need_truncate) {
        const Status tr =
            disk_->file_manager.truncate_to_pages(disk_->file_manager.file_header().page_count);
        if (!tr.ok()) {
            return tr.error();
        }
    }
    const Status sy = disk_->file_manager.sync();
    if (!sy.ok()) {
        return sy.error();
    }
    disk_->record_manager.reset_scan_hints();
    return rebuild_indexes_from_disk();
}

Status Collection::set_enforced_schema(EnforcedSchema schema) {
    const Status st = schema_registry_.set_enforced_schema(std::move(schema));
    if (!st.ok()) {
        return st;
    }
    if (on_metadata_changed_) {
        return on_metadata_changed_();
    }
    return Status::success();
}

Status Collection::set_validation_mode(ValidationMode mode) {
    const Status st = schema_registry_.set_validation_mode(mode);
    if (!st.ok()) {
        return st;
    }
    if (on_metadata_changed_) {
        return on_metadata_changed_();
    }
    return Status::success();
}

Status Collection::set_schema_sample_policy(SamplePolicy policy) {
    schema_registry_.set_sample_policy(policy);
    if (policy == SamplePolicy::RedactedPreview) {
        const Status rec = recompute_observed_schema(0);
        if (!rec.ok()) {
            return rec;
        }
    }
    if (on_metadata_changed_) {
        return on_metadata_changed_();
    }
    return Status::success();
}

Status Collection::recompute_observed_schema(std::size_t sample_limit) {
    auto docs_res = scan_all();
    if (!docs_res.ok()) {
        return docs_res.error();
    }
    std::vector<nlohmann::json> raw;
    raw.reserve(docs_res.value().size());
    for (const auto& doc : docs_res.value()) {
        raw.push_back(doc.json());
    }
    schema_registry_.recompute(raw, sample_limit, sample_limit == 0);
    if (on_metadata_changed_) {
        return on_metadata_changed_();
    }
    return Status::success();
}

}  // namespace nexus
