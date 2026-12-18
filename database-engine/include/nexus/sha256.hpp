#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <string_view>

namespace nexus {

/// Computes SHA-256 digest bytes over `data`.
[[nodiscard]] std::array<std::uint8_t, 32> sha256_bytes(std::string_view data) noexcept;

/// Computes lowercase hex-encoded SHA-256 digest (64 characters).
[[nodiscard]] std::string sha256_hex(std::string_view data);

/// Constant-time string comparison for fixed-length token digests.
[[nodiscard]] bool constant_time_equals(std::string_view a, std::string_view b) noexcept;

}  // namespace nexus
