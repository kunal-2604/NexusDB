#pragma once

#include "nexus/document_id.hpp"
#include "nexus/error.hpp"
#include "nexus/index.hpp"
#include "nexus/storage_types.hpp"

#include <cstddef>
#include <optional>
#include <unordered_map>
#include <vector>

namespace nexus {

/// Unique primary index mapping logical `_id` (`DocumentId`) to physical `RecordId`.
class PrimaryIndex final : public IIndex {
public:
    PrimaryIndex();

    [[nodiscard]] const IndexMetadata& metadata() const noexcept override {
        return metadata_;
    }

    [[nodiscard]] Status insert(const IndexKey& key, const RecordId& rid) override;
    [[nodiscard]] Status remove(const IndexKey& key, const RecordId& rid) override;
    [[nodiscard]] std::vector<RecordId> find_eq(const IndexKey& key) const override;
    [[nodiscard]] Result<std::vector<RecordId>> range_scan(
        const std::optional<IndexKey>& min_key, bool min_inclusive,
        const std::optional<IndexKey>& max_key, bool max_inclusive) const override;
    [[nodiscard]] std::vector<std::pair<IndexKey, RecordId>> all_entries() const override;
    void clear() override;
    [[nodiscard]] IndexStats stats() const override;

    // Fast direct DocumentId helpers for primary collection lookup.
    [[nodiscard]] Status insert_doc_id(const DocumentId& id, const RecordId& rid);
    [[nodiscard]] Status update_doc_id(const DocumentId& id, const RecordId& new_rid);
    [[nodiscard]] Status remove_doc_id(const DocumentId& id);
    [[nodiscard]] std::optional<RecordId> find_rid(const DocumentId& id) const;
    [[nodiscard]] bool contains(const DocumentId& id) const;
    [[nodiscard]] std::vector<DocumentId> list_doc_ids() const;
    [[nodiscard]] std::size_t size() const noexcept {
        return map_.size();
    }

private:
    IndexMetadata metadata_;
    std::unordered_map<DocumentId, RecordId> map_;
};

}  // namespace nexus
