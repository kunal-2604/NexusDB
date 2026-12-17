#pragma once

#include "nexus/buffer_pool.hpp"
#include "nexus/file_manager.hpp"
#include "nexus/index_manager.hpp"
#include "nexus/page_allocator.hpp"
#include "nexus/record_manager.hpp"

#include <utility>

namespace nexus {

struct DiskCollectionState {
    FileManager file_manager;
    BufferPool buffer_pool;
    PageAllocator allocator;
    RecordManager record_manager;
    IndexManager index_manager;
    bool open{true};

    DiskCollectionState(FileManager fm, BufferPool bp)
        : file_manager(std::move(fm)),
          buffer_pool(std::move(bp)),
          allocator(file_manager, buffer_pool),
          record_manager(file_manager, buffer_pool, allocator) {}
};

}  // namespace nexus
