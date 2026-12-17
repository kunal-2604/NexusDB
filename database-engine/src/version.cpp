#include "nexus/version.hpp"

#include <sstream>

namespace nexus {

namespace {

constexpr std::string_view kCompilerId =
#if defined(__clang__)
    "Clang"
#elif defined(__GNUC__)
    "GCC"
#elif defined(_MSC_VER)
    "MSVC"
#else
    "Unknown"
#endif
    ;

constexpr long kCppStandard =
#if defined(_MSVC_LANG)
    _MSVC_LANG
#else
    __cplusplus
#endif
    ;

}  // namespace

VersionInfo get_version_info() noexcept {
    return VersionInfo{
        .major = NEXUS_ENGINE_VERSION_MAJOR,
        .minor = NEXUS_ENGINE_VERSION_MINOR,
        .patch = NEXUS_ENGINE_VERSION_PATCH,
        .version = NEXUS_ENGINE_VERSION_STRING,
        .build_type = NEXUS_BUILD_TYPE,
        .compiler_id = kCompilerId,
        .cpp_standard = kCppStandard,
    };
}

std::string format_version_banner() {
    const VersionInfo info = get_version_info();
    std::ostringstream out;
    out << "NEXUS DB Engine v" << info.version
        << " (build=" << info.build_type
        << ", compiler=" << info.compiler_id
        << ", cpp_std=" << info.cpp_standard << ")";
    return out.str();
}

}  // namespace nexus
