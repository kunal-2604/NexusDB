#pragma once

#include "nexus/error.hpp"
#include "nexus/storage_types.hpp"

#include <nlohmann/json.hpp>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace nexus {

enum class IndexType {
    Primary,
    Hash,
    BPlusTree,
};

[[nodiscard]] constexpr std::string_view to_string(IndexType type) noexcept {
    switch (type) {
        case IndexType::Primary:
            return "primary";
        case IndexType::Hash:
            return "hash";
        case IndexType::BPlusTree:
            return "btree";
    }
    return "unknown";
}

enum class IndexValueType : std::uint8_t {
    Null = 0x01,
    Bool = 0x02,
    Number = 0x03,
    String = 0x04,
};

struct IndexMetadata {
    std::string name;
    std::string field_path;
    IndexType type{IndexType::Hash};
    bool unique{false};
};

struct IndexStats {
    std::size_t key_count{0};
    std::size_t entry_count{0};
    std::size_t height{0};
    std::size_t node_count{0};
};

/// Canonical sortable and hashable scalar index key.
///
/// Encoding layout:
/// - 0x01: null
/// - 0x02 + [0x00|0x01]: bool
/// - 0x03 + 8-byte order-preserving big-endian IEEE-754 double (all JSON numbers)
/// - 0x04 + raw UTF-8 string bytes
class IndexKey {
public:
    [[nodiscard]] static Result<IndexKey> from_json(const nlohmann::json& value);
    [[nodiscard]] static IndexKey from_string(std::string_view text);
    [[nodiscard]] static IndexKey from_number(double num);
    [[nodiscard]] static IndexKey from_int64(std::int64_t num);
    [[nodiscard]] static IndexKey from_bool(bool b);
    [[nodiscard]] static IndexKey null_key();

    /// Extracts an indexed scalar key at `field_path` (supporting dot-separated nested objects).
    /// Returns `std::nullopt` when the field is missing; returns `Error` on array/object values.
    [[nodiscard]] static std::optional<Result<IndexKey>> extract_from_document(
        const nlohmann::json& root, std::string_view field_path);

    [[nodiscard]] IndexValueType type() const noexcept;
    [[nodiscard]] const std::vector<std::uint8_t>& encoded_bytes() const noexcept {
        return encoded_;
    }

    [[nodiscard]] std::uint64_t hash64() const noexcept;
    [[nodiscard]] std::string debug_string() const;

    [[nodiscard]] friend bool operator==(const IndexKey& lhs, const IndexKey& rhs) noexcept {
        return lhs.encoded_ == rhs.encoded_;
    }

    [[nodiscard]] friend bool operator!=(const IndexKey& lhs, const IndexKey& rhs) noexcept {
        return !(lhs == rhs);
    }

    [[nodiscard]] friend bool operator<(const IndexKey& lhs, const IndexKey& rhs) noexcept {
        return lhs.encoded_ < rhs.encoded_;
    }

    [[nodiscard]] friend bool operator<=(const IndexKey& lhs, const IndexKey& rhs) noexcept {
        return lhs.encoded_ <= rhs.encoded_;
    }

    [[nodiscard]] friend bool operator>(const IndexKey& lhs, const IndexKey& rhs) noexcept {
        return lhs.encoded_ > rhs.encoded_;
    }

    [[nodiscard]] friend bool operator>=(const IndexKey& lhs, const IndexKey& rhs) noexcept {
        return lhs.encoded_ >= rhs.encoded_;
    }

private:
    explicit IndexKey(std::vector<std::uint8_t> encoded) : encoded_(std::move(encoded)) {}

    std::vector<std::uint8_t> encoded_;
};

/// Abstract index interface implemented by Primary, Hash, and B+ Tree indexes.
class IIndex {
public:
    virtual ~IIndex() = default;

    [[nodiscard]] virtual const IndexMetadata& metadata() const noexcept = 0;
    [[nodiscard]] virtual Status insert(const IndexKey& key, const RecordId& rid) = 0;
    [[nodiscard]] virtual Status remove(const IndexKey& key, const RecordId& rid) = 0;
    [[nodiscard]] virtual std::vector<RecordId> find_eq(const IndexKey& key) const = 0;
    [[nodiscard]] virtual Result<std::vector<RecordId>> range_scan(
        const std::optional<IndexKey>& min_key, bool min_inclusive,
        const std::optional<IndexKey>& max_key, bool max_inclusive) const = 0;
    [[nodiscard]] virtual std::vector<std::pair<IndexKey, RecordId>> all_entries() const = 0;
    virtual void clear() = 0;
    [[nodiscard]] virtual IndexStats stats() const = 0;
};

}  // namespace nexus

template <>
struct std::hash<nexus::IndexKey> {
    std::size_t operator()(const nexus::IndexKey& key) const noexcept {
        return static_cast<std::size_t>(key.hash64());
    }
};
