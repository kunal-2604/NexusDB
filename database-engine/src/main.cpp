#include "nexus/database.hpp"
#include "nexus/version.hpp"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace {

void print_usage() {
    std::cout
        << nexus::format_version_banner() << "\n"
        << "Usage:\n"
        << "  nexus_db [--version]\n"
        << "  nexus_db --db <dir> init <db_name>\n"
        << "  nexus_db --db <dir> create-collection <col>\n"
        << "  nexus_db --db <dir> drop-collection <col>\n"
        << "  nexus_db --db <dir> list-collections\n"
        << "  nexus_db --db <dir> insert <col> <json_object>\n"
        << "  nexus_db --db <dir> get <col> <id>\n"
        << "  nexus_db --db <dir> update <col> <id> <json_patch>\n"
        << "  nexus_db --db <dir> delete <col> <id>\n"
        << "  nexus_db --db <dir> scan <col>\n"
        << "  nexus_db --db <dir> create-index <col> <idx_name> <field> <hash|btree> [unique]\n"
        << "  nexus_db --db <dir> drop-index <col> <idx_name>\n"
        << "  nexus_db --db <dir> list-indexes <col>\n"
        << "  nexus_db --db <dir> find-eq <col> <idx_name> <json_value>\n"
        << "  nexus_db --db <dir> find-range <col> <idx_name> <min_json> <max_json> "
           "[--min-exclusive] [--max-exclusive]\n"
        << "  nexus_db --db <dir> query <json_query>\n"
        << "  nexus_db --db <dir> explain <json_query>\n"
        << "  nexus_db --db <dir> check-consistency <col>\n"
        << "  nexus_db --db <dir> inspect-schema <col> [--sample <n>]\n"
        << "  nexus_db --db <dir> recompute-schema <col> [--sample <n>]\n"
        << "  nexus_db --db <dir> set-schema-mode <col> <off|warn|reject>\n"
        << "  nexus_db --db <dir> set-schema-policy <col> <none|redacted_preview>\n"
        << "  nexus_db --db <dir> set-schema-rules <col> <json_rules>\n"
        << "  nexus_db --db <dir> get-schema-rules <col>\n"
        << "  nexus_db --db <dir> validate-doc <col> <json_doc>\n"
        << "  nexus_db --db <dir> drift-events <col>\n"
        << "  nexus_db --db <dir> checkpoint\n"
        << "  nexus_db --db <dir> wal-status\n"
        << "  nexus_db --db <dir> repl [db_name]   (supports begin/commit/abort/checkpoint/wal-status)\n";
}

std::vector<std::string> tokenize_repl_line(std::string_view line) {
    std::vector<std::string> tokens;
    std::size_t i = 0;
    while (i < line.size()) {
        while (i < line.size() && (line[i] == ' ' || line[i] == '\t' || line[i] == '\r')) {
            ++i;
        }
        if (i >= line.size()) {
            break;
        }

        if (line[i] == '{' || line[i] == '[') {
            const char open_ch = line[i];
            const char close_ch = (open_ch == '{') ? '}' : ']';
            int depth = 0;
            bool in_str = false;
            bool escaped = false;
            const std::size_t start = i;
            while (i < line.size()) {
                const char c = line[i++];
                if (escaped) {
                    escaped = false;
                    continue;
                }
                if (in_str) {
                    if (c == '\\') {
                        escaped = true;
                    } else if (c == '"') {
                        in_str = false;
                    }
                    continue;
                }
                if (c == '"') {
                    in_str = true;
                } else if (c == open_ch) {
                    ++depth;
                } else if (c == close_ch) {
                    --depth;
                    if (depth == 0) {
                        break;
                    }
                }
            }
            tokens.emplace_back(line.substr(start, i - start));
            continue;
        }

        if (line[i] == '"' || line[i] == '\'') {
            const char quote = line[i++];
            const std::size_t start = i;
            while (i < line.size() && line[i] != quote) {
                if (line[i] == '\\' && i + 1 < line.size()) {
                    ++i;
                }
                ++i;
            }
            tokens.emplace_back(line.substr(start, i - start));
            if (i < line.size()) {
                ++i;
            }
            continue;
        }

        const std::size_t start = i;
        while (i < line.size() && line[i] != ' ' && line[i] != '\t' && line[i] != '\r') {
            ++i;
        }
        tokens.emplace_back(line.substr(start, i - start));
    }
    return tokens;
}

nexus::Result<nlohmann::json> parse_json_arg(std::string_view raw) {
    nlohmann::json parsed = nlohmann::json::parse(raw.begin(), raw.end(), nullptr, false);
    if (parsed.is_discarded()) {
        return nexus::make_error(nexus::ErrorCode::InvalidArgument, "Invalid JSON argument",
                                 std::string(raw));
    }
    return parsed;
}

nlohmann::json parse_scalar_or_json(std::string_view raw) {
    nlohmann::json parsed = nlohmann::json::parse(raw.begin(), raw.end(), nullptr, false);
    if (!parsed.is_discarded()) {
        return parsed;
    }
    return nlohmann::json(std::string(raw));
}

int execute_command(nexus::Database& db, const std::vector<std::string>& args) {
    if (args.empty()) {
        return 0;
    }
    const std::string& cmd = args[0];

    if (cmd == "help") {
        print_usage();
        return 0;
    }
    if (cmd == "flush") {
        const auto st = db.flush();
        if (!st.ok()) {
            std::cerr << st.error().format() << '\n';
            return 1;
        }
        std::cout << "Flushed.\n";
        return 0;
    }
    if (cmd == "begin") {
        auto txn_res = db.begin_transaction();
        if (!txn_res.ok()) {
            std::cerr << txn_res.error().format() << '\n';
            return 1;
        }
        std::cout << "Transaction started: txn_id=" << txn_res.value() << '\n';
        return 0;
    }
    if (cmd == "commit") {
        const auto active = db.active_transaction_id();
        nexus::TxnId tid = active.value_or(0ULL);
        if (args.size() >= 2) {
            try {
                tid = std::stoull(args[1]);
            } catch (...) {
                std::cerr << "Invalid txn_id: " << args[1] << '\n';
                return 1;
            }
        } else if (!active.has_value()) {
            std::cerr << "No active transaction to commit\n";
            return 1;
        }
        const auto st = db.commit_transaction(tid);
        if (!st.ok()) {
            std::cerr << st.error().format() << '\n';
            return 1;
        }
        std::cout << "Committed txn_id=" << tid << '\n';
        return 0;
    }
    if (cmd == "abort") {
        const auto active = db.active_transaction_id();
        nexus::TxnId tid = active.value_or(0ULL);
        if (args.size() >= 2) {
            try {
                tid = std::stoull(args[1]);
            } catch (...) {
                std::cerr << "Invalid txn_id: " << args[1] << '\n';
                return 1;
            }
        } else if (!active.has_value()) {
            std::cerr << "No active transaction to abort\n";
            return 1;
        }
        const auto st = db.abort_transaction(tid);
        if (!st.ok()) {
            std::cerr << st.error().format() << '\n';
            return 1;
        }
        std::cout << "Aborted txn_id=" << tid << '\n';
        return 0;
    }
    if (cmd == "checkpoint") {
        const auto st = db.checkpoint();
        if (!st.ok()) {
            std::cerr << st.error().format() << '\n';
            return 1;
        }
        std::cout << "Checkpoint complete (flushed_lsn=" << db.wal_flushed_lsn() << ")\n";
        return 0;
    }
    if (cmd == "wal-status") {
        const auto& rec = db.last_recovery_report();
        const auto active = db.active_transaction_id();
        std::cout << "WAL flushed_lsn=" << db.wal_flushed_lsn()
                  << " last_lsn=" << db.wal_last_lsn()
                  << " active_txn=" << (active.has_value() ? std::to_string(*active) : "none")
                  << "\nRecovery: wal_existed=" << (rec.wal_existed ? "true" : "false")
                  << " committed=" << rec.committed_txns
                  << " aborted=" << rec.aborted_txns
                  << " recovered_active=" << rec.recovered_active_txns
                  << " redo_pages=" << rec.redo_pages_applied
                  << " undo_pages=" << rec.undo_pages_applied
                  << " truncated_tail=" << (rec.truncated_tail ? "true" : "false") << '\n';
        return 0;
    }
    if (cmd == "list-collections") {
        for (const auto& name : db.list_collections()) {
            std::cout << name << '\n';
        }
        return 0;
    }
    if (cmd == "create-collection" && args.size() >= 2) {
        auto res = db.create_collection(args[1]);
        if (!res.ok()) {
            std::cerr << res.error().format() << '\n';
            return 1;
        }
        std::cout << "Created collection '" << args[1] << "' (id=" << res.value()->id() << ")\n";
        return 0;
    }
    if (cmd == "drop-collection" && args.size() >= 2) {
        const auto st = db.drop_collection(args[1]);
        if (!st.ok()) {
            std::cerr << st.error().format() << '\n';
            return 1;
        }
        std::cout << "Dropped collection '" << args[1] << "'\n";
        return 0;
    }
    if (cmd == "insert" && args.size() >= 3) {
        auto col_res = db.collection(args[1]);
        if (!col_res.ok()) {
            std::cerr << col_res.error().format() << '\n';
            return 1;
        }
        auto json_res = parse_json_arg(args[2]);
        if (!json_res.ok()) {
            std::cerr << json_res.error().format() << '\n';
            return 1;
        }
        auto ins = col_res.value()->insert(std::move(json_res.value()));
        if (!ins.ok()) {
            std::cerr << ins.error().format() << '\n';
            return 1;
        }
        std::cout << ins.value().value() << '\n';
        if (col_res.value()->last_validation_report().has_value() &&
            !col_res.value()->last_validation_report()->valid) {
            std::cout << "WARNING: " << col_res.value()->last_validation_report()->format_summary()
                      << '\n';
        }
        return 0;
    }
    if (cmd == "get" && args.size() >= 3) {
        auto col_res = db.collection(args[1]);
        if (!col_res.ok()) {
            std::cerr << col_res.error().format() << '\n';
            return 1;
        }
        auto id_res = nexus::DocumentId::from_string(args[2]);
        if (!id_res.ok()) {
            std::cerr << id_res.error().format() << '\n';
            return 1;
        }
        auto doc_res = col_res.value()->find_by_id(id_res.value());
        if (!doc_res.ok()) {
            std::cerr << doc_res.error().format() << '\n';
            return 1;
        }
        std::cout << doc_res.value().dump() << '\n';
        return 0;
    }
    if (cmd == "update" && args.size() >= 4) {
        auto col_res = db.collection(args[1]);
        if (!col_res.ok()) {
            std::cerr << col_res.error().format() << '\n';
            return 1;
        }
        auto id_res = nexus::DocumentId::from_string(args[2]);
        if (!id_res.ok()) {
            std::cerr << id_res.error().format() << '\n';
            return 1;
        }
        auto patch_res = parse_json_arg(args[3]);
        if (!patch_res.ok()) {
            std::cerr << patch_res.error().format() << '\n';
            return 1;
        }
        const auto st = col_res.value()->update_by_id(id_res.value(), patch_res.value());
        if (!st.ok()) {
            std::cerr << st.error().format() << '\n';
            return 1;
        }
        std::cout << "Updated '" << args[2] << "'\n";
        if (col_res.value()->last_validation_report().has_value() &&
            !col_res.value()->last_validation_report()->valid) {
            std::cout << "WARNING: " << col_res.value()->last_validation_report()->format_summary()
                      << '\n';
        }
        return 0;
    }
    if (cmd == "delete" && args.size() >= 3) {
        auto col_res = db.collection(args[1]);
        if (!col_res.ok()) {
            std::cerr << col_res.error().format() << '\n';
            return 1;
        }
        auto id_res = nexus::DocumentId::from_string(args[2]);
        if (!id_res.ok()) {
            std::cerr << id_res.error().format() << '\n';
            return 1;
        }
        const auto st = col_res.value()->delete_by_id(id_res.value());
        if (!st.ok()) {
            std::cerr << st.error().format() << '\n';
            return 1;
        }
        std::cout << "Deleted '" << args[2] << "'\n";
        return 0;
    }
    if (cmd == "scan" && args.size() >= 2) {
        auto col_res = db.collection(args[1]);
        if (!col_res.ok()) {
            std::cerr << col_res.error().format() << '\n';
            return 1;
        }
        auto docs = col_res.value()->scan_all();
        if (!docs.ok()) {
            std::cerr << docs.error().format() << '\n';
            return 1;
        }
        for (const auto& d : docs.value()) {
            std::cout << d.dump() << '\n';
        }
        std::cout << "Total: " << docs.value().size() << '\n';
        return 0;
    }
    if (cmd == "create-index" && args.size() >= 5) {
        auto col_res = db.collection(args[1]);
        if (!col_res.ok()) {
            std::cerr << col_res.error().format() << '\n';
            return 1;
        }
        nexus::IndexType type = nexus::IndexType::Hash;
        if (args[4] == "hash") {
            type = nexus::IndexType::Hash;
        } else if (args[4] == "btree") {
            type = nexus::IndexType::BPlusTree;
        } else {
            std::cerr << "Invalid index type '" << args[4] << "' (expected hash|btree)\n";
            return 1;
        }
        const bool unique = (args.size() >= 6 && args[5] == "unique");
        const auto st = col_res.value()->create_index(args[2], args[3], type, unique);
        if (!st.ok()) {
            std::cerr << st.error().format() << '\n';
            return 1;
        }
        std::cout << "Created " << args[4] << " index '" << args[2] << "' on '" << args[3]
                  << "'\n";
        return 0;
    }
    if (cmd == "drop-index" && args.size() >= 3) {
        auto col_res = db.collection(args[1]);
        if (!col_res.ok()) {
            std::cerr << col_res.error().format() << '\n';
            return 1;
        }
        const auto st = col_res.value()->drop_index(args[2]);
        if (!st.ok()) {
            std::cerr << st.error().format() << '\n';
            return 1;
        }
        std::cout << "Dropped index '" << args[2] << "'\n";
        return 0;
    }
    if (cmd == "list-indexes" && args.size() >= 2) {
        auto col_res = db.collection(args[1]);
        if (!col_res.ok()) {
            std::cerr << col_res.error().format() << '\n';
            return 1;
        }
        for (const auto& meta : col_res.value()->list_indexes()) {
            const auto stats = col_res.value()->index_stats(meta.name);
            std::cout << meta.name << " field=" << meta.field_path
                      << " type=" << nexus::to_string(meta.type)
                      << " unique=" << (meta.unique ? "true" : "false");
            if (stats.ok()) {
                std::cout << " keys=" << stats.value().key_count
                          << " entries=" << stats.value().entry_count
                          << " height=" << stats.value().height;
            }
            std::cout << '\n';
        }
        return 0;
    }
    if (cmd == "find-eq" && args.size() >= 4) {
        auto col_res = db.collection(args[1]);
        if (!col_res.ok()) {
            std::cerr << col_res.error().format() << '\n';
            return 1;
        }
        const nlohmann::json val = parse_scalar_or_json(args[3]);
        auto docs = col_res.value()->find_by_index_eq(args[2], val);
        if (!docs.ok()) {
            std::cerr << docs.error().format() << '\n';
            return 1;
        }
        for (const auto& d : docs.value()) {
            std::cout << d.dump() << '\n';
        }
        std::cout << "Matches: " << docs.value().size() << '\n';
        return 0;
    }
    if (cmd == "find-range" && args.size() >= 5) {
        auto col_res = db.collection(args[1]);
        if (!col_res.ok()) {
            std::cerr << col_res.error().format() << '\n';
            return 1;
        }
        const nlohmann::json min_val = parse_scalar_or_json(args[3]);
        const nlohmann::json max_val = parse_scalar_or_json(args[4]);
        bool min_inc = true;
        bool max_inc = true;
        for (std::size_t i = 5; i < args.size(); ++i) {
            if (args[i] == "--min-exclusive") {
                min_inc = false;
            } else if (args[i] == "--max-exclusive") {
                max_inc = false;
            }
        }
        auto docs = col_res.value()->find_by_index_range(args[2], min_val, min_inc, max_val,
                                                         max_inc);
        if (!docs.ok()) {
            std::cerr << docs.error().format() << '\n';
            return 1;
        }
        for (const auto& d : docs.value()) {
            std::cout << d.dump() << '\n';
        }
        std::cout << "Matches: " << docs.value().size() << '\n';
        return 0;
    }
    if (cmd == "query" && args.size() >= 2) {
        auto res = db.execute_query(args[1]);
        if (!res.ok()) {
            std::cerr << res.error().format() << '\n';
            return 1;
        }
        for (const auto& doc : res.value().documents) {
            std::cout << doc.dump() << '\n';
        }
        std::cout << "Returned: " << res.value().documents.size()
                  << " strategy=" << nexus::to_string(res.value().explain.strategy)
                  << " examined=" << res.value().explain.documents_examined
                  << " page_reads=" << res.value().explain.page_reads
                  << " elapsed_us=" << res.value().explain.elapsed_us << '\n';
        return 0;
    }
    if (cmd == "explain" && args.size() >= 2) {
        auto res = db.explain_query(args[1]);
        if (!res.ok()) {
            std::cerr << res.error().format() << '\n';
            return 1;
        }
        std::cout << res.value().to_json().dump(2) << '\n';
        return 0;
    }
    if (cmd == "check-consistency" && args.size() >= 2) {
        auto col_res = db.collection(args[1]);
        if (!col_res.ok()) {
            std::cerr << col_res.error().format() << '\n';
            return 1;
        }
        auto doc_chk = col_res.value()->check_consistency();
        auto idx_chk = col_res.value()->check_index_consistency();
        if (!doc_chk.ok() || !idx_chk.ok()) {
            std::cerr << "Consistency check failed to run\n";
            return 1;
        }
        std::cout << "Storage consistent=" << (doc_chk.value().is_consistent() ? "true" : "false")
                  << " live_records=" << doc_chk.value().live_records_on_disk << '\n';
        std::cout << "Indexes consistent=" << (idx_chk.value().is_consistent() ? "true" : "false")
                  << " indexes_checked=" << idx_chk.value().indexes_checked
                  << " records_scanned=" << idx_chk.value().records_scanned << '\n';
        for (const auto& issue : doc_chk.value().issues) {
            std::cout << "  ISSUE: " << issue << '\n';
        }
        for (const auto& issue : idx_chk.value().issues) {
            std::cout << "  ISSUE: " << issue << '\n';
        }
        return (doc_chk.value().is_consistent() && idx_chk.value().is_consistent()) ? 0 : 1;
    }
    if ((cmd == "inspect-schema" || cmd == "recompute-schema") && args.size() >= 2) {
        auto col_res = db.collection(args[1]);
        if (!col_res.ok()) {
            std::cerr << col_res.error().format() << '\n';
            return 1;
        }
        std::size_t sample_limit = 0;
        if (args.size() >= 4 && args[2] == "--sample") {
            try {
                sample_limit = std::stoull(args[3]);
            } catch (...) {
                std::cerr << "Invalid --sample value: " << args[3] << '\n';
                return 1;
            }
        }
        if (cmd == "recompute-schema" || sample_limit > 0) {
            const auto rec = col_res.value()->recompute_observed_schema(sample_limit);
            if (!rec.ok()) {
                std::cerr << rec.error().format() << '\n';
                return 1;
            }
        }
        std::cout << col_res.value()->observed_schema().to_json().dump(2) << '\n';
        return 0;
    }
    if (cmd == "set-schema-mode" && args.size() >= 3) {
        auto col_res = db.collection(args[1]);
        if (!col_res.ok()) {
            std::cerr << col_res.error().format() << '\n';
            return 1;
        }
        auto mode_res = nexus::parse_validation_mode(args[2]);
        if (!mode_res.ok()) {
            std::cerr << mode_res.error().format() << '\n';
            return 1;
        }
        const auto st = col_res.value()->set_validation_mode(mode_res.value());
        if (!st.ok()) {
            std::cerr << st.error().format() << '\n';
            return 1;
        }
        std::cout << "Validation mode for '" << args[1] << "' set to '"
                  << nexus::to_string(mode_res.value()) << "'\n";
        return 0;
    }
    if (cmd == "set-schema-policy" && args.size() >= 3) {
        auto col_res = db.collection(args[1]);
        if (!col_res.ok()) {
            std::cerr << col_res.error().format() << '\n';
            return 1;
        }
        auto pol_res = nexus::parse_sample_policy(args[2]);
        if (!pol_res.ok()) {
            std::cerr << pol_res.error().format() << '\n';
            return 1;
        }
        const auto st = col_res.value()->set_schema_sample_policy(pol_res.value());
        if (!st.ok()) {
            std::cerr << st.error().format() << '\n';
            return 1;
        }
        std::cout << "Sample policy for '" << args[1] << "' set to '"
                  << nexus::to_string(pol_res.value()) << "'\n";
        return 0;
    }
    if (cmd == "set-schema-rules" && args.size() >= 3) {
        auto col_res = db.collection(args[1]);
        if (!col_res.ok()) {
            std::cerr << col_res.error().format() << '\n';
            return 1;
        }
        auto json_res = parse_json_arg(args[2]);
        if (!json_res.ok()) {
            std::cerr << json_res.error().format() << '\n';
            return 1;
        }
        auto sch_res = nexus::EnforcedSchema::from_json(json_res.value());
        if (!sch_res.ok()) {
            std::cerr << sch_res.error().format() << '\n';
            return 1;
        }
        const auto st = col_res.value()->set_enforced_schema(std::move(sch_res.value()));
        if (!st.ok()) {
            std::cerr << st.error().format() << '\n';
            return 1;
        }
        std::cout << "Updated enforced schema for '" << args[1] << "'\n";
        return 0;
    }
    if (cmd == "get-schema-rules" && args.size() >= 2) {
        auto col_res = db.collection(args[1]);
        if (!col_res.ok()) {
            std::cerr << col_res.error().format() << '\n';
            return 1;
        }
        std::cout << col_res.value()->enforced_schema().to_json().dump(2) << '\n';
        return 0;
    }
    if (cmd == "validate-doc" && args.size() >= 3) {
        auto col_res = db.collection(args[1]);
        if (!col_res.ok()) {
            std::cerr << col_res.error().format() << '\n';
            return 1;
        }
        auto json_res = parse_json_arg(args[2]);
        if (!json_res.ok()) {
            std::cerr << json_res.error().format() << '\n';
            return 1;
        }
        const auto report = col_res.value()->validate_document(json_res.value());
        std::cout << report.to_json().dump(2) << '\n';
        return report.valid ? 0 : 1;
    }
    if (cmd == "drift-events" && args.size() >= 2) {
        auto col_res = db.collection(args[1]);
        if (!col_res.ok()) {
            std::cerr << col_res.error().format() << '\n';
            return 1;
        }
        nlohmann::json arr = nlohmann::json::array();
        for (const auto& ev : col_res.value()->drift_events()) {
            arr.push_back(ev.to_json());
        }
        std::cout << arr.dump(2) << '\n';
        return 0;
    }

    std::cerr << "Unknown or incomplete command '" << cmd << "'. Run 'help' for usage.\n";
    return 1;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc <= 1) {
        print_usage();
        return 0;
    }
    if (argc == 2 && std::string_view(argv[1]) == "--version") {
        std::cout << nexus::format_version_banner() << '\n';
        return 0;
    }

    std::filesystem::path db_dir;
    std::vector<std::string> cmd_args;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg == "--db" && i + 1 < argc) {
            db_dir = argv[++i];
        } else if (arg == "--help" || arg == "-h") {
            print_usage();
            return 0;
        } else {
            cmd_args.emplace_back(arg);
        }
    }

    if (db_dir.empty() || cmd_args.empty()) {
        print_usage();
        return 1;
    }

    if (cmd_args[0] == "init") {
        const std::string db_name = (cmd_args.size() >= 2) ? cmd_args[1] : "nexus_db";
        auto db_res = nexus::Database::create_at(db_dir, db_name);
        if (!db_res.ok()) {
            std::cerr << db_res.error().format() << '\n';
            return 1;
        }
        std::cout << "Initialized NexusDB '" << db_name << "' at " << db_dir.string() << '\n';
        return db_res.value().close().ok() ? 0 : 1;
    }

    if (cmd_args[0] == "repl") {
        const std::string default_name = (cmd_args.size() >= 2) ? cmd_args[1] : "nexus_db";
        auto db_res = nexus::Database::open_or_create(db_dir, default_name);
        if (!db_res.ok()) {
            std::cerr << db_res.error().format() << '\n';
            return 1;
        }
        nexus::Database db = std::move(db_res.value());
        std::cout << nexus::format_version_banner() << " [db=" << db.name() << "]\n"
                  << "Type 'help' for commands, 'exit' to flush and quit.\n";

        std::string line;
        while (std::cout << "nexus> " && std::getline(std::cin, line)) {
            const auto tokens = tokenize_repl_line(line);
            if (tokens.empty()) {
                continue;
            }
            if (tokens[0] == "exit" || tokens[0] == "quit") {
                break;
            }
            (void)execute_command(db, tokens);
        }
        const auto cl = db.close();
        if (!cl.ok()) {
            std::cerr << cl.error().format() << '\n';
            return 1;
        }
        return 0;
    }

    auto db_res = nexus::Database::open(db_dir);
    if (!db_res.ok()) {
        std::cerr << db_res.error().format() << '\n';
        return 1;
    }
    nexus::Database db = std::move(db_res.value());
    const int rc = execute_command(db, cmd_args);
    const auto cl = db.close();
    if (!cl.ok()) {
        std::cerr << cl.error().format() << '\n';
        return 1;
    }
    return rc;
}
