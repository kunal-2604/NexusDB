#pragma once

#include "nexus/document.hpp"
#include "nexus/error.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace nexus {

/// Serializes and deserializes logical Documents to/from v1 record envelopes.
///
/// Record envelope layout:
/// - bytes 0..2: magic "NXR"
/// - byte 3: record format version (1)
/// - bytes 4..N-1: UTF-8 JSON object bytes (containing `_id`)
class Serializer {
public:
    static constexpr std::array<std::uint8_t, 3> kRecordMagic = {'N', 'X', 'R'};
    static constexpr std::uint8_t kRecordVersion = 1;
    static constexpr std::size_t kRecordHeaderSize = 4;

    [[nodiscard]] static Result<std::vector<std::uint8_t>> serialize(const Document& document);
    [[nodiscard]] static Result<Document> deserialize(std::span<const std::uint8_t> bytes);
};

}  // namespace nexus
