#pragma once

#include "nexus/error.hpp"
#include "nexus/storage_types.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace nexus {

struct PageHeader {
    std::uint16_t format_version{kStorageFormatVersion};
    PageType page_type{PageType::Data};
    std::uint8_t flags{0};
    PageId page_id{kInvalidPageId};
    Lsn lsn{0};
    std::uint16_t slot_count{0};
    std::uint16_t free_space_start{static_cast<std::uint16_t>(kPageHeaderSize)};
    std::uint16_t free_space_end{static_cast<std::uint16_t>(kPageSize)};
    std::uint16_t fragmented_space{0};
    std::uint32_t checksum{0};

    void encode_into(std::span<std::uint8_t> dst) const noexcept;
    [[nodiscard]] static Result<PageHeader> decode(std::span<const std::uint8_t> src);
};

struct SlotEntry {
    std::uint16_t offset{0};
    std::uint16_t length{0};
    SlotFlags flags{SlotFlags::Free};
    std::uint16_t reserved{0};
    Generation generation{0};

    void encode_into(std::span<std::uint8_t> dst, std::size_t byte_offset) const noexcept;
    [[nodiscard]] static Result<SlotEntry> decode_at(std::span<const std::uint8_t> src,
                                                     std::size_t byte_offset);
};

/// Fixed 4096-byte slotted page storing variable-length records with stale-RID protection.
class SlottedPage {
public:
    [[nodiscard]] static Result<SlottedPage> create(PageId page_id,
                                                    PageType type = PageType::Data);
    [[nodiscard]] static Result<SlottedPage> from_bytes(std::span<const std::uint8_t> raw);

    [[nodiscard]] Result<RecordId> insert(std::span<const std::uint8_t> record);
    [[nodiscard]] Result<std::vector<std::uint8_t>> fetch(const RecordId& rid) const;
    [[nodiscard]] Result<std::span<const std::uint8_t>> fetch_view(const RecordId& rid) const;
    [[nodiscard]] Status update(const RecordId& rid, std::span<const std::uint8_t> new_record);
    [[nodiscard]] Status erase(const RecordId& rid);
    [[nodiscard]] Status compact();

    void set_lsn(Lsn lsn) noexcept;
    void set_page_type(PageType type) noexcept;
    [[nodiscard]] Status set_free_next_page_id(PageId next_page_id);
    [[nodiscard]] Result<PageId> free_next_page_id() const;

    [[nodiscard]] PageId page_id() const noexcept {
        return header_.page_id;
    }

    [[nodiscard]] PageType page_type() const noexcept {
        return header_.page_type;
    }

    [[nodiscard]] Lsn lsn() const noexcept {
        return header_.lsn;
    }

    [[nodiscard]] std::uint16_t slot_count() const noexcept {
        return header_.slot_count;
    }

    [[nodiscard]] std::size_t live_record_count() const noexcept;

    [[nodiscard]] std::size_t contiguous_free_space() const noexcept {
        return static_cast<std::size_t>(header_.free_space_end - header_.free_space_start);
    }

    [[nodiscard]] std::size_t fragmented_space() const noexcept {
        return header_.fragmented_space;
    }

    [[nodiscard]] std::size_t total_free_space() const noexcept {
        return contiguous_free_space() + fragmented_space();
    }

    [[nodiscard]] const PageHeader& header() const noexcept {
        return header_;
    }

    [[nodiscard]] Result<SlotEntry> slot_entry(SlotId slot_id) const;

    [[nodiscard]] std::span<const std::uint8_t, kPageSize> bytes() const noexcept {
        return buffer_;
    }

    [[nodiscard]] Status validate() const;

private:
    SlottedPage() = default;

    [[nodiscard]] Result<SlotEntry> validate_rid(const RecordId& rid) const;
    void write_slot(SlotId slot_id, const SlotEntry& entry) noexcept;
    void sync_header_and_checksum() noexcept;

    PageHeader header_{};
    std::array<std::uint8_t, kPageSize> buffer_{};
};

}  // namespace nexus
