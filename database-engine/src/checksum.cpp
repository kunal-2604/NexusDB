#include "nexus/checksum.hpp"

#include <array>

namespace nexus {

namespace {

constexpr std::array<std::uint32_t, 256> make_crc32_table() noexcept {
    std::array<std::uint32_t, 256> table{};
    for (std::uint32_t i = 0; i < 256; ++i) {
        std::uint32_t c = i;
        for (int bit = 0; bit < 8; ++bit) {
            if ((c & 1U) != 0U) {
                c = 0xEDB88320U ^ (c >> 1U);
            } else {
                c >>= 1U;
            }
        }
        table[i] = c;
    }
    return table;
}

constexpr auto kCrc32Table = make_crc32_table();

std::uint32_t crc32_step(std::uint32_t crc, std::uint8_t byte) noexcept {
    return kCrc32Table[(crc ^ byte) & 0xFFU] ^ (crc >> 8U);
}

}  // namespace

std::uint32_t crc32(std::span<const std::uint8_t> data) noexcept {
    std::uint32_t crc = 0xFFFFFFFFU;
    for (const std::uint8_t byte : data) {
        crc = crc32_step(crc, byte);
    }
    return crc ^ 0xFFFFFFFFU;
}

std::uint32_t crc32_with_zeroed_range(std::span<const std::uint8_t> data, std::size_t zero_offset,
                                      std::size_t zero_len) noexcept {
    std::uint32_t crc = 0xFFFFFFFFU;
    const std::size_t zero_end = zero_offset + zero_len;
    for (std::size_t i = 0; i < data.size(); ++i) {
        const std::uint8_t byte = (i >= zero_offset && i < zero_end) ? 0U : data[i];
        crc = crc32_step(crc, byte);
    }
    return crc ^ 0xFFFFFFFFU;
}

}  // namespace nexus
