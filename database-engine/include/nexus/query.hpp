#pragma once

#include "nexus/document.hpp"
#include "nexus/index.hpp"

#include <nlohmann/json.hpp>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace nexus {

enum class QueryOperation {
    Find,
    Explain,
};

enum class ComparisonOp {
    Eq,
    Ne,
    Gt,
    Gte,
    Lt,
    Lte,
};

struct QueryLimits {
    std::size_t default_limit{1000};
    std::size_t max_limit{10000};
    std::size_t max_skip{100000};
    std::size_t max_filter_depth{16};
    std::size_t max_predicates{64};
    std::size_t max_in_values{256};
    std::size_t max_sort_fields{8};
};

struct ComparisonExpr {
    std::string field_path;
    ComparisonOp op{ComparisonOp::Eq};
    nlohmann::json value;
};

struct MembershipExpr {
    std::string field_path;
    bool negate{false};  // false => $in, true => $nin
    std::vector<nlohmann::json> values;
};

struct ExistsExpr {
    std::string field_path;
    bool expected{true};
};

struct FilterExpr;

struct LogicalAndExpr {
    std::vector<FilterExpr> children;
};

struct LogicalOrExpr {
    std::vector<FilterExpr> children;
};

struct LogicalNotExpr {
    std::vector<FilterExpr> child;  // Always 1 element; vector avoids incomplete-type cycle.
};

struct MatchAllExpr {};

struct FilterExpr {
    using Variant = std::variant<MatchAllExpr, ComparisonExpr, MembershipExpr, ExistsExpr,
                                 LogicalAndExpr, LogicalOrExpr, LogicalNotExpr>;
    Variant node{MatchAllExpr{}};
};

enum class ProjectionMode {
    None,
    Include,
    Exclude,
};

struct ProjectionSpec {
    ProjectionMode mode{ProjectionMode::None};
    bool include_id{true};
    std::vector<std::string> fields;
};

struct SortField {
    std::string field_path;
    bool ascending{true};
};

struct QueryRequest {
    std::string collection;
    QueryOperation operation{QueryOperation::Find};
    FilterExpr filter{};
    ProjectionSpec projection{};
    std::vector<SortField> sort;
    std::size_t limit{1000};
    std::size_t skip{0};
};

enum class ScanStrategy {
    CollectionScan,
    PrimaryIndexScan,
    HashIndexEqScan,
    BPlusTreeEqScan,
    BPlusTreeRangeScan,
};

[[nodiscard]] constexpr std::string_view to_string(ScanStrategy strategy) noexcept {
    switch (strategy) {
        case ScanStrategy::CollectionScan:
            return "CollectionScan";
        case ScanStrategy::PrimaryIndexScan:
            return "PrimaryIndexScan";
        case ScanStrategy::HashIndexEqScan:
            return "HashIndexEqScan";
        case ScanStrategy::BPlusTreeEqScan:
            return "BPlusTreeEqScan";
        case ScanStrategy::BPlusTreeRangeScan:
            return "BPlusTreeRangeScan";
    }
    return "Unknown";
}

struct ExplainPlan {
    std::string collection;
    ScanStrategy strategy{ScanStrategy::CollectionScan};
    std::vector<std::string> operators;
    std::optional<std::string> index_used;
    std::optional<std::string> index_field;
    std::size_t candidate_count{0};
    std::size_t documents_examined{0};
    std::size_t documents_matched{0};
    std::size_t documents_returned{0};
    std::uint64_t page_reads{0};
    std::uint64_t cache_hits{0};
    std::uint64_t cache_misses{0};
    std::uint64_t elapsed_us{0};

    [[nodiscard]] nlohmann::json to_json() const;
};

struct QueryResult {
    std::vector<nlohmann::json> documents;
    ExplainPlan explain;
};

}  // namespace nexus
