#pragma once

#include "nexus/document.hpp"
#include "nexus/query.hpp"

#include <nlohmann/json.hpp>
#include <string_view>
#include <vector>

namespace nexus {

/// Deterministic predicate evaluator, projection, and sort helpers for Phase 06 queries.
class QueryEvaluator {
public:
    /// Resolves a dot-separated field path; returns nullptr when any segment is missing.
    [[nodiscard]] static const nlohmann::json* resolve_field(const nlohmann::json& root,
                                                             std::string_view field_path);

    /// Evaluates a typed `FilterExpr` against a document JSON object without silent coercion.
    [[nodiscard]] static bool matches(const nlohmann::json& doc_json, const FilterExpr& filter);

    /// Compares two JSON values for equality (int64 == double when numerically equal; no
    /// string/number coercion).
    [[nodiscard]] static bool values_equal(const nlohmann::json& lhs, const nlohmann::json& rhs);

    /// Compares two values for ordering (`<=>`); returns std::nullopt when types are incompatible
    /// for range comparison (`$gt`/`$gte`/`$lt`/`$lte`).
    [[nodiscard]] static std::optional<int> compare_same_type(const nlohmann::json& lhs,
                                                              const nlohmann::json& rhs);

    /// Applies `ProjectionSpec` to a document JSON object.
    [[nodiscard]] static nlohmann::json apply_projection(const nlohmann::json& doc_json,
                                                         const ProjectionSpec& projection);

    /// Sorts matching documents deterministically according to `sort_fields`, breaking ties by
    /// `_id` ascending.
    static void sort_documents(std::vector<Document>& docs,
                               const std::vector<SortField>& sort_fields);
};

}  // namespace nexus
