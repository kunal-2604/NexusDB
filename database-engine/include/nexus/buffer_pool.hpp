#pragma once

#include "nexus/error.hpp"
#include "nexus/file_manager.hpp"
#include "nexus/storage_types.hpp"
#include "nexus/transaction_manager.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <unordered_map>
#include <vector>

namespace nexus {

struct BufferPoolMetrics {
    std::uint64_t cache_hits{0};
    std::uint64_t cache_misses{0};
    std::uint64_t evictions{0};
    std::uint64_t flushes{0};
};

class BufferPool;

/// RAII pin guard ensuring a fetched buffer-pool page is always unpinned on scope exit.
class PinnedPage {
public:
    PinnedPage(const PinnedPage&) = delete;
    PinnedPage& operator=(const PinnedPage&) = delete;
    PinnedPage(PinnedPage&& other) noexcept;
    PinnedPage& operator=(PinnedPage&& other) noexcept;
    ~PinnedPage();

    [[nodiscard]] PageId page_id() const noexcept {
        return page_id_;
    }

    [[nodiscard]] std::span<std::uint8_t, kPageSize> bytes() noexcept {
        return std::span<std::uint8_t, kPageSize>{data_, kPageSize};
    }

    [[nodiscard]] std::span<const std::uint8_t, kPageSize> bytes() const noexcept {
        return std::span<const std::uint8_t, kPageSize>{data_, kPageSize};
    }

    void mark_dirty() noexcept {
        dirty_ = true;
    }

    [[nodiscard]] Status unpin();

private:
    friend class BufferPool;

    PinnedPage(BufferPool* pool, PageId page_id, std::uint8_t* data) noexcept
        : pool_(pool), page_id_(page_id), data_(data) {}

    BufferPool* pool_{nullptr};
    PageId page_id_{kInvalidPageId};
    std::uint8_t* data_{nullptr};
    bool dirty_{false};
};

/// Fixed-capacity page cache with pin tracking, dirty tracking, and deterministic LRU eviction.
class BufferPool {
public:
    [[nodiscard]] static Result<BufferPool> create(FileManager& file_manager,
                                                   std::size_t num_frames);

    ~BufferPool() = default;
    BufferPool(const BufferPool&) = delete;
    BufferPool& operator=(const BufferPool&) = delete;
    BufferPool(BufferPool&&) noexcept = default;
    BufferPool& operator=(BufferPool&&) noexcept = default;

    /// Fetches and pins a page (`1 <= page_id < file_manager.page_count()`).
    [[nodiscard]] Result<std::span<std::uint8_t, kPageSize>> fetch_page(PageId page_id);

    /// RAII helper around `fetch_page` + `unpin_page`.
    [[nodiscard]] Result<PinnedPage> fetch_pinned(PageId page_id);

    [[nodiscard]] Status unpin_page(PageId page_id, bool is_dirty = false);
    [[nodiscard]] Status mark_dirty(PageId page_id);
    [[nodiscard]] Status flush_page(PageId page_id);
    [[nodiscard]] Status flush_all();

    void set_wal(std::shared_ptr<WalRuntime> runtime) noexcept {
        wal_runtime_ = std::move(runtime);
    }

    /// Restores a page's before-image into both cache and disk during transaction abort.
    [[nodiscard]] Status overwrite_page_for_undo(PageId page_id,
                                                 std::span<const std::uint8_t, kPageSize> bytes);

    /// Removes a page from cache when truncated on abort.
    void discard_page(PageId page_id) noexcept;

    [[nodiscard]] std::size_t pool_size() const noexcept {
        return frames_.size();
    }

    [[nodiscard]] const BufferPoolMetrics& metrics() const noexcept {
        return metrics_;
    }

    [[nodiscard]] bool is_cached(PageId page_id) const noexcept;
    [[nodiscard]] std::optional<std::uint32_t> pin_count(PageId page_id) const noexcept;
    [[nodiscard]] std::optional<bool> is_dirty(PageId page_id) const noexcept;
    [[nodiscard]] std::size_t dirty_frame_count() const noexcept;
    [[nodiscard]] std::size_t pinned_frame_count() const noexcept;

private:
    struct Frame {
        PageId page_id{kInvalidPageId};
        bool valid{false};
        std::uint32_t pin_count{0};
        bool dirty{false};
        std::uint64_t last_used_tick{0};
        std::array<std::uint8_t, kPageSize> data{};
    };

    BufferPool(FileManager* file_manager, std::size_t num_frames);

    [[nodiscard]] std::optional<std::size_t> select_victim_frame() const noexcept;
    [[nodiscard]] Status enforce_wal_before_write(
        std::span<const std::uint8_t, kPageSize> page_bytes);

    FileManager* file_manager_{nullptr};
    std::shared_ptr<WalRuntime> wal_runtime_;
    std::vector<Frame> frames_;
    std::unordered_map<PageId, std::size_t> page_table_;
    std::uint64_t access_tick_{0};
    BufferPoolMetrics metrics_{};
};

}  // namespace nexus
