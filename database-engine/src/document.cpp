#include "nexus/document.hpp"

#include <unordered_set>

namespace nexus {

namespace {

Status validate_update_spec(const DocumentUpdate& update) {
    if (!update.set_fields.is_object()) {
        return make_error(ErrorCode::InvalidUpdate, "Update set_fields must be a JSON object");
    }
    if (update.set_fields.contains("_id")) {
        return make_error(ErrorCode::ImmutableField, "Field '_id' is immutable and cannot be set");
    }

    std::unordered_set<std::string_view> unset_seen;
    for (const std::string& field : update.unset_fields) {
        if (field.empty()) {
            return make_error(ErrorCode::InvalidUpdate, "Unset field name must not be empty");
        }
        if (field == "_id") {
            return make_error(ErrorCode::ImmutableField,
                              "Field '_id' is immutable and cannot be removed");
        }
        if (update.set_fields.contains(field)) {
            return make_error(ErrorCode::InvalidUpdate,
                              "Field cannot appear in both set_fields and unset_fields", field);
        }
        unset_seen.insert(field);
    }

    return Status::success();
}

}  // namespace

Result<Document> Document::create(nlohmann::json body) {
    if (!body.is_object()) {
        return make_error(ErrorCode::InvalidDocument, "Document root must be a JSON object");
    }

    if (body.contains("_id")) {
        const auto& raw_id = body["_id"];
        if (!raw_id.is_string()) {
            return make_error(ErrorCode::InvalidDocumentId, "Document '_id' must be a string");
        }
        auto parsed_id = DocumentId::from_string(raw_id.get_ref<const std::string&>());
        if (!parsed_id.ok()) {
            return parsed_id.error();
        }
        return Document(std::move(parsed_id.value()), std::move(body));
    }

    DocumentId generated = DocumentId::generate();
    body["_id"] = generated.value();
    return Document(std::move(generated), std::move(body));
}

Result<Document> Document::create_with_id(DocumentId id, nlohmann::json body) {
    if (!body.is_object()) {
        return make_error(ErrorCode::InvalidDocument, "Document root must be a JSON object");
    }
    if (body.contains("_id")) {
        if (!body["_id"].is_string()) {
            return make_error(ErrorCode::InvalidDocumentId, "Document '_id' must be a string");
        }
        if (body["_id"].get_ref<const std::string&>() != id.value()) {
            return make_error(ErrorCode::InvalidDocumentId,
                              "Supplied '_id' in body does not match explicit DocumentId");
        }
    } else {
        body["_id"] = id.value();
    }
    return Document(std::move(id), std::move(body));
}

bool Document::has_field(std::string_view key) const {
    return payload_.contains(key);
}

bool Document::is_null(std::string_view key) const {
    const auto it = payload_.find(key);
    return it != payload_.end() && it->is_null();
}

std::optional<nlohmann::json> Document::get_field(std::string_view key) const {
    const auto it = payload_.find(key);
    if (it == payload_.end()) {
        return std::nullopt;
    }
    return *it;
}

std::string Document::dump(int indent) const {
    return payload_.dump(indent);
}

Status Document::apply_update(const DocumentUpdate& update) {
    const Status valid = validate_update_spec(update);
    if (!valid.ok()) {
        return valid.error();
    }

    for (const auto& [key, val] : update.set_fields.items()) {
        payload_[key] = val;
    }
    for (const std::string& key : update.unset_fields) {
        payload_.erase(key);
    }
    return Status::success();
}

}  // namespace nexus
