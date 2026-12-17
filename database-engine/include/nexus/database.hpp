#pragma once

#include "nexus/catalog_manager.hpp"
#include "nexus/error.hpp"
#include "nexus/query.hpp"
#include "nexus/recovery_manager.hpp"
#include "nexus/wal.hpp"

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace nexus {

struct DatabaseOptions {
    std::size_t buffer_pool_frames{Collection::kDefaultBufferPoolFrames};
    bool overwrite{false};
    CrashPoint crash_point{CrashPoint::None};
};

/// Top-level database coordinator supporting Phase 01 in-memory mode and Phase 04 disk mode.
class Database {
public:
    /// Creates an in-memory logical database (Phase 01 mode).
    [[nodiscard]] static Result<Database> create(std::string name);

    /// Creates a new disk-backed database at `directory` (Phase 04 mode).
    [[nodiscard]] static Result<Database> create_at(const std::filesystem::path& directory,
                                                    std::string name,
                                                    DatabaseOptions options = {});

    /// Opens an existing disk-backed database from `directory` and rebuilds collection maps.
    [[nodiscard]] static Result<Database> open(const std::filesystem::path& directory,
                                               DatabaseOptions options = {});

    /// Opens an existing disk-backed database if `catalog.nxcat` exists, or creates a new one.
    [[nodiscard]] static Result<Database> open_or_create(const std::filesystem::path& directory,
                                                         std::string name,
                                                         DatabaseOptions options = {});

    ~Database();
    Database(const Database&) = delete;
    Database& operator=(const Database&) = delete;
    Database(Database&&) noexcept = default;
    Database& operator=(Database&&) noexcept = default;

    [[nodiscard]] const std::string& name() const noexcept {
        return name_;
    }

    [[nodiscard]] bool is_persistent() const noexcept {
        return catalog_.is_persistent();
    }

    [[nodiscard]] bool is_open() const noexcept {
        return catalog_.is_open();
    }

    [[nodiscard]] const std::filesystem::path& directory() const noexcept {
        return catalog_.directory();
    }

    [[nodiscard]] CatalogManager& catalog() noexcept {
        return catalog_;
    }

    [[nodiscard]] const CatalogManager& catalog() const noexcept {
        return catalog_;
    }

    [[nodiscard]] Result<Collection*> create_collection(std::string_view name);
    [[nodiscard]] Result<Collection*> collection(std::string_view name);
    [[nodiscard]] Result<const Collection*> collection(std::string_view name) const;
    [[nodiscard]] std::vector<std::string> list_collections() const;
    [[nodiscard]] Status drop_collection(std::string_view name);
    [[nodiscard]] bool has_collection(std::string_view name) const;

    [[nodiscard]] Status flush();
    [[nodiscard]] Status close();

    // Phase 06: Query execution and explain
    [[nodiscard]] Result<QueryResult> execute_query(const QueryRequest& request) const;
    [[nodiscard]] Result<QueryResult> execute_query(std::string_view query_json,
                                                    const QueryLimits& limits = {}) const;
    [[nodiscard]] Result<ExplainPlan> explain_query(const QueryRequest& request) const;
    [[nodiscard]] Result<ExplainPlan> explain_query(std::string_view query_json,
                                                    const QueryLimits& limits = {}) const;

    // Phase 07: Transactions, WAL, recovery, and checkpoints
    [[nodiscard]] Result<TxnId> begin_transaction();
    [[nodiscard]] Status commit_transaction(TxnId txn_id);
    [[nodiscard]] Status abort_transaction(TxnId txn_id);
    [[nodiscard]] Status checkpoint();

    [[nodiscard]] bool has_active_transaction() const noexcept;
    [[nodiscard]] std::optional<TxnId> active_transaction_id() const noexcept;
    void set_crash_point(CrashPoint cp) noexcept;
    [[nodiscard]] CrashPoint crash_point() const noexcept;
    [[nodiscard]] const RecoveryReport& last_recovery_report() const noexcept;
    [[nodiscard]] Lsn wal_flushed_lsn() const noexcept;
    [[nodiscard]] Lsn wal_last_lsn() const noexcept;

private:
    Database(std::string name, CatalogManager catalog)
        : name_(std::move(name)), catalog_(std::move(catalog)) {}

    std::string name_;
    CatalogManager catalog_;
};

}  // namespace nexus
