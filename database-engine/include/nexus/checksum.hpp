#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

namespace nexus {

/// Computes standard IEEE 802.3 CRC-32 (reflected polynomial 0xEDB88320).
[[nodiscard]] std::uint32_t crc32(std::span<const std::uint8_t> data) noexcept;

/// Computes IEEE 802.3 CRC-32 while treating [zero_offset, zero_offset + zero_len) as 0x00 bytes.
[[nodiscard]] std::uint32_t crc32_with_zeroed_range(std::span<const std::uint8_t> data,
                                                    std::size_t zero_offset,
                                                    std::size_t zero_len) noexcept;

}  // namespace nexus
