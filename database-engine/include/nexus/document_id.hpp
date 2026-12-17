#pragma once

#include "nexus/error.hpp"

#include <cstddef>
#include <functional>
#include <string>
#include <string_view>

namespace nexus {

/// Stable logical identity for a document within a collection.
///
/// Auto-generated IDs use canonical lowercase RFC 4122 UUID v4 strings (36 chars).
/// User-supplied string IDs are accepted if non-empty, <= kMaxLength bytes,
/// free of control characters, and without leading/trailing whitespace.
class DocumentId {
public:
    static constexpr std::size_t kMaxLength = 128;

    [[nodiscard]] static DocumentId generate();
    [[nodiscard]] static Result<DocumentId> from_string(std::string_view raw);
    [[nodiscard]] static bool is_valid_uuid_v4(std::string_view value) noexcept;

    [[nodiscard]] const std::string& value() const noexcept {
        return value_;
    }

    [[nodiscard]] std::string_view view() const noexcept {
        return value_;
    }

    [[nodiscard]] bool empty() const noexcept {
        return value_.empty();
    }

    [[nodiscard]] friend bool operator==(const DocumentId& lhs, const DocumentId& rhs) noexcept {
        return lhs.value_ == rhs.value_;
    }

    [[nodiscard]] friend bool operator!=(const DocumentId& lhs, const DocumentId& rhs) noexcept {
        return !(lhs == rhs);
    }

    [[nodiscard]] friend bool operator<(const DocumentId& lhs, const DocumentId& rhs) noexcept {
        return lhs.value_ < rhs.value_;
    }

private:
    explicit DocumentId(std::string value) : value_(std::move(value)) {}

    std::string value_;
};

}  // namespace nexus

template <>
struct std::hash<nexus::DocumentId> {
    std::size_t operator()(const nexus::DocumentId& id) const noexcept {
        return std::hash<std::string>{}(id.value());
    }
};
