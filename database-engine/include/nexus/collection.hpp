#pragma once

#include "nexus/document.hpp"
#include "nexus/document_id.hpp"
#include "nexus/error.hpp"
#include "nexus/index_manager.hpp"
#include "nexus/schema.hpp"
#include "nexus/storage_types.hpp"
#include "nexus/transaction_manager.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace nexus {

struct CollectionMetadata {
    std::uint64_t id{0};
    std::string name;
};

struct ConsistencyReport {
    std::size_t pages_scanned{0};
    std::size_t live_records_on_disk{0};
    std::size_t id_map_entries{0};
    std::vector<std::string> issues;

    [[nodiscard]] bool is_consistent() const noexcept {
        return issues.empty();
    }
};

struct IndexConsistencyReport {
    std::size_t indexes_checked{0};
    std::size_t records_scanned{0};
    std::vector<std::string> issues;

    [[nodiscard]] bool is_consistent() const noexcept {
        return issues.empty();
    }
};

struct CollectionStorageStats {
    std::uint64_t page_reads{0};
    std::uint64_t page_writes{0};
    std::uint64_t cache_hits{0};
    std::uint64_t cache_misses{0};
};

struct PersistedSchemaConfig {
    EnforcedSchema enforced;
    SamplePolicy sample_policy{SamplePolicy::None};
    std::uint64_t schema_version{0};
};

struct DiskCollectionState;

/// Logical collection supporting Phase 01 in-memory mode, Phase 04 disk mode, and Phase 05 indexes.
class Collection {
public:
    static constexpr std::size_t kDefaultBufferPoolFrames = 64;

    Collection(std::uint64_t id, std::string name);
    ~Collection();

    Collection(const Collection&) = delete;
    Collection& operator=(const Collection&) = delete;
    Collection(Collection&&) noexcept;
    Collection& operator=(Collection&&) noexcept;

    [[nodiscard]] static Result<std::unique_ptr<Collection>> create_persistent(
        std::uint64_t id, std::string name, const std::filesystem::path& file_path,
        std::size_t buffer_pool_frames = kDefaultBufferPoolFrames);

    [[nodiscard]] static Result<std::unique_ptr<Collection>> open_persistent(
        std::uint64_t id, std::string name, const std::filesystem::path& file_path,
        std::size_t buffer_pool_frames = kDefaultBufferPoolFrames,
        std::vector<IndexMetadata> initial_indexes = {},
        std::optional<PersistedSchemaConfig> initial_schema = std::nullopt);

    [[nodiscard]] bool is_persistent() const noexcept {
        return disk_ != nullptr;
    }

    [[nodiscard]] const CollectionMetadata& metadata() const noexcept {
        return metadata_;
    }

    [[nodiscard]] std::uint64_t id() const noexcept {
        return metadata_.id;
    }

    [[nodiscard]] const std::string& name() const noexcept {
        return metadata_.name;
    }

    [[nodiscard]] std::size_t size() const noexcept;
    [[nodiscard]] bool empty() const noexcept;
    [[nodiscard]] bool contains(const DocumentId& id) const;
    [[nodiscard]] std::vector<DocumentId> list_ids() const;
    [[nodiscard]] std::optional<RecordId> rid_for(const DocumentId& id) const;

    [[nodiscard]] Result<DocumentId> insert(nlohmann::json body);
    [[nodiscard]] Result<DocumentId> insert(Document document);
    [[nodiscard]] Result<Document> find_by_id(const DocumentId& id) const;
    [[nodiscard]] Status update_by_id(const DocumentId& id, const DocumentUpdate& update);
    [[nodiscard]] Status update_by_id(const DocumentId& id, const nlohmann::json& patch);
    [[nodiscard]] Status delete_by_id(const DocumentId& id);
    [[nodiscard]] Result<std::vector<Document>> scan_all() const;

    // Phase 05: Indexing operations
    [[nodiscard]] Status create_index(std::string name, std::string field_path, IndexType type,
                                      bool unique = false);
    [[nodiscard]] Status drop_index(std::string_view name);
    [[nodiscard]] std::vector<IndexMetadata> list_indexes() const;
    [[nodiscard]] std::vector<IndexMetadata> secondary_indexes() const;
    [[nodiscard]] Result<IndexStats> index_stats(std::string_view index_name) const;
    [[nodiscard]] Result<std::vector<RecordId>> index_lookup_eq_rids(
        std::string_view index_name, const nlohmann::json& value) const;
    [[nodiscard]] Result<std::vector<RecordId>> index_range_rids(
        std::string_view index_name, const std::optional<nlohmann::json>& min_val,
        bool min_inclusive, const std::optional<nlohmann::json>& max_val,
        bool max_inclusive) const;
    [[nodiscard]] Result<std::vector<Document>> find_by_index_eq(
        std::string_view index_name, const nlohmann::json& value) const;
    [[nodiscard]] Result<std::vector<Document>> find_by_index_range(
        std::string_view index_name, const std::optional<nlohmann::json>& min_val,
        bool min_inclusive, const std::optional<nlohmann::json>& max_val,
        bool max_inclusive) const;
    [[nodiscard]] Result<Document> fetch_by_rid(const RecordId& rid) const;
    [[nodiscard]] std::optional<CollectionStorageStats> storage_stats() const noexcept;

    [[nodiscard]] Status flush();
    [[nodiscard]] Status close();
    [[nodiscard]] Result<ConsistencyReport> check_consistency() const;
    [[nodiscard]] Result<IndexConsistencyReport> check_index_consistency() const;

    /// Internal hook used by CatalogManager to persist index metadata changes.
    void set_metadata_change_hook(std::function<Status()> hook);

    /// Attaches shared WAL/Transaction runtime to a persistent collection.
    void attach_wal(std::shared_ptr<WalRuntime> runtime) noexcept;

    /// Rolls back logged page images for this collection during transaction abort and rebuilds indexes.
    [[nodiscard]] Status rollback_pages_and_reload(const std::vector<TxnUndoPage>& undo_pages);

    /// Rebuilds primary and secondary indexes by scanning live slotted pages on disk.
    [[nodiscard]] Status rebuild_indexes_from_disk();

    // Phase 08: Schema Intelligence
    [[nodiscard]] const ObservedSchema& observed_schema() const noexcept {
        return schema_registry_.observed();
    }
    [[nodiscard]] const EnforcedSchema& enforced_schema() const noexcept {
        return schema_registry_.enforced();
    }
    [[nodiscard]] ValidationMode validation_mode() const noexcept {
        return schema_registry_.validation_mode();
    }
    [[nodiscard]] SamplePolicy schema_sample_policy() const noexcept {
        return schema_registry_.sample_policy();
    }
    [[nodiscard]] const std::vector<DriftEvent>& drift_events() const noexcept {
        return schema_registry_.drift_events();
    }
    [[nodiscard]] const std::optional<ValidationReport>& last_validation_report() const noexcept {
        return last_validation_report_;
    }
    [[nodiscard]] Status set_enforced_schema(EnforcedSchema schema);
    [[nodiscard]] Status set_validation_mode(ValidationMode mode);
    [[nodiscard]] Status set_schema_sample_policy(SamplePolicy policy);
    [[nodiscard]] Status recompute_observed_schema(std::size_t sample_limit = 0);
    [[nodiscard]] ValidationReport validate_document(const nlohmann::json& doc) const {
        return schema_registry_.validate_document(doc);
    }
    [[nodiscard]] SchemaPreviewResult preview_schema_candidates(
        const std::vector<nlohmann::json>& candidates) const {
        return schema_registry_.preview_candidates(candidates);
    }

private:
    friend class DocumentManager;

    [[nodiscard]] IndexManager& active_indexes() noexcept;
    [[nodiscard]] const IndexManager& active_indexes() const noexcept;
    [[nodiscard]] Result<Document> fetch_by_rid_internal(const RecordId& rid) const;

    CollectionMetadata metadata_;
    std::unordered_map<DocumentId, Document> documents_;
    std::unique_ptr<IndexManager> mem_indexes_;
    std::unordered_map<std::uint64_t, DocumentId> mem_seq_to_id_;
    std::unordered_map<DocumentId, RecordId> mem_id_to_rid_;
    std::uint64_t next_mem_seq_{1};
    std::unique_ptr<DiskCollectionState> disk_;
    std::function<Status()> on_metadata_changed_;
    SchemaRegistry schema_registry_;
    std::optional<ValidationReport> last_validation_report_;
};

}  // namespace nexus
