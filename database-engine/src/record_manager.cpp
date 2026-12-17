#include "nexus/record_manager.hpp"

#include "nexus/slotted_page.hpp"

#include <algorithm>
#include <array>
#include <cstdlib>

namespace nexus {

Status RecordManager::finalize_page_mutation(
    PinnedPage& pinned, SlottedPage& page,
    std::span<const std::uint8_t, kPageSize> before_image) {
    if (wal_runtime_ != nullptr && wal_runtime_->enabled && wal_runtime_->wal.has_value() &&
        wal_runtime_->txn.has_active_transaction()) {
        const TxnId tid = *wal_runtime_->txn.active_txn_id();
        const Lsn lsn = wal_runtime_->wal->reserve_next_lsn();
        page.set_lsn(lsn);
        auto log_res = wal_runtime_->txn.log_page_write(tid, collection_id_, page.page_id(),
                                                        before_image, page.bytes(), lsn);
        if (!log_res.ok()) {
            return log_res.error();
        }
        if (wal_runtime_->crash_point == CrashPoint::AfterWalPageWriteBeforeDataFlush) {
            (void)wal_runtime_->wal->flush();
            std::_Exit(99);
        }
    }

    const auto updated_bytes = page.bytes();
    std::copy(updated_bytes.begin(), updated_bytes.end(), pinned.bytes().begin());
    pinned.mark_dirty();
    return pinned.unpin();
}

Result<RecordId> RecordManager::try_insert_into_page(PageId page_id,
                                                     std::span<const std::uint8_t> payload) {
    auto pinned_res = buffer_pool_->fetch_pinned(page_id);
    if (!pinned_res.ok()) {
        return pinned_res.error();
    }
    PinnedPage pinned = std::move(pinned_res.value());

    std::array<std::uint8_t, kPageSize> before_image{};
    std::copy(pinned.bytes().begin(), pinned.bytes().end(), before_image.begin());

    auto page_res = SlottedPage::from_bytes(pinned.bytes());
    if (!page_res.ok()) {
        return page_res.error();
    }
    SlottedPage page = std::move(page_res.value());
    if (page.page_type() != PageType::Data) {
        free_space_hints_.erase(page_id);
        return make_error(ErrorCode::PageFull, "Page is not a Data page");
    }

    auto rid_res = page.insert(payload);
    free_space_hints_[page_id] = page.total_free_space();
    if (!rid_res.ok()) {
        return rid_res.error();
    }

    const Status fin = finalize_page_mutation(pinned, page, before_image);
    if (!fin.ok()) {
        return fin.error();
    }
    return rid_res.value();
}

Result<RecordId> RecordManager::insert_record(std::span<const std::uint8_t> payload) {
    if (payload.size() < kMinRecordSize) {
        return make_error(ErrorCode::InvalidArgument, "Record payload must not be empty");
    }
    if (payload.size() > kMaxRecordSize) {
        return make_error(ErrorCode::RecordTooLarge, "Record exceeds single-page maximum size",
                          std::to_string(payload.size()));
    }

    // 1. Check hinted data pages first.
    std::vector<PageId> candidates;
    for (const auto& [pid, approx_free] : free_space_hints_) {
        if (approx_free >= payload.size()) {
            candidates.push_back(pid);
        }
    }
    for (const PageId pid : candidates) {
        auto res = try_insert_into_page(pid, payload);
        if (res.ok()) {
            return res.value();
        }
        if (res.error().code != ErrorCode::PageFull) {
            return res.error();
        }
    }

    // 2. Scan any uninspected pages from a reopened file before allocating a new page.
    while (next_scan_page_ < file_manager_->page_count()) {
        const PageId pid = next_scan_page_++;
        if (free_space_hints_.contains(pid)) {
            continue;
        }
        auto res = try_insert_into_page(pid, payload);
        if (res.ok()) {
            return res.value();
        }
        if (res.error().code != ErrorCode::PageFull) {
            return res.error();
        }
    }

    // 3. Allocate a new Data page and insert into it.
    auto alloc_res = allocator_->allocate_page(PageType::Data);
    if (!alloc_res.ok()) {
        return alloc_res.error();
    }
    const PageId new_pid = alloc_res.value();
    next_scan_page_ = std::max(next_scan_page_, new_pid + 1ULL);
    return try_insert_into_page(new_pid, payload);
}

Result<std::vector<std::uint8_t>> RecordManager::fetch_record(const RecordId& rid) {
    if (!rid.is_valid()) {
        return make_error(ErrorCode::StaleRecordId, "Invalid RecordId");
    }
    if (rid.page_id == 0 || rid.page_id >= file_manager_->page_count()) {
        return make_error(ErrorCode::InvalidPageId, "RecordId references invalid page_id",
                          std::to_string(rid.page_id));
    }

    auto pinned_res = buffer_pool_->fetch_pinned(rid.page_id);
    if (!pinned_res.ok()) {
        return pinned_res.error();
    }
    auto page_res = SlottedPage::from_bytes(pinned_res.value().bytes());
    if (!page_res.ok()) {
        return page_res.error();
    }
    if (page_res.value().page_type() != PageType::Data) {
        return make_error(ErrorCode::StaleRecordId, "Target page is no longer a Data page");
    }
    return page_res.value().fetch(rid);
}

Status RecordManager::update_record_in_place(const RecordId& rid,
                                             std::span<const std::uint8_t> payload) {
    if (!rid.is_valid()) {
        return make_error(ErrorCode::StaleRecordId, "Invalid RecordId");
    }
    if (rid.page_id == 0 || rid.page_id >= file_manager_->page_count()) {
        return make_error(ErrorCode::InvalidPageId, "RecordId references invalid page_id",
                          std::to_string(rid.page_id));
    }

    auto pinned_res = buffer_pool_->fetch_pinned(rid.page_id);
    if (!pinned_res.ok()) {
        return pinned_res.error();
    }
    PinnedPage pinned = std::move(pinned_res.value());

    std::array<std::uint8_t, kPageSize> before_image{};
    std::copy(pinned.bytes().begin(), pinned.bytes().end(), before_image.begin());

    auto page_res = SlottedPage::from_bytes(pinned.bytes());
    if (!page_res.ok()) {
        return page_res.error();
    }
    SlottedPage page = std::move(page_res.value());
    if (page.page_type() != PageType::Data) {
        return make_error(ErrorCode::StaleRecordId, "Target page is no longer a Data page");
    }

    const Status upd = page.update(rid, payload);
    if (!upd.ok()) {
        return upd.error();
    }

    free_space_hints_[rid.page_id] = page.total_free_space();
    return finalize_page_mutation(pinned, page, before_image);
}

Result<RecordId> RecordManager::replace_record(const RecordId& rid,
                                               std::span<const std::uint8_t> payload) {
    if (payload.size() < kMinRecordSize) {
        return make_error(ErrorCode::InvalidArgument, "Record payload must not be empty");
    }
    if (payload.size() > kMaxRecordSize) {
        return make_error(ErrorCode::RecordTooLarge, "Record exceeds single-page maximum size",
                          std::to_string(payload.size()));
    }

    const Status in_place = update_record_in_place(rid, payload);
    if (in_place.ok()) {
        return rid;
    }
    if (in_place.error().code != ErrorCode::PageFull) {
        return in_place.error();
    }

    // Insert new record first so failure never loses the existing record.
    auto new_rid = insert_record(payload);
    if (!new_rid.ok()) {
        return new_rid.error();
    }
    const Status del_st = delete_record(rid);
    if (!del_st.ok()) {
        (void)delete_record(new_rid.value());
        return del_st.error();
    }
    return new_rid.value();
}

Status RecordManager::delete_record(const RecordId& rid) {
    if (!rid.is_valid()) {
        return make_error(ErrorCode::StaleRecordId, "Invalid RecordId");
    }
    if (rid.page_id == 0 || rid.page_id >= file_manager_->page_count()) {
        return make_error(ErrorCode::InvalidPageId, "RecordId references invalid page_id",
                          std::to_string(rid.page_id));
    }

    auto pinned_res = buffer_pool_->fetch_pinned(rid.page_id);
    if (!pinned_res.ok()) {
        return pinned_res.error();
    }
    PinnedPage pinned = std::move(pinned_res.value());

    std::array<std::uint8_t, kPageSize> before_image{};
    std::copy(pinned.bytes().begin(), pinned.bytes().end(), before_image.begin());

    auto page_res = SlottedPage::from_bytes(pinned.bytes());
    if (!page_res.ok()) {
        return page_res.error();
    }
    SlottedPage page = std::move(page_res.value());
    if (page.page_type() != PageType::Data) {
        return make_error(ErrorCode::StaleRecordId, "Target page is no longer a Data page");
    }

    const Status del = page.erase(rid);
    if (!del.ok()) {
        return del.error();
    }

    free_space_hints_[rid.page_id] = page.total_free_space();
    return finalize_page_mutation(pinned, page, before_image);
}

Status RecordManager::flush() {
    return buffer_pool_->flush_all();
}

}  // namespace nexus
