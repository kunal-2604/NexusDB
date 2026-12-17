#pragma once

#include "nexus/error.hpp"
#include "nexus/file_header.hpp"
#include "nexus/storage_types.hpp"

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <span>

namespace nexus {

struct FileMetrics {
    std::uint64_t page_reads{0};
    std::uint64_t page_writes{0};
    std::uint64_t syncs{0};
};

/// RAII collection file manager enforcing validated, page-aligned 4096-byte I/O.
///
/// Page 0 is reserved exclusively for `FileHeader` metadata and cannot be
/// overwritten through `write_page`.
class FileManager {
public:
    ~FileManager();

    FileManager(const FileManager&) = delete;
    FileManager& operator=(const FileManager&) = delete;
    FileManager(FileManager&& other) noexcept;
    FileManager& operator=(FileManager&& other) noexcept;

    [[nodiscard]] static Result<FileManager> create(const std::filesystem::path& path,
                                                    std::uint64_t collection_id,
                                                    bool overwrite = false);
    [[nodiscard]] static Result<FileManager> open(const std::filesystem::path& path);

    [[nodiscard]] Status close();

    [[nodiscard]] bool is_open() const noexcept {
        return file_ != nullptr;
    }

    [[nodiscard]] const std::filesystem::path& path() const noexcept {
        return path_;
    }

    [[nodiscard]] const FileHeader& file_header() const noexcept {
        return header_;
    }

    [[nodiscard]] std::uint64_t page_count() const noexcept {
        return header_.page_count;
    }

    [[nodiscard]] const FileMetrics& metrics() const noexcept {
        return metrics_;
    }

    /// Reads one 4096-byte data/metadata/free page (`1 <= page_id < page_count()`).
    [[nodiscard]] Status read_page(PageId page_id, std::span<std::uint8_t, kPageSize> dst);

    /// Writes one 4096-byte data/metadata/free page (`1 <= page_id < page_count()`).
    [[nodiscard]] Status write_page(PageId page_id, std::span<const std::uint8_t, kPageSize> src);

    /// Appends a new page at `page_id == page_count()`, writes its 4096 bytes, and updates
    /// `FileHeader.page_count` on Page 0.
    [[nodiscard]] Result<PageId> append_page(std::span<const std::uint8_t, kPageSize> src);

    /// Updates and persists the FileHeader on reserved Page 0.
    [[nodiscard]] Status write_file_header(const FileHeader& updated_header);

    /// Truncates the file back to `new_page_count` pages (for transaction abort undo).
    [[nodiscard]] Status truncate_to_pages(std::uint64_t new_page_count);

    /// Flushes OS buffers to durable storage.
    [[nodiscard]] Status sync();

private:
    FileManager() = default;

    [[nodiscard]] Status read_raw_page(PageId page_id, std::span<std::uint8_t, kPageSize> dst);
    [[nodiscard]] Status write_raw_page(PageId page_id,
                                        std::span<const std::uint8_t, kPageSize> src);

    std::FILE* file_{nullptr};
    std::filesystem::path path_;
    FileHeader header_{};
    FileMetrics metrics_{};
};

}  // namespace nexus
