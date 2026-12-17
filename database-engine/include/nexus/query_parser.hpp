#pragma once

#include "nexus/error.hpp"
#include "nexus/query.hpp"

#include <nlohmann/json.hpp>
#include <string_view>

namespace nexus {

/// Parses and validates JSON query requests into typed `QueryRequest` ASTs.
class QueryParser {
public:
    [[nodiscard]] static Result<QueryRequest> parse(std::string_view json_text,
                                                    const QueryLimits& limits = {});
    [[nodiscard]] static Result<QueryRequest> from_ordered_json(
        const nlohmann::ordered_json& json_obj, const QueryLimits& limits = {});
    [[nodiscard]] static Result<QueryRequest> from_json(const nlohmann::json& json_obj,
                                                        const QueryLimits& limits = {});
};

}  // namespace nexus
