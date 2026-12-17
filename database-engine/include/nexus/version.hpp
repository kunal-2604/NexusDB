#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace nexus {

struct VersionInfo {
    std::uint32_t major;
    std::uint32_t minor;
    std::uint32_t patch;
    std::string_view version;
    std::string_view build_type;
    std::string_view compiler_id;
    long cpp_standard;
};

[[nodiscard]] VersionInfo get_version_info() noexcept;
[[nodiscard]] std::string format_version_banner();

}  // namespace nexus
