#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>

namespace nexus {

using PageId = std::uint64_t;
using SlotId = std::uint16_t;
using Generation = std::uint32_t;
using Lsn = std::uint64_t;

inline constexpr PageId kInvalidPageId = (std::numeric_limits<PageId>::max)();
inline constexpr std::uint16_t kStorageFormatVersion = 1;
inline constexpr std::size_t kPageSize = 4096;
inline constexpr std::size_t kFileHeaderSize = 64;
inline constexpr std::size_t kPageHeaderSize = 48;
inline constexpr std::size_t kSlotEntrySize = 12;
inline constexpr std::size_t kMinRecordSize = 1;
inline constexpr std::size_t kMaxRecordSize = kPageSize - kPageHeaderSize - kSlotEntrySize;

inline constexpr std::array<std::uint8_t, 8> kFileMagic = {
    'N', 'E', 'X', 'U', 'S', 'D', 'B', '\0',
};

inline constexpr std::array<std::uint8_t, 4> kPageMagic = {
    'N', 'X', 'P', 'G',
};

enum class PageType : std::uint8_t {
    Invalid = 0,
    Metadata = 1,
    Data = 2,
    Free = 3,
};

enum class SlotFlags : std::uint16_t {
    Free = 0,
    Live = 1,
    Tombstone = 2,
};

/// Physical record location on disk (distinct from logical DocumentId `_id`).
struct RecordId {
    PageId page_id{kInvalidPageId};
    SlotId slot_id{0};
    Generation generation{0};

    [[nodiscard]] constexpr bool is_valid() const noexcept {
        return page_id != kInvalidPageId && generation != 0;
    }

    [[nodiscard]] friend constexpr bool operator==(const RecordId& lhs,
                                                   const RecordId& rhs) noexcept = default;
};

}  // namespace nexus
