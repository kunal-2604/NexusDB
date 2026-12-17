#pragma once

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <span>

namespace nexus::endian {

inline void write_u8(std::span<std::uint8_t> dst, std::size_t offset, std::uint8_t value) noexcept {
    assert(offset + 1 <= dst.size());
    dst[offset] = value;
}

inline void write_u16_le(std::span<std::uint8_t> dst, std::size_t offset,
                         std::uint16_t value) noexcept {
    assert(offset + 2 <= dst.size());
    dst[offset] = static_cast<std::uint8_t>(value & 0xFFU);
    dst[offset + 1] = static_cast<std::uint8_t>((value >> 8U) & 0xFFU);
}

inline void write_u32_le(std::span<std::uint8_t> dst, std::size_t offset,
                         std::uint32_t value) noexcept {
    assert(offset + 4 <= dst.size());
    dst[offset] = static_cast<std::uint8_t>(value & 0xFFU);
    dst[offset + 1] = static_cast<std::uint8_t>((value >> 8U) & 0xFFU);
    dst[offset + 2] = static_cast<std::uint8_t>((value >> 16U) & 0xFFU);
    dst[offset + 3] = static_cast<std::uint8_t>((value >> 24U) & 0xFFU);
}

inline void write_u64_le(std::span<std::uint8_t> dst, std::size_t offset,
                         std::uint64_t value) noexcept {
    assert(offset + 8 <= dst.size());
    for (std::size_t i = 0; i < 8; ++i) {
        dst[offset + i] = static_cast<std::uint8_t>((value >> (i * 8U)) & 0xFFU);
    }
}

[[nodiscard]] inline std::uint8_t read_u8(std::span<const std::uint8_t> src,
                                          std::size_t offset) noexcept {
    assert(offset + 1 <= src.size());
    return src[offset];
}

[[nodiscard]] inline std::uint16_t read_u16_le(std::span<const std::uint8_t> src,
                                            std::size_t offset) noexcept {
    assert(offset + 2 <= src.size());
    return static_cast<std::uint16_t>(static_cast<std::uint16_t>(src[offset]) |
                                      (static_cast<std::uint16_t>(src[offset + 1]) << 8U));
}

[[nodiscard]] inline std::uint32_t read_u32_le(std::span<const std::uint8_t> src,
                                            std::size_t offset) noexcept {
    assert(offset + 4 <= src.size());
    return static_cast<std::uint32_t>(src[offset]) |
           (static_cast<std::uint32_t>(src[offset + 1]) << 8U) |
           (static_cast<std::uint32_t>(src[offset + 2]) << 16U) |
           (static_cast<std::uint32_t>(src[offset + 3]) << 24U);
}

[[nodiscard]] inline std::uint64_t read_u64_le(std::span<const std::uint8_t> src,
                                            std::size_t offset) noexcept {
    assert(offset + 8 <= src.size());
    std::uint64_t result = 0;
    for (std::size_t i = 0; i < 8; ++i) {
        result |= (static_cast<std::uint64_t>(src[offset + i]) << (i * 8U));
    }
    return result;
}

}  // namespace nexus::endian
