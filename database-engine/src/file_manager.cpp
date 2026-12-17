#include "nexus/file_manager.hpp"

#include <array>
#include <cerrno>
#include <cstring>
#include <limits>
#include <utility>

#if defined(_WIN32)
#include <io.h>
#else
#include <unistd.h>
#endif

namespace nexus {

namespace {

int seek_64(std::FILE* file, std::int64_t offset, int origin) noexcept {
#if defined(_WIN32)
    return _fseeki64(file, offset, origin);
#else
    return fseeko(file, static_cast<off_t>(offset), origin);
#endif
}

std::int64_t tell_64(std::FILE* file) noexcept {
#if defined(_WIN32)
    return _ftelli64(file);
#else
    return static_cast<std::int64_t>(ftello(file));
#endif
}

std::FILE* open_binary_file(const std::filesystem::path& path, const char* mode) noexcept {
#if defined(_WIN32)
    const wchar_t* wmode = (std::strcmp(mode, "wb+") == 0) ? L"wb+" : L"rb+";
    std::FILE* fp = nullptr;
    if (_wfopen_s(&fp, path.c_str(), wmode) != 0) {
        return nullptr;
    }
    return fp;
#else
    return std::fopen(path.c_str(), mode);
#endif
}

bool commit_file(std::FILE* file) noexcept {
    if (std::fflush(file) != 0) {
        return false;
    }
#if defined(_WIN32)
    const int fd = _fileno(file);
    return fd >= 0 && _commit(fd) == 0;
#else
    const int fd = fileno(file);
    return fd >= 0 && fsync(fd) == 0;
#endif
}

}  // namespace

FileManager::~FileManager() {
    if (file_ != nullptr) {
        (void)std::fflush(file_);
        (void)std::fclose(file_);
        file_ = nullptr;
    }
}

FileManager::FileManager(FileManager&& other) noexcept
    : file_(std::exchange(other.file_, nullptr)),
      path_(std::move(other.path_)),
      header_(other.header_),
      metrics_(other.metrics_) {}

FileManager& FileManager::operator=(FileManager&& other) noexcept {
    if (this != &other) {
        if (file_ != nullptr) {
            (void)std::fclose(file_);
        }
        file_ = std::exchange(other.file_, nullptr);
        path_ = std::move(other.path_);
        header_ = other.header_;
        metrics_ = other.metrics_;
    }
    return *this;
}

Result<FileManager> FileManager::create(const std::filesystem::path& path,
                                        std::uint64_t collection_id, bool overwrite) {
    if (path.empty()) {
        return make_error(ErrorCode::InvalidArgument, "Collection file path must not be empty");
    }

    std::error_code ec;
    if (!overwrite && std::filesystem::exists(path, ec)) {
        return make_error(ErrorCode::FileAlreadyExists, "Collection file already exists",
                          path.string());
    }

    if (path.has_parent_path()) {
        std::filesystem::create_directories(path.parent_path(), ec);
        if (ec) {
            return make_error(ErrorCode::IoError, "Failed to create parent directory",
                              ec.message());
        }
    }

    std::FILE* fp = open_binary_file(path, "wb+");
    if (fp == nullptr) {
        return make_error(ErrorCode::IoError, "Failed to create collection file", path.string());
    }

    FileManager mgr;
    mgr.file_ = fp;
    mgr.path_ = path;
    mgr.header_.collection_id = collection_id;
    mgr.header_.page_count = 1;
    mgr.header_.first_free_page_id = 0;

    std::array<std::uint8_t, kPageSize> page0{};
    const Status enc = mgr.header_.encode_into(page0);
    if (!enc.ok()) {
        return enc.error();
    }

    const Status wr = mgr.write_raw_page(0, page0);
    if (!wr.ok()) {
        return wr.error();
    }

    const Status sy = mgr.sync();
    if (!sy.ok()) {
        return sy.error();
    }

    // Refresh header_ with computed checksum from encoded buffer.
    auto decoded = FileHeader::decode(page0);
    if (!decoded.ok()) {
        return decoded.error();
    }
    mgr.header_ = decoded.value();
    return mgr;
}

Result<FileManager> FileManager::open(const std::filesystem::path& path) {
    if (path.empty()) {
        return make_error(ErrorCode::InvalidArgument, "Collection file path must not be empty");
    }

    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        return make_error(ErrorCode::FileNotFound, "Collection file does not exist", path.string());
    }

    std::FILE* fp = open_binary_file(path, "rb+");
    if (fp == nullptr) {
        return make_error(ErrorCode::IoError, "Failed to open collection file", path.string());
    }

    if (seek_64(fp, 0, SEEK_END) != 0) {
        (void)std::fclose(fp);
        return make_error(ErrorCode::IoError, "Failed to seek to end of file", path.string());
    }
    const std::int64_t file_size = tell_64(fp);
    if (file_size < 0) {
        (void)std::fclose(fp);
        return make_error(ErrorCode::IoError, "Failed to query file size", path.string());
    }
    if (file_size < static_cast<std::int64_t>(kPageSize) ||
        (static_cast<std::uint64_t>(file_size) % kPageSize) != 0ULL) {
        (void)std::fclose(fp);
        return make_error(ErrorCode::CorruptPage,
                          "Collection file size is truncated or not page-aligned",
                          std::to_string(file_size));
    }

    FileManager mgr;
    mgr.file_ = fp;
    mgr.path_ = path;

    std::array<std::uint8_t, kPageSize> page0{};
    const Status rd = mgr.read_raw_page(0, page0);
    if (!rd.ok()) {
        return rd.error();
    }

    auto decoded = FileHeader::decode(page0);
    if (!decoded.ok()) {
        return decoded.error();
    }
    mgr.header_ = decoded.value();

    const std::uint64_t actual_pages = static_cast<std::uint64_t>(file_size) / kPageSize;
    if (mgr.header_.page_count != actual_pages) {
        return make_error(ErrorCode::CorruptPage,
                          "FileHeader page_count does not match file size on disk",
                          "header=" + std::to_string(mgr.header_.page_count) +
                              ", disk=" + std::to_string(actual_pages));
    }

    return mgr;
}

Status FileManager::close() {
    if (file_ == nullptr) {
        return Status::success();
    }
    const bool ok_commit = commit_file(file_);
    const int close_rc = std::fclose(file_);
    file_ = nullptr;
    if (!ok_commit || close_rc != 0) {
        return make_error(ErrorCode::IoError, "Failed to flush or close collection file",
                          path_.string());
    }
    return Status::success();
}

Status FileManager::read_page(PageId page_id, std::span<std::uint8_t, kPageSize> dst) {
    if (!is_open()) {
        return make_error(ErrorCode::IoError, "Collection file is closed");
    }
    if (page_id == 0 || page_id >= header_.page_count) {
        return make_error(ErrorCode::InvalidPageId, "Page ID out of bounds or reserved",
                          std::to_string(page_id));
    }
    return read_raw_page(page_id, dst);
}

Status FileManager::write_page(PageId page_id, std::span<const std::uint8_t, kPageSize> src) {
    if (!is_open()) {
        return make_error(ErrorCode::IoError, "Collection file is closed");
    }
    if (page_id == 0 || page_id >= header_.page_count) {
        return make_error(ErrorCode::InvalidPageId, "Page ID out of bounds or reserved",
                          std::to_string(page_id));
    }
    return write_raw_page(page_id, src);
}

Result<PageId> FileManager::append_page(std::span<const std::uint8_t, kPageSize> src) {
    if (!is_open()) {
        return make_error(ErrorCode::IoError, "Collection file is closed");
    }
    const PageId new_id = header_.page_count;
    const Status wr = write_raw_page(new_id, src);
    if (!wr.ok()) {
        return wr.error();
    }

    FileHeader updated = header_;
    updated.page_count = new_id + 1ULL;
    const Status hdr_st = write_file_header(updated);
    if (!hdr_st.ok()) {
        return hdr_st.error();
    }
    return new_id;
}

Status FileManager::write_file_header(const FileHeader& updated_header) {
    if (!is_open()) {
        return make_error(ErrorCode::IoError, "Collection file is closed");
    }
    if (updated_header.page_count == 0) {
        return make_error(ErrorCode::InvalidArgument, "FileHeader page_count must be >= 1");
    }

    std::array<std::uint8_t, kPageSize> page0{};
    const Status enc = updated_header.encode_into(page0);
    if (!enc.ok()) {
        return enc.error();
    }
    const Status wr = write_raw_page(0, page0);
    if (!wr.ok()) {
        return wr.error();
    }

    auto decoded = FileHeader::decode(page0);
    if (!decoded.ok()) {
        return decoded.error();
    }
    header_ = decoded.value();
    return Status::success();
}

Status FileManager::truncate_to_pages(std::uint64_t new_page_count) {
    if (!is_open()) {
        return make_error(ErrorCode::IoError, "Collection file is closed");
    }
    if (new_page_count == 0) {
        return make_error(ErrorCode::InvalidArgument, "File must retain at least Page 0");
    }
    if (file_ != nullptr) {
        (void)commit_file(file_);
        std::fclose(file_);
        file_ = nullptr;
    }

    std::error_code ec;
    std::filesystem::resize_file(path_, static_cast<std::uintmax_t>(new_page_count * kPageSize), ec);
    file_ = open_binary_file(path_, "rb+");
    if (ec) {
        return make_error(ErrorCode::IoError, "Failed to truncate collection file", ec.message());
    }
    if (file_ == nullptr) {
        return make_error(ErrorCode::IoError, "Failed to reopen collection file after truncate",
                          path_.string());
    }

    std::array<std::uint8_t, kPageSize> page0{};
    const Status rd = read_raw_page(0, page0);
    if (!rd.ok()) {
        return rd.error();
    }
    auto decoded = FileHeader::decode(page0);
    if (!decoded.ok()) {
        return decoded.error();
    }
    header_ = decoded.value();
    return Status::success();
}

Status FileManager::sync() {
    if (!is_open()) {
        return make_error(ErrorCode::IoError, "Collection file is closed");
    }
    if (!commit_file(file_)) {
        return make_error(ErrorCode::IoError, "Failed to sync file to disk", path_.string());
    }
    ++metrics_.syncs;
    return Status::success();
}

Status FileManager::read_raw_page(PageId page_id, std::span<std::uint8_t, kPageSize> dst) {
    if (page_id > static_cast<std::uint64_t>((std::numeric_limits<std::int64_t>::max)()) /
                      kPageSize) {
        return make_error(ErrorCode::InvalidPageId, "Page offset overflows 64-bit signed offset");
    }
    const std::int64_t offset = static_cast<std::int64_t>(page_id * kPageSize);
    if (seek_64(file_, offset, SEEK_SET) != 0) {
        return make_error(ErrorCode::IoError, "Seek failed before page read",
                          std::to_string(page_id));
    }
    std::clearerr(file_);
    const std::size_t nread = std::fread(dst.data(), 1, kPageSize, file_);
    if (nread != kPageSize || std::ferror(file_) != 0) {
        return make_error(ErrorCode::IoError, "Short read or I/O error on page",
                          "page_id=" + std::to_string(page_id) +
                              ", bytes=" + std::to_string(nread));
    }
    ++metrics_.page_reads;
    return Status::success();
}

Status FileManager::write_raw_page(PageId page_id, std::span<const std::uint8_t, kPageSize> src) {
    if (page_id > static_cast<std::uint64_t>((std::numeric_limits<std::int64_t>::max)()) /
                      kPageSize) {
        return make_error(ErrorCode::InvalidPageId, "Page offset overflows 64-bit signed offset");
    }
    const std::int64_t offset = static_cast<std::int64_t>(page_id * kPageSize);
    if (seek_64(file_, offset, SEEK_SET) != 0) {
        return make_error(ErrorCode::IoError, "Seek failed before page write",
                          std::to_string(page_id));
    }
    std::clearerr(file_);
    const std::size_t nwritten = std::fwrite(src.data(), 1, kPageSize, file_);
    if (nwritten != kPageSize || std::ferror(file_) != 0) {
        return make_error(ErrorCode::IoError, "Short write or I/O error on page",
                          "page_id=" + std::to_string(page_id) +
                              ", bytes=" + std::to_string(nwritten));
    }
    if (std::fflush(file_) != 0) {
        return make_error(ErrorCode::IoError, "Stream flush failed after page write",
                          std::to_string(page_id));
    }
    ++metrics_.page_writes;
    return Status::success();
}

}  // namespace nexus
