#pragma once

#include "nexus/collection.hpp"
#include "nexus/error.hpp"
#include "nexus/query.hpp"

#include <optional>
#include <string>

namespace nexus {

struct QueryPlan {
    ScanStrategy strategy{ScanStrategy::CollectionScan};
    std::optional<std::string> index_name;
    std::optional<std::string> index_field;
    std::optional<nlohmann::json> eq_value;
    std::optional<nlohmann::json> min_value;
    bool min_inclusive{true};
    std::optional<nlohmann::json> max_value;
    bool max_inclusive{true};
};

/// Deterministic rule-based query planner for NEXUS DB collections.
class QueryPlanner {
public:
    [[nodiscard]] static QueryPlan plan(const Collection& collection, const QueryRequest& request);
};

/// Executes a validated `QueryRequest` using `QueryPlanner`, full predicate verification,
/// projection, deterministic sorting, skip/limit, and live storage telemetry.
class QueryEngine {
public:
    [[nodiscard]] static Result<QueryResult> execute(const Collection& collection,
                                                     const QueryRequest& request);

    /// Executes `request` with a forced `CollectionScan` plan (useful for differential testing).
    [[nodiscard]] static Result<QueryResult> execute_collection_scan(const Collection& collection,
                                                                     const QueryRequest& request);
};

}  // namespace nexus
