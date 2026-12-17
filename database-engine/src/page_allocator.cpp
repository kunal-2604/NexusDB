#include "nexus/page_allocator.hpp"

#include "nexus/slotted_page.hpp"

#include <algorithm>

namespace nexus {

Result<PageId> PageAllocator::allocate_page(PageType type) {
    if (type == PageType::Invalid) {
        return make_error(ErrorCode::InvalidArgument, "Cannot allocate PageType::Invalid");
    }

    FileHeader hdr = file_manager_->file_header();
    if (hdr.first_free_page_id != 0) {
        const PageId recycled_id = hdr.first_free_page_id;
        auto pinned_res = buffer_pool_->fetch_pinned(recycled_id);
        if (!pinned_res.ok()) {
            return pinned_res.error();
        }
        PinnedPage pinned = std::move(pinned_res.value());

        auto page_res = SlottedPage::from_bytes(pinned.bytes());
        if (!page_res.ok()) {
            return page_res.error();
        }
        auto next_free = page_res.value().free_next_page_id();
        if (!next_free.ok()) {
            return next_free.error();
        }

        auto fresh_res = SlottedPage::create(recycled_id, type);
        if (!fresh_res.ok()) {
            return fresh_res.error();
        }

        hdr.first_free_page_id = next_free.value();
        const Status hdr_st = file_manager_->write_file_header(hdr);
        if (!hdr_st.ok()) {
            return hdr_st.error();
        }

        const auto fresh_bytes = fresh_res.value().bytes();
        std::copy(fresh_bytes.begin(), fresh_bytes.end(), pinned.bytes().begin());
        pinned.mark_dirty();
        const Status unpin_st = pinned.unpin();
        if (!unpin_st.ok()) {
            return unpin_st.error();
        }
        return recycled_id;
    }

    const PageId new_id = file_manager_->page_count();
    auto fresh_res = SlottedPage::create(new_id, type);
    if (!fresh_res.ok()) {
        return fresh_res.error();
    }
    return file_manager_->append_page(fresh_res.value().bytes());
}

Status PageAllocator::free_page(PageId page_id) {
    if (page_id == 0 || page_id >= file_manager_->page_count()) {
        return make_error(ErrorCode::InvalidPageId,
                          "Cannot free reserved page 0 or out-of-bounds page_id",
                          std::to_string(page_id));
    }

    if (buffer_pool_->pin_count(page_id).value_or(0U) > 0U) {
        return make_error(ErrorCode::PagePinned, "Cannot free a currently pinned page",
                          std::to_string(page_id));
    }

    auto pinned_res = buffer_pool_->fetch_pinned(page_id);
    if (!pinned_res.ok()) {
        return pinned_res.error();
    }
    PinnedPage pinned = std::move(pinned_res.value());

    auto existing = SlottedPage::from_bytes(pinned.bytes());
    if (!existing.ok()) {
        return existing.error();
    }
    if (existing.value().page_type() == PageType::Free) {
        return make_error(ErrorCode::InvalidArgument, "Page is already free",
                          std::to_string(page_id));
    }

    auto free_page_res = SlottedPage::create(page_id, PageType::Free);
    if (!free_page_res.ok()) {
        return free_page_res.error();
    }
    FileHeader hdr = file_manager_->file_header();
    const Status link_st = free_page_res.value().set_free_next_page_id(hdr.first_free_page_id);
    if (!link_st.ok()) {
        return link_st.error();
    }

    hdr.first_free_page_id = page_id;
    const Status hdr_st = file_manager_->write_file_header(hdr);
    if (!hdr_st.ok()) {
        return hdr_st.error();
    }

    const auto free_bytes = free_page_res.value().bytes();
    std::copy(free_bytes.begin(), free_bytes.end(), pinned.bytes().begin());
    pinned.mark_dirty();
    return pinned.unpin();
}

Result<PageType> PageAllocator::page_type(PageId page_id) {
    if (page_id == 0) {
        return PageType::Metadata;
    }
    if (page_id >= file_manager_->page_count()) {
        return make_error(ErrorCode::InvalidPageId, "Page ID out of bounds",
                          std::to_string(page_id));
    }
    auto pinned_res = buffer_pool_->fetch_pinned(page_id);
    if (!pinned_res.ok()) {
        return pinned_res.error();
    }
    auto hdr = PageHeader::decode(pinned_res.value().bytes());
    if (!hdr.ok()) {
        return hdr.error();
    }
    return hdr.value().page_type;
}

}  // namespace nexus
