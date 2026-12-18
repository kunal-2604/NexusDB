#include "nexus/backup.hpp"

#include "nexus/sha256.hpp"
#include "nexus/version.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <iterator>
#if defined(_WIN32)
#include <share.h>
#endif

namespace nexus {

namespace {

std::string utc_now_iso() {
    const std::time_t raw = std::time(nullptr);
    std::tm utc_tm{};
#if defined(_WIN32)
    gmtime_s(&utc_tm, &raw);
#else
    gmtime_r(&raw, &utc_tm);
#endif
    char buf[32]{};
    if (std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &utc_tm) == 0) {
        return "1970-01-01T00:00:00Z";
    }
    return std::string(buf);
}

bool is_safe_backup_relpath(const std::string& rel) {
    if (rel.empty() || rel.find('\\') != std::string::npos || rel.find(':') != std::string::npos) {
        return false;
    }
    const std::filesystem::path p(rel);
    if (p.is_absolute()) {
        return false;
    }
    for (const auto& part : p) {
        if (part == "..") {
            return false;
        }
    }
    return rel == "catalog.nxcat" || rel == "wal/nexus.wal" ||
           (rel.starts_with("collections/") && rel.ends_with(".nxdb") &&
            rel.find('/', std::string("collections/").size()) == std::string::npos);
}

Result<std::string> read_file_bytes(const std::filesystem::path& path) {
#if defined(_WIN32)
    std::FILE* fp = _wfsopen(path.c_str(), L"rb", _SH_DENYNO);
    if (fp == nullptr) {
        return make_error(ErrorCode::IoError, "Failed to open file for backup checksum",
                          path.filename().string());
    }
    std::string data;
    char buf[8192];
    while (true) {
        const std::size_t n = std::fread(buf, 1, sizeof(buf), fp);
        if (n > 0) {
            data.append(buf, n);
        }
        if (n < sizeof(buf)) {
            const bool bad = std::ferror(fp) != 0;
            (void)std::fclose(fp);
            if (bad) {
                return make_error(ErrorCode::IoError, "Failed reading file bytes",
                                  path.filename().string());
            }
            return data;
        }
    }
#else
    std::ifstream in(path, std::ios::binary);
    if (!in.is_open()) {
        return make_error(ErrorCode::IoError, "Failed to open file for backup checksum",
                          path.filename().string());
    }
    std::string data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (in.bad()) {
        return make_error(ErrorCode::IoError, "Failed reading file bytes",
                          path.filename().string());
    }
    return data;
#endif
}

Status write_file_bytes(const std::filesystem::path& path, const std::string& data) {
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    if (ec) {
        return make_error(ErrorCode::IoError, "Failed to create directory for file write",
                          ec.message());
    }
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out.is_open()) {
        return make_error(ErrorCode::IoError, "Failed to open file for writing",
                          path.filename().string());
    }
    if (!data.empty()) {
        out.write(data.data(), static_cast<std::streamsize>(data.size()));
    }
    out.flush();
    if (!out.good()) {
        return make_error(ErrorCode::IoError, "Failed writing file contents",
                          path.filename().string());
    }
    return Status::success();
}

}  // namespace

nlohmann::json BackupFileEntry::to_json() const {
    return {
        {"relpath", relpath},
        {"bytes", bytes},
        {"sha256", sha256},
    };
}

nlohmann::json BackupManifest::to_json() const {
    nlohmann::json file_arr = nlohmann::json::array();
    for (const auto& f : files) {
        file_arr.push_back(f.to_json());
    }
    return {
        {"manifest_version", manifest_version},
        {"database_name", database_name},
        {"nexus_version", nexus_version},
        {"storage_format_version", storage_format_version},
        {"catalog_format_version", catalog_format_version},
        {"wal_flushed_lsn", wal_flushed_lsn},
        {"created_at_utc", created_at_utc},
        {"files", std::move(file_arr)},
    };
}

Result<BackupManifest> BackupManifest::from_json(const nlohmann::json& j) {
    if (!j.is_object()) {
        return make_error(ErrorCode::CorruptRecord, "Backup manifest must be a JSON object");
    }
    if (!j.contains("manifest_version") || !j["manifest_version"].is_number_unsigned()) {
        return make_error(ErrorCode::CorruptRecord, "Backup manifest missing 'manifest_version'");
    }
    const std::uint32_t mv = j["manifest_version"].get<std::uint32_t>();
    if (mv != 1) {
        return make_error(ErrorCode::UnsupportedFormatVersion,
                          "Unsupported backup manifest version", std::to_string(mv));
    }
    if (!j.contains("storage_format_version") ||
        !j["storage_format_version"].is_number_unsigned() ||
        !j.contains("catalog_format_version") ||
        !j["catalog_format_version"].is_number_unsigned()) {
        return make_error(ErrorCode::CorruptRecord, "Backup manifest missing format version fields");
    }
    const std::uint16_t sfv = j["storage_format_version"].get<std::uint16_t>();
    const std::uint16_t cfv = j["catalog_format_version"].get<std::uint16_t>();
    if (sfv != kStorageFormatVersion || cfv != CatalogManager::kCatalogFormatVersion) {
        return make_error(ErrorCode::UnsupportedFormatVersion,
                          "Unsupported database storage/catalog format version in backup");
    }
    if (!j.contains("database_name") || !j["database_name"].is_string() ||
        !j.contains("files") || !j["files"].is_array()) {
        return make_error(ErrorCode::CorruptRecord,
                          "Backup manifest missing database_name or files list");
    }

    BackupManifest m;
    m.manifest_version = mv;
    m.database_name = j["database_name"].get<std::string>();
    m.nexus_version = j.value("nexus_version", std::string("unknown"));
    m.storage_format_version = sfv;
    m.catalog_format_version = cfv;
    m.wal_flushed_lsn = j.value("wal_flushed_lsn", Lsn{0});
    m.created_at_utc = j.value("created_at_utc", std::string(""));
    for (const auto& item : j["files"]) {
        if (!item.is_object() || !item.contains("relpath") || !item["relpath"].is_string() ||
            !item.contains("bytes") || !item["bytes"].is_number_unsigned() ||
            !item.contains("sha256") || !item["sha256"].is_string()) {
            return make_error(ErrorCode::CorruptRecord, "Malformed file entry in backup manifest");
        }
        BackupFileEntry entry;
        entry.relpath = item["relpath"].get<std::string>();
        entry.bytes = item["bytes"].get<std::uint64_t>();
        entry.sha256 = item["sha256"].get<std::string>();
        if (!is_safe_backup_relpath(entry.relpath)) {
            return make_error(ErrorCode::InvalidArgument,
                              "Unsafe relative path in backup manifest", entry.relpath);
        }
        m.files.push_back(std::move(entry));
    }
    return m;
}

Result<BackupManifest> create_database_backup(Database& db,
                                              const std::filesystem::path& backup_dir) {
    if (!db.is_persistent() || !db.is_open()) {
        return make_error(ErrorCode::DatabaseClosed,
                          "Only an open persistent database can be backed up");
    }
    if (db.has_active_transaction()) {
        return make_error(ErrorCode::TransactionError,
                          "Cannot create consistent backup while transaction is active");
    }

    const Status ck = db.checkpoint();
    if (!ck.ok()) {
        return ck.error();
    }
    const Status fl = db.flush();
    if (!fl.ok()) {
        return fl.error();
    }

    std::error_code ec;
    if (std::filesystem::exists(backup_dir, ec) && !std::filesystem::is_empty(backup_dir, ec)) {
        return make_error(ErrorCode::FileAlreadyExists,
                          "Backup destination directory already exists and is not empty");
    }
    std::filesystem::create_directories(backup_dir, ec);
    if (ec) {
        return make_error(ErrorCode::IoError, "Failed to create backup directory", ec.message());
    }

    const std::filesystem::path src_dir = db.directory();
    std::vector<std::string> relpaths;
    if (std::filesystem::exists(src_dir / "catalog.nxcat", ec)) {
        relpaths.emplace_back("catalog.nxcat");
    }
    const std::filesystem::path cols_dir = src_dir / "collections";
    if (std::filesystem::exists(cols_dir, ec)) {
        for (const auto& entry : std::filesystem::directory_iterator(cols_dir, ec)) {
            if (!entry.is_regular_file()) {
                continue;
            }
            if (entry.path().extension() == ".nxdb") {
                relpaths.emplace_back("collections/" + entry.path().filename().string());
            }
        }
    }
    if (std::filesystem::exists(src_dir / "wal" / "nexus.wal", ec)) {
        relpaths.emplace_back("wal/nexus.wal");
    }
    std::sort(relpaths.begin(), relpaths.end());

    BackupManifest manifest;
    manifest.manifest_version = 1;
    manifest.database_name = db.name();
    manifest.nexus_version = std::string(get_version_info().version);
    manifest.storage_format_version = kStorageFormatVersion;
    manifest.catalog_format_version = CatalogManager::kCatalogFormatVersion;
    manifest.wal_flushed_lsn = db.wal_flushed_lsn();
    manifest.created_at_utc = utc_now_iso();

    for (const auto& rel : relpaths) {
        auto bytes_res = read_file_bytes(src_dir / std::filesystem::path(rel));
        if (!bytes_res.ok()) {
            return bytes_res.error();
        }
        const Status wr =
            write_file_bytes(backup_dir / std::filesystem::path(rel), bytes_res.value());
        if (!wr.ok()) {
            return wr.error();
        }
        BackupFileEntry entry;
        entry.relpath = rel;
        entry.bytes = static_cast<std::uint64_t>(bytes_res.value().size());
        entry.sha256 = sha256_hex(bytes_res.value());
        manifest.files.push_back(std::move(entry));
    }

    const Status wr_m = write_file_bytes(backup_dir / "manifest.json", manifest.to_json().dump(2));
    if (!wr_m.ok()) {
        return wr_m.error();
    }
    return manifest;
}

Result<BackupManifest> restore_database_backup(const std::filesystem::path& backup_dir,
                                               const std::filesystem::path& target_dir,
                                               bool overwrite) {
    std::error_code ec;
    const std::filesystem::path manifest_path = backup_dir / "manifest.json";
    if (!std::filesystem::exists(manifest_path, ec)) {
        return make_error(ErrorCode::FileNotFound, "Backup manifest.json not found");
    }
    auto m_bytes = read_file_bytes(manifest_path);
    if (!m_bytes.ok()) {
        return m_bytes.error();
    }
    nlohmann::json parsed =
        nlohmann::json::parse(m_bytes.value().begin(), m_bytes.value().end(), nullptr, false);
    if (parsed.is_discarded()) {
        return make_error(ErrorCode::CorruptRecord, "Backup manifest.json is malformed JSON");
    }
    auto manifest_res = BackupManifest::from_json(parsed);
    if (!manifest_res.ok()) {
        return manifest_res.error();
    }
    const BackupManifest& manifest = manifest_res.value();

    bool has_catalog = false;
    std::vector<std::pair<std::string, std::string>> staged_files;
    staged_files.reserve(manifest.files.size());
    for (const auto& entry : manifest.files) {
        if (entry.relpath == "catalog.nxcat") {
            has_catalog = true;
        }
        const std::filesystem::path src = backup_dir / std::filesystem::path(entry.relpath);
        if (!std::filesystem::exists(src, ec)) {
            return make_error(ErrorCode::FileNotFound, "Missing backup payload file",
                              entry.relpath);
        }
        auto bytes_res = read_file_bytes(src);
        if (!bytes_res.ok()) {
            return bytes_res.error();
        }
        if (static_cast<std::uint64_t>(bytes_res.value().size()) != entry.bytes) {
            return make_error(ErrorCode::ChecksumMismatch,
                              "Backup file size mismatch against manifest", entry.relpath);
        }
        if (sha256_hex(bytes_res.value()) != entry.sha256) {
            return make_error(ErrorCode::ChecksumMismatch,
                              "Backup file SHA-256 mismatch against manifest", entry.relpath);
        }
        staged_files.emplace_back(entry.relpath, std::move(bytes_res.value()));
    }
    if (!has_catalog) {
        return make_error(ErrorCode::CorruptRecord, "Backup manifest does not contain catalog.nxcat");
    }

    if (std::filesystem::exists(target_dir / "catalog.nxcat", ec)) {
        if (!overwrite) {
            return make_error(ErrorCode::FileAlreadyExists,
                              "Target directory already contains a NexusDB catalog");
        }
        std::filesystem::remove_all(target_dir, ec);
        if (ec) {
            return make_error(ErrorCode::IoError, "Failed to clear existing target directory",
                              ec.message());
        }
    }

    std::filesystem::create_directories(target_dir, ec);
    if (ec) {
        return make_error(ErrorCode::IoError, "Failed to create restore directory", ec.message());
    }

    for (const auto& [rel, content] : staged_files) {
        const Status wr = write_file_bytes(target_dir / std::filesystem::path(rel), content);
        if (!wr.ok()) {
            return wr.error();
        }
    }

    // Verify restored database opens cleanly and passes page/index integrity checks.
    auto opened = Database::open(target_dir);
    if (!opened.ok()) {
        return opened.error();
    }
    for (const auto& col_name : opened.value().list_collections()) {
        auto col_res = opened.value().collection(col_name);
        if (!col_res.ok()) {
            return col_res.error();
        }
        auto rep = col_res.value()->check_consistency();
        if (!rep.ok()) {
            return rep.error();
        }
        if (!rep.value().is_consistent()) {
            return make_error(ErrorCode::CorruptPage,
                              "Restored collection failed consistency verification", col_name);
        }
    }
    const Status cl = opened.value().close();
    if (!cl.ok()) {
        return cl.error();
    }
    return manifest;
}

}  // namespace nexus
