#pragma once

#include "nexus/error.hpp"

#include <nlohmann/json.hpp>

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace nexus {

enum class SchemaValueType {
    Null,
    Boolean,
    Integer,
    Float,
    String,
    Array,
    Object,
};

[[nodiscard]] constexpr std::string_view to_string(SchemaValueType t) noexcept {
    switch (t) {
        case SchemaValueType::Null:
            return "null";
        case SchemaValueType::Boolean:
            return "boolean";
        case SchemaValueType::Integer:
            return "integer";
        case SchemaValueType::Float:
            return "float";
        case SchemaValueType::String:
            return "string";
        case SchemaValueType::Array:
            return "array";
        case SchemaValueType::Object:
            return "object";
    }
    return "unknown";
}

[[nodiscard]] Result<SchemaValueType> parse_schema_value_type(std::string_view text);

enum class ValidationMode {
    Off,
    Warn,
    Reject,
};

[[nodiscard]] constexpr std::string_view to_string(ValidationMode mode) noexcept {
    switch (mode) {
        case ValidationMode::Off:
            return "off";
        case ValidationMode::Warn:
            return "warn";
        case ValidationMode::Reject:
            return "reject";
    }
    return "off";
}

[[nodiscard]] Result<ValidationMode> parse_validation_mode(std::string_view text);

enum class SamplePolicy {
    None,
    RedactedPreview,
};

[[nodiscard]] constexpr std::string_view to_string(SamplePolicy policy) noexcept {
    switch (policy) {
        case SamplePolicy::None:
            return "none";
        case SamplePolicy::RedactedPreview:
            return "redacted_preview";
    }
    return "none";
}

[[nodiscard]] Result<SamplePolicy> parse_sample_policy(std::string_view text);

enum class DriftCategory {
    NewField,
    FieldNoLongerObserved,
    TypeChange,
    NullabilityChange,
    NestedStructureChange,
    ArrayElementTypeChange,
};

[[nodiscard]] constexpr std::string_view to_string(DriftCategory cat) noexcept {
    switch (cat) {
        case DriftCategory::NewField:
            return "new_field";
        case DriftCategory::FieldNoLongerObserved:
            return "field_no_longer_observed";
        case DriftCategory::TypeChange:
            return "type_change";
        case DriftCategory::NullabilityChange:
            return "nullability_change";
        case DriftCategory::NestedStructureChange:
            return "nested_structure_change";
        case DriftCategory::ArrayElementTypeChange:
            return "array_element_type_change";
    }
    return "unknown";
}

struct DriftEvent {
    std::uint64_t schema_version{0};
    DriftCategory category{DriftCategory::NewField};
    std::string field_path;
    std::string details;
    std::string timestamp;

    [[nodiscard]] nlohmann::json to_json() const;
};

struct FieldObservation {
    static constexpr std::size_t kMaxTrackedDistinct = 256;
    static constexpr std::size_t kMaxSampleValues = 3;

    std::string field_path;
    std::map<SchemaValueType, std::uint64_t> type_counts;
    std::map<SchemaValueType, std::uint64_t> array_element_type_counts;
    std::uint64_t presence_count{0};
    std::uint64_t null_count{0};
    std::uint64_t heterogeneous_array_count{0};
    std::string first_seen_ts;
    std::string last_seen_ts;
    std::vector<std::string> sample_values;
    std::unordered_map<std::string, std::uint64_t> distinct_refcounts;
    bool distinct_truncated{false};

    [[nodiscard]] std::uint64_t missing_count(std::uint64_t total_docs) const noexcept {
        return total_docs > presence_count ? (total_docs - presence_count) : 0ULL;
    }

    [[nodiscard]] std::size_t distinct_estimate() const noexcept {
        return distinct_refcounts.size();
    }

    [[nodiscard]] bool is_mixed_type() const noexcept;
    [[nodiscard]] nlohmann::json to_json(std::uint64_t total_docs) const;
};

struct ObservedSchema {
    std::uint64_t schema_version{0};
    std::uint64_t document_count{0};
    SamplePolicy sample_policy{SamplePolicy::None};
    bool sampled{false};
    std::uint64_t sample_size{0};
    double confidence{1.0};
    std::map<std::string, FieldObservation> fields;

    [[nodiscard]] bool has_structural_parity(const ObservedSchema& other) const noexcept;
    [[nodiscard]] nlohmann::json to_json() const;
};

struct FieldRule {
    std::string field_path;
    bool required{false};
    bool nullable{false};
    std::optional<SchemaValueType> expected_type;
    bool allow_int_to_float{true};  // Documented numeric widening when expected_type == Float.
    std::optional<double> min_value;
    std::optional<double> max_value;
    std::optional<std::size_t> min_length;
    std::optional<std::size_t> max_length;
    std::vector<nlohmann::json> enum_values;
    std::optional<std::string> format;  // Initially supports "email".

    [[nodiscard]] Status validate_definition() const;
    [[nodiscard]] nlohmann::json to_json() const;
    [[nodiscard]] static Result<FieldRule> from_json(const nlohmann::json& j);
};

struct EnforcedSchema {
    ValidationMode mode{ValidationMode::Off};
    std::map<std::string, FieldRule> rules;

    [[nodiscard]] Status validate_definition() const;
    [[nodiscard]] nlohmann::json to_json() const;
    [[nodiscard]] static Result<EnforcedSchema> from_json(const nlohmann::json& j);
};

struct ValidationIssue {
    std::string field_path;
    std::string rule;
    std::string message;

    [[nodiscard]] nlohmann::json to_json() const;
};

struct ValidationReport {
    ValidationMode mode{ValidationMode::Off};
    bool valid{true};
    std::vector<ValidationIssue> issues;

    [[nodiscard]] nlohmann::json to_json() const;
    [[nodiscard]] std::string format_summary() const;
};

struct SchemaPreviewResult {
    std::size_t sample_count{0};
    ObservedSchema proposed_schema;
    std::vector<DriftEvent> predicted_drift;
    ValidationMode validation_mode{ValidationMode::Off};
    std::size_t valid_count{0};
    std::size_t invalid_count{0};
    std::vector<ValidationIssue> sample_errors;

    [[nodiscard]] nlohmann::json to_json() const;
};

/// Validates deterministic schema inference, drift tracking, and rule enforcement per collection.
class SchemaRegistry {
public:
    static constexpr std::size_t kMaxDriftHistory = 512;

    [[nodiscard]] const ObservedSchema& observed() const noexcept {
        return observed_;
    }

    [[nodiscard]] const EnforcedSchema& enforced() const noexcept {
        return enforced_;
    }

    [[nodiscard]] ValidationMode validation_mode() const noexcept {
        return enforced_.mode;
    }

    [[nodiscard]] SamplePolicy sample_policy() const noexcept {
        return observed_.sample_policy;
    }

    [[nodiscard]] const std::vector<DriftEvent>& drift_events() const noexcept {
        return drift_events_;
    }

    [[nodiscard]] Status set_enforced_schema(EnforcedSchema schema);
    [[nodiscard]] Status set_validation_mode(ValidationMode mode) noexcept;
    void set_sample_policy(SamplePolicy policy) noexcept;
    void restore_schema_version(std::uint64_t version) noexcept;

    void observe_insert(const nlohmann::json& doc);
    void observe_update(const nlohmann::json& old_doc, const nlohmann::json& new_doc);
    void observe_delete(const nlohmann::json& old_doc);

    /// Deterministically recomputes observed schema from a fixture/collection snapshot.
    ///
    /// If `sample_limit > 0 && docs.size() > sample_limit`, evenly samples `sample_limit`
    /// records and populates `sampled`, `sample_size`, and `confidence`.
    void recompute(const std::vector<nlohmann::json>& docs, std::size_t sample_limit = 0,
                   bool preserve_version_on_identical = true);

    /// Validates a single document against `enforced()` rules regardless of `ValidationMode`.
    [[nodiscard]] ValidationReport validate_document(const nlohmann::json& doc) const;

    /// Evaluates configured `ValidationMode`:
    /// - `Off`: skips validation and returns ok
    /// - `Warn`: validates and returns report (writes proceed with recorded warnings)
    /// - `Reject`: rejects with `ErrorCode::SchemaValidationFailed` on any violation
    [[nodiscard]] Result<ValidationReport> check_write(const nlohmann::json& doc) const;

    /// Computes non-mutating preview of sample schema, validation errors, and predicted drift.
    [[nodiscard]] SchemaPreviewResult preview_candidates(
        const std::vector<nlohmann::json>& candidates) const;

    void reset_observations();

    [[nodiscard]] static SchemaValueType classify_json_value(const nlohmann::json& val) noexcept;
    [[nodiscard]] static bool is_valid_email_format(std::string_view value) noexcept;

private:
    struct DocFieldFact {
        std::set<SchemaValueType> types;
        std::map<SchemaValueType, std::uint64_t> array_elements;
        bool has_null{false};
        bool has_heterogeneous_array{false};
        std::set<std::string> distinct_tokens;
        std::vector<std::string> safe_samples;
    };

    using DocObservationMap = std::map<std::string, DocFieldFact>;

    static void extract_doc_facts(const nlohmann::json& node, const std::string& prefix,
                                  SamplePolicy policy, DocObservationMap& out);
    static void apply_doc_delta(ObservedSchema& target, const DocObservationMap& facts,
                                int sign, std::string_view ts);
    void record_drift(DriftCategory cat, std::string path, std::string details,
                      std::string_view ts, bool& bumped_version);
    void compare_and_emit_drift(const ObservedSchema& before, const ObservedSchema& after,
                                std::string_view ts);

    ObservedSchema observed_;
    EnforcedSchema enforced_;
    std::vector<DriftEvent> drift_events_;
};

}  // namespace nexus
