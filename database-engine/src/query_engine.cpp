#include "nexus/query_engine.hpp"

#include "nexus/query_evaluator.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <set>
#include <tuple>
#include <vector>

namespace nexus {

namespace {

void collect_conjuncts(const FilterExpr& expr, std::vector<const ComparisonExpr*>& out) {
    if (const auto* cmp = std::get_if<ComparisonExpr>(&expr.node)) {
        out.push_back(cmp);
    } else if (const auto* and_expr = std::get_if<LogicalAndExpr>(&expr.node)) {
        for (const auto& child : and_expr->children) {
            collect_conjuncts(child, out);
        }
    }
}

bool is_indexable_scalar(const nlohmann::json& val) {
    return IndexKey::from_json(val).ok();
}

Result<QueryResult> execute_with_plan(const Collection& collection, const QueryRequest& request,
                                      const QueryPlan& plan) {
    const auto start_time = std::chrono::steady_clock::now();
    const auto stats_before = collection.storage_stats();

    ExplainPlan explain;
    explain.collection = request.collection;
    explain.strategy = plan.strategy;
    explain.index_used = plan.index_name;
    explain.index_field = plan.index_field;

    std::string scan_op(to_string(plan.strategy));
    if (plan.index_name.has_value()) {
        scan_op += "(" + *plan.index_name + ")";
    }
    explain.operators.push_back(std::move(scan_op));
    if (!std::holds_alternative<MatchAllExpr>(request.filter.node)) {
        explain.operators.emplace_back("Filter");
    }
    if (!request.sort.empty()) {
        explain.operators.emplace_back("Sort");
    }
    if (request.skip > 0 || request.limit > 0) {
        explain.operators.emplace_back("SkipLimit");
    }
    if (request.projection.mode != ProjectionMode::None) {
        explain.operators.emplace_back("Projection");
    }

    // 1. Candidate retrieval.
    std::vector<Document> candidates;
    if (plan.strategy == ScanStrategy::CollectionScan) {
        auto scan_res = collection.scan_all();
        if (!scan_res.ok()) {
            return scan_res.error();
        }
        candidates = std::move(scan_res.value());
        explain.candidate_count = candidates.size();
    } else {
        Result<std::vector<RecordId>> rids_res(std::vector<RecordId>{});
        if (plan.strategy == ScanStrategy::PrimaryIndexScan ||
            plan.strategy == ScanStrategy::HashIndexEqScan ||
            plan.strategy == ScanStrategy::BPlusTreeEqScan) {
            rids_res = collection.index_lookup_eq_rids(*plan.index_name, *plan.eq_value);
        } else if (plan.strategy == ScanStrategy::BPlusTreeRangeScan) {
            rids_res = collection.index_range_rids(*plan.index_name, plan.min_value,
                                                   plan.min_inclusive, plan.max_value,
                                                   plan.max_inclusive);
        }
        if (!rids_res.ok()) {
            return rids_res.error();
        }

        // Deduplicate candidate RIDs while preserving index order.
        std::set<std::tuple<PageId, SlotId, Generation>> seen_rids;
        std::vector<RecordId> unique_rids;
        unique_rids.reserve(rids_res.value().size());
        for (const RecordId& rid : rids_res.value()) {
            if (seen_rids.emplace(rid.page_id, rid.slot_id, rid.generation).second) {
                unique_rids.push_back(rid);
            }
        }
        explain.candidate_count = unique_rids.size();
        candidates.reserve(unique_rids.size());
        for (const RecordId& rid : unique_rids) {
            auto doc_res = collection.fetch_by_rid(rid);
            if (!doc_res.ok()) {
                return doc_res.error();
            }
            candidates.push_back(std::move(doc_res.value()));
        }
    }

    // 2. Full predicate verification against authoritative documents.
    std::vector<Document> matched;
    matched.reserve(candidates.size());
    for (auto& doc : candidates) {
        ++explain.documents_examined;
        if (QueryEvaluator::matches(doc.json(), request.filter)) {
            matched.push_back(std::move(doc));
        }
    }
    explain.documents_matched = matched.size();

    // 3. Deterministic sort.
    if (!request.sort.empty()) {
        QueryEvaluator::sort_documents(matched, request.sort);
    }

    // 4. Skip, limit, and projection.
    std::vector<nlohmann::json> projected;
    if (request.operation == QueryOperation::Find && request.skip < matched.size() &&
        request.limit > 0) {
        const std::size_t end = std::min(matched.size(), request.skip + request.limit);
        projected.reserve(end - request.skip);
        for (std::size_t i = request.skip; i < end; ++i) {
            projected.push_back(
                QueryEvaluator::apply_projection(matched[i].json(), request.projection));
        }
    } else if (request.operation == QueryOperation::Explain) {
        const std::size_t after_skip =
            (request.skip < matched.size()) ? (matched.size() - request.skip) : 0U;
        explain.documents_returned = std::min(after_skip, request.limit);
    }

    if (request.operation == QueryOperation::Find) {
        explain.documents_returned = projected.size();
    }

    const auto stats_after = collection.storage_stats();
    if (stats_before.has_value() && stats_after.has_value()) {
        explain.page_reads = stats_after->page_reads - stats_before->page_reads;
        explain.cache_hits = stats_after->cache_hits - stats_before->cache_hits;
        explain.cache_misses = stats_after->cache_misses - stats_before->cache_misses;
    }
    const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - start_time);
    explain.elapsed_us = static_cast<std::uint64_t>(elapsed.count());

    return QueryResult{
        .documents = std::move(projected),
        .explain = std::move(explain),
    };
}

}  // namespace

QueryPlan QueryPlanner::plan(const Collection& collection, const QueryRequest& request) {
    std::vector<const ComparisonExpr*> conjuncts;
    collect_conjuncts(request.filter, conjuncts);
    if (conjuncts.empty()) {
        return QueryPlan{};
    }

    const auto indexes = collection.list_indexes();

    // 1. Primary _id equality lookup.
    for (const ComparisonExpr* cmp : conjuncts) {
        if (cmp->field_path == "_id" && cmp->op == ComparisonOp::Eq && cmp->value.is_string() &&
            is_indexable_scalar(cmp->value)) {
            QueryPlan p;
            p.strategy = ScanStrategy::PrimaryIndexScan;
            p.index_name = "_id_pk";
            p.index_field = "_id";
            p.eq_value = cmp->value;
            return p;
        }
    }

    // 2. Secondary B+ tree equality or bounded range scan.
    for (const IndexMetadata& idx : indexes) {
        if (idx.type != IndexType::BPlusTree) {
            continue;
        }
        std::optional<nlohmann::json> eq_val;
        std::optional<nlohmann::json> min_val;
        bool min_inc = true;
        std::optional<nlohmann::json> max_val;
        bool max_inc = true;

        for (const ComparisonExpr* cmp : conjuncts) {
            if (cmp->field_path != idx.field_path || !is_indexable_scalar(cmp->value)) {
                continue;
            }
            if (cmp->op == ComparisonOp::Eq) {
                eq_val = cmp->value;
                break;
            }
            if (cmp->op == ComparisonOp::Gt || cmp->op == ComparisonOp::Gte) {
                const bool inc = (cmp->op == ComparisonOp::Gte);
                if (!min_val.has_value()) {
                    min_val = cmp->value;
                    min_inc = inc;
                } else {
                    const auto k_new = IndexKey::from_json(cmp->value).value();
                    const auto k_cur = IndexKey::from_json(*min_val).value();
                    if (k_new > k_cur || (k_new == k_cur && !inc)) {
                        min_val = cmp->value;
                        min_inc = inc;
                    }
                }
            } else if (cmp->op == ComparisonOp::Lt || cmp->op == ComparisonOp::Lte) {
                const bool inc = (cmp->op == ComparisonOp::Lte);
                if (!max_val.has_value()) {
                    max_val = cmp->value;
                    max_inc = inc;
                } else {
                    const auto k_new = IndexKey::from_json(cmp->value).value();
                    const auto k_cur = IndexKey::from_json(*max_val).value();
                    if (k_new < k_cur || (k_new == k_cur && !inc)) {
                        max_val = cmp->value;
                        max_inc = inc;
                    }
                }
            }
        }

        if (eq_val.has_value()) {
            QueryPlan p;
            p.strategy = ScanStrategy::BPlusTreeEqScan;
            p.index_name = idx.name;
            p.index_field = idx.field_path;
            p.eq_value = std::move(eq_val);
            return p;
        }
        if (min_val.has_value() || max_val.has_value()) {
            QueryPlan p;
            p.strategy = ScanStrategy::BPlusTreeRangeScan;
            p.index_name = idx.name;
            p.index_field = idx.field_path;
            p.min_value = std::move(min_val);
            p.min_inclusive = min_inc;
            p.max_value = std::move(max_val);
            p.max_inclusive = max_inc;
            return p;
        }
    }

    // 3. Secondary Hash equality lookup.
    for (const IndexMetadata& idx : indexes) {
        if (idx.type != IndexType::Hash) {
            continue;
        }
        for (const ComparisonExpr* cmp : conjuncts) {
            if (cmp->field_path == idx.field_path && cmp->op == ComparisonOp::Eq &&
                is_indexable_scalar(cmp->value)) {
                QueryPlan p;
                p.strategy = ScanStrategy::HashIndexEqScan;
                p.index_name = idx.name;
                p.index_field = idx.field_path;
                p.eq_value = cmp->value;
                return p;
            }
        }
    }

    // 4. Correctness fallback: full collection scan.
    return QueryPlan{};
}

Result<QueryResult> QueryEngine::execute(const Collection& collection,
                                         const QueryRequest& request) {
    const QueryPlan plan = QueryPlanner::plan(collection, request);
    return execute_with_plan(collection, request, plan);
}

Result<QueryResult> QueryEngine::execute_collection_scan(const Collection& collection,
                                                         const QueryRequest& request) {
    return execute_with_plan(collection, request, QueryPlan{});
}

}  // namespace nexus
