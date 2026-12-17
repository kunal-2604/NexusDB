#include "nexus/file_header.hpp"

#include "nexus/checksum.hpp"
#include "nexus/endian.hpp"

#include <algorithm>

namespace nexus {

namespace {

constexpr std::size_t kOffsetMagic = 0;
constexpr std::size_t kOffsetVersion = 8;
constexpr std::size_t kOffsetHeaderLength = 10;
constexpr std::size_t kOffsetPageSize = 12;
constexpr std::size_t kOffsetCollectionId = 16;
constexpr std::size_t kOffsetPageCount = 24;
constexpr std::size_t kOffsetFirstFreePage = 32;
constexpr std::size_t kOffsetFlags = 40;
constexpr std::size_t kOffsetChecksum = 44;

}  // namespace

std::array<std::uint8_t, kFileHeaderSize> FileHeader::encode() const noexcept {
    std::array<std::uint8_t, kFileHeaderSize> out{};
    std::copy(kFileMagic.begin(), kFileMagic.end(), out.begin() + kOffsetMagic);
    endian::write_u16_le(out, kOffsetVersion, format_version);
    endian::write_u16_le(out, kOffsetHeaderLength, header_length);
    endian::write_u32_le(out, kOffsetPageSize, page_size);
    endian::write_u64_le(out, kOffsetCollectionId, collection_id);
    endian::write_u64_le(out, kOffsetPageCount, page_count);
    endian::write_u64_le(out, kOffsetFirstFreePage, first_free_page_id);
    endian::write_u32_le(out, kOffsetFlags, flags);
    endian::write_u32_le(out, kOffsetChecksum, 0U);

    const std::uint32_t computed = crc32_with_zeroed_range(out, kOffsetChecksum, 4);
    endian::write_u32_le(out, kOffsetChecksum, computed);
    return out;
}

Status FileHeader::encode_into(std::span<std::uint8_t> dst) const noexcept {
    if (dst.size() < kFileHeaderSize) {
        return make_error(ErrorCode::InvalidArgument,
                          "Destination buffer too small for FileHeader");
    }
    const auto encoded = encode();
    std::copy(encoded.begin(), encoded.end(), dst.begin());
    return Status::success();
}

Result<FileHeader> FileHeader::decode(std::span<const std::uint8_t> src) {
    if (src.size() < kFileHeaderSize) {
        return make_error(ErrorCode::CorruptPage, "Buffer smaller than 64-byte FileHeader");
    }

    const auto header_span = src.first(kFileHeaderSize);
    if (!std::equal(kFileMagic.begin(), kFileMagic.end(), header_span.begin())) {
        return make_error(ErrorCode::InvalidMagic, "Invalid NEXUS file header magic bytes");
    }

    const std::uint16_t version = endian::read_u16_le(header_span, kOffsetVersion);
    if (version != kStorageFormatVersion) {
        return make_error(ErrorCode::UnsupportedFormatVersion, "Unsupported file format version",
                          std::to_string(version));
    }

    const std::uint16_t hdr_len = endian::read_u16_le(header_span, kOffsetHeaderLength);
    if (hdr_len != kFileHeaderSize) {
        return make_error(ErrorCode::CorruptPage, "Unexpected FileHeader length",
                          std::to_string(hdr_len));
    }

    const std::uint32_t pg_size = endian::read_u32_le(header_span, kOffsetPageSize);
    if (pg_size != kPageSize) {
        return make_error(ErrorCode::CorruptPage, "Unsupported page size in FileHeader",
                          std::to_string(pg_size));
    }

    const std::uint32_t stored_checksum = endian::read_u32_le(header_span, kOffsetChecksum);
    const std::uint32_t actual_checksum =
        crc32_with_zeroed_range(header_span, kOffsetChecksum, 4);
    if (stored_checksum != actual_checksum) {
        return make_error(ErrorCode::ChecksumMismatch, "FileHeader checksum mismatch");
    }

    const std::uint64_t pg_count = endian::read_u64_le(header_span, kOffsetPageCount);
    if (pg_count == 0) {
        return make_error(ErrorCode::CorruptPage, "FileHeader page_count must be >= 1");
    }

    FileHeader out;
    out.format_version = version;
    out.header_length = hdr_len;
    out.page_size = pg_size;
    out.collection_id = endian::read_u64_le(header_span, kOffsetCollectionId);
    out.page_count = pg_count;
    out.first_free_page_id = endian::read_u64_le(header_span, kOffsetFirstFreePage);
    out.flags = endian::read_u32_le(header_span, kOffsetFlags);
    out.header_checksum = stored_checksum;
    return out;
}

}  // namespace nexus
