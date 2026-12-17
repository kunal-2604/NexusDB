#include "nexus/collection.hpp"

#include "disk_collection_state.hpp"
#include "nexus/document_manager.hpp"
#include "nexus/serializer.hpp"
#include "nexus/slotted_page.hpp"

#include <algorithm>
#include <unordered_set>

namespace nexus {

Collection::Collection(std::uint64_t id, std::string name)
    : metadata_{id, std::move(name)} {}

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
    // Rebind internal references after DiskCollectionState moves fm/bp into place.
    col->disk_->buffer_pool =
        BufferPool::create(col->disk_->file_manager, buffer_pool_frames).value();
    col->disk_->allocator = PageAllocator(col->disk_->file_manager, col->disk_->buffer_pool);
    col->disk_->record_manager = RecordManager(col->disk_->file_manager, col->disk_->buffer_pool,
                                               col->disk_->allocator);
    return col;
}

Result<std::unique_ptr<Collection>> Collection::open_persistent(
    std::uint64_t id, std::string name, const std::filesystem::path& file_path,
    std::size_t buffer_pool_frames) {
    auto fm_res = FileManager::open(file_path);
    if (!fm_res.ok()) {
        return fm_res.error();
    }
    if (fm_res.value().file_header().collection_id != id) {
        return make_error(ErrorCode::CorruptPage,
                          "Collection file header collection_id disagrees with catalog",
                          name);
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

    // Rebuild primary _id -> RID map by scanning all live records on disk.
    const std::uint64_t total_pages = col->disk_->file_manager.page_count();
    for (PageId pid = 1; pid < total_pages; ++pid) {
        auto pinned_res = col->disk_->buffer_pool.fetch_pinned(pid);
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
            if (!col->disk_->id_to_rid.emplace(doc_res.value().id(), rid).second) {
                return make_error(ErrorCode::DuplicateDocumentId,
                                  "Duplicate _id found during collection scan",
                                  doc_res.value().id().value());
            }
        }
    }

    return col;
}

std::size_t Collection::size() const noexcept {
    if (disk_ != nullptr) {
        return disk_->id_to_rid.size();
    }
    return documents_.size();
}

bool Collection::empty() const noexcept {
    return size() == 0;
}

bool Collection::contains(const DocumentId& id) const {
    if (disk_ != nullptr) {
        return disk_->id_to_rid.contains(id);
    }
    return documents_.contains(id);
}

std::vector<DocumentId> Collection::list_ids() const {
    std::vector<DocumentId> ids;
    if (disk_ != nullptr) {
        ids.reserve(disk_->id_to_rid.size());
        for (const auto& [id, rid] : disk_->id_to_rid) {
            (void)rid;
            ids.push_back(id);
        }
    } else {
        ids.reserve(documents_.size());
        for (const auto& [id, doc] : documents_) {
            (void)doc;
            ids.push_back(id);
        }
    }
    std::sort(ids.begin(), ids.end());
    return ids;
}

std::optional<RecordId> Collection::rid_for(const DocumentId& id) const {
    if (disk_ == nullptr) {
        return std::nullopt;
    }
    const auto it = disk_->id_to_rid.find(id);
    if (it == disk_->id_to_rid.end()) {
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

    report.id_map_entries = disk_->id_to_rid.size();
    std::unordered_set<DocumentId> seen_ids;
    seen_ids.reserve(disk_->id_to_rid.size());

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
            const auto map_it = disk_->id_to_rid.find(doc_id);
            if (map_it == disk_->id_to_rid.end()) {
                report.issues.push_back("Missing ID map entry for live document: " +
                                        doc_id.value());
            } else if (map_it->second != rid) {
                report.issues.push_back("RID mismatch in ID map for document: " + doc_id.value());
            }
        }
    }

    for (const auto& [doc_id, rid] : disk_->id_to_rid) {
        (void)rid;
        if (!seen_ids.contains(doc_id)) {
            report.issues.push_back("Dangling ID map entry with no live record on disk: " +
                                    doc_id.value());
        }
    }

    return report;
}

void Collection::debug_drop_id_map_entry(const DocumentId& id) {
    if (disk_ != nullptr) {
        disk_->id_to_rid.erase(id);
    }
}

}  // namespace nexus
