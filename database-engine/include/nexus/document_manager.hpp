#pragma once

#include "nexus/collection.hpp"

#include <cstddef>

namespace nexus {

/// Enforces logical document CRUD semantics and ID uniqueness across memory or disk storage.
class DocumentManager {
public:
    static constexpr std::size_t kMaxIdGenerationAttempts = 16;

    [[nodiscard]] static Result<DocumentId> insert(Collection& collection, nlohmann::json body);
    [[nodiscard]] static Result<DocumentId> insert(Collection& collection, Document document);
    [[nodiscard]] static Result<Document> find_by_id(const Collection& collection,
                                                     const DocumentId& id);
    [[nodiscard]] static Status update_by_id(Collection& collection, const DocumentId& id,
                                             const DocumentUpdate& update);
    [[nodiscard]] static Status update_by_id(Collection& collection, const DocumentId& id,
                                             const nlohmann::json& patch);
    [[nodiscard]] static Status delete_by_id(Collection& collection, const DocumentId& id);
};

}  // namespace nexus
