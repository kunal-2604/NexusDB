#include "nexus/query_parser.hpp"

#include "nexus/catalog_manager.hpp"
#include "nexus/index_manager.hpp"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <set>
#include <string>

namespace nexus {

namespace {

template <typename JsonType>
nlohmann::json to_standard_json(const JsonType& val) {
    if constexpr (std::is_same_v<JsonType, nlohmann::json>) {
        return val;
    } else {
        // Convert ordered_json to standard nlohmann::json via dump/parse or recursive copy.
        if (val.is_object()) {
            nlohmann::json obj = nlohmann::json::object();
            for (const auto& [k, v] : val.items()) {
                obj[k] = to_standard_json(v);
            }
            return obj;
        }
        if (val.is_array()) {
            nlohmann::json arr = nlohmann::json::array();
            for (const auto& elem : val) {
                arr.push_back(to_standard_json(elem));
            }
            return arr;
        }
        return nlohmann::json::parse(val.dump());
    }
}

struct ParseBudget {
    const QueryLimits& limits;
    std::size_t predicate_count{0};

    [[nodiscard]] Status count_predicate() {
        ++predicate_count;
        if (predicate_count > limits.max_predicates) {
            return make_error(ErrorCode::QueryLimitExceeded,
                              "Query exceeds maximum number of filter predicates",
                              std::to_string(limits.max_predicates));
        }
        return Status::success();
    }
};

Status validate_scalar_or_value(const nlohmann::json& val) {
    if (val.is_number_float() && !std::isfinite(val.get<double>())) {
        return make_error(ErrorCode::InvalidQuery, "Non-finite float value in query filter");
    }
    return Status::success();
}

template <typename JsonType>
Result<FilterExpr> parse_filter_object(const JsonType& obj, std::size_t depth,
                                       ParseBudget& budget);

template <typename JsonType>
Result<FilterExpr> parse_field_condition(const std::string& field_path, const JsonType& cond,
                                         std::size_t depth, ParseBudget& budget) {
    const Status path_st = IndexManager::validate_field_path(field_path);
    if (!path_st.ok()) {
        return make_error(ErrorCode::InvalidQuery, "Invalid field path in query filter",
                          field_path);
    }
    if (depth > budget.limits.max_filter_depth) {
        return make_error(ErrorCode::QueryLimitExceeded,
                          "Query filter exceeds maximum nesting depth",
                          std::to_string(budget.limits.max_filter_depth));
    }

    if (!cond.is_object()) {
        const Status p_st = budget.count_predicate();
        if (!p_st.ok()) {
            return p_st.error();
        }
        nlohmann::json val = to_standard_json(cond);
        const Status v_st = validate_scalar_or_value(val);
        if (!v_st.ok()) {
            return v_st.error();
        }
        return FilterExpr{ComparisonExpr{field_path, ComparisonOp::Eq, std::move(val)}};
    }

    // Check whether object uses $-operators or is a plain nested object equality value.
    bool has_operator_key = false;
    bool has_non_operator_key = false;
    for (const auto& [k, v] : cond.items()) {
        (void)v;
        if (!k.empty() && k[0] == '$') {
            has_operator_key = true;
        } else {
            has_non_operator_key = true;
        }
    }

    if (!has_operator_key) {
        const Status p_st = budget.count_predicate();
        if (!p_st.ok()) {
            return p_st.error();
        }
        return FilterExpr{
            ComparisonExpr{field_path, ComparisonOp::Eq, to_standard_json(cond)}};
    }
    if (has_non_operator_key) {
        return make_error(ErrorCode::InvalidQuery,
                          "Cannot mix $-operators and plain fields in field predicate", field_path);
    }

    std::vector<FilterExpr> parts;
    for (const auto& [op_name, op_val] : cond.items()) {
        if (op_name == "$not") {
            if (!op_val.is_object()) {
                return make_error(ErrorCode::InvalidQuery,
                                  "Field-level $not expects an operator object", field_path);
            }
            auto inner = parse_field_condition(field_path, op_val, depth + 1U, budget);
            if (!inner.ok()) {
                return inner.error();
            }
            LogicalNotExpr not_expr;
            not_expr.child.push_back(std::move(inner.value()));
            parts.push_back(FilterExpr{std::move(not_expr)});
            continue;
        }

        const Status p_st = budget.count_predicate();
        if (!p_st.ok()) {
            return p_st.error();
        }

        if (op_name == "$eq" || op_name == "$ne" || op_name == "$gt" || op_name == "$gte" ||
            op_name == "$lt" || op_name == "$lte") {
            nlohmann::json val = to_standard_json(op_val);
            const Status v_st = validate_scalar_or_value(val);
            if (!v_st.ok()) {
                return v_st.error();
            }
            ComparisonOp cop = ComparisonOp::Eq;
            if (op_name == "$ne") {
                cop = ComparisonOp::Ne;
            } else if (op_name == "$gt") {
                cop = ComparisonOp::Gt;
            } else if (op_name == "$gte") {
                cop = ComparisonOp::Gte;
            } else if (op_name == "$lt") {
                cop = ComparisonOp::Lt;
            } else if (op_name == "$lte") {
                cop = ComparisonOp::Lte;
            }
            parts.push_back(FilterExpr{ComparisonExpr{field_path, cop, std::move(val)}});
        } else if (op_name == "$in" || op_name == "$nin") {
            if (!op_val.is_array()) {
                return make_error(ErrorCode::InvalidQuery,
                                  op_name + " operator requires a JSON array", field_path);
            }
            if (op_val.size() > budget.limits.max_in_values) {
                return make_error(ErrorCode::QueryLimitExceeded,
                                  op_name + " array exceeds maximum allowed size",
                                  std::to_string(budget.limits.max_in_values));
            }
            MembershipExpr mem;
            mem.field_path = field_path;
            mem.negate = (op_name == "$nin");
            for (const auto& elem : op_val) {
                nlohmann::json v = to_standard_json(elem);
                const Status v_st = validate_scalar_or_value(v);
                if (!v_st.ok()) {
                    return v_st.error();
                }
                mem.values.push_back(std::move(v));
            }
            parts.push_back(FilterExpr{std::move(mem)});
        } else if (op_name == "$exists") {
            if (!op_val.is_boolean()) {
                return make_error(ErrorCode::InvalidQuery,
                                  "$exists operator requires a boolean value", field_path);
            }
            parts.push_back(FilterExpr{ExistsExpr{field_path, op_val.template get<bool>()}});
        } else {
            return make_error(ErrorCode::UnsupportedOperator, "Unsupported query operator",
                              op_name);
        }
    }

    if (parts.empty()) {
        return make_error(ErrorCode::InvalidQuery, "Empty operator object for field", field_path);
    }
    if (parts.size() == 1U) {
        return std::move(parts.front());
    }
    return FilterExpr{LogicalAndExpr{std::move(parts)}};
}

template <typename JsonType>
Result<FilterExpr> parse_filter_object(const JsonType& obj, std::size_t depth,
                                       ParseBudget& budget) {
    if (!obj.is_object()) {
        return make_error(ErrorCode::InvalidQuery, "Filter must be a JSON object");
    }
    if (depth > budget.limits.max_filter_depth) {
        return make_error(ErrorCode::QueryLimitExceeded,
                          "Query filter exceeds maximum nesting depth",
                          std::to_string(budget.limits.max_filter_depth));
    }
    if (obj.empty()) {
        return FilterExpr{MatchAllExpr{}};
    }

    std::vector<FilterExpr> conjuncts;
    for (const auto& [key, val] : obj.items()) {
        if (!key.empty() && key[0] == '$') {
            if (key == "$and" || key == "$or") {
                if (!val.is_array() || val.empty()) {
                    return make_error(ErrorCode::InvalidQuery,
                                      key + " requires a non-empty array of filter objects");
                }
                std::vector<FilterExpr> children;
                children.reserve(val.size());
                for (const auto& item : val) {
                    auto sub = parse_filter_object(item, depth + 1U, budget);
                    if (!sub.ok()) {
                        return sub.error();
                    }
                    children.push_back(std::move(sub.value()));
                }
                if (key == "$and") {
                    conjuncts.push_back(FilterExpr{LogicalAndExpr{std::move(children)}});
                } else {
                    conjuncts.push_back(FilterExpr{LogicalOrExpr{std::move(children)}});
                }
            } else if (key == "$not") {
                auto sub = parse_filter_object(val, depth + 1U, budget);
                if (!sub.ok()) {
                    return sub.error();
                }
                LogicalNotExpr not_expr;
                not_expr.child.push_back(std::move(sub.value()));
                conjuncts.push_back(FilterExpr{std::move(not_expr)});
            } else {
                return make_error(ErrorCode::UnsupportedOperator,
                                  "Unsupported top-level query operator", key);
            }
        } else {
            auto field_expr = parse_field_condition(key, val, depth + 1U, budget);
            if (!field_expr.ok()) {
                return field_expr.error();
            }
            conjuncts.push_back(std::move(field_expr.value()));
        }
    }

    if (conjuncts.size() == 1U) {
        return std::move(conjuncts.front());
    }
    return FilterExpr{LogicalAndExpr{std::move(conjuncts)}};
}

template <typename JsonType>
Result<ProjectionSpec> parse_projection(const JsonType& proj_json) {
    if (!proj_json.is_object()) {
        return make_error(ErrorCode::InvalidQuery, "Projection must be a JSON object");
    }
    ProjectionSpec spec;
    if (proj_json.empty()) {
        return spec;
    }

    bool saw_include = false;
    bool saw_exclude = false;
    for (const auto& [field, flag] : proj_json.items()) {
        const Status path_st = IndexManager::validate_field_path(field);
        if (!path_st.ok()) {
            return make_error(ErrorCode::InvalidQuery, "Invalid field path in projection", field);
        }
        bool include = false;
        if (flag.is_boolean()) {
            include = flag.template get<bool>();
        } else if (flag.is_number_integer()) {
            const auto num = flag.template get<std::int64_t>();
            if (num == 1) {
                include = true;
            } else if (num == 0) {
                include = false;
            } else {
                return make_error(ErrorCode::InvalidQuery,
                                  "Projection field value must be 0, 1, or boolean", field);
            }
        } else {
            return make_error(ErrorCode::InvalidQuery,
                              "Projection field value must be 0, 1, or boolean", field);
        }

        if (field == "_id") {
            spec.include_id = include;
            if (include) {
                saw_include = true;
            }
            continue;
        }
        if (include) {
            saw_include = true;
        } else {
            saw_exclude = true;
        }
        spec.fields.push_back(field);
    }

    if (saw_include && saw_exclude) {
        return make_error(
            ErrorCode::InvalidQuery,
            "Projection cannot mix inclusion and exclusion fields (except '_id': 0)");
    }
    if (saw_include) {
        spec.mode = ProjectionMode::Include;
    } else if (saw_exclude || !spec.include_id) {
        spec.mode = ProjectionMode::Exclude;
    }
    return spec;
}

template <typename JsonType>
Result<std::vector<SortField>> parse_sort(const JsonType& sort_json, const QueryLimits& limits) {
    if (!sort_json.is_object()) {
        return make_error(ErrorCode::InvalidQuery, "Sort must be a JSON object");
    }
    if (sort_json.size() > limits.max_sort_fields) {
        return make_error(ErrorCode::QueryLimitExceeded, "Sort exceeds maximum number of fields",
                          std::to_string(limits.max_sort_fields));
    }

    std::vector<SortField> out;
    out.reserve(sort_json.size());
    for (const auto& [field, dir] : sort_json.items()) {
        const Status path_st = IndexManager::validate_field_path(field);
        if (!path_st.ok()) {
            return make_error(ErrorCode::InvalidQuery, "Invalid field path in sort", field);
        }
        if (!dir.is_number_integer()) {
            return make_error(ErrorCode::InvalidQuery, "Sort direction must be 1 or -1", field);
        }
        const auto d = dir.template get<std::int64_t>();
        if (d != 1 && d != -1) {
            return make_error(ErrorCode::InvalidQuery, "Sort direction must be 1 or -1", field);
        }
        out.push_back(SortField{field, d == 1});
    }
    return out;
}

template <typename JsonType>
Result<QueryRequest> parse_impl(const JsonType& root, const QueryLimits& limits) {
    if (!root.is_object()) {
        return make_error(ErrorCode::InvalidQuery, "Query request must be a JSON object");
    }

    static const std::set<std::string> kAllowedTopKeys = {
        "collection", "operation", "filter", "projection", "sort", "limit", "skip",
    };
    for (const auto& [k, v] : root.items()) {
        (void)v;
        if (!kAllowedTopKeys.contains(k)) {
            return make_error(ErrorCode::InvalidQuery, "Unknown top-level query field", k);
        }
    }

    if (!root.contains("collection") || !root["collection"].is_string()) {
        return make_error(ErrorCode::InvalidQuery, "Query request requires a string 'collection'");
    }
    QueryRequest req;
    req.collection = root["collection"].template get<std::string>();
    const Status col_st = CatalogManager::validate_collection_name(req.collection);
    if (!col_st.ok()) {
        return col_st.error();
    }

    if (root.contains("operation")) {
        if (!root["operation"].is_string()) {
            return make_error(ErrorCode::InvalidQuery, "Query 'operation' must be a string");
        }
        const std::string op = root["operation"].template get<std::string>();
        if (op == "find") {
            req.operation = QueryOperation::Find;
        } else if (op == "explain") {
            req.operation = QueryOperation::Explain;
        } else {
            return make_error(ErrorCode::UnsupportedOperator, "Unsupported query operation", op);
        }
    }

    if (root.contains("filter")) {
        ParseBudget budget{limits};
        auto filter_res = parse_filter_object(root["filter"], 0U, budget);
        if (!filter_res.ok()) {
            return filter_res.error();
        }
        req.filter = std::move(filter_res.value());
    }

    if (root.contains("projection")) {
        auto proj_res = parse_projection(root["projection"]);
        if (!proj_res.ok()) {
            return proj_res.error();
        }
        req.projection = std::move(proj_res.value());
    }

    if (root.contains("sort")) {
        auto sort_res = parse_sort(root["sort"], limits);
        if (!sort_res.ok()) {
            return sort_res.error();
        }
        req.sort = std::move(sort_res.value());
    }

    req.limit = limits.default_limit;
    if (root.contains("limit")) {
        const auto& lim = root["limit"];
        if (!lim.is_number_integer()) {
            return make_error(ErrorCode::InvalidQuery, "Query 'limit' must be an integer");
        }
        const auto raw_lim = lim.template get<std::int64_t>();
        if (raw_lim < 0 || static_cast<std::size_t>(raw_lim) > limits.max_limit) {
            return make_error(ErrorCode::QueryLimitExceeded,
                              "Query 'limit' out of allowed bounds",
                              "max=" + std::to_string(limits.max_limit));
        }
        req.limit = static_cast<std::size_t>(raw_lim);
    }

    if (root.contains("skip")) {
        const auto& sk = root["skip"];
        if (!sk.is_number_integer()) {
            return make_error(ErrorCode::InvalidQuery, "Query 'skip' must be an integer");
        }
        const auto raw_skip = sk.template get<std::int64_t>();
        if (raw_skip < 0 || static_cast<std::size_t>(raw_skip) > limits.max_skip) {
            return make_error(ErrorCode::QueryLimitExceeded,
                              "Query 'skip' out of allowed bounds",
                              "max=" + std::to_string(limits.max_skip));
        }
        req.skip = static_cast<std::size_t>(raw_skip);
    }

    return req;
}

}  // namespace

Result<QueryRequest> QueryParser::parse(std::string_view json_text, const QueryLimits& limits) {
    nlohmann::ordered_json parsed =
        nlohmann::ordered_json::parse(json_text.begin(), json_text.end(), nullptr, false);
    if (parsed.is_discarded()) {
        return make_error(ErrorCode::InvalidQuery, "Malformed JSON in query request");
    }
    return from_ordered_json(parsed, limits);
}

Result<QueryRequest> QueryParser::from_ordered_json(const nlohmann::ordered_json& json_obj,
                                                    const QueryLimits& limits) {
    return parse_impl(json_obj, limits);
}

Result<QueryRequest> QueryParser::from_json(const nlohmann::json& json_obj,
                                            const QueryLimits& limits) {
    return parse_impl(json_obj, limits);
}

}  // namespace nexus
