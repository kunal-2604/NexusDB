#include "nexus/slotted_page.hpp"

#include "nexus/checksum.hpp"
#include "nexus/endian.hpp"

#include <algorithm>
#include <limits>
#include <utility>
#include <vector>

namespace nexus {

namespace {

constexpr std::size_t kPhOffsetMagic = 0;
constexpr std::size_t kPhOffsetVersion = 4;
constexpr std::size_t kPhOffsetType = 6;
constexpr std::size_t kPhOffsetFlags = 7;
constexpr std::size_t kPhOffsetPageId = 8;
constexpr std::size_t kPhOffsetLsn = 16;
constexpr std::size_t kPhOffsetSlotCount = 24;
constexpr std::size_t kPhOffsetFreeStart = 26;
constexpr std::size_t kPhOffsetFreeEnd = 28;
constexpr std::size_t kPhOffsetFragmented = 30;
constexpr std::size_t kPhOffsetChecksum = 32;

constexpr std::size_t kSlotOffsetPos = 0;
constexpr std::size_t kSlotOffsetLen = 2;
constexpr std::size_t kSlotOffsetFlags = 4;
constexpr std::size_t kSlotOffsetReserved = 6;
constexpr std::size_t kSlotOffsetGen = 8;

bool is_valid_page_type(std::uint8_t raw) noexcept {
    return raw == static_cast<std::uint8_t>(PageType::Metadata) ||
           raw == static_cast<std::uint8_t>(PageType::Data) ||
           raw == static_cast<std::uint8_t>(PageType::Free);
}

bool is_valid_slot_flags(std::uint16_t raw) noexcept {
    return raw == static_cast<std::uint16_t>(SlotFlags::Free) ||
           raw == static_cast<std::uint16_t>(SlotFlags::Live) ||
           raw == static_cast<std::uint16_t>(SlotFlags::Tombstone);
}

Generation next_generation(Generation current) noexcept {
    if (current == 0 || current == (std::numeric_limits<Generation>::max)()) {
        return 1U;
    }
    return current + 1U;
}

std::size_t slot_byte_offset(SlotId slot_id) noexcept {
    return kPageHeaderSize + static_cast<std::size_t>(slot_id) * kSlotEntrySize;
}

}  // namespace

void PageHeader::encode_into(std::span<std::uint8_t> dst) const noexcept {
    std::copy(kPageMagic.begin(), kPageMagic.end(), dst.begin() + kPhOffsetMagic);
    endian::write_u16_le(dst, kPhOffsetVersion, format_version);
    endian::write_u8(dst, kPhOffsetType, static_cast<std::uint8_t>(page_type));
    endian::write_u8(dst, kPhOffsetFlags, flags);
    endian::write_u64_le(dst, kPhOffsetPageId, page_id);
    endian::write_u64_le(dst, kPhOffsetLsn, lsn);
    endian::write_u16_le(dst, kPhOffsetSlotCount, slot_count);
    endian::write_u16_le(dst, kPhOffsetFreeStart, free_space_start);
    endian::write_u16_le(dst, kPhOffsetFreeEnd, free_space_end);
    endian::write_u16_le(dst, kPhOffsetFragmented, fragmented_space);
    endian::write_u32_le(dst, kPhOffsetChecksum, checksum);
    std::fill(dst.begin() + 36, dst.begin() + kPageHeaderSize, std::uint8_t{0});
}

Result<PageHeader> PageHeader::decode(std::span<const std::uint8_t> src) {
    if (src.size() < kPageHeaderSize) {
        return make_error(ErrorCode::CorruptPage, "Buffer smaller than 48-byte PageHeader");
    }
    if (!std::equal(kPageMagic.begin(), kPageMagic.end(), src.begin())) {
        return make_error(ErrorCode::InvalidMagic, "Invalid NEXUS page magic bytes");
    }

    const std::uint16_t version = endian::read_u16_le(src, kPhOffsetVersion);
    if (version != kStorageFormatVersion) {
        return make_error(ErrorCode::UnsupportedFormatVersion, "Unsupported page format version",
                          std::to_string(version));
    }

    const std::uint8_t raw_type = endian::read_u8(src, kPhOffsetType);
    if (!is_valid_page_type(raw_type)) {
        return make_error(ErrorCode::CorruptPage, "Invalid page_type in PageHeader",
                          std::to_string(raw_type));
    }

    PageHeader hdr;
    hdr.format_version = version;
    hdr.page_type = static_cast<PageType>(raw_type);
    hdr.flags = endian::read_u8(src, kPhOffsetFlags);
    hdr.page_id = endian::read_u64_le(src, kPhOffsetPageId);
    hdr.lsn = endian::read_u64_le(src, kPhOffsetLsn);
    hdr.slot_count = endian::read_u16_le(src, kPhOffsetSlotCount);
    hdr.free_space_start = endian::read_u16_le(src, kPhOffsetFreeStart);
    hdr.free_space_end = endian::read_u16_le(src, kPhOffsetFreeEnd);
    hdr.fragmented_space = endian::read_u16_le(src, kPhOffsetFragmented);
    hdr.checksum = endian::read_u32_le(src, kPhOffsetChecksum);

    if (hdr.page_id == kInvalidPageId) {
        return make_error(ErrorCode::CorruptPage, "PageHeader has invalid page_id");
    }
    return hdr;
}

void SlotEntry::encode_into(std::span<std::uint8_t> dst, std::size_t byte_offset) const noexcept {
    endian::write_u16_le(dst, byte_offset + kSlotOffsetPos, offset);
    endian::write_u16_le(dst, byte_offset + kSlotOffsetLen, length);
    endian::write_u16_le(dst, byte_offset + kSlotOffsetFlags, static_cast<std::uint16_t>(flags));
    endian::write_u16_le(dst, byte_offset + kSlotOffsetReserved, reserved);
    endian::write_u32_le(dst, byte_offset + kSlotOffsetGen, generation);
}

Result<SlotEntry> SlotEntry::decode_at(std::span<const std::uint8_t> src, std::size_t byte_offset) {
    if (byte_offset + kSlotEntrySize > src.size()) {
        return make_error(ErrorCode::CorruptPage, "SlotEntry offset exceeds page bounds");
    }
    const std::uint16_t raw_flags = endian::read_u16_le(src, byte_offset + kSlotOffsetFlags);
    if (!is_valid_slot_flags(raw_flags)) {
        return make_error(ErrorCode::CorruptPage, "Invalid slot flags", std::to_string(raw_flags));
    }

    SlotEntry entry;
    entry.offset = endian::read_u16_le(src, byte_offset + kSlotOffsetPos);
    entry.length = endian::read_u16_le(src, byte_offset + kSlotOffsetLen);
    entry.flags = static_cast<SlotFlags>(raw_flags);
    entry.reserved = endian::read_u16_le(src, byte_offset + kSlotOffsetReserved);
    entry.generation = endian::read_u32_le(src, byte_offset + kSlotOffsetGen);
    return entry;
}

Result<SlottedPage> SlottedPage::create(PageId page_id, PageType type) {
    if (page_id == kInvalidPageId) {
        return make_error(ErrorCode::InvalidArgument, "page_id must not be kInvalidPageId");
    }
    if (type == PageType::Invalid) {
        return make_error(ErrorCode::InvalidArgument, "PageType must not be Invalid");
    }

    SlottedPage page;
    page.header_.format_version = kStorageFormatVersion;
    page.header_.page_type = type;
    page.header_.flags = 0;
    page.header_.page_id = page_id;
    page.header_.lsn = 0;
    page.header_.slot_count = 0;
    page.header_.free_space_start = static_cast<std::uint16_t>(kPageHeaderSize);
    page.header_.free_space_end = static_cast<std::uint16_t>(kPageSize);
    page.header_.fragmented_space = 0;
    page.sync_header_and_checksum();
    return page;
}

Result<SlottedPage> SlottedPage::from_bytes(std::span<const std::uint8_t> raw) {
    if (raw.size() != kPageSize) {
        return make_error(ErrorCode::CorruptPage, "Page buffer must be exactly 4096 bytes",
                          std::to_string(raw.size()));
    }

    auto hdr = PageHeader::decode(raw);
    if (!hdr.ok()) {
        return hdr.error();
    }

    const std::uint32_t actual_checksum = crc32_with_zeroed_range(raw, kPhOffsetChecksum, 4);
    if (hdr.value().checksum != actual_checksum) {
        return make_error(ErrorCode::ChecksumMismatch, "Page checksum mismatch");
    }

    SlottedPage page;
    page.header_ = hdr.value();
    std::copy(raw.begin(), raw.end(), page.buffer_.begin());

    const Status valid = page.validate();
    if (!valid.ok()) {
        return valid.error();
    }
    return page;
}

Status SlottedPage::validate() const {
    const std::size_t expected_free_start =
        kPageHeaderSize + static_cast<std::size_t>(header_.slot_count) * kSlotEntrySize;
    if (header_.free_space_start != expected_free_start) {
        return make_error(ErrorCode::CorruptPage,
                          "PageHeader free_space_start disagrees with slot_count");
    }
    if (header_.free_space_start < kPageHeaderSize ||
        header_.free_space_start > header_.free_space_end ||
        header_.free_space_end > kPageSize) {
        return make_error(ErrorCode::CorruptPage, "Invalid free space pointers in PageHeader");
    }

    std::vector<std::pair<std::uint16_t, std::uint16_t>> live_ranges;
    live_ranges.reserve(header_.slot_count);

    for (SlotId i = 0; i < header_.slot_count; ++i) {
        auto slot_res = SlotEntry::decode_at(buffer_, slot_byte_offset(i));
        if (!slot_res.ok()) {
            return slot_res.error();
        }
        const SlotEntry& slot = slot_res.value();
        if (slot.flags == SlotFlags::Free || slot.flags == SlotFlags::Tombstone) {
            if (slot.offset != 0 || slot.length != 0) {
                return make_error(ErrorCode::CorruptPage,
                                  "Non-live slot must have zero offset and length");
            }
            continue;
        }

        if (slot.generation == 0) {
            return make_error(ErrorCode::CorruptPage, "Live slot has zero generation");
        }
        if (slot.length < kMinRecordSize || slot.length > kMaxRecordSize) {
            return make_error(ErrorCode::CorruptPage, "Live slot record length out of bounds");
        }
        const std::size_t end = static_cast<std::size_t>(slot.offset) + slot.length;
        if (slot.offset < header_.free_space_end || end > kPageSize) {
            return make_error(ErrorCode::CorruptPage, "Live slot payload offset/length out of bounds");
        }
        live_ranges.emplace_back(slot.offset, static_cast<std::uint16_t>(end));
    }

    std::sort(live_ranges.begin(), live_ranges.end());
    for (std::size_t i = 1; i < live_ranges.size(); ++i) {
        if (live_ranges[i].first < live_ranges[i - 1].second) {
            return make_error(ErrorCode::CorruptPage, "Overlapping live record payloads in page");
        }
    }

    return Status::success();
}

Result<RecordId> SlottedPage::insert(std::span<const std::uint8_t> record) {
    if (record.size() < kMinRecordSize) {
        return make_error(ErrorCode::InvalidArgument, "Record payload must not be empty");
    }
    if (record.size() > kMaxRecordSize) {
        return make_error(ErrorCode::RecordTooLarge, "Record exceeds single-page maximum size",
                          std::to_string(record.size()));
    }

    bool found_reusable = false;
    SlotId target_slot = header_.slot_count;
    SlotEntry reusable_entry{};

    for (SlotId i = 0; i < header_.slot_count; ++i) {
        auto slot_res = SlotEntry::decode_at(buffer_, slot_byte_offset(i));
        if (!slot_res.ok()) {
            return slot_res.error();
        }
        if (slot_res.value().flags == SlotFlags::Free ||
            slot_res.value().flags == SlotFlags::Tombstone) {
            found_reusable = true;
            target_slot = i;
            reusable_entry = slot_res.value();
            break;
        }
    }

    const std::size_t slot_overhead = found_reusable ? 0 : kSlotEntrySize;
    const std::size_t needed = slot_overhead + record.size();

    if (total_free_space() < needed) {
        return make_error(ErrorCode::PageFull, "Insufficient space in slotted page for insert");
    }

    if (contiguous_free_space() < needed) {
        const Status compacted = compact();
        if (!compacted.ok()) {
            return compacted.error();
        }
    }

    const auto new_end = static_cast<std::uint16_t>(header_.free_space_end - record.size());
    std::copy(record.begin(), record.end(), buffer_.begin() + new_end);
    header_.free_space_end = new_end;

    SlotEntry new_slot;
    new_slot.offset = new_end;
    new_slot.length = static_cast<std::uint16_t>(record.size());
    new_slot.flags = SlotFlags::Live;
    new_slot.reserved = 0;

    if (found_reusable) {
        new_slot.generation = (reusable_entry.generation == 0) ? 1U : reusable_entry.generation;
    } else {
        new_slot.generation = 1U;
        header_.slot_count = static_cast<std::uint16_t>(header_.slot_count + 1U);
        header_.free_space_start =
            static_cast<std::uint16_t>(header_.free_space_start + kSlotEntrySize);
    }

    write_slot(target_slot, new_slot);
    sync_header_and_checksum();
    return RecordId{header_.page_id, target_slot, new_slot.generation};
}

Result<std::vector<std::uint8_t>> SlottedPage::fetch(const RecordId& rid) const {
    auto view = fetch_view(rid);
    if (!view.ok()) {
        return view.error();
    }
    return std::vector<std::uint8_t>(view.value().begin(), view.value().end());
}

Result<std::span<const std::uint8_t>> SlottedPage::fetch_view(const RecordId& rid) const {
    auto slot_res = validate_rid(rid);
    if (!slot_res.ok()) {
        return slot_res.error();
    }
    const SlotEntry& slot = slot_res.value();
    return std::span<const std::uint8_t>(buffer_.data() + slot.offset, slot.length);
}

Status SlottedPage::update(const RecordId& rid, std::span<const std::uint8_t> new_record) {
    if (new_record.size() < kMinRecordSize) {
        return make_error(ErrorCode::InvalidArgument, "Record payload must not be empty");
    }
    if (new_record.size() > kMaxRecordSize) {
        return make_error(ErrorCode::RecordTooLarge, "Record exceeds single-page maximum size",
                          std::to_string(new_record.size()));
    }

    auto slot_res = validate_rid(rid);
    if (!slot_res.ok()) {
        return slot_res.error();
    }
    SlotEntry slot = slot_res.value();

    if (new_record.size() <= slot.length) {
        const std::uint16_t delta = static_cast<std::uint16_t>(slot.length - new_record.size());
        std::copy(new_record.begin(), new_record.end(), buffer_.begin() + slot.offset);
        std::fill(buffer_.begin() + slot.offset + new_record.size(),
                  buffer_.begin() + slot.offset + slot.length, std::uint8_t{0});
        slot.length = static_cast<std::uint16_t>(new_record.size());
        header_.fragmented_space = static_cast<std::uint16_t>(header_.fragmented_space + delta);
        write_slot(rid.slot_id, slot);
        sync_header_and_checksum();
        return Status::success();
    }

    if (total_free_space() + slot.length < new_record.size()) {
        return make_error(ErrorCode::PageFull, "Insufficient space in slotted page for update");
    }

    if (contiguous_free_space() >= new_record.size()) {
        std::fill(buffer_.begin() + slot.offset, buffer_.begin() + slot.offset + slot.length,
                  std::uint8_t{0});
        if (slot.offset == header_.free_space_end) {
            header_.free_space_end = static_cast<std::uint16_t>(header_.free_space_end + slot.length);
        } else {
            header_.fragmented_space =
                static_cast<std::uint16_t>(header_.fragmented_space + slot.length);
        }
    } else {
        // Temporarily release the old slot payload, compact remaining live records,
        // and place the enlarged record into the resulting contiguous space.
        const Generation preserved_gen = slot.generation;
        header_.fragmented_space =
            static_cast<std::uint16_t>(header_.fragmented_space + slot.length);
        SlotEntry cleared{0, 0, SlotFlags::Free, 0, preserved_gen};
        write_slot(rid.slot_id, cleared);

        const Status compacted = compact();
        if (!compacted.ok()) {
            return compacted.error();
        }
        slot.generation = preserved_gen;
        slot.flags = SlotFlags::Live;
        slot.reserved = 0;
    }

    const auto new_end = static_cast<std::uint16_t>(header_.free_space_end - new_record.size());
    std::copy(new_record.begin(), new_record.end(), buffer_.begin() + new_end);
    header_.free_space_end = new_end;
    slot.offset = new_end;
    slot.length = static_cast<std::uint16_t>(new_record.size());
    write_slot(rid.slot_id, slot);
    sync_header_and_checksum();
    return Status::success();
}

Status SlottedPage::erase(const RecordId& rid) {
    auto slot_res = validate_rid(rid);
    if (!slot_res.ok()) {
        return slot_res.error();
    }
    const SlotEntry old_slot = slot_res.value();

    std::fill(buffer_.begin() + old_slot.offset,
              buffer_.begin() + old_slot.offset + old_slot.length, std::uint8_t{0});

    if (old_slot.offset == header_.free_space_end) {
        header_.free_space_end =
            static_cast<std::uint16_t>(header_.free_space_end + old_slot.length);
    } else {
        header_.fragmented_space =
            static_cast<std::uint16_t>(header_.fragmented_space + old_slot.length);
    }

    SlotEntry tombstoned;
    tombstoned.offset = 0;
    tombstoned.length = 0;
    tombstoned.flags = SlotFlags::Tombstone;
    tombstoned.reserved = 0;
    tombstoned.generation = next_generation(old_slot.generation);

    write_slot(rid.slot_id, tombstoned);
    sync_header_and_checksum();
    return Status::success();
}

Status SlottedPage::compact() {
    std::array<std::uint8_t, kPageSize> scratch{};
    std::copy(buffer_.begin(), buffer_.begin() + header_.free_space_start, scratch.begin());

    std::uint16_t write_cursor = static_cast<std::uint16_t>(kPageSize);
    for (SlotId i = 0; i < header_.slot_count; ++i) {
        auto slot_res = SlotEntry::decode_at(buffer_, slot_byte_offset(i));
        if (!slot_res.ok()) {
            return slot_res.error();
        }
        SlotEntry slot = slot_res.value();
        if (slot.flags != SlotFlags::Live) {
            continue;
        }
        if (slot.offset < header_.free_space_end ||
            static_cast<std::size_t>(slot.offset) + slot.length > kPageSize) {
            return make_error(ErrorCode::CorruptPage,
                              "Cannot compact page with out-of-bounds live slot");
        }
        write_cursor = static_cast<std::uint16_t>(write_cursor - slot.length);
        std::copy(buffer_.begin() + slot.offset, buffer_.begin() + slot.offset + slot.length,
                  scratch.begin() + write_cursor);
        slot.offset = write_cursor;
        slot.encode_into(scratch, slot_byte_offset(i));
    }

    buffer_ = scratch;
    header_.free_space_end = write_cursor;
    header_.fragmented_space = 0;
    sync_header_and_checksum();
    return Status::success();
}

void SlottedPage::set_lsn(Lsn lsn) noexcept {
    header_.lsn = lsn;
    sync_header_and_checksum();
}

void SlottedPage::set_page_type(PageType type) noexcept {
    if (type != PageType::Invalid) {
        header_.page_type = type;
        sync_header_and_checksum();
    }
}

Status SlottedPage::set_free_next_page_id(PageId next_page_id) {
    if (header_.page_type != PageType::Free) {
        return make_error(ErrorCode::InvalidArgument,
                          "set_free_next_page_id requires PageType::Free");
    }
    endian::write_u64_le(buffer_, kPageHeaderSize, next_page_id);
    sync_header_and_checksum();
    return Status::success();
}

Result<PageId> SlottedPage::free_next_page_id() const {
    if (header_.page_type != PageType::Free) {
        return make_error(ErrorCode::CorruptPage,
                          "free_next_page_id requires PageType::Free");
    }
    return endian::read_u64_le(buffer_, kPageHeaderSize);
}

std::size_t SlottedPage::live_record_count() const noexcept {
    std::size_t count = 0;
    for (SlotId i = 0; i < header_.slot_count; ++i) {
        auto slot_res = SlotEntry::decode_at(buffer_, slot_byte_offset(i));
        if (slot_res.ok() && slot_res.value().flags == SlotFlags::Live) {
            ++count;
        }
    }
    return count;
}

Result<SlotEntry> SlottedPage::slot_entry(SlotId slot_id) const {
    if (slot_id >= header_.slot_count) {
        return make_error(ErrorCode::RecordNotFound, "Slot index out of range",
                          std::to_string(slot_id));
    }
    return SlotEntry::decode_at(buffer_, slot_byte_offset(slot_id));
}

Result<SlotEntry> SlottedPage::validate_rid(const RecordId& rid) const {
    if (rid.page_id != header_.page_id || rid.generation == 0) {
        return make_error(ErrorCode::StaleRecordId, "RecordId page_id or generation is invalid");
    }
    if (rid.slot_id >= header_.slot_count) {
        return make_error(ErrorCode::RecordNotFound, "Slot index does not exist in page");
    }

    auto slot_res = SlotEntry::decode_at(buffer_, slot_byte_offset(rid.slot_id));
    if (!slot_res.ok()) {
        return slot_res.error();
    }
    const SlotEntry& slot = slot_res.value();

    if (slot.flags != SlotFlags::Live) {
        return make_error(ErrorCode::StaleRecordId, "Target slot is not live");
    }
    if (slot.generation != rid.generation) {
        return make_error(ErrorCode::StaleRecordId, "RecordId generation mismatch (stale RID)");
    }
    if (slot.length < kMinRecordSize || slot.offset < header_.free_space_end ||
        static_cast<std::size_t>(slot.offset) + slot.length > kPageSize) {
        return make_error(ErrorCode::CorruptPage, "Slot bounds invalid during lookup");
    }
    return slot;
}

void SlottedPage::write_slot(SlotId slot_id, const SlotEntry& entry) noexcept {
    entry.encode_into(buffer_, slot_byte_offset(slot_id));
}

void SlottedPage::sync_header_and_checksum() noexcept {
    header_.checksum = 0U;
    header_.encode_into(buffer_);
    header_.checksum = crc32_with_zeroed_range(buffer_, kPhOffsetChecksum, 4);
    endian::write_u32_le(buffer_, kPhOffsetChecksum, header_.checksum);
}

}  // namespace nexus
