#pragma once

#include "nexus/buffer_pool.hpp"
#include "nexus/error.hpp"
#include "nexus/file_manager.hpp"
#include "nexus/page_allocator.hpp"
#include "nexus/storage_types.hpp"

#include <cstddef>
#include <cstdint>
#include <map>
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

    FileManager* file_manager_;
    BufferPool* buffer_pool_;
    PageAllocator* allocator_;
    std::map<PageId, std::size_t> free_space_hints_;
    PageId next_scan_page_{1};
};

}  // namespace nexus
