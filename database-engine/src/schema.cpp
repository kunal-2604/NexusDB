#include "nexus/schema.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <ctime>
#include <functional>
#include <iomanip>
#include <set>
#include <sstream>

namespace nexus {

namespace {

std::string current_utc_timestamp() {
    const auto now = std::chrono::system_clock::now();
    const std::time_t raw = std::chrono::system_clock::to_time_t(now);
    std::tm utc_tm{};
#if defined(_WIN32)
    gmtime_s(&utc_tm, &raw);
#else
    gmtime_r(&raw, &utc_tm);
#endif
    char buf[32]{};
    if (std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &utc_tm) == 0) {
        return "1970-01-01T00:00:00Z";
    }
    return std::string(buf);
}

std::string to_lower_ascii(std::string_view sv) {
    std::string out(sv);
    for (char& ch : out) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return out;
}

bool is_sensitive_field_path(std::string_view path) {
    const std::string lower = to_lower_ascii(path);
    static constexpr std::string_view kSensitiveTerms[] = {
        "password", "passwd", "secret", "token", "api_key", "apikey",
        "ssn",      "credit_card", "card_number", "cvv", "private_key",
    };
    for (const std::string_view term : kSensitiveTerms) {
        if (lower.find(term) != std::string::npos) {
            return true;
        }
    }
    return false;
}

std::string canonical_distinct_token(const nlohmann::json& val) {
    if (val.is_null()) {
        return "null";
    }
    if (val.is_boolean()) {
        return val.get<bool>() ? "b:true" : "b:false";
    }
    if (val.is_number_integer() || val.is_number_unsigned()) {
        return "i:" + val.dump();
    }
    if (val.is_number_float()) {
        return "f:" + val.dump();
    }
    if (val.is_string()) {
        const std::string& s = val.get_ref<const std::string&>();
        return "s:" + (s.size() > 64 ? s.substr(0, 64) : s);
    }
    if (val.is_array()) {
        return "a:" + std::to_string(val.size());
    }
    return "o:" + std::to_string(val.size());
}

std::optional<std::string> make_safe_sample(const std::string& path, const nlohmann::json& val,
                                            SamplePolicy policy) {
    if (policy == SamplePolicy::None || val.is_object() || val.is_array()) {
        return std::nullopt;
    }
    if (is_sensitive_field_path(path)) {
        return std::string("[REDACTED]");
    }
    if (val.is_null()) {
        return std::string("null");
    }
    if (val.is_string()) {
        std::string s = val.get<std::string>();
        if (s.size() > 48) {
            s.resize(45);
            s += "...";
        }
        return s;
    }
    return val.dump();
}

const nlohmann::json* resolve_dot_path(const nlohmann::json& doc, std::string_view path) {
    if (!doc.is_object() || path.empty()) {
        return nullptr;
    }
    const nlohmann::json* curr = &doc;
    std::size_t pos = 0;
    while (pos < path.size()) {
        const std::size_t dot = path.find('.', pos);
        const std::string_view seg =
            (dot == std::string_view::npos) ? path.substr(pos) : path.substr(pos, dot - pos);
        if (seg.empty() || !curr->is_object()) {
            return nullptr;
        }
        const auto it = curr->find(std::string(seg));
        if (it == curr->end()) {
            return nullptr;
        }
        curr = &(*it);
        if (dot == std::string_view::npos) {
            return curr;
        }
        pos = dot + 1;
    }
    return nullptr;
}

bool is_email_local_char(char ch) noexcept {
    const unsigned char u = static_cast<unsigned char>(ch);
    return std::isalnum(u) != 0 || ch == '.' || ch == '_' || ch == '+' || ch == '-';
}

bool is_email_domain_char(char ch) noexcept {
    const unsigned char u = static_cast<unsigned char>(ch);
    return std::isalnum(u) != 0 || ch == '-';
}

}  // namespace

Result<SchemaValueType> parse_schema_value_type(std::string_view text) {
    const std::string lower = to_lower_ascii(text);
    if (lower == "null") {
        return SchemaValueType::Null;
    }
    if (lower == "boolean" || lower == "bool") {
        return SchemaValueType::Boolean;
    }
    if (lower == "integer" || lower == "int") {
        return SchemaValueType::Integer;
    }
    if (lower == "float" || lower == "double" || lower == "number") {
        return SchemaValueType::Float;
    }
    if (lower == "string") {
        return SchemaValueType::String;
    }
    if (lower == "array") {
        return SchemaValueType::Array;
    }
    if (lower == "object") {
        return SchemaValueType::Object;
    }
    return make_error(ErrorCode::InvalidSchemaRule, "Unsupported schema value type",
                      std::string(text));
}

Result<ValidationMode> parse_validation_mode(std::string_view text) {
    const std::string lower = to_lower_ascii(text);
    if (lower == "off") {
        return ValidationMode::Off;
    }
    if (lower == "warn") {
        return ValidationMode::Warn;
    }
    if (lower == "reject") {
        return ValidationMode::Reject;
    }
    return make_error(ErrorCode::InvalidSchemaRule, "Unsupported validation mode",
                      std::string(text));
}

Result<SamplePolicy> parse_sample_policy(std::string_view text) {
    const std::string lower = to_lower_ascii(text);
    if (lower == "none") {
        return SamplePolicy::None;
    }
    if (lower == "redacted_preview" || lower == "redacted") {
        return SamplePolicy::RedactedPreview;
    }
    return make_error(ErrorCode::InvalidSchemaRule, "Unsupported sample policy", std::string(text));
}

nlohmann::json DriftEvent::to_json() const {
    return {
        {"schema_version", schema_version},
        {"category", std::string(to_string(category))},
        {"field_path", field_path},
        {"details", details},
        {"timestamp", timestamp},
    };
}

bool FieldObservation::is_mixed_type() const noexcept {
    std::size_t non_null_types = 0;
    for (const auto& [t, cnt] : type_counts) {
        if (cnt > 0 && t != SchemaValueType::Null) {
            ++non_null_types;
        }
    }
    return non_null_types > 1;
}

nlohmann::json FieldObservation::to_json(std::uint64_t total_docs) const {
    nlohmann::json types_json = nlohmann::json::object();
    for (const auto& [t, cnt] : type_counts) {
        if (cnt > 0) {
            types_json[std::string(to_string(t))] = cnt;
        }
    }
    nlohmann::json elem_json = nlohmann::json::object();
    for (const auto& [t, cnt] : array_element_type_counts) {
        if (cnt > 0) {
            elem_json[std::string(to_string(t))] = cnt;
        }
    }
    return {
        {"field_path", field_path},
        {"presence_count", presence_count},
        {"missing_count", missing_count(total_docs)},
        {"null_count", null_count},
        {"mixed_type", is_mixed_type()},
        {"types", std::move(types_json)},
        {"array_element_types", std::move(elem_json)},
        {"heterogeneous_array_count", heterogeneous_array_count},
        {"distinct_estimate", distinct_estimate()},
        {"distinct_truncated", distinct_truncated},
        {"first_seen", first_seen_ts},
        {"last_seen", last_seen_ts},
        {"sample_values", sample_values},
    };
}

bool ObservedSchema::has_structural_parity(const ObservedSchema& other) const noexcept {
    if (document_count != other.document_count || fields.size() != other.fields.size()) {
        return false;
    }
    for (const auto& [path, lhs] : fields) {
        const auto it = other.fields.find(path);
        if (it == other.fields.end()) {
            return false;
        }
        const FieldObservation& rhs = it->second;
        if (lhs.presence_count != rhs.presence_count || lhs.null_count != rhs.null_count ||
            lhs.heterogeneous_array_count != rhs.heterogeneous_array_count ||
            lhs.type_counts != rhs.type_counts ||
            lhs.array_element_type_counts != rhs.array_element_type_counts ||
            lhs.distinct_refcounts.size() != rhs.distinct_refcounts.size()) {
            return false;
        }
    }
    return true;
}

nlohmann::json ObservedSchema::to_json() const {
    nlohmann::json fields_json = nlohmann::json::object();
    for (const auto& [path, obs] : fields) {
        fields_json[path] = obs.to_json(document_count);
    }
    return {
        {"schema_version", schema_version},
        {"document_count", document_count},
        {"sample_policy", std::string(to_string(sample_policy))},
        {"sampled", sampled},
        {"sample_size", sample_size},
        {"confidence", confidence},
        {"fields", std::move(fields_json)},
    };
}

Status FieldRule::validate_definition() const {
    if (field_path.empty()) {
        return make_error(ErrorCode::InvalidSchemaRule, "Field rule path must not be empty");
    }
    if (min_value.has_value() && max_value.has_value() && *min_value > *max_value) {
        return make_error(ErrorCode::InvalidSchemaRule,
                          "Field rule min_value exceeds max_value", field_path);
    }
    if (min_length.has_value() && max_length.has_value() && *min_length > *max_length) {
        return make_error(ErrorCode::InvalidSchemaRule,
                          "Field rule min_length exceeds max_length", field_path);
    }
    if (format.has_value() && *format != "email") {
        return make_error(ErrorCode::InvalidSchemaRule,
                          "Unsupported schema format constraint (supported: 'email')", *format);
    }
    return Status::success();
}

nlohmann::json FieldRule::to_json() const {
    nlohmann::json out = {
        {"field_path", field_path},
        {"required", required},
        {"nullable", nullable},
        {"allow_int_to_float", allow_int_to_float},
    };
    if (expected_type.has_value()) {
        out["type"] = std::string(to_string(*expected_type));
    }
    if (min_value.has_value()) {
        out["min"] = *min_value;
    }
    if (max_value.has_value()) {
        out["max"] = *max_value;
    }
    if (min_length.has_value()) {
        out["min_length"] = *min_length;
    }
    if (max_length.has_value()) {
        out["max_length"] = *max_length;
    }
    if (!enum_values.empty()) {
        out["enum"] = enum_values;
    }
    if (format.has_value()) {
        out["format"] = *format;
    }
    return out;
}

Result<FieldRule> FieldRule::from_json(const nlohmann::json& j) {
    if (!j.is_object() || !j.contains("field_path") || !j["field_path"].is_string()) {
        return make_error(ErrorCode::InvalidSchemaRule,
                          "Field rule must be an object with string 'field_path'");
    }
    FieldRule rule;
    rule.field_path = j["field_path"].get<std::string>();
    if (j.contains("required")) {
        if (!j["required"].is_boolean()) {
            return make_error(ErrorCode::InvalidSchemaRule, "'required' must be boolean");
        }
        rule.required = j["required"].get<bool>();
    }
    if (j.contains("nullable")) {
        if (!j["nullable"].is_boolean()) {
            return make_error(ErrorCode::InvalidSchemaRule, "'nullable' must be boolean");
        }
        rule.nullable = j["nullable"].get<bool>();
    }
    if (j.contains("allow_int_to_float")) {
        if (!j["allow_int_to_float"].is_boolean()) {
            return make_error(ErrorCode::InvalidSchemaRule, "'allow_int_to_float' must be boolean");
        }
        rule.allow_int_to_float = j["allow_int_to_float"].get<bool>();
    }
    if (j.contains("type")) {
        if (!j["type"].is_string()) {
            return make_error(ErrorCode::InvalidSchemaRule, "'type' must be string");
        }
        auto t_res = parse_schema_value_type(j["type"].get<std::string>());
        if (!t_res.ok()) {
            return t_res.error();
        }
        rule.expected_type = t_res.value();
    }
    if (j.contains("min")) {
        if (!j["min"].is_number()) {
            return make_error(ErrorCode::InvalidSchemaRule, "'min' must be numeric");
        }
        rule.min_value = j["min"].get<double>();
    }
    if (j.contains("max")) {
        if (!j["max"].is_number()) {
            return make_error(ErrorCode::InvalidSchemaRule, "'max' must be numeric");
        }
        rule.max_value = j["max"].get<double>();
    }
    if (j.contains("min_length")) {
        if (!(j["min_length"].is_number_integer() || j["min_length"].is_number_unsigned()) ||
            j["min_length"].get<std::int64_t>() < 0) {
            return make_error(ErrorCode::InvalidSchemaRule,
                              "'min_length' must be a non-negative integer");
        }
        rule.min_length = static_cast<std::size_t>(j["min_length"].get<std::uint64_t>());
    }
    if (j.contains("max_length")) {
        if (!(j["max_length"].is_number_integer() || j["max_length"].is_number_unsigned()) ||
            j["max_length"].get<std::int64_t>() < 0) {
            return make_error(ErrorCode::InvalidSchemaRule,
                              "'max_length' must be a non-negative integer");
        }
        rule.max_length = static_cast<std::size_t>(j["max_length"].get<std::uint64_t>());
    }
    if (j.contains("enum")) {
        if (!j["enum"].is_array()) {
            return make_error(ErrorCode::InvalidSchemaRule, "'enum' must be an array");
        }
        rule.enum_values = j["enum"].get<std::vector<nlohmann::json>>();
    }
    if (j.contains("format")) {
        if (!j["format"].is_string()) {
            return make_error(ErrorCode::InvalidSchemaRule, "'format' must be string");
        }
        rule.format = j["format"].get<std::string>();
    }

    const Status valid = rule.validate_definition();
    if (!valid.ok()) {
        return valid.error();
    }
    return rule;
}

Status EnforcedSchema::validate_definition() const {
    for (const auto& [path, rule] : rules) {
        if (path != rule.field_path) {
            return make_error(ErrorCode::InvalidSchemaRule,
                              "Enforced rule map key disagrees with rule.field_path", path);
        }
        const Status st = rule.validate_definition();
        if (!st.ok()) {
            return st;
        }
    }
    return Status::success();
}

nlohmann::json EnforcedSchema::to_json() const {
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& [path, rule] : rules) {
        (void)path;
        arr.push_back(rule.to_json());
    }
    return {
        {"mode", std::string(to_string(mode))},
        {"rules", std::move(arr)},
    };
}

Result<EnforcedSchema> EnforcedSchema::from_json(const nlohmann::json& j) {
    if (!j.is_object()) {
        return make_error(ErrorCode::InvalidSchemaRule, "Enforced schema must be a JSON object");
    }
    EnforcedSchema schema;
    if (j.contains("mode")) {
        if (!j["mode"].is_string()) {
            return make_error(ErrorCode::InvalidSchemaRule, "'mode' must be a string");
        }
        auto mode_res = parse_validation_mode(j["mode"].get<std::string>());
        if (!mode_res.ok()) {
            return mode_res.error();
        }
        schema.mode = mode_res.value();
    }
    if (j.contains("rules")) {
        if (!j["rules"].is_array()) {
            return make_error(ErrorCode::InvalidSchemaRule, "'rules' must be an array");
        }
        for (const auto& rj : j["rules"]) {
            auto r_res = FieldRule::from_json(rj);
            if (!r_res.ok()) {
                return r_res.error();
            }
            schema.rules.emplace(r_res.value().field_path, std::move(r_res.value()));
        }
    }
    return schema;
}

nlohmann::json ValidationIssue::to_json() const {
    return {
        {"field_path", field_path},
        {"rule", rule},
        {"message", message},
    };
}

nlohmann::json ValidationReport::to_json() const {
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& issue : issues) {
        arr.push_back(issue.to_json());
    }
    return {
        {"mode", std::string(to_string(mode))},
        {"valid", valid},
        {"issues", std::move(arr)},
    };
}

std::string ValidationReport::format_summary() const {
    std::ostringstream out;
    for (std::size_t i = 0; i < issues.size(); ++i) {
        if (i > 0) {
            out << "; ";
        }
        out << issues[i].field_path << " [" << issues[i].rule << "]: " << issues[i].message;
    }
    return out.str();
}

nlohmann::json SchemaPreviewResult::to_json() const {
    nlohmann::json drift_arr = nlohmann::json::array();
    for (const auto& ev : predicted_drift) {
        drift_arr.push_back(ev.to_json());
    }
    nlohmann::json err_arr = nlohmann::json::array();
    for (const auto& iss : sample_errors) {
        err_arr.push_back(iss.to_json());
    }
    return {
        {"sample_count", sample_count},
        {"proposed_schema", proposed_schema.to_json()},
        {"predicted_drift", std::move(drift_arr)},
        {"validation",
         {
             {"mode", std::string(to_string(validation_mode))},
             {"valid_count", valid_count},
             {"invalid_count", invalid_count},
             {"sample_errors", std::move(err_arr)},
         }},
    };
}

SchemaValueType SchemaRegistry::classify_json_value(const nlohmann::json& val) noexcept {
    if (val.is_null()) {
        return SchemaValueType::Null;
    }
    if (val.is_boolean()) {
        return SchemaValueType::Boolean;
    }
    if (val.is_number_integer() || val.is_number_unsigned()) {
        return SchemaValueType::Integer;
    }
    if (val.is_number_float()) {
        return SchemaValueType::Float;
    }
    if (val.is_string()) {
        return SchemaValueType::String;
    }
    if (val.is_array()) {
        return SchemaValueType::Array;
    }
    return SchemaValueType::Object;
}

bool SchemaRegistry::is_valid_email_format(std::string_view value) noexcept {
    if (value.empty() || value.size() > 254) {
        return false;
    }
    const std::size_t at = value.find('@');
    if (at == std::string_view::npos || at == 0 || at + 1 >= value.size() ||
        value.find('@', at + 1) != std::string_view::npos) {
        return false;
    }
    const std::string_view local = value.substr(0, at);
    const std::string_view domain = value.substr(at + 1);
    if (local.size() > 64 || local.front() == '.' || local.back() == '.') {
        return false;
    }
    for (std::size_t i = 0; i < local.size(); ++i) {
        if (!is_email_local_char(local[i])) {
            return false;
        }
        if (local[i] == '.' && i + 1 < local.size() && local[i + 1] == '.') {
            return false;
        }
    }

    const std::size_t dot = domain.find('.');
    if (dot == std::string_view::npos || domain.front() == '.' || domain.back() == '.') {
        return false;
    }
    std::size_t label_start = 0;
    std::size_t label_len = 0;
    for (std::size_t i = 0; i <= domain.size(); ++i) {
        if (i == domain.size() || domain[i] == '.') {
            const std::string_view label = domain.substr(label_start, i - label_start);
            if (label.empty() || label.size() > 63 || label.front() == '-' || label.back() == '-') {
                return false;
            }
            label_len = label.size();
            label_start = i + 1;
        } else if (!is_email_domain_char(domain[i])) {
            return false;
        }
    }
    return label_len >= 2;
}

Status SchemaRegistry::set_enforced_schema(EnforcedSchema schema) {
    const Status st = schema.validate_definition();
    if (!st.ok()) {
        return st;
    }
    enforced_ = std::move(schema);
    return Status::success();
}

Status SchemaRegistry::set_validation_mode(ValidationMode mode) noexcept {
    enforced_.mode = mode;
    return Status::success();
}

void SchemaRegistry::set_sample_policy(SamplePolicy policy) noexcept {
    observed_.sample_policy = policy;
    if (policy == SamplePolicy::None) {
        for (auto& [path, obs] : observed_.fields) {
            (void)path;
            obs.sample_values.clear();
        }
    }
}

void SchemaRegistry::restore_schema_version(std::uint64_t version) noexcept {
    if (version > observed_.schema_version) {
        observed_.schema_version = version;
    }
}

void SchemaRegistry::extract_doc_facts(const nlohmann::json& node, const std::string& prefix,
                                       SamplePolicy policy, DocObservationMap& out) {
    if (!node.is_object()) {
        return;
    }
    for (auto it = node.begin(); it != node.end(); ++it) {
        const std::string path = prefix.empty() ? it.key() : (prefix + "." + it.key());
        const nlohmann::json& val = it.value();
        DocFieldFact& fact = out[path];
        const SchemaValueType vtype = classify_json_value(val);
        fact.types.insert(vtype);
        if (vtype == SchemaValueType::Null) {
            fact.has_null = true;
        } else {
            fact.distinct_tokens.insert(canonical_distinct_token(val));
            const auto sample = make_safe_sample(path, val, policy);
            if (sample.has_value() && fact.safe_samples.size() < FieldObservation::kMaxSampleValues) {
                if (std::find(fact.safe_samples.begin(), fact.safe_samples.end(), *sample) ==
                    fact.safe_samples.end()) {
                    fact.safe_samples.push_back(*sample);
                }
            }
        }

        if (val.is_object()) {
            extract_doc_facts(val, path, policy, out);
        } else if (val.is_array()) {
            std::set<SchemaValueType> distinct_elem_types;
            for (const auto& elem : val) {
                const SchemaValueType et = classify_json_value(elem);
                fact.array_elements[et] += 1ULL;
                distinct_elem_types.insert(et);
                if (elem.is_object()) {
                    extract_doc_facts(elem, path + "[]", policy, out);
                }
            }
            if (distinct_elem_types.size() > 1) {
                fact.has_heterogeneous_array = true;
            }
        }
    }
}

void SchemaRegistry::apply_doc_delta(ObservedSchema& target, const DocObservationMap& facts,
                                     int sign, std::string_view ts) {
    if (sign > 0) {
        ++target.document_count;
        if (!target.sampled) {
            target.sample_size = target.document_count;
        }
    } else if (sign < 0 && target.document_count > 0) {
        --target.document_count;
        if (!target.sampled) {
            target.sample_size = target.document_count;
        }
    }

    for (const auto& [path, fact] : facts) {
        if (sign > 0) {
            auto [it, inserted] = target.fields.try_emplace(path);
            FieldObservation& obs = it->second;
            if (inserted) {
                obs.field_path = path;
                obs.first_seen_ts = std::string(ts);
            }
            obs.last_seen_ts = std::string(ts);
            ++obs.presence_count;
            if (fact.has_null) {
                ++obs.null_count;
            }
            if (fact.has_heterogeneous_array) {
                ++obs.heterogeneous_array_count;
            }
            for (const SchemaValueType t : fact.types) {
                obs.type_counts[t] += 1ULL;
            }
            for (const auto& [et, cnt] : fact.array_elements) {
                obs.array_element_type_counts[et] += cnt;
            }
            for (const auto& tok : fact.distinct_tokens) {
                auto dist_it = obs.distinct_refcounts.find(tok);
                if (dist_it != obs.distinct_refcounts.end()) {
                    ++dist_it->second;
                } else if (obs.distinct_refcounts.size() < FieldObservation::kMaxTrackedDistinct) {
                    obs.distinct_refcounts.emplace(tok, 1ULL);
                } else {
                    obs.distinct_truncated = true;
                }
            }
            if (target.sample_policy == SamplePolicy::RedactedPreview) {
                for (const auto& s : fact.safe_samples) {
                    if (obs.sample_values.size() >= FieldObservation::kMaxSampleValues) {
                        break;
                    }
                    if (std::find(obs.sample_values.begin(), obs.sample_values.end(), s) ==
                        obs.sample_values.end()) {
                        obs.sample_values.push_back(s);
                    }
                }
            }
        } else if (sign < 0) {
            const auto it = target.fields.find(path);
            if (it == target.fields.end()) {
                continue;
            }
            FieldObservation& obs = it->second;
            if (obs.presence_count > 0) {
                --obs.presence_count;
            }
            if (fact.has_null && obs.null_count > 0) {
                --obs.null_count;
            }
            if (fact.has_heterogeneous_array && obs.heterogeneous_array_count > 0) {
                --obs.heterogeneous_array_count;
            }
            for (const SchemaValueType t : fact.types) {
                auto tc = obs.type_counts.find(t);
                if (tc != obs.type_counts.end()) {
                    if (tc->second <= 1ULL) {
                        obs.type_counts.erase(tc);
                    } else {
                        --tc->second;
                    }
                }
            }
            for (const auto& [et, cnt] : fact.array_elements) {
                auto ac = obs.array_element_type_counts.find(et);
                if (ac != obs.array_element_type_counts.end()) {
                    if (ac->second <= cnt) {
                        obs.array_element_type_counts.erase(ac);
                    } else {
                        ac->second -= cnt;
                    }
                }
            }
            for (const auto& tok : fact.distinct_tokens) {
                auto dist_it = obs.distinct_refcounts.find(tok);
                if (dist_it != obs.distinct_refcounts.end()) {
                    if (dist_it->second <= 1ULL) {
                        obs.distinct_refcounts.erase(dist_it);
                    } else {
                        --dist_it->second;
                    }
                }
            }
            if (obs.presence_count == 0) {
                target.fields.erase(it);
            }
        }
    }
}

void SchemaRegistry::record_drift(DriftCategory cat, std::string path, std::string details,
                                  std::string_view ts, bool& bumped_version) {
    if (!bumped_version) {
        ++observed_.schema_version;
        bumped_version = true;
    }
    if (drift_events_.size() >= kMaxDriftHistory) {
        drift_events_.erase(drift_events_.begin());
    }
    drift_events_.push_back(DriftEvent{
        observed_.schema_version,
        cat,
        std::move(path),
        std::move(details),
        std::string(ts),
    });
}

namespace {

struct CompactFieldShape {
    std::uint16_t type_mask{0};
    std::uint16_t array_elem_mask{0};
    bool nullable_or_optional{false};
    bool hetero_array{false};
};

using CompactShapeSnapshot = std::map<std::string, CompactFieldShape>;

CompactShapeSnapshot capture_shape(const ObservedSchema& obs_schema) {
    CompactShapeSnapshot snap;
    for (const auto& [path, obs] : obs_schema.fields) {
        CompactFieldShape fs;
        for (const auto& [t, cnt] : obs.type_counts) {
            if (cnt > 0) {
                fs.type_mask |= static_cast<std::uint16_t>(1U << static_cast<unsigned>(t));
            }
        }
        for (const auto& [et, cnt] : obs.array_element_type_counts) {
            if (cnt > 0) {
                fs.array_elem_mask |= static_cast<std::uint16_t>(1U << static_cast<unsigned>(et));
            }
        }
        fs.nullable_or_optional =
            (obs.null_count > 0) || (obs_schema.document_count > obs.presence_count);
        fs.hetero_array = (obs.heterogeneous_array_count > 0);
        snap.emplace(path, fs);
    }
    return snap;
}

std::string format_type_mask(std::uint16_t mask) {
    std::string out;
    for (int i = 0; i <= static_cast<int>(SchemaValueType::Object); ++i) {
        if ((mask & (1U << i)) != 0U) {
            if (!out.empty()) {
                out += "|";
            }
            out += to_string(static_cast<SchemaValueType>(i));
        }
    }
    return out;
}

void emit_shape_drift(const CompactShapeSnapshot& before, const ObservedSchema& after,
                      std::string_view ts,
                      const std::function<void(DriftCategory, std::string, std::string)>& emit) {
    for (const auto& [path, new_obs] : after.fields) {
        std::uint16_t new_type_mask = 0;
        for (const auto& [t, cnt] : new_obs.type_counts) {
            if (cnt > 0) {
                new_type_mask |= static_cast<std::uint16_t>(1U << static_cast<unsigned>(t));
            }
        }
        std::uint16_t new_arr_mask = 0;
        for (const auto& [et, cnt] : new_obs.array_element_type_counts) {
            if (cnt > 0) {
                new_arr_mask |= static_cast<std::uint16_t>(1U << static_cast<unsigned>(et));
            }
        }
        const bool new_nullable =
            (new_obs.null_count > 0) || (after.document_count > new_obs.presence_count);
        const bool new_hetero = (new_obs.heterogeneous_array_count > 0);

        const auto old_it = before.find(path);
        if (old_it == before.end()) {
            emit(DriftCategory::NewField, path,
                 "Observed new field with type(s): " + format_type_mask(new_type_mask));
            const std::size_t dot = path.rfind('.');
            if (dot != std::string::npos) {
                const std::string parent = path.substr(0, dot);
                if (before.contains(parent)) {
                    emit(DriftCategory::NestedStructureChange, parent,
                         "Added nested child field '" + path + "'");
                }
            }
            continue;
        }

        const CompactFieldShape& old_fs = old_it->second;
        if (old_fs.type_mask != new_type_mask) {
            const std::uint16_t obj_bit =
                static_cast<std::uint16_t>(1U << static_cast<unsigned>(SchemaValueType::Object));
            if ((old_fs.type_mask & obj_bit) != (new_type_mask & obj_bit)) {
                emit(DriftCategory::NestedStructureChange, path,
                     "Field nested object structure changed");
            }
            emit(DriftCategory::TypeChange, path,
                 "Observed types updated to: " + format_type_mask(new_type_mask));
        }

        if (old_fs.array_elem_mask != new_arr_mask || (!old_fs.hetero_array && new_hetero)) {
            emit(DriftCategory::ArrayElementTypeChange, path,
                 new_hetero ? "Array element types changed (heterogeneous elements observed)"
                            : "Array element types changed");
        }

        if (old_fs.nullable_or_optional != new_nullable) {
            emit(DriftCategory::NullabilityChange, path,
                 new_nullable ? "Field became nullable or optional"
                              : "Field became consistently present and non-null");
        }
    }

    for (const auto& [path, old_fs] : before) {
        (void)old_fs;
        if (!after.fields.contains(path)) {
            emit(DriftCategory::FieldNoLongerObserved, path,
                 "Field is no longer observed in any document");
        }
    }
    (void)ts;
}

}  // namespace

void SchemaRegistry::compare_and_emit_drift(const ObservedSchema& before,
                                            const ObservedSchema& after, std::string_view ts) {
    bool bumped = false;
    emit_shape_drift(capture_shape(before), after, ts,
                     [&](DriftCategory cat, std::string path, std::string details) {
                         record_drift(cat, std::move(path), std::move(details), ts, bumped);
                     });
}

void SchemaRegistry::observe_insert(const nlohmann::json& doc) {
    const std::string ts = current_utc_timestamp();
    const CompactShapeSnapshot before = capture_shape(observed_);
    DocObservationMap facts;
    extract_doc_facts(doc, "", observed_.sample_policy, facts);
    apply_doc_delta(observed_, facts, +1, ts);
    bool bumped = false;
    emit_shape_drift(before, observed_, ts,
                     [&](DriftCategory cat, std::string path, std::string details) {
                         record_drift(cat, std::move(path), std::move(details), ts, bumped);
                     });
}

void SchemaRegistry::observe_update(const nlohmann::json& old_doc, const nlohmann::json& new_doc) {
    const std::string ts = current_utc_timestamp();
    const CompactShapeSnapshot before = capture_shape(observed_);
    DocObservationMap old_facts;
    DocObservationMap new_facts;
    extract_doc_facts(old_doc, "", observed_.sample_policy, old_facts);
    extract_doc_facts(new_doc, "", observed_.sample_policy, new_facts);
    apply_doc_delta(observed_, old_facts, -1, ts);
    apply_doc_delta(observed_, new_facts, +1, ts);
    bool bumped = false;
    emit_shape_drift(before, observed_, ts,
                     [&](DriftCategory cat, std::string path, std::string details) {
                         record_drift(cat, std::move(path), std::move(details), ts, bumped);
                     });
}

void SchemaRegistry::observe_delete(const nlohmann::json& old_doc) {
    const std::string ts = current_utc_timestamp();
    const CompactShapeSnapshot before = capture_shape(observed_);
    DocObservationMap old_facts;
    extract_doc_facts(old_doc, "", observed_.sample_policy, old_facts);
    apply_doc_delta(observed_, old_facts, -1, ts);
    bool bumped = false;
    emit_shape_drift(before, observed_, ts,
                     [&](DriftCategory cat, std::string path, std::string details) {
                         record_drift(cat, std::move(path), std::move(details), ts, bumped);
                     });
}

void SchemaRegistry::recompute(const std::vector<nlohmann::json>& docs, std::size_t sample_limit,
                               bool preserve_version_on_identical) {
    const std::string ts = current_utc_timestamp();
    const ObservedSchema previous = observed_;

    ObservedSchema fresh;
    fresh.schema_version = previous.schema_version;
    fresh.sample_policy = previous.sample_policy;

    if (sample_limit > 0 && docs.size() > sample_limit) {
        fresh.sampled = true;
        fresh.confidence = static_cast<double>(sample_limit) / static_cast<double>(docs.size());
        for (std::size_t i = 0; i < sample_limit; ++i) {
            const std::size_t idx = (i * docs.size()) / sample_limit;
            DocObservationMap facts;
            extract_doc_facts(docs[idx], "", fresh.sample_policy, facts);
            apply_doc_delta(fresh, facts, +1, ts);
        }
        fresh.sample_size = sample_limit;
        fresh.document_count = docs.size();
    } else {
        fresh.sampled = false;
        fresh.confidence = 1.0;
        for (const auto& doc : docs) {
            DocObservationMap facts;
            extract_doc_facts(doc, "", fresh.sample_policy, facts);
            apply_doc_delta(fresh, facts, +1, ts);
        }
        fresh.sample_size = docs.size();
    }

    // Preserve historical first_seen_ts when fields already existed.
    for (auto& [path, obs] : fresh.fields) {
        const auto prev_it = previous.fields.find(path);
        if (prev_it != previous.fields.end() && !prev_it->second.first_seen_ts.empty()) {
            obs.first_seen_ts = prev_it->second.first_seen_ts;
        }
    }

    observed_ = std::move(fresh);
    if (preserve_version_on_identical && previous.has_structural_parity(observed_)) {
        return;
    }
    if (previous.document_count > 0 || !observed_.fields.empty()) {
        compare_and_emit_drift(previous, observed_, ts);
    }
}

void SchemaRegistry::reset_observations() {
    const SamplePolicy policy = observed_.sample_policy;
    observed_ = ObservedSchema{};
    observed_.sample_policy = policy;
    drift_events_.clear();
}

ValidationReport SchemaRegistry::validate_document(const nlohmann::json& doc) const {
    ValidationReport report;
    report.mode = enforced_.mode;

    if (!doc.is_object()) {
        report.valid = false;
        report.issues.push_back(ValidationIssue{"$", "object", "Document root must be a JSON object"});
        return report;
    }

    for (const auto& [path, rule] : enforced_.rules) {
        const nlohmann::json* val = resolve_dot_path(doc, path);
        if (val == nullptr) {
            if (rule.required) {
                report.issues.push_back(ValidationIssue{
                    path, "required", "Required field '" + path + "' is missing"});
            }
            continue;
        }

        if (val->is_null()) {
            if (!rule.nullable && (rule.required || rule.expected_type.has_value())) {
                if (!rule.expected_type.has_value() ||
                    *rule.expected_type != SchemaValueType::Null) {
                    report.issues.push_back(ValidationIssue{
                        path, "nullable", "Field '" + path + "' cannot be null"});
                }
            }
            continue;
        }

        const SchemaValueType actual_type = classify_json_value(*val);
        if (rule.expected_type.has_value()) {
            bool type_ok = (actual_type == *rule.expected_type);
            if (!type_ok && *rule.expected_type == SchemaValueType::Float &&
                actual_type == SchemaValueType::Integer && rule.allow_int_to_float) {
                type_ok = true;
            }
            if (!type_ok) {
                report.issues.push_back(ValidationIssue{
                    path,
                    "type",
                    "Expected type '" + std::string(to_string(*rule.expected_type)) +
                        "' but got '" + std::string(to_string(actual_type)) + "'",
                });
                continue;
            }
        }

        if (rule.min_value.has_value() || rule.max_value.has_value()) {
            if (!val->is_number()) {
                report.issues.push_back(ValidationIssue{
                    path, "range", "Numeric min/max rule requires a numeric value"});
            } else {
                const double num = val->get<double>();
                if (rule.min_value.has_value() && num < *rule.min_value) {
                    report.issues.push_back(ValidationIssue{
                        path, "min", "Value is less than minimum " + std::to_string(*rule.min_value)});
                }
                if (rule.max_value.has_value() && num > *rule.max_value) {
                    report.issues.push_back(ValidationIssue{
                        path, "max", "Value exceeds maximum " + std::to_string(*rule.max_value)});
                }
            }
        }

        if (rule.min_length.has_value() || rule.max_length.has_value()) {
            if (!val->is_string() && !val->is_array()) {
                report.issues.push_back(ValidationIssue{
                    path, "length", "Length constraint requires a string or array"});
            } else {
                const std::size_t len =
                    val->is_string() ? val->get_ref<const std::string&>().size() : val->size();
                if (rule.min_length.has_value() && len < *rule.min_length) {
                    report.issues.push_back(ValidationIssue{
                        path, "min_length",
                        "Length " + std::to_string(len) + " is less than " +
                            std::to_string(*rule.min_length)});
                }
                if (rule.max_length.has_value() && len > *rule.max_length) {
                    report.issues.push_back(ValidationIssue{
                        path, "max_length",
                        "Length " + std::to_string(len) + " exceeds " +
                            std::to_string(*rule.max_length)});
                }
            }
        }

        if (!rule.enum_values.empty()) {
            const bool matched =
                std::find(rule.enum_values.begin(), rule.enum_values.end(), *val) !=
                rule.enum_values.end();
            if (!matched) {
                report.issues.push_back(ValidationIssue{
                    path, "enum", "Value is not in allowed enum set"});
            }
        }

        if (rule.format.has_value() && *rule.format == "email") {
            if (!val->is_string() || !is_valid_email_format(val->get_ref<const std::string&>())) {
                report.issues.push_back(ValidationIssue{
                    path, "format", "Value does not match deterministic email format"});
            }
        }
    }

    report.valid = report.issues.empty();
    return report;
}

Result<ValidationReport> SchemaRegistry::check_write(const nlohmann::json& doc) const {
    if (enforced_.mode == ValidationMode::Off) {
        ValidationReport ok_rep;
        ok_rep.mode = ValidationMode::Off;
        ok_rep.valid = true;
        return ok_rep;
    }

    ValidationReport report = validate_document(doc);
    if (!report.valid && enforced_.mode == ValidationMode::Reject) {
        return make_error(ErrorCode::SchemaValidationFailed, "Document failed enforced schema rules",
                          report.format_summary());
    }
    return report;
}

SchemaPreviewResult SchemaRegistry::preview_candidates(
    const std::vector<nlohmann::json>& candidates) const {
    SchemaPreviewResult out;
    out.sample_count = candidates.size();
    out.validation_mode = enforced_.mode;

    // 1. Standalone sample schema inference
    SchemaRegistry sample_only;
    sample_only.set_sample_policy(observed_.sample_policy);
    sample_only.recompute(candidates, 0, true);
    out.proposed_schema = sample_only.observed();

    // 2. Non-mutating shadow simulation for drift prediction & rule validation
    SchemaRegistry shadow = *this;
    shadow.drift_events_.clear();
    static constexpr std::size_t kMaxPreviewErrors = 25;
    for (const auto& doc : candidates) {
        if (enforced_.mode != ValidationMode::Off) {
            const ValidationReport rep = validate_document(doc);
            if (rep.valid) {
                ++out.valid_count;
            } else {
                ++out.invalid_count;
                for (const auto& iss : rep.issues) {
                    if (out.sample_errors.size() >= kMaxPreviewErrors) {
                        break;
                    }
                    out.sample_errors.push_back(iss);
                }
            }
        } else {
            ++out.valid_count;
        }
        shadow.observe_insert(doc);
    }
    out.predicted_drift = std::move(shadow.drift_events_);
    return out;
}

}  // namespace nexus
