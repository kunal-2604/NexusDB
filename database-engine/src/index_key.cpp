#include "nexus/index.hpp"

#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <sstream>

namespace nexus {

namespace {

void append_order_preserving_double(std::vector<std::uint8_t>& out, double val) {
    if (val == 0.0) {
        val = 0.0;  // canonicalize -0.0 to +0.0
    }
    std::uint64_t bits = std::bit_cast<std::uint64_t>(val);
    if ((bits & (1ULL << 63U)) != 0ULL) {
        bits = ~bits;
    } else {
        bits ^= (1ULL << 63U);
    }
    for (int shift = 56; shift >= 0; shift -= 8) {
        out.push_back(static_cast<std::uint8_t>((bits >> static_cast<unsigned>(shift)) & 0xFFU));
    }
}

double decode_order_preserving_double(const std::uint8_t* ptr) noexcept {
    std::uint64_t bits = 0;
    for (int i = 0; i < 8; ++i) {
        bits = (bits << 8U) | static_cast<std::uint64_t>(ptr[i]);
    }
    if ((bits & (1ULL << 63U)) != 0ULL) {
        bits ^= (1ULL << 63U);
    } else {
        bits = ~bits;
    }
    return std::bit_cast<double>(bits);
}

}  // namespace

Result<IndexKey> IndexKey::from_json(const nlohmann::json& value) {
    if (value.is_null()) {
        return null_key();
    }
    if (value.is_boolean()) {
        return from_bool(value.get<bool>());
    }
    if (value.is_number_integer()) {
        return from_int64(value.get<std::int64_t>());
    }
    if (value.is_number_unsigned()) {
        return from_number(static_cast<double>(value.get<std::uint64_t>()));
    }
    if (value.is_number_float()) {
        const double d = value.get<double>();
        if (!std::isfinite(d)) {
            return make_error(ErrorCode::UnsupportedIndexKeyType,
                              "Non-finite floating-point number cannot be indexed");
        }
        return from_number(d);
    }
    if (value.is_string()) {
        return from_string(value.get_ref<const std::string&>());
    }
    if (value.is_array()) {
        return make_error(ErrorCode::UnsupportedIndexKeyType,
                          "Array values are not supported by v1 indexes");
    }
    return make_error(ErrorCode::UnsupportedIndexKeyType,
                      "Nested object values cannot be directly indexed");
}

IndexKey IndexKey::from_string(std::string_view text) {
    std::vector<std::uint8_t> bytes;
    bytes.reserve(1 + text.size());
    bytes.push_back(static_cast<std::uint8_t>(IndexValueType::String));
    bytes.insert(bytes.end(), text.begin(), text.end());
    return IndexKey(std::move(bytes));
}

IndexKey IndexKey::from_number(double num) {
    std::vector<std::uint8_t> bytes;
    bytes.reserve(9);
    bytes.push_back(static_cast<std::uint8_t>(IndexValueType::Number));
    append_order_preserving_double(bytes, num);
    return IndexKey(std::move(bytes));
}

IndexKey IndexKey::from_int64(std::int64_t num) {
    return from_number(static_cast<double>(num));
}

IndexKey IndexKey::from_bool(bool b) {
    return IndexKey({static_cast<std::uint8_t>(IndexValueType::Bool), b ? std::uint8_t{1}
                                                                       : std::uint8_t{0}});
}

IndexKey IndexKey::null_key() {
    return IndexKey({static_cast<std::uint8_t>(IndexValueType::Null)});
}

std::optional<Result<IndexKey>> IndexKey::extract_from_document(const nlohmann::json& root,
                                                                std::string_view field_path) {
    if (!root.is_object() || field_path.empty()) {
        return std::nullopt;
    }

    const nlohmann::json* current = &root;
    std::size_t start = 0;
    while (start <= field_path.size()) {
        const std::size_t dot = field_path.find('.', start);
        const std::string_view segment = (dot == std::string_view::npos)
                                             ? field_path.substr(start)
                                             : field_path.substr(start, dot - start);
        if (segment.empty() || !current->is_object()) {
            return std::nullopt;
        }
        const auto it = current->find(segment);
        if (it == current->end()) {
            return std::nullopt;
        }
        current = &(*it);
        if (dot == std::string_view::npos) {
            return IndexKey::from_json(*current);
        }
        start = dot + 1;
    }
    return std::nullopt;
}

IndexValueType IndexKey::type() const noexcept {
    if (encoded_.empty()) {
        return IndexValueType::Null;
    }
    return static_cast<IndexValueType>(encoded_[0]);
}

std::uint64_t IndexKey::hash64() const noexcept {
    // 64-bit FNV-1a
    std::uint64_t h = 14695981039346656037ULL;
    for (const std::uint8_t b : encoded_) {
        h ^= b;
        h *= 1099511628211ULL;
    }
    return h;
}

std::string IndexKey::debug_string() const {
    if (encoded_.empty()) {
        return "<empty>";
    }
    switch (type()) {
        case IndexValueType::Null:
            return "null";
        case IndexValueType::Bool:
            return (encoded_.size() >= 2 && encoded_[1] != 0) ? "true" : "false";
        case IndexValueType::Number: {
            if (encoded_.size() < 9) {
                return "<invalid_number>";
            }
            std::ostringstream out;
            out << decode_order_preserving_double(encoded_.data() + 1);
            return out.str();
        }
        case IndexValueType::String:
            return "\"" + std::string(encoded_.begin() + 1, encoded_.end()) + "\"";
    }
    return "<unknown>";
}

}  // namespace nexus
