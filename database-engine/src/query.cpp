#include "nexus/query.hpp"

namespace nexus {

nlohmann::json ExplainPlan::to_json() const {
    nlohmann::json out = {
        {"collection", collection},
        {"strategy", std::string(to_string(strategy))},
        {"operators", operators},
        {"index_used", index_used.has_value() ? nlohmann::json(*index_used) : nlohmann::json(nullptr)},
        {"index_field",
         index_field.has_value() ? nlohmann::json(*index_field) : nlohmann::json(nullptr)},
        {"candidate_count", candidate_count},
        {"documents_examined", documents_examined},
        {"documents_matched", documents_matched},
        {"documents_returned", documents_returned},
        {"page_reads", page_reads},
        {"cache_hits", cache_hits},
        {"cache_misses", cache_misses},
        {"elapsed_us", elapsed_us},
    };
    return out;
}

}  // namespace nexus
