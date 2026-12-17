#pragma once

#include "nexus/buffer_pool.hpp"
#include "nexus/error.hpp"
#include "nexus/file_manager.hpp"
#include "nexus/page_allocator.hpp"
#include "nexus/storage_types.hpp"
#include "nexus/transaction_manager.hpp"

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <span>
#include <vector>

namespace nexus {

/// Physical record CRUD across slotted pages backed by BufferPool and PageAllocator.
///
/// Does not own logical document IDs (`_id`); operates solely on byte payloads and `RecordId`.
class RecordManager {
public:
    RecordManager(FileManager& file_manager, BufferPool& buffer_pool,
                  PageAllocator& allocator) noexcept
        : file_manager_(&file_manager), buffer_pool_(&buffer_pool), allocator_(&allocator) {}

    void attach_wal(std::shared_ptr<WalRuntime> runtime, std::uint64_t collection_id) noexcept {
        wal_runtime_ = std::move(runtime);
        collection_id_ = collection_id;
    }

    void reset_scan_hints() noexcept {
        free_space_hints_.clear();
        next_scan_page_ = 1;
    }

    [[nodiscard]] Result<RecordId> insert_record(std::span<const std::uint8_t> payload);
    [[nodiscard]] Result<std::vector<std::uint8_t>> fetch_record(const RecordId& rid);
    [[nodiscard]] Status update_record_in_place(const RecordId& rid,
                                                std::span<const std::uint8_t> payload);
    [[nodiscard]] Result<RecordId> replace_record(const RecordId& rid,
                                                  std::span<const std::uint8_t> payload);
    [[nodiscard]] Status delete_record(const RecordId& rid);
    [[nodiscard]] Status flush();

private:
    [[nodiscard]] Result<RecordId> try_insert_into_page(PageId page_id,
                                                        std::span<const std::uint8_t> payload);
    [[nodiscard]] Status finalize_page_mutation(
        PinnedPage& pinned, class SlottedPage& page,
        std::span<const std::uint8_t, kPageSize> before_image);

    FileManager* file_manager_;
    BufferPool* buffer_pool_;
    PageAllocator* allocator_;
    std::shared_ptr<WalRuntime> wal_runtime_;
    std::uint64_t collection_id_{0};
    std::map<PageId, std::size_t> free_space_hints_;
    PageId next_scan_page_{1};
};

}  // namespace nexus
