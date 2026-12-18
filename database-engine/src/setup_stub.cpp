#include <array>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace {

constexpr std::array<char, 8> kFooterMagic = {'N', 'X', 'S', 'E', 'T', 'U', 'P', '1'};

std::filesystem::path self_executable_path(const char* argv0) {
#if defined(_WIN32)
    std::wstring buf(32768, L'\0');
    const DWORD len = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
    if (len > 0 && len < buf.size()) {
        buf.resize(len);
        return std::filesystem::path(buf);
    }
#endif
    return std::filesystem::path(argv0 != nullptr ? argv0 : "");
}

std::uint64_t read_u64_le(const std::uint8_t* p) noexcept {
    std::uint64_t v = 0;
    for (std::size_t i = 0; i < 8; ++i) {
        v |= (static_cast<std::uint64_t>(p[i]) << (8U * i));
    }
    return v;
}

bool write_slice(std::ifstream& in, std::uint64_t offset, std::uint64_t size,
                 const std::filesystem::path& dst) {
    in.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
    std::ofstream out(dst, std::ios::binary | std::ios::trunc);
    if (!in.good() || !out.is_open()) {
        return false;
    }
    std::vector<char> chunk(65536);
    std::uint64_t rem = size;
    while (rem > 0) {
        const std::size_t take =
            static_cast<std::size_t>((rem < chunk.size()) ? rem : chunk.size());
        in.read(chunk.data(), static_cast<std::streamsize>(take));
        if (static_cast<std::size_t>(in.gcount()) != take) {
            return false;
        }
        out.write(chunk.data(), static_cast<std::streamsize>(take));
        rem -= take;
    }
    return out.good();
}

}  // namespace

int main(int argc, char** argv) {
    const std::filesystem::path exe_path = self_executable_path(argc > 0 ? argv[0] : nullptr);
    std::ifstream in(exe_path, std::ios::binary | std::ios::ate);
    if (!in.is_open()) {
        std::cerr << "Failed to open setup executable.\n";
        return 1;
    }
    const std::uint64_t total_size = static_cast<std::uint64_t>(in.tellg());
    if (total_size < 24) {
        std::cerr << "Installer payload not attached.\n";
        return 1;
    }

    in.seekg(static_cast<std::streamoff>(total_size - 24), std::ios::beg);
    std::array<std::uint8_t, 24> footer{};
    in.read(reinterpret_cast<char*>(footer.data()), 24);
    for (std::size_t i = 0; i < 8; ++i) {
        if (static_cast<char>(footer[16 + i]) != kFooterMagic[i]) {
            std::cerr << "Installer payload footer missing or corrupt.\n";
            return 1;
        }
    }

    const std::uint64_t zip_len = read_u64_le(footer.data());
    const std::uint64_t ps1_len = read_u64_le(footer.data() + 8);
    if (zip_len + ps1_len + 24 > total_size) {
        std::cerr << "Corrupt installer payload bounds.\n";
        return 1;
    }

    const std::uint64_t ps1_off = total_size - 24 - ps1_len;
    const std::uint64_t zip_off = ps1_off - zip_len;

    std::error_code ec;
    const std::filesystem::path stage_dir =
        std::filesystem::temp_directory_path(ec) / ("nexus_setup_" + std::to_string(
#if defined(_WIN32)
                                                                         GetCurrentProcessId()
#else
                                                                         0
#endif
                                                                             ));
    std::filesystem::remove_all(stage_dir, ec);
    std::filesystem::create_directories(stage_dir, ec);
    if (ec) {
        std::cerr << "Failed to create temporary setup directory.\n";
        return 1;
    }

    const std::filesystem::path zip_dst = stage_dir / "nexusdb_payload.zip";
    const std::filesystem::path ps1_dst = stage_dir / "setup_gui.ps1";
    const bool ok_zip = write_slice(in, zip_off, zip_len, zip_dst);
    const bool ok_ps1 = write_slice(in, ps1_off, ps1_len, ps1_dst);
    in.close();
    if (!ok_zip || !ok_ps1) {
        std::filesystem::remove_all(stage_dir, ec);
        std::cerr << "Failed extracting setup payload.\n";
        return 1;
    }

    bool silent = false;
    std::string extra_args;
    for (int i = 1; i < argc; ++i) {
        const std::string arg(argv[i]);
        if (arg == "-Silent" || arg == "--silent") {
            silent = true;
            extra_args += " -Silent";
        } else if (arg.find(' ') != std::string::npos) {
            extra_args += " \"" + arg + "\"";
        } else {
            extra_args += " " + arg;
        }
    }

    std::string cmd = "powershell -NoProfile -ExecutionPolicy Bypass ";
    if (!silent) {
        cmd += "-WindowStyle Hidden ";
    }
    cmd += "-File \"" + ps1_dst.string() + "\"" + extra_args;

    const int rc = std::system(cmd.c_str());
    std::filesystem::remove_all(stage_dir, ec);
    return rc;
}
