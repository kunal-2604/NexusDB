#pragma once

#include "nexus/bplus_tree_index.hpp"
#include "nexus/error.hpp"
#include "nexus/hash_index.hpp"
#include "nexus/index.hpp"
#include "nexus/primary_index.hpp"
#include "nexus/storage_types.hpp"

#include <nlohmann/json.hpp>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace nexus {

/// Owns and coordinates the primary `_id` index and secondary indexes for one collection.
class IndexManager {
public:
    IndexManager() = default;

    [[nodiscard]] static Status validate_index_name(std::string_view name);
    [[nodiscard]] static Status validate_field_path(std::string_view field_path);

    [[nodiscard]] PrimaryIndex& primary() noexcept {
        return primary_;
    }

    [[nodiscard]] const PrimaryIndex& primary() const noexcept {
        return primary_;
    }

    [[nodiscard]] Status register_secondary_index(IndexMetadata metadata);
    [[nodiscard]] Status drop_secondary_index(std::string_view name);
    [[nodiscard]] bool has_index(std::string_view name) const;
    [[nodiscard]] Result<const IIndex*> get_index(std::string_view name) const;
    [[nodiscard]] Result<IIndex*> get_index_mut(std::string_view name);

    [[nodiscard]] std::vector<IndexMetadata> list_indexes() const;
    [[nodiscard]] std::vector<IndexMetadata> secondary_metadata() const;

    /// Validates that inserting `doc` does not violate key-type or unique-index rules.
    [[nodiscard]] Status validate_insert(const nlohmann::json& doc) const;

    /// Inserts secondary index entries for `(doc, rid)` with rollback on any error.
    [[nodiscard]] Status on_insert(const nlohmann::json& doc, const RecordId& rid);

    /// Updates all secondary indexes when a document transitions from `(old_doc, old_rid)`
    /// to `(new_doc, new_rid)`.
    [[nodiscard]] Status on_update(const nlohmann::json& old_doc, const RecordId& old_rid,
                                    const nlohmann::json& new_doc, const RecordId& new_rid);

    /// Removes secondary index entries for `(doc, rid)`.
    void on_delete(const nlohmann::json& doc, const RecordId& rid);

    void clear_all_entries();

private:
    PrimaryIndex primary_;
    std::map<std::string, std::unique_ptr<IIndex>, std::less<>> secondary_;
};

}  // namespace nexus
