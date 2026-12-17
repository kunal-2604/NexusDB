#include "nexus/query_evaluator.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>

namespace nexus {

namespace {

int type_rank(const nlohmann::json* val) noexcept {
    if (val == nullptr) {
        return 0;  // Missing
    }
    if (val->is_null()) {
        return 1;
    }
    if (val->is_boolean()) {
        return 2;
    }
    if (val->is_number()) {
        return 3;
    }
    if (val->is_string()) {
        return 4;
    }
    if (val->is_array()) {
        return 5;
    }
    return 6;  // Object
}

int compare_numbers(const nlohmann::json& a, const nlohmann::json& b) noexcept {
    using val_t = nlohmann::json::value_t;
    if (a.type() == val_t::number_integer && b.type() == val_t::number_integer) {
        const auto ia = a.get<std::int64_t>();
        const auto ib = b.get<std::int64_t>();
        return (ia < ib) ? -1 : ((ia > ib) ? 1 : 0);
    }
    if (a.type() == val_t::number_unsigned && b.type() == val_t::number_unsigned) {
        const auto ua = a.get<std::uint64_t>();
        const auto ub = b.get<std::uint64_t>();
        return (ua < ub) ? -1 : ((ua > ub) ? 1 : 0);
    }
    if (a.type() == val_t::number_integer && b.type() == val_t::number_unsigned) {
        const auto ia = a.get<std::int64_t>();
        if (ia < 0) {
            return -1;
        }
        const auto ua = static_cast<std::uint64_t>(ia);
        const auto ub = b.get<std::uint64_t>();
        return (ua < ub) ? -1 : ((ua > ub) ? 1 : 0);
    }
    if (a.type() == val_t::number_unsigned && b.type() == val_t::number_integer) {
        const auto ib = b.get<std::int64_t>();
        if (ib < 0) {
            return 1;
        }
        const auto ua = a.get<std::uint64_t>();
        const auto ub = static_cast<std::uint64_t>(ib);
        return (ua < ub) ? -1 : ((ua > ub) ? 1 : 0);
    }
    const double da = a.get<double>();
    const double db = b.get<double>();
    if (da < db) {
        return -1;
    }
    if (da > db) {
        return 1;
    }
    return 0;
}

int compare_for_sort(const nlohmann::json* a, const nlohmann::json* b) {
    const int ra = type_rank(a);
    const int rb = type_rank(b);
    if (ra != rb) {
        return (ra < rb) ? -1 : 1;
    }
    if (a == nullptr || b == nullptr || a->is_null()) {
        return 0;
    }
    if (a->is_boolean()) {
        const bool ba = a->get<bool>();
        const bool bb = b->get<bool>();
        return (ba == bb) ? 0 : (ba ? 1 : -1);
    }
    if (a->is_number()) {
        return compare_numbers(*a, *b);
    }
    if (a->is_string()) {
        const auto& sa = a->get_ref<const std::string&>();
        const auto& sb = b->get_ref<const std::string&>();
        return (sa < sb) ? -1 : ((sa > sb) ? 1 : 0);
    }
    if (a->is_array()) {
        const std::size_t n = std::min(a->size(), b->size());
        for (std::size_t i = 0; i < n; ++i) {
            const int cmp = compare_for_sort(&((*a)[i]), &((*b)[i]));
            if (cmp != 0) {
                return cmp;
            }
        }
        return (a->size() < b->size()) ? -1 : ((a->size() > b->size()) ? 1 : 0);
    }
    const std::string da = a->dump();
    const std::string db = b->dump();
    return (da < db) ? -1 : ((da > db) ? 1 : 0);
}

void set_nested_field(nlohmann::json& target, std::string_view path, const nlohmann::json& value) {
    const std::size_t dot = path.find('.');
    if (dot == std::string_view::npos) {
        target[std::string(path)] = value;
        return;
    }
    const std::string head(path.substr(0, dot));
    if (!target.contains(head) || !target[head].is_object()) {
        target[head] = nlohmann::json::object();
    }
    set_nested_field(target[head], path.substr(dot + 1U), value);
}

void erase_nested_field(nlohmann::json& target, std::string_view path) {
    if (!target.is_object()) {
        return;
    }
    const std::size_t dot = path.find('.');
    if (dot == std::string_view::npos) {
        target.erase(std::string(path));
        return;
    }
    const std::string head(path.substr(0, dot));
    const auto it = target.find(head);
    if (it != target.end() && it->is_object()) {
        erase_nested_field(*it, path.substr(dot + 1U));
    }
}

}  // namespace

const nlohmann::json* QueryEvaluator::resolve_field(const nlohmann::json& root,
                                                    std::string_view field_path) {
    if (!root.is_object() || field_path.empty()) {
        return nullptr;
    }
    const nlohmann::json* current = &root;
    std::size_t start = 0;
    while (start <= field_path.size()) {
        const std::size_t dot = field_path.find('.', start);
        const std::string_view seg = (dot == std::string_view::npos)
                                         ? field_path.substr(start)
                                         : field_path.substr(start, dot - start);
        if (seg.empty() || !current->is_object()) {
            return nullptr;
        }
        const auto it = current->find(seg);
        if (it == current->end()) {
            return nullptr;
        }
        current = &(*it);
        if (dot == std::string_view::npos) {
            return current;
        }
        start = dot + 1U;
    }
    return nullptr;
}

bool QueryEvaluator::values_equal(const nlohmann::json& lhs, const nlohmann::json& rhs) {
    if (lhs.is_number() && rhs.is_number()) {
        return compare_numbers(lhs, rhs) == 0;
    }
    if (lhs.is_array() && rhs.is_array()) {
        if (lhs.size() != rhs.size()) {
            return false;
        }
        for (std::size_t i = 0; i < lhs.size(); ++i) {
            if (!values_equal(lhs[i], rhs[i])) {
                return false;
            }
        }
        return true;
    }
    if (lhs.is_object() && rhs.is_object()) {
        if (lhs.size() != rhs.size()) {
            return false;
        }
        for (const auto& [k, v] : lhs.items()) {
            const auto it = rhs.find(k);
            if (it == rhs.end() || !values_equal(v, *it)) {
                return false;
            }
        }
        return true;
    }
    return lhs == rhs;
}

std::optional<int> QueryEvaluator::compare_same_type(const nlohmann::json& lhs,
                                                     const nlohmann::json& rhs) {
    if (lhs.is_number() && rhs.is_number()) {
        return compare_numbers(lhs, rhs);
    }
    if (lhs.is_string() && rhs.is_string()) {
        const auto& a = lhs.get_ref<const std::string&>();
        const auto& b = rhs.get_ref<const std::string&>();
        return (a < b) ? -1 : ((a > b) ? 1 : 0);
    }
    if (lhs.is_boolean() && rhs.is_boolean()) {
        const bool a = lhs.get<bool>();
        const bool b = rhs.get<bool>();
        return (a == b) ? 0 : (a ? 1 : -1);
    }
    return std::nullopt;
}

bool QueryEvaluator::matches(const nlohmann::json& doc_json, const FilterExpr& filter) {
    return std::visit(
        [&doc_json](const auto& node) -> bool {
            using T = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<T, MatchAllExpr>) {
                return true;
            } else if constexpr (std::is_same_v<T, ComparisonExpr>) {
                const nlohmann::json* field = resolve_field(doc_json, node.field_path);
                if (node.op == ComparisonOp::Eq) {
                    return field != nullptr && values_equal(*field, node.value);
                }
                if (node.op == ComparisonOp::Ne) {
                    return field == nullptr || !values_equal(*field, node.value);
                }
                if (field == nullptr) {
                    return false;
                }
                const auto cmp = compare_same_type(*field, node.value);
                if (!cmp.has_value()) {
                    return false;
                }
                switch (node.op) {
                    case ComparisonOp::Gt:
                        return *cmp > 0;
                    case ComparisonOp::Gte:
                        return *cmp >= 0;
                    case ComparisonOp::Lt:
                        return *cmp < 0;
                    case ComparisonOp::Lte:
                        return *cmp <= 0;
                    case ComparisonOp::Eq:
                    case ComparisonOp::Ne:
                        return false;
                }
                return false;
            } else if constexpr (std::is_same_v<T, MembershipExpr>) {
                const nlohmann::json* field = resolve_field(doc_json, node.field_path);
                bool found = false;
                if (field != nullptr) {
                    for (const auto& candidate : node.values) {
                        if (values_equal(*field, candidate)) {
                            found = true;
                            break;
                        }
                    }
                }
                return node.negate ? !found : found;
            } else if constexpr (std::is_same_v<T, ExistsExpr>) {
                const bool exists = resolve_field(doc_json, node.field_path) != nullptr;
                return exists == node.expected;
            } else if constexpr (std::is_same_v<T, LogicalAndExpr>) {
                for (const auto& child : node.children) {
                    if (!matches(doc_json, child)) {
                        return false;
                    }
                }
                return true;
            } else if constexpr (std::is_same_v<T, LogicalOrExpr>) {
                for (const auto& child : node.children) {
                    if (matches(doc_json, child)) {
                        return true;
                    }
                }
                return false;
            } else if constexpr (std::is_same_v<T, LogicalNotExpr>) {
                return node.child.empty() ? false : !matches(doc_json, node.child.front());
            }
        },
        filter.node);
}

nlohmann::json QueryEvaluator::apply_projection(const nlohmann::json& doc_json,
                                                const ProjectionSpec& projection) {
    if (projection.mode == ProjectionMode::None) {
        return doc_json;
    }
    if (projection.mode == ProjectionMode::Include) {
        nlohmann::json out = nlohmann::json::object();
        if (projection.include_id && doc_json.contains("_id")) {
            out["_id"] = doc_json["_id"];
        }
        for (const std::string& path : projection.fields) {
            const nlohmann::json* val = resolve_field(doc_json, path);
            if (val != nullptr) {
                set_nested_field(out, path, *val);
            }
        }
        return out;
    }

    nlohmann::json out = doc_json;
    if (!projection.include_id) {
        out.erase("_id");
    }
    for (const std::string& path : projection.fields) {
        erase_nested_field(out, path);
    }
    return out;
}

void QueryEvaluator::sort_documents(std::vector<Document>& docs,
                                    const std::vector<SortField>& sort_fields) {
    if (sort_fields.empty() || docs.size() <= 1U) {
        return;
    }
    std::sort(docs.begin(), docs.end(), [&sort_fields](const Document& a, const Document& b) {
        for (const auto& sf : sort_fields) {
            const nlohmann::json* va = QueryEvaluator::resolve_field(a.json(), sf.field_path);
            const nlohmann::json* vb = QueryEvaluator::resolve_field(b.json(), sf.field_path);
            const int cmp = compare_for_sort(va, vb);
            if (cmp != 0) {
                return sf.ascending ? (cmp < 0) : (cmp > 0);
            }
        }
        return a.id() < b.id();
    });
}

}  // namespace nexus
