#pragma once

#include "nexus/error.hpp"
#include "nexus/storage_types.hpp"

#include <array>
#include <cstdint>
#include <span>

namespace nexus {

/// Explicit v1 collection superblock header (64 bytes, little-endian).
struct FileHeader {
    std::uint16_t format_version{kStorageFormatVersion};
    std::uint16_t header_length{static_cast<std::uint16_t>(kFileHeaderSize)};
    std::uint32_t page_size{static_cast<std::uint32_t>(kPageSize)};
    std::uint64_t collection_id{0};
    std::uint64_t page_count{1};
    PageId first_free_page_id{0};
    std::uint32_t flags{0};
    std::uint32_t header_checksum{0};

    /// Encodes the header into a 64-byte little-endian buffer with computed CRC-32 checksum.
    [[nodiscard]] std::array<std::uint8_t, kFileHeaderSize> encode() const noexcept;

    /// Encodes directly into the first 64 bytes of `dst` (must be >= 64 bytes).
    [[nodiscard]] Status encode_into(std::span<std::uint8_t> dst) const noexcept;

    /// Decodes and validates magic, version, header length, page size, and CRC-32 checksum.
    [[nodiscard]] static Result<FileHeader> decode(std::span<const std::uint8_t> src);
};

}  // namespace nexus
