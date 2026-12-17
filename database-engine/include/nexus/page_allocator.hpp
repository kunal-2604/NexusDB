#pragma once

#include "nexus/buffer_pool.hpp"
#include "nexus/error.hpp"
#include "nexus/file_manager.hpp"
#include "nexus/storage_types.hpp"
#include "nexus/transaction_manager.hpp"

#include <cstdint>
#include <memory>

namespace nexus {

/// Allocates and recycles pages (`page_id >= 1`) using persisted superblock metadata.
///
/// Page 0 is reserved for `FileHeader` and can never be allocated or freed.
class PageAllocator {
public:
    PageAllocator(FileManager& file_manager, BufferPool& buffer_pool) noexcept
        : file_manager_(&file_manager), buffer_pool_(&buffer_pool) {}

    void attach_wal(std::shared_ptr<WalRuntime> runtime, std::uint64_t collection_id) noexcept {
        wal_runtime_ = std::move(runtime);
        collection_id_ = collection_id;
    }

    [[nodiscard]] Result<PageId> allocate_page(PageType type = PageType::Data);
    [[nodiscard]] Status free_page(PageId page_id);
    [[nodiscard]] Result<PageType> page_type(PageId page_id);

    [[nodiscard]] std::uint64_t page_count() const noexcept {
        return file_manager_->page_count();
    }

    [[nodiscard]] PageId first_free_page_id() const noexcept {
        return file_manager_->file_header().first_free_page_id;
    }

private:
    [[nodiscard]] Status log_header_update(const FileHeader& before_hdr,
                                           const FileHeader& after_hdr);

    FileManager* file_manager_;
    BufferPool* buffer_pool_;
    std::shared_ptr<WalRuntime> wal_runtime_;
    std::uint64_t collection_id_{0};
};

}  // namespace nexus
