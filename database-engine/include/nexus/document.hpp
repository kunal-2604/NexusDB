#pragma once

#include "nexus/document_id.hpp"
#include "nexus/error.hpp"

#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace nexus {

/// Explicit shallow update specification for Phase 01 logical documents.
///
/// - `set_fields`: JSON object whose top-level keys replace or add fields.
///   Setting a key to JSON `null` preserves an explicit null field.
/// - `unset_fields`: top-level field names to remove completely.
/// - Modifying or removing `_id` is always rejected with `ErrorCode::ImmutableField`.
struct DocumentUpdate {
    nlohmann::json set_fields = nlohmann::json::object();
    std::vector<std::string> unset_fields{};
};

/// In-memory logical JSON document owning a validated JSON object and `_id`.
class Document {
public:
    [[nodiscard]] static Result<Document> create(nlohmann::json body);
    [[nodiscard]] static Result<Document> create_with_id(DocumentId id, nlohmann::json body);

    [[nodiscard]] const DocumentId& id() const noexcept {
        return id_;
    }

    [[nodiscard]] const nlohmann::json& json() const noexcept {
        return payload_;
    }

    [[nodiscard]] bool has_field(std::string_view key) const;
    [[nodiscard]] bool is_null(std::string_view key) const;
    [[nodiscard]] std::optional<nlohmann::json> get_field(std::string_view key) const;
    [[nodiscard]] std::string dump(int indent = -1) const;

    [[nodiscard]] Status apply_update(const DocumentUpdate& update);

    [[nodiscard]] friend bool operator==(const Document& lhs, const Document& rhs) {
        return lhs.id_ == rhs.id_ && lhs.payload_ == rhs.payload_;
    }

private:
    Document(DocumentId id, nlohmann::json payload)
        : id_(std::move(id)), payload_(std::move(payload)) {}

    DocumentId id_;
    nlohmann::json payload_;
};

}  // namespace nexus
