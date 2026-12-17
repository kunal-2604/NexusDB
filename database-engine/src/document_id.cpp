#include "nexus/document_id.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <random>

namespace nexus {

namespace {

constexpr char kHexDigits[] = "0123456789abcdef";

bool is_lower_hex(char ch) noexcept {
    return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
}

bool is_ascii_whitespace(unsigned char ch) noexcept {
    return ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r' || ch == '\v' || ch == '\f';
}

bool is_control_char(unsigned char ch) noexcept {
    return ch < 0x20 || ch == 0x7F;
}

std::uint64_t splitmix64(std::uint64_t x) noexcept {
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30U)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27U)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31U);
}

std::mt19937_64 make_seeded_engine() {
    std::random_device rd;
    const auto now = static_cast<std::uint64_t>(
        std::chrono::steady_clock::now().time_since_epoch().count());
    const std::uint64_t seed_hi =
        (static_cast<std::uint64_t>(rd()) << 32U) ^ static_cast<std::uint64_t>(rd());
    const std::uint64_t seed_lo =
        (static_cast<std::uint64_t>(rd()) << 32U) ^ static_cast<std::uint64_t>(rd());
    std::seed_seq seq{
        static_cast<std::uint32_t>(seed_hi >> 32U),
        static_cast<std::uint32_t>(seed_hi & 0xffffffffU),
        static_cast<std::uint32_t>(seed_lo >> 32U),
        static_cast<std::uint32_t>(seed_lo & 0xffffffffU),
        static_cast<std::uint32_t>(now >> 32U),
        static_cast<std::uint32_t>(now & 0xffffffffU),
    };
    return std::mt19937_64(seq);
}

}  // namespace

DocumentId DocumentId::generate() {
    static std::atomic<std::uint64_t> counter{0};
    thread_local std::mt19937_64 rng = make_seeded_engine();

    const std::uint64_t seq = counter.fetch_add(1, std::memory_order_relaxed);
    const std::uint64_t hi = rng() ^ splitmix64(seq);
    const std::uint64_t lo = rng() ^ splitmix64(seq + 0x9e3779b97f4a7c15ULL);

    std::array<std::uint8_t, 16> bytes{};
    for (std::size_t i = 0; i < 8; ++i) {
        bytes[i] = static_cast<std::uint8_t>((hi >> ((7U - i) * 8U)) & 0xffU);
        bytes[i + 8] = static_cast<std::uint8_t>((lo >> ((7U - i) * 8U)) & 0xffU);
    }

    // RFC 4122 version 4 and variant 10xx bits.
    bytes[6] = static_cast<std::uint8_t>((bytes[6] & 0x0fU) | 0x40U);
    bytes[8] = static_cast<std::uint8_t>((bytes[8] & 0x3fU) | 0x80U);

    std::string formatted;
    formatted.reserve(36);
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        if (i == 4 || i == 6 || i == 8 || i == 10) {
            formatted.push_back('-');
        }
        formatted.push_back(kHexDigits[(bytes[i] >> 4U) & 0x0fU]);
        formatted.push_back(kHexDigits[bytes[i] & 0x0fU]);
    }

    return DocumentId(std::move(formatted));
}

Result<DocumentId> DocumentId::from_string(std::string_view raw) {
    if (raw.empty()) {
        return make_error(ErrorCode::InvalidDocumentId, "Document _id must not be empty");
    }
    if (raw.size() > kMaxLength) {
        return make_error(ErrorCode::InvalidDocumentId, "Document _id exceeds maximum length",
                          "max_bytes=128");
    }
    if (is_ascii_whitespace(static_cast<unsigned char>(raw.front())) ||
        is_ascii_whitespace(static_cast<unsigned char>(raw.back()))) {
        return make_error(ErrorCode::InvalidDocumentId,
                          "Document _id must not have leading or trailing whitespace");
    }
    for (const char ch : raw) {
        if (is_control_char(static_cast<unsigned char>(ch))) {
            return make_error(ErrorCode::InvalidDocumentId,
                              "Document _id must not contain control characters");
        }
    }
    return DocumentId(std::string(raw));
}

bool DocumentId::is_valid_uuid_v4(std::string_view value) noexcept {
    if (value.size() != 36) {
        return false;
    }
    for (std::size_t i = 0; i < value.size(); ++i) {
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (value[i] != '-') {
                return false;
            }
            continue;
        }
        if (!is_lower_hex(value[i])) {
            return false;
        }
    }
    if (value[14] != '4') {
        return false;
    }
    const char variant = value[19];
    return variant == '8' || variant == '9' || variant == 'a' || variant == 'b';
}

}  // namespace nexus
