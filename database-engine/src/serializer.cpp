#include "nexus/serializer.hpp"

#include <algorithm>
#include <string>

namespace nexus {

Result<std::vector<std::uint8_t>> Serializer::serialize(const Document& document) {
    std::string json_text;
    try {
        json_text =
            document.json().dump(-1, ' ', false, nlohmann::json::error_handler_t::strict);
    } catch (const nlohmann::json::type_error& ex) {
        return make_error(ErrorCode::InvalidDocument, "Document contains invalid UTF-8 string",
                          ex.what());
    }

    std::vector<std::uint8_t> out;
    out.reserve(kRecordHeaderSize + json_text.size());
    out.insert(out.end(), kRecordMagic.begin(), kRecordMagic.end());
    out.push_back(kRecordVersion);
    out.insert(out.end(), json_text.begin(), json_text.end());
    return out;
}

Result<Document> Serializer::deserialize(std::span<const std::uint8_t> bytes) {
    if (bytes.size() < kRecordHeaderSize + 2U) {
        return make_error(ErrorCode::CorruptRecord, "Record payload smaller than minimum envelope");
    }
    if (!std::equal(kRecordMagic.begin(), kRecordMagic.end(), bytes.begin())) {
        return make_error(ErrorCode::CorruptRecord, "Invalid record envelope magic bytes");
    }
    if (bytes[3] != kRecordVersion) {
        return make_error(ErrorCode::UnsupportedFormatVersion, "Unsupported record envelope version",
                          std::to_string(bytes[3]));
    }

    const auto json_span = bytes.subspan(kRecordHeaderSize);
    nlohmann::json parsed =
        nlohmann::json::parse(json_span.begin(), json_span.end(), nullptr, false);
    if (parsed.is_discarded()) {
        return make_error(ErrorCode::CorruptRecord, "Malformed JSON in stored record payload");
    }
    if (!parsed.is_object() || !parsed.contains("_id")) {
        return make_error(ErrorCode::CorruptRecord,
                          "Stored record JSON must be an object containing '_id'");
    }

    auto doc = Document::create(std::move(parsed));
    if (!doc.ok()) {
        return make_error(ErrorCode::CorruptRecord, "Stored record failed document validation",
                          doc.error().format());
    }
    return doc;
}

}  // namespace nexus
