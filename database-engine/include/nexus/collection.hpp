#pragma once

#include "nexus/document.hpp"
#include "nexus/document_id.hpp"
#include "nexus/error.hpp"
#include "nexus/storage_types.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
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

struct DiskCollectionState;

/// Logical collection supporting both Phase 01 in-memory mode and Phase 04 persistent disk mode.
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
        std::size_t buffer_pool_frames = kDefaultBufferPoolFrames);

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

    [[nodiscard]] Status flush();
    [[nodiscard]] Status close();
    [[nodiscard]] Result<ConsistencyReport> check_consistency() const;

    /// Diagnostic test hook: corrupts/removes an entry in the in-memory ID map to verify
    /// `check_consistency()` detects map-vs-disk drift.
    void debug_drop_id_map_entry(const DocumentId& id);

private:
    friend class DocumentManager;

    CollectionMetadata metadata_;
    std::unordered_map<DocumentId, Document> documents_;
    std::unique_ptr<DiskCollectionState> disk_;
};

}  // namespace nexus
