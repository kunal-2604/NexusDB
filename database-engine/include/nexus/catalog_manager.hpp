#pragma once

#include "nexus/collection.hpp"
#include "nexus/error.hpp"
#include "nexus/recovery_manager.hpp"
#include "nexus/transaction_manager.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace nexus {

/// Validates database and collection identifier names.
///
/// Rules: 1..64 ASCII characters, starting with [A-Za-z0-9], remaining chars in [A-Za-z0-9_-].
[[nodiscard]] Status validate_identifier(std::string_view name, std::string_view kind,
                                         ErrorCode error_code);

/// Manages logical collection metadata, IDs, disk mapping, and lifecycle within a database.
class CatalogManager {
public:
    static constexpr std::size_t kMaxCollectionNameLength = 64;
    static constexpr std::array<std::uint8_t, 8> kCatalogMagic = {
        'N', 'X', 'C', 'A', 'T', 'v', '1', '\0',
    };
    static constexpr std::uint16_t kCatalogFormatVersion = 1;
    static constexpr std::size_t kCatalogHeaderSize = 20;

    CatalogManager() = default;
    CatalogManager(const CatalogManager&) = delete;
    CatalogManager& operator=(const CatalogManager&) = delete;
    CatalogManager(CatalogManager&& other) noexcept;
    CatalogManager& operator=(CatalogManager&& other) noexcept;
    ~CatalogManager() = default;

    [[nodiscard]] static Status validate_collection_name(std::string_view name);
    [[nodiscard]] static bool is_safe_collection_relpath(const std::filesystem::path& relpath);

    [[nodiscard]] static Result<CatalogManager> create_persistent(
        const std::filesystem::path& directory, std::string database_name,
        std::size_t buffer_pool_frames, bool overwrite = false);

    [[nodiscard]] static Result<std::pair<CatalogManager, std::string>> open_persistent(
        const std::filesystem::path& directory, std::size_t buffer_pool_frames,
        CrashPoint crash_point = CrashPoint::None);

    [[nodiscard]] bool is_persistent() const noexcept {
        return persistent_;
    }

    [[nodiscard]] bool is_open() const noexcept {
        return open_;
    }

    [[nodiscard]] const std::filesystem::path& directory() const noexcept {
        return directory_;
    }

    [[nodiscard]] Result<Collection*> create_collection(std::string_view name);
    [[nodiscard]] Result<Collection*> get_collection(std::string_view name);
    [[nodiscard]] Result<const Collection*> get_collection(std::string_view name) const;
    [[nodiscard]] Result<CollectionMetadata> get_collection_metadata(std::string_view name) const;
    [[nodiscard]] Result<std::string> find_collection_name_by_id(std::uint64_t id) const;
    [[nodiscard]] Status drop_collection(std::string_view name);

    [[nodiscard]] bool has_collection(std::string_view name) const;
    [[nodiscard]] std::vector<std::string> list_collections() const;
    [[nodiscard]] std::size_t collection_count() const noexcept {
        return collections_by_name_.size();
    }

    [[nodiscard]] Status flush();
    [[nodiscard]] Status close();

    // Phase 07: Transactions, WAL, recovery, and checkpoints
    [[nodiscard]] Result<TxnId> begin_transaction();
    [[nodiscard]] Status commit_transaction(TxnId txn_id);
    [[nodiscard]] Status abort_transaction(TxnId txn_id);
    [[nodiscard]] Status checkpoint();

    [[nodiscard]] bool has_active_transaction() const noexcept;
    [[nodiscard]] std::optional<TxnId> active_transaction_id() const noexcept;
    void set_crash_point(CrashPoint cp) noexcept;
    [[nodiscard]] CrashPoint crash_point() const noexcept;
    [[nodiscard]] const RecoveryReport& last_recovery_report() const noexcept {
        return last_recovery_report_;
    }
    [[nodiscard]] Lsn wal_flushed_lsn() const noexcept;
    [[nodiscard]] Lsn wal_last_lsn() const noexcept;

private:
    [[nodiscard]] Status save_catalog_file() const;
    void rebind_hooks();

    bool persistent_{false};
    bool open_{true};
    std::filesystem::path directory_;
    std::string database_name_;
    std::size_t buffer_pool_frames_{Collection::kDefaultBufferPoolFrames};
    std::uint64_t next_collection_id_{1};
    // Declared before collections_by_name_ so WAL outlives Collection destructors.
    std::shared_ptr<WalRuntime> wal_runtime_;
    RecoveryReport last_recovery_report_{};
    std::map<std::string, std::unique_ptr<Collection>, std::less<>> collections_by_name_;
    std::unordered_map<std::uint64_t, std::string> names_by_id_;
    std::map<std::string, std::string, std::less<>> relpaths_by_name_;
};

}  // namespace nexus
