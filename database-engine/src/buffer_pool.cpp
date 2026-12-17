#include "nexus/buffer_pool.hpp"

#include "nexus/slotted_page.hpp"

#include <algorithm>
#include <limits>
#include <utility>

namespace nexus {

PinnedPage::PinnedPage(PinnedPage&& other) noexcept
    : pool_(std::exchange(other.pool_, nullptr)),
      page_id_(std::exchange(other.page_id_, kInvalidPageId)),
      data_(std::exchange(other.data_, nullptr)),
      dirty_(std::exchange(other.dirty_, false)) {}

PinnedPage& PinnedPage::operator=(PinnedPage&& other) noexcept {
    if (this != &other) {
        if (pool_ != nullptr) {
            (void)pool_->unpin_page(page_id_, dirty_);
        }
        pool_ = std::exchange(other.pool_, nullptr);
        page_id_ = std::exchange(other.page_id_, kInvalidPageId);
        data_ = std::exchange(other.data_, nullptr);
        dirty_ = std::exchange(other.dirty_, false);
    }
    return *this;
}

PinnedPage::~PinnedPage() {
    if (pool_ != nullptr) {
        (void)pool_->unpin_page(page_id_, dirty_);
        pool_ = nullptr;
    }
}

Status PinnedPage::unpin() {
    if (pool_ == nullptr) {
        return Status::success();
    }
    BufferPool* target = std::exchange(pool_, nullptr);
    const PageId id = std::exchange(page_id_, kInvalidPageId);
    const bool dirty = std::exchange(dirty_, false);
    return target->unpin_page(id, dirty);
}

BufferPool::BufferPool(FileManager* file_manager, std::size_t num_frames)
    : file_manager_(file_manager), frames_(num_frames) {
    page_table_.reserve(num_frames);
}

Result<BufferPool> BufferPool::create(FileManager& file_manager, std::size_t num_frames) {
    if (!file_manager.is_open()) {
        return make_error(ErrorCode::IoError, "FileManager must be open before creating BufferPool");
    }
    if (num_frames == 0) {
        return make_error(ErrorCode::InvalidArgument, "BufferPool must have at least 1 frame");
    }
    return BufferPool(&file_manager, num_frames);
}

Result<std::span<std::uint8_t, kPageSize>> BufferPool::fetch_page(PageId page_id) {
    if (page_id == 0 || page_id >= file_manager_->page_count()) {
        return make_error(ErrorCode::InvalidPageId,
                          "Cannot fetch reserved page 0 or out-of-bounds page_id",
                          std::to_string(page_id));
    }

    const auto existing = page_table_.find(page_id);
    if (existing != page_table_.end()) {
        Frame& frame = frames_[existing->second];
        ++frame.pin_count;
        frame.last_used_tick = ++access_tick_;
        ++metrics_.cache_hits;
        return std::span<std::uint8_t, kPageSize>(frame.data);
    }

    ++metrics_.cache_misses;
    const auto victim_opt = select_victim_frame();
    if (!victim_opt.has_value()) {
        return make_error(ErrorCode::BufferPoolFull,
                          "All buffer pool frames are pinned; cannot evict");
    }

    const std::size_t victim_idx = *victim_opt;
    Frame& victim = frames_[victim_idx];

    if (victim.valid) {
        if (victim.dirty) {
            const Status wal_st = enforce_wal_before_write(victim.data);
            if (!wal_st.ok()) {
                return wal_st.error();
            }
            const Status wr = file_manager_->write_page(victim.page_id, victim.data);
            if (!wr.ok()) {
                return wr.error();
            }
            victim.dirty = false;
            ++metrics_.flushes;
        }
        page_table_.erase(victim.page_id);
        victim.valid = false;
        victim.page_id = kInvalidPageId;
        ++metrics_.evictions;
    }

    const Status rd = file_manager_->read_page(page_id, victim.data);
    if (!rd.ok()) {
        return rd.error();
    }

    victim.page_id = page_id;
    victim.valid = true;
    victim.pin_count = 1;
    victim.dirty = false;
    victim.last_used_tick = ++access_tick_;
    page_table_.emplace(page_id, victim_idx);
    return std::span<std::uint8_t, kPageSize>(victim.data);
}

Result<PinnedPage> BufferPool::fetch_pinned(PageId page_id) {
    auto span_res = fetch_page(page_id);
    if (!span_res.ok()) {
        return span_res.error();
    }
    return PinnedPage(this, page_id, span_res.value().data());
}

Status BufferPool::unpin_page(PageId page_id, bool is_dirty) {
    const auto it = page_table_.find(page_id);
    if (it == page_table_.end()) {
        return make_error(ErrorCode::InvalidPageId, "Page is not resident in BufferPool",
                          std::to_string(page_id));
    }
    Frame& frame = frames_[it->second];
    if (frame.pin_count == 0) {
        return make_error(ErrorCode::InvalidArgument, "Cannot unpin page with zero pin_count",
                          std::to_string(page_id));
    }
    --frame.pin_count;
    if (is_dirty) {
        frame.dirty = true;
    }
    return Status::success();
}

Status BufferPool::mark_dirty(PageId page_id) {
    const auto it = page_table_.find(page_id);
    if (it == page_table_.end()) {
        return make_error(ErrorCode::InvalidPageId, "Page is not resident in BufferPool",
                          std::to_string(page_id));
    }
    frames_[it->second].dirty = true;
    return Status::success();
}

Status BufferPool::flush_page(PageId page_id) {
    const auto it = page_table_.find(page_id);
    if (it == page_table_.end()) {
        return Status::success();
    }
    Frame& frame = frames_[it->second];
    if (frame.valid && frame.dirty) {
        const Status wal_st = enforce_wal_before_write(frame.data);
        if (!wal_st.ok()) {
            return wal_st.error();
        }
        const Status wr = file_manager_->write_page(frame.page_id, frame.data);
        if (!wr.ok()) {
            return wr.error();
        }
        frame.dirty = false;
        ++metrics_.flushes;
    }
    return Status::success();
}

Status BufferPool::flush_all() {
    std::vector<std::pair<PageId, std::size_t>> dirty_list;
    dirty_list.reserve(frames_.size());
    for (std::size_t i = 0; i < frames_.size(); ++i) {
        if (frames_[i].valid && frames_[i].dirty) {
            dirty_list.emplace_back(frames_[i].page_id, i);
        }
    }
    std::sort(dirty_list.begin(), dirty_list.end());

    for (const auto& [page_id, idx] : dirty_list) {
        const Status wal_st = enforce_wal_before_write(frames_[idx].data);
        if (!wal_st.ok()) {
            return wal_st.error();
        }
        const Status wr = file_manager_->write_page(page_id, frames_[idx].data);
        if (!wr.ok()) {
            return wr.error();
        }
        frames_[idx].dirty = false;
        ++metrics_.flushes;
    }

    return file_manager_->sync();
}

Status BufferPool::overwrite_page_for_undo(PageId page_id,
                                           std::span<const std::uint8_t, kPageSize> bytes) {
    const auto it = page_table_.find(page_id);
    if (it != page_table_.end()) {
        Frame& frame = frames_[it->second];
        std::copy(bytes.begin(), bytes.end(), frame.data.begin());
        frame.dirty = false;
    }
    return file_manager_->write_page(page_id, bytes);
}

void BufferPool::discard_page(PageId page_id) noexcept {
    const auto it = page_table_.find(page_id);
    if (it != page_table_.end()) {
        Frame& frame = frames_[it->second];
        frame.valid = false;
        frame.dirty = false;
        frame.pin_count = 0;
        frame.page_id = kInvalidPageId;
        page_table_.erase(it);
    }
}

Status BufferPool::enforce_wal_before_write(std::span<const std::uint8_t, kPageSize> page_bytes) {
    if (wal_runtime_ == nullptr || !wal_runtime_->enabled || !wal_runtime_->wal.has_value()) {
        return Status::success();
    }
    auto hdr = PageHeader::decode(page_bytes);
    if (!hdr.ok()) {
        return hdr.error();
    }
    if (hdr.value().lsn > 0) {
        return wal_runtime_->wal->flush_up_to(hdr.value().lsn);
    }
    return Status::success();
}

bool BufferPool::is_cached(PageId page_id) const noexcept {
    return page_table_.contains(page_id);
}

std::optional<std::uint32_t> BufferPool::pin_count(PageId page_id) const noexcept {
    const auto it = page_table_.find(page_id);
    if (it == page_table_.end()) {
        return std::nullopt;
    }
    return frames_[it->second].pin_count;
}

std::optional<bool> BufferPool::is_dirty(PageId page_id) const noexcept {
    const auto it = page_table_.find(page_id);
    if (it == page_table_.end()) {
        return std::nullopt;
    }
    return frames_[it->second].dirty;
}

std::size_t BufferPool::dirty_frame_count() const noexcept {
    std::size_t count = 0;
    for (const Frame& frame : frames_) {
        if (frame.valid && frame.dirty) {
            ++count;
        }
    }
    return count;
}

std::size_t BufferPool::pinned_frame_count() const noexcept {
    std::size_t count = 0;
    for (const Frame& frame : frames_) {
        if (frame.valid && frame.pin_count > 0) {
            ++count;
        }
    }
    return count;
}

std::optional<std::size_t> BufferPool::select_victim_frame() const noexcept {
    for (std::size_t i = 0; i < frames_.size(); ++i) {
        if (!frames_[i].valid) {
            return i;
        }
    }

    std::optional<std::size_t> best_idx;
    std::uint64_t best_tick = (std::numeric_limits<std::uint64_t>::max)();
    for (std::size_t i = 0; i < frames_.size(); ++i) {
        if (frames_[i].pin_count == 0 && frames_[i].last_used_tick < best_tick) {
            best_tick = frames_[i].last_used_tick;
            best_idx = i;
        }
    }
    return best_idx;
}

}  // namespace nexus
