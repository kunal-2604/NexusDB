#pragma once

#include "nexus/database.hpp"
#include "nexus/error.hpp"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace nexus {

struct BackupFileEntry {
    std::string relpath;
    std::uint64_t bytes{0};
    std::string sha256;

    [[nodiscard]] nlohmann::json to_json() const;
};

struct BackupManifest {
    std::uint32_t manifest_version{1};
    std::string database_name;
    std::string nexus_version;
    std::uint16_t storage_format_version{kStorageFormatVersion};
    std::uint16_t catalog_format_version{CatalogManager::kCatalogFormatVersion};
    Lsn wal_flushed_lsn{0};
    std::string created_at_utc;
    std::vector<BackupFileEntry> files;

    [[nodiscard]] nlohmann::json to_json() const;
    [[nodiscard]] static Result<BackupManifest> from_json(const nlohmann::json& j);
};

/// Checkpoints & flushes `db`, copies persistent state into `backup_dir`, and writes SHA-256 manifest.
[[nodiscard]] Result<BackupManifest> create_database_backup(
    Database& db, const std::filesystem::path& backup_dir);

/// Verifies `backup_dir/manifest.json` checksums & format versions, restores into `target_dir`,
/// and verifies the restored database opens cleanly and passes collection consistency checks.
[[nodiscard]] Result<BackupManifest> restore_database_backup(
    const std::filesystem::path& backup_dir, const std::filesystem::path& target_dir,
    bool overwrite = false);

}  // namespace nexus
