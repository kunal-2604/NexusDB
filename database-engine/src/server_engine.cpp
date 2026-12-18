#include "nexus/server_engine.hpp"

#include "nexus/backup.hpp"
#include "nexus/query_parser.hpp"
#include "nexus/sha256.hpp"
#include "nexus/version.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <ctime>
#include <iostream>
#include <sstream>

namespace nexus {

namespace {

std::string utc_now_iso() {
    const std::time_t raw = std::time(nullptr);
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

std::string sanitize_error_detail(std::string_view detail) {
    if (detail.empty()) {
        return "";
    }
    // Never leak internal filesystem paths, drive prefixes, or raw storage filenames to clients.
    if (detail.find('\\') != std::string_view::npos || detail.find('/') != std::string_view::npos ||
        detail.find(':') != std::string_view::npos ||
        detail.find(".nxdb") != std::string_view::npos ||
        detail.find(".nxcat") != std::string_view::npos ||
        detail.find(".wal") != std::string_view::npos) {
        return "redacted";
    }
    return std::string(detail);
}

HttpResponse make_api_error(int http_code, std::string_view http_status, std::string_view err_code,
                            std::string_view message, std::string_view detail = "") {
    nlohmann::json err_obj = {
        {"code", std::string(err_code)},
        {"message", std::string(message)},
    };
    const std::string safe_detail = sanitize_error_detail(detail);
    if (!safe_detail.empty()) {
        err_obj["detail"] = safe_detail;
    }
    return HttpResponse::json(http_code, std::string(http_status),
                              nlohmann::json{{"error", std::move(err_obj)}}.dump());
}

Result<std::string> url_decode(std::string_view in) {
    std::string out;
    out.reserve(in.size());
    for (std::size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '%') {
            if (i + 2 >= in.size()) {
                return make_error(ErrorCode::InvalidArgument, "Invalid percent-encoding in URL");
            }
            const auto hex_val = [](char ch) -> int {
                if (ch >= '0' && ch <= '9') {
                    return ch - '0';
                }
                if (ch >= 'a' && ch <= 'f') {
                    return 10 + (ch - 'a');
                }
                if (ch >= 'A' && ch <= 'F') {
                    return 10 + (ch - 'A');
                }
                return -1;
            };
            const int hi = hex_val(in[i + 1]);
            const int lo = hex_val(in[i + 2]);
            if (hi < 0 || lo < 0) {
                return make_error(ErrorCode::InvalidArgument, "Invalid hex digit in URL");
            }
            out.push_back(static_cast<char>((hi << 4) | lo));
            i += 2;
        } else if (in[i] == '+') {
            out.push_back(' ');
        } else {
            out.push_back(in[i]);
        }
    }
    return out;
}

Result<std::vector<std::string>> split_path_segments(std::string_view path) {
    std::vector<std::string> segs;
    std::size_t pos = 0;
    while (pos < path.size()) {
        while (pos < path.size() && path[pos] == '/') {
            ++pos;
        }
        if (pos >= path.size()) {
            break;
        }
        const std::size_t next = path.find('/', pos);
        const std::string_view raw =
            (next == std::string_view::npos) ? path.substr(pos) : path.substr(pos, next - pos);
        auto dec = url_decode(raw);
        if (!dec.ok()) {
            return dec.error();
        }
        segs.push_back(std::move(dec.value()));
        if (next == std::string_view::npos) {
            break;
        }
        pos = next + 1;
    }
    return segs;
}

bool role_allows(PrincipalRole actual, PrincipalRole required) noexcept {
    return static_cast<int>(actual) >= static_cast<int>(required);
}

bool principal_allows_scope(const ApiKeyCredential& cred, std::string_view db_name,
                            std::string_view col_name = "") {
    if (!cred.allowed_databases.empty() &&
        !cred.allowed_databases.contains(std::string(db_name))) {
        return false;
    }
    if (!col_name.empty() && !cred.allowed_collections.empty() &&
        !cred.allowed_collections.contains(std::string(col_name))) {
        return false;
    }
    return true;
}

}  // namespace

Result<PrincipalRole> parse_principal_role(std::string_view text) {
    std::string lower(text);
    for (char& ch : lower) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    if (lower == "reader") {
        return PrincipalRole::Reader;
    }
    if (lower == "writer") {
        return PrincipalRole::Writer;
    }
    if (lower == "admin") {
        return PrincipalRole::Admin;
    }
    return make_error(ErrorCode::InvalidArgument, "Unsupported principal role", std::string(text));
}

ApiKeyCredential ApiKeyCredential::from_raw_key(std::string principal_id, std::string_view raw_key,
                                                PrincipalRole role,
                                                std::set<std::string> allowed_dbs,
                                                std::set<std::string> allowed_cols) {
    ApiKeyCredential cred;
    cred.principal_id = std::move(principal_id);
    cred.key_sha256 = sha256_hex(raw_key);
    cred.role = role;
    cred.allowed_databases = std::move(allowed_dbs);
    cred.allowed_collections = std::move(allowed_cols);
    return cred;
}

Result<std::unique_ptr<ServerEngine>> ServerEngine::create(ServerEngineConfig config) {
    if (config.data_dir.empty()) {
        return make_error(ErrorCode::InvalidArgument, "Server data_dir must not be empty");
    }
    std::error_code ec;
    std::filesystem::create_directories(config.data_dir, ec);
    if (ec) {
        return make_error(ErrorCode::IoError, "Failed to initialize server data directory");
    }

    auto engine = std::unique_ptr<ServerEngine>(new ServerEngine(std::move(config)));
    const Status open_st = engine->open_existing_databases();
    if (!open_st.ok()) {
        return open_st.error();
    }
    return engine;
}

ServerEngine::ServerEngine(ServerEngineConfig config) : config_(std::move(config)) {}

ServerEngine::~ServerEngine() {
    (void)shutdown();
}

Status ServerEngine::open_existing_databases() {
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(config_.data_dir, ec)) {
        if (!entry.is_directory()) {
            continue;
        }
        if (!std::filesystem::exists(entry.path() / "catalog.nxcat", ec)) {
            continue;
        }
        DatabaseOptions opts;
        opts.buffer_pool_frames = config_.buffer_pool_frames;
        auto db_res = Database::open(entry.path(), opts);
        if (!db_res.ok()) {
            return db_res.error();
        }
        auto managed = std::make_shared<ManagedDatabase>();
        managed->db = std::make_unique<Database>(std::move(db_res.value()));
        const std::string db_name = managed->db->name();
        databases_.emplace(db_name, std::move(managed));
    }
    if (ec) {
        return make_error(ErrorCode::IoError, "Failed to scan server data directory");
    }
    return Status::success();
}

Status ServerEngine::shutdown() {
    std::lock_guard<std::mutex> lock(registry_mutex_);
    Status first_err = Status::success();
    for (auto& [name, managed] : databases_) {
        (void)name;
        if (managed == nullptr || managed->db == nullptr) {
            continue;
        }
        std::lock_guard<std::mutex> db_lock(managed->db_mutex);
        const Status cl = managed->db->close();
        if (!cl.ok() && first_err.ok()) {
            first_err = cl;
        }
    }
    databases_.clear();
    return first_err;
}

Result<ApiKeyCredential> ServerEngine::authenticate(const HttpRequest& req) const {
    if (!config_.auth_enabled) {
        ApiKeyCredential anon;
        anon.principal_id = "anonymous";
        anon.role = PrincipalRole::Admin;
        return anon;
    }

    std::string token;
    const auto auth_it = req.headers.find("authorization");
    if (auth_it != req.headers.end()) {
        const std::string_view hdr = auth_it->second;
        constexpr std::string_view kBearer = "Bearer ";
        if (hdr.size() > kBearer.size() && hdr.substr(0, kBearer.size()) == kBearer) {
            token = std::string(hdr.substr(kBearer.size()));
        }
    }
    if (token.empty()) {
        const auto key_it = req.headers.find("x-api-key");
        if (key_it != req.headers.end()) {
            token = key_it->second;
        }
    }
    if (token.empty()) {
        return make_error(ErrorCode::TransactionError, "Authentication token is required");
    }

    const std::string digest = sha256_hex(token);
    for (const auto& cred : config_.credentials) {
        if (constant_time_equals(digest, cred.key_sha256)) {
            return cred;
        }
    }
    return make_error(ErrorCode::TransactionError, "Invalid API key or bearer token");
}

bool ServerEngine::check_rate_limit(const std::string& bucket_key) {
    if (config_.rate_limit_per_minute == 0) {
        return true;
    }
    const auto now = std::chrono::steady_clock::now();
    const auto window_start = now - std::chrono::minutes(1);

    std::lock_guard<std::mutex> lock(rate_mutex_);
    auto& q = rate_buckets_[bucket_key];
    while (!q.empty() && q.front() < window_start) {
        q.pop_front();
    }
    if (q.size() >= config_.rate_limit_per_minute) {
        return false;
    }
    q.push_back(now);
    return true;
}

void ServerEngine::emit_audit(std::string_view principal_id, std::string_view method,
                              std::string_view path, int status_code, std::string_view note) const {
    const nlohmann::json entry = {
        {"timestamp", utc_now_iso()},
        {"principal", std::string(principal_id)},
        {"method", std::string(method)},
        {"path", std::string(path)},
        {"status", status_code},
        {"note", std::string(note)},
    };
    const std::string line = "[AUDIT] " + entry.dump();
    if (config_.audit_sink) {
        config_.audit_sink(line);
    } else {
        std::cerr << line << '\n';
    }
}

std::shared_ptr<ServerEngine::ManagedDatabase> ServerEngine::find_database(const std::string& name) {
    std::lock_guard<std::mutex> lock(registry_mutex_);
    const auto it = databases_.find(name);
    return (it != databases_.end()) ? it->second : nullptr;
}

HttpResponse ServerEngine::map_error_response(const Error& err) const {
    int status = 500;
    std::string status_text = "Internal Server Error";
    switch (err.code) {
        case ErrorCode::InvalidArgument:
        case ErrorCode::InvalidDocument:
        case ErrorCode::InvalidDocumentId:
        case ErrorCode::ImmutableField:
        case ErrorCode::InvalidUpdate:
        case ErrorCode::InvalidCollectionName:
        case ErrorCode::InvalidIndexDefinition:
        case ErrorCode::UnsupportedIndexKeyType:
        case ErrorCode::InvalidQuery:
        case ErrorCode::UnsupportedOperator:
        case ErrorCode::QueryLimitExceeded:
        case ErrorCode::InvalidSchemaRule:
        case ErrorCode::RecordTooLarge:
            status = 400;
            status_text = "Bad Request";
            break;
        case ErrorCode::SchemaValidationFailed:
            status = 422;
            status_text = "Unprocessable Entity";
            break;
        case ErrorCode::DocumentNotFound:
        case ErrorCode::CollectionNotFound:
        case ErrorCode::IndexNotFound:
        case ErrorCode::RecordNotFound:
        case ErrorCode::FileNotFound:
            status = 404;
            status_text = "Not Found";
            break;
        case ErrorCode::DuplicateDocumentId:
        case ErrorCode::CollectionAlreadyExists:
        case ErrorCode::FileAlreadyExists:
        case ErrorCode::IndexAlreadyExists:
        case ErrorCode::DuplicateKey:
        case ErrorCode::TransactionAlreadyActive:
            status = 409;
            status_text = "Conflict";
            break;
        case ErrorCode::DatabaseClosed:
            status = 503;
            status_text = "Service Unavailable";
            break;
        default:
            status = 500;
            status_text = "Internal Server Error";
            break;
    }
    return make_api_error(status, status_text, to_string(err.code), err.message, err.detail);
}

nlohmann::json ServerEngine::build_openapi_spec() {
    return {
        {"openapi", "3.0.3"},
        {"info",
         {
             {"title", "NexusDB Server API"},
             {"version", "1.0.0"},
             {"description", "Versioned HTTP/JSON API for NexusDB (v1)"},
         }},
        {"paths",
         {
             {"/v1/health", {{"get", {{"summary", "Health probe"}}}}},
             {"/v1/auth/me", {{"get", {{"summary", "Inspect authenticated principal & role"}}}}},
             {"/v1/openapi.json", {{"get", {{"summary", "OpenAPI 3.0 contract"}}}}},
             {"/v1/databases",
              {{"get", {{"summary", "List databases"}}},
               {"post", {{"summary", "Create persistent database (admin)"}}}}},
             {"/v1/databases/{db}/collections",
              {{"get", {{"summary", "List collections"}}},
               {"post", {{"summary", "Create collection (admin)"}}}}},
             {"/v1/databases/{db}/collections/{collection}",
              {{"delete", {{"summary", "Drop collection (admin)"}}}}},
             {"/v1/databases/{db}/collections/{collection}/documents",
              {{"post", {{"summary", "Insert document"}}}}},
             {"/v1/databases/{db}/collections/{collection}/documents/batch",
              {{"post", {{"summary", "Batch insert documents inside WAL txn"}}}}},
             {"/v1/databases/{db}/collections/{collection}/documents/{id}",
              {{"get", {{"summary", "Fetch document by _id"}}},
               {"patch", {{"summary", "Update document by _id"}}},
               {"delete", {{"summary", "Delete document by _id"}}}}},
             {"/v1/databases/{db}/collections/{collection}/query",
              {{"post", {{"summary", "Execute structured query or explain"}}}}},
             {"/v1/databases/{db}/collections/{collection}/indexes",
              {{"get", {{"summary", "List secondary indexes"}}},
               {"post", {{"summary", "Create index (admin)"}}}}},
             {"/v1/databases/{db}/collections/{collection}/indexes/{index}",
              {{"delete", {{"summary", "Drop index (admin)"}}}}},
             {"/v1/databases/{db}/collections/{collection}/schema",
              {{"get", {{"summary", "Inspect observed and enforced schema"}}}}},
             {"/v1/databases/{db}/collections/{collection}/schema/rules",
              {{"put", {{"summary", "Set enforced schema rules and mode (admin)"}}}}},
             {"/v1/databases/{db}/collections/{collection}/schema/drift",
              {{"get", {{"summary", "Get schema drift events"}}}}},
             {"/v1/databases/{db}/checkpoint",
              {{"post", {{"summary", "Compact WAL with checkpoint (admin)"}}}}},
             {"/v1/databases/{db}/metrics",
              {{"get", {{"summary", "Inspect real database and collection storage metrics"}}}}},
             {"/v1/databases/{db}/backup",
              {{"post", {{"summary", "Create verified consistent backup snapshot (admin)"}}}}},
         }},
    };
}

HttpResponse ServerEngine::handle(const HttpRequest& req) {
    if (req.path == "/v1/health" && req.method == "GET") {
        return HttpResponse::json(
            200, "OK",
            nlohmann::json{{"status", "ok"}, {"version", format_version_banner()}}.dump());
    }
    if (req.path == "/v1/openapi.json" && req.method == "GET") {
        return HttpResponse::json(200, "OK", build_openapi_spec().dump(2));
    }

    auto auth_res = authenticate(req);
    if (!auth_res.ok()) {
        emit_audit("unauthenticated", req.method, req.path, 401, "auth_failed");
        return make_api_error(401, "Unauthorized", "UNAUTHORIZED", auth_res.error().message);
    }
    const ApiKeyCredential cred = auth_res.value();

    const std::string rate_key =
        config_.auth_enabled ? cred.principal_id : req.remote_addr;
    if (!check_rate_limit(rate_key)) {
        emit_audit(cred.principal_id, req.method, req.path, 429, "rate_limited");
        return make_api_error(429, "Too Many Requests", "RATE_LIMIT_EXCEEDED",
                              "Request rate limit exceeded");
    }

    if (req.path == "/v1/auth/me" && req.method == "GET") {
        std::string role_name = "reader";
        if (cred.role == PrincipalRole::Admin) {
            role_name = "admin";
        } else if (cred.role == PrincipalRole::Writer) {
            role_name = "writer";
        }
        nlohmann::json dbs = nlohmann::json::array();
        for (const auto& d : cred.allowed_databases) {
            dbs.push_back(d);
        }
        nlohmann::json cols = nlohmann::json::array();
        for (const auto& c : cred.allowed_collections) {
            cols.push_back(c);
        }
        return HttpResponse::json(200, "OK",
                                  nlohmann::json{
                                      {"principal_id", cred.principal_id},
                                      {"role", role_name},
                                      {"auth_enabled", config_.auth_enabled},
                                      {"allowed_databases", std::move(dbs)},
                                      {"allowed_collections", std::move(cols)},
                                  }
                                      .dump());
    }

    auto segs_res = split_path_segments(req.path);
    if (!segs_res.ok()) {
        return map_error_response(segs_res.error());
    }
    const auto& segs = segs_res.value();

    // Parse optional JSON request body for non-GET/DELETE requests.
    auto parse_json_body = [&]() -> Result<nlohmann::json> {
        if (req.body.empty()) {
            return make_error(ErrorCode::InvalidArgument, "Request body must not be empty JSON");
        }
        nlohmann::json parsed =
            nlohmann::json::parse(req.body.begin(), req.body.end(), nullptr, false);
        if (parsed.is_discarded() || !parsed.is_object()) {
            return make_error(ErrorCode::InvalidArgument, "Request body must be a JSON object");
        }
        return parsed;
    };

    // Route: /v1/databases
    if (segs.size() == 2 && segs[0] == "v1" && segs[1] == "databases") {
        if (req.method == "GET") {
            std::lock_guard<std::mutex> lock(registry_mutex_);
            nlohmann::json arr = nlohmann::json::array();
            for (const auto& [name, managed] : databases_) {
                (void)managed;
                if (principal_allows_scope(cred, name)) {
                    arr.push_back(name);
                }
            }
            return HttpResponse::json(200, "OK", nlohmann::json{{"databases", arr}}.dump());
        }
        if (req.method == "POST") {
            if (!role_allows(cred.role, PrincipalRole::Admin)) {
                emit_audit(cred.principal_id, req.method, req.path, 403, "forbidden");
                return make_api_error(403, "Forbidden", "FORBIDDEN",
                                      "Admin role required to create databases");
            }
            auto body_res = parse_json_body();
            if (!body_res.ok()) {
                return map_error_response(body_res.error());
            }
            if (!body_res.value().contains("name") || !body_res.value()["name"].is_string()) {
                return make_api_error(400, "Bad Request", "INVALID_ARGUMENT",
                                      "Missing string 'name'");
            }
            const std::string db_name = body_res.value()["name"].get<std::string>();
            const Status valid = validate_identifier(db_name, "Database", ErrorCode::InvalidArgument);
            if (!valid.ok()) {
                return map_error_response(valid.error());
            }
            if (!principal_allows_scope(cred, db_name)) {
                return make_api_error(403, "Forbidden", "FORBIDDEN",
                                      "Database not permitted for principal");
            }

            std::lock_guard<std::mutex> lock(registry_mutex_);
            if (databases_.contains(db_name)) {
                return make_api_error(409, "Conflict", "DATABASE_ALREADY_EXISTS",
                                      "Database already exists", db_name);
            }
            DatabaseOptions opts;
            opts.buffer_pool_frames = config_.buffer_pool_frames;
            auto db_res = Database::create_at(config_.data_dir / db_name, db_name, opts);
            if (!db_res.ok()) {
                return map_error_response(db_res.error());
            }
            auto managed = std::make_shared<ManagedDatabase>();
            managed->db = std::make_unique<Database>(std::move(db_res.value()));
            databases_.emplace(db_name, std::move(managed));
            emit_audit(cred.principal_id, req.method, req.path, 201, "create_database:" + db_name);
            return HttpResponse::json(201, "Created",
                                      nlohmann::json{{"name", db_name}, {"created", true}}.dump());
        }
    }

    // All remaining routes require /v1/databases/{db}/...
    if (segs.size() < 4 || segs[0] != "v1" || segs[1] != "databases") {
        return make_api_error(404, "Not Found", "ROUTE_NOT_FOUND", "Unknown API endpoint");
    }

    const std::string& db_name = segs[2];
    if (!principal_allows_scope(cred, db_name)) {
        emit_audit(cred.principal_id, req.method, req.path, 403, "forbidden_db");
        return make_api_error(403, "Forbidden", "FORBIDDEN",
                              "Access denied for requested database");
    }
    auto managed = find_database(db_name);
    if (managed == nullptr) {
        return make_api_error(404, "Not Found", "DATABASE_NOT_FOUND", "Database not found",
                              db_name);
    }

    // POST /v1/databases/{db}/checkpoint
    if (segs.size() == 4 && segs[3] == "checkpoint" && req.method == "POST") {
        if (!role_allows(cred.role, PrincipalRole::Admin)) {
            emit_audit(cred.principal_id, req.method, req.path, 403, "forbidden");
            return make_api_error(403, "Forbidden", "FORBIDDEN",
                                  "Admin role required for checkpoint");
        }
        std::lock_guard<std::mutex> wr(managed->db_mutex);
        const Status st = managed->db->checkpoint();
        if (!st.ok()) {
            return map_error_response(st.error());
        }
        emit_audit(cred.principal_id, req.method, req.path, 200, "checkpoint");
        return HttpResponse::json(
            200, "OK",
            nlohmann::json{{"flushed_lsn", managed->db->wal_flushed_lsn()}}.dump());
    }

    // GET /v1/databases/{db}/metrics
    if (segs.size() == 4 && segs[3] == "metrics" && req.method == "GET") {
        std::lock_guard<std::mutex> rd(managed->db_mutex);
        nlohmann::json col_metrics = nlohmann::json::array();
        std::size_t total_docs = 0;
        std::size_t total_indexes = 0;
        std::uint64_t total_reads = 0;
        std::uint64_t total_writes = 0;
        std::uint64_t total_hits = 0;
        std::uint64_t total_misses = 0;

        for (const auto& cname : managed->db->list_collections()) {
            if (!principal_allows_scope(cred, db_name, cname)) {
                continue;
            }
            auto col_res = managed->db->collection(cname);
            if (!col_res.ok()) {
                continue;
            }
            const Collection* col = col_res.value();
            const std::size_t docs = col->size();
            const auto idxs = col->list_indexes();
            total_docs += docs;
            total_indexes += idxs.size();

            nlohmann::json storage_json = nullptr;
            const auto st_opt = col->storage_stats();
            if (st_opt.has_value()) {
                total_reads += st_opt->page_reads;
                total_writes += st_opt->page_writes;
                total_hits += st_opt->cache_hits;
                total_misses += st_opt->cache_misses;
                const std::uint64_t lookups = st_opt->cache_hits + st_opt->cache_misses;
                const double ratio =
                    (lookups > 0)
                        ? static_cast<double>(st_opt->cache_hits) / static_cast<double>(lookups)
                        : 0.0;
                storage_json = {
                    {"page_reads", st_opt->page_reads},
                    {"page_writes", st_opt->page_writes},
                    {"cache_hits", st_opt->cache_hits},
                    {"cache_misses", st_opt->cache_misses},
                    {"cache_hit_ratio", ratio},
                };
            }
            nlohmann::json idx_arr = nlohmann::json::array();
            for (const auto& idx : idxs) {
                idx_arr.push_back({
                    {"name", idx.name},
                    {"field_path", idx.field_path},
                    {"type", std::string(to_string(idx.type))},
                    {"unique", idx.unique},
                });
            }
            col_metrics.push_back({
                {"collection", cname},
                {"document_count", docs},
                {"index_count", idxs.size()},
                {"indexes", std::move(idx_arr)},
                {"schema_version", col->observed_schema().schema_version},
                {"validation_mode", std::string(to_string(col->validation_mode()))},
                {"drift_event_count", col->drift_events().size()},
                {"storage_stats", std::move(storage_json)},
            });
        }

        const auto& rec = managed->db->last_recovery_report();
        const std::uint64_t all_lookups = total_hits + total_misses;
        const double hit_ratio =
            (all_lookups > 0)
                ? static_cast<double>(total_hits) / static_cast<double>(all_lookups)
                : 0.0;
        nlohmann::json out = {
            {"database", db_name},
            {"persistent", managed->db->is_persistent()},
            {"collection_count", col_metrics.size()},
            {"total_documents", total_docs},
            {"total_indexes", total_indexes},
            {"wal",
             {
                 {"flushed_lsn", managed->db->wal_flushed_lsn()},
                 {"last_lsn", managed->db->wal_last_lsn()},
                 {"active_transaction", managed->db->has_active_transaction()},
             }},
            {"buffer_pool",
             {
                 {"page_reads", total_reads},
                 {"page_writes", total_writes},
                 {"cache_hits", total_hits},
                 {"cache_misses", total_misses},
                 {"cache_hit_ratio", hit_ratio},
             }},
            {"recovery",
             {
                 {"wal_existed", rec.wal_existed},
                 {"committed_txns", rec.committed_txns},
                 {"aborted_txns", rec.aborted_txns},
                 {"redo_pages_applied", rec.redo_pages_applied},
                 {"undo_pages_applied", rec.undo_pages_applied},
             }},
            {"collections", std::move(col_metrics)},
        };
        return HttpResponse::json(200, "OK", out.dump());
    }

    // POST /v1/databases/{db}/backup
    if (segs.size() == 4 && segs[3] == "backup" && req.method == "POST") {
        if (!role_allows(cred.role, PrincipalRole::Admin)) {
            emit_audit(cred.principal_id, req.method, req.path, 403, "forbidden");
            return make_api_error(403, "Forbidden", "FORBIDDEN",
                                  "Admin role required for database backup");
        }
        std::string snap_name = "backup_" + utc_now_iso();
        std::replace(snap_name.begin(), snap_name.end(), ':', '-');
        if (!req.body.empty()) {
            auto body_res = parse_json_body();
            if (!body_res.ok()) {
                return map_error_response(body_res.error());
            }
            if (body_res.value().contains("name")) {
                if (!body_res.value()["name"].is_string()) {
                    return make_api_error(400, "Bad Request", "INVALID_ARGUMENT",
                                          "'name' must be a string");
                }
                snap_name = body_res.value()["name"].get<std::string>();
            }
        }
        const Status id_st = validate_identifier(snap_name, "Backup", ErrorCode::InvalidArgument);
        if (!id_st.ok()) {
            return map_error_response(id_st.error());
        }
        const std::filesystem::path backup_dir =
            config_.data_dir / "_backups" / db_name / snap_name;
        std::lock_guard<std::mutex> wr(managed->db_mutex);
        auto b_res = create_database_backup(*managed->db, backup_dir);
        if (!b_res.ok()) {
            return map_error_response(b_res.error());
        }
        emit_audit(cred.principal_id, req.method, req.path, 201, "backup:" + snap_name);
        nlohmann::json out = {
            {"database", db_name},
            {"backup_name", snap_name},
            {"manifest", b_res.value().to_json()},
        };
        return HttpResponse::json(201, "Created", out.dump());
    }

    // Route: /v1/databases/{db}/collections
    if (segs.size() == 4 && segs[3] == "collections") {
        if (req.method == "GET") {
            std::lock_guard<std::mutex> rd(managed->db_mutex);
            nlohmann::json arr = nlohmann::json::array();
            for (const auto& col_name : managed->db->list_collections()) {
                if (principal_allows_scope(cred, db_name, col_name)) {
                    arr.push_back(col_name);
                }
            }
            return HttpResponse::json(200, "OK", nlohmann::json{{"collections", arr}}.dump());
        }
        if (req.method == "POST") {
            if (!role_allows(cred.role, PrincipalRole::Admin)) {
                emit_audit(cred.principal_id, req.method, req.path, 403, "forbidden");
                return make_api_error(403, "Forbidden", "FORBIDDEN",
                                      "Admin role required to create collections");
            }
            auto body_res = parse_json_body();
            if (!body_res.ok()) {
                return map_error_response(body_res.error());
            }
            if (!body_res.value().contains("name") || !body_res.value()["name"].is_string()) {
                return make_api_error(400, "Bad Request", "INVALID_ARGUMENT",
                                      "Missing string 'name'");
            }
            const std::string col_name = body_res.value()["name"].get<std::string>();
            if (!principal_allows_scope(cred, db_name, col_name)) {
                return make_api_error(403, "Forbidden", "FORBIDDEN",
                                      "Access denied for requested collection");
            }
            std::lock_guard<std::mutex> wr(managed->db_mutex);
            auto col_res = managed->db->create_collection(col_name);
            if (!col_res.ok()) {
                return map_error_response(col_res.error());
            }
            emit_audit(cred.principal_id, req.method, req.path, 201,
                       "create_collection:" + col_name);
            return HttpResponse::json(
                201, "Created",
                nlohmann::json{{"name", col_name}, {"id", col_res.value()->id()}}.dump());
        }
    }

    // Remaining routes require /v1/databases/{db}/collections/{collection}...
    if (segs.size() < 5 || segs[3] != "collections") {
        return make_api_error(404, "Not Found", "ROUTE_NOT_FOUND", "Unknown API endpoint");
    }
    const std::string& col_name = segs[4];
    if (!principal_allows_scope(cred, db_name, col_name)) {
        emit_audit(cred.principal_id, req.method, req.path, 403, "forbidden_collection");
        return make_api_error(403, "Forbidden", "FORBIDDEN",
                              "Access denied for requested collection");
    }

    // DELETE /v1/databases/{db}/collections/{col}
    if (segs.size() == 5 && req.method == "DELETE") {
        if (!role_allows(cred.role, PrincipalRole::Admin)) {
            emit_audit(cred.principal_id, req.method, req.path, 403, "forbidden");
            return make_api_error(403, "Forbidden", "FORBIDDEN",
                                  "Admin role required to drop collections");
        }
        std::lock_guard<std::mutex> wr(managed->db_mutex);
        const Status st = managed->db->drop_collection(col_name);
        if (!st.ok()) {
            return map_error_response(st.error());
        }
        emit_audit(cred.principal_id, req.method, req.path, 200, "drop_collection:" + col_name);
        return HttpResponse::json(200, "OK", nlohmann::json{{"dropped", col_name}}.dump());
    }

    // Document routes: /v1/databases/{db}/collections/{col}/documents...
    if (segs.size() >= 6 && segs[5] == "documents") {
        // POST /documents (insert one)
        if (segs.size() == 6 && req.method == "POST") {
            if (!role_allows(cred.role, PrincipalRole::Writer)) {
                return make_api_error(403, "Forbidden", "FORBIDDEN",
                                      "Writer role required to insert documents");
            }
            auto body_res = parse_json_body();
            if (!body_res.ok()) {
                return map_error_response(body_res.error());
            }
            std::lock_guard<std::mutex> wr(managed->db_mutex);
            auto col_res = managed->db->collection(col_name);
            if (!col_res.ok()) {
                return map_error_response(col_res.error());
            }
            auto ins_res = col_res.value()->insert(std::move(body_res.value()));
            if (!ins_res.ok()) {
                return map_error_response(ins_res.error());
            }
            nlohmann::json out = {{"_id", ins_res.value().value()}};
            if (col_res.value()->last_validation_report().has_value() &&
                !col_res.value()->last_validation_report()->valid) {
                out["warnings"] = col_res.value()->last_validation_report()->format_summary();
            }
            return HttpResponse::json(201, "Created", out.dump());
        }

        // POST /documents/batch
        if (segs.size() == 7 && segs[6] == "batch" && req.method == "POST") {
            if (!role_allows(cred.role, PrincipalRole::Writer)) {
                return make_api_error(403, "Forbidden", "FORBIDDEN",
                                      "Writer role required for batch insert");
            }
            auto body_res = parse_json_body();
            if (!body_res.ok()) {
                return map_error_response(body_res.error());
            }
            const auto& body = body_res.value();
            if (!body.contains("documents") || !body["documents"].is_array()) {
                return make_api_error(400, "Bad Request", "INVALID_ARGUMENT",
                                      "Missing array 'documents'");
            }
            const std::string idempotency =
                (body.contains("idempotency") && body["idempotency"].is_string())
                    ? body["idempotency"].get<std::string>()
                    : "skip";
            if (idempotency != "skip" && idempotency != "fail") {
                return make_api_error(400, "Bad Request", "INVALID_ARGUMENT",
                                      "Invalid idempotency mode");
            }

            std::lock_guard<std::mutex> wr(managed->db_mutex);
            auto col_res = managed->db->collection(col_name);
            if (!col_res.ok()) {
                return map_error_response(col_res.error());
            }
            Collection* col = col_res.value();

            auto tid_res = managed->db->begin_transaction();
            if (!tid_res.ok()) {
                return map_error_response(tid_res.error());
            }

            std::size_t total = body["documents"].size();
            std::size_t inserted = 0;
            std::size_t skipped_duplicates = 0;
            std::size_t rejected_count = 0;
            std::size_t warning_count = 0;
            nlohmann::json rejected_arr = nlohmann::json::array();
            nlohmann::json warning_arr = nlohmann::json::array();
            static constexpr std::size_t kMaxDetailItems = 100;

            for (std::size_t i = 0; i < body["documents"].size(); ++i) {
                const auto& doc_val = body["documents"][i];
                if (!doc_val.is_object()) {
                    ++rejected_count;
                    if (rejected_arr.size() < kMaxDetailItems) {
                        rejected_arr.push_back({{"batch_index", i},
                                                {"id", nullptr},
                                                {"error_code", "INVALID_DOCUMENT"},
                                                {"message", "Batch element must be JSON object"}});
                    }
                    continue;
                }

                std::string id_str;
                if (doc_val.contains("_id") && doc_val["_id"].is_string()) {
                    id_str = doc_val["_id"].get<std::string>();
                    if (idempotency == "skip") {
                        auto id_res = DocumentId::from_string(id_str);
                        if (id_res.ok() && col->contains(id_res.value())) {
                            ++skipped_duplicates;
                            continue;
                        }
                    }
                }

                auto ins = col->insert(doc_val);
                if (!ins.ok()) {
                    if (idempotency == "skip" &&
                        ins.error().code == ErrorCode::DuplicateDocumentId) {
                        ++skipped_duplicates;
                        continue;
                    }
                    ++rejected_count;
                    if (rejected_arr.size() < kMaxDetailItems) {
                        rejected_arr.push_back({
                            {"batch_index", i},
                            {"id", id_str.empty() ? nlohmann::json(nullptr) : nlohmann::json(id_str)},
                            {"error_code", std::string(to_string(ins.error().code))},
                            {"message", ins.error().message},
                            {"detail", sanitize_error_detail(ins.error().detail)},
                        });
                    }
                    continue;
                }

                ++inserted;
                if (col->last_validation_report().has_value() &&
                    !col->last_validation_report()->valid) {
                    ++warning_count;
                    if (warning_arr.size() < kMaxDetailItems) {
                        warning_arr.push_back({
                            {"batch_index", i},
                            {"id", ins.value().value()},
                            {"issues", col->last_validation_report()->format_summary()},
                        });
                    }
                }
            }

            const Status cm = managed->db->commit_transaction(tid_res.value());
            if (!cm.ok()) {
                return map_error_response(cm.error());
            }

            const nlohmann::json res = {
                {"total", total},
                {"inserted", inserted},
                {"skipped_duplicates", skipped_duplicates},
                {"rejected_count", rejected_count},
                {"warning_count", warning_count},
                {"rejected", std::move(rejected_arr)},
                {"warnings", std::move(warning_arr)},
                {"schema_version", col->observed_schema().schema_version},
            };
            return HttpResponse::json(200, "OK", res.dump());
        }

        // GET/PATCH/DELETE /documents/{id}
        if (segs.size() == 7) {
            auto id_res = DocumentId::from_string(segs[6]);
            if (!id_res.ok()) {
                return map_error_response(id_res.error());
            }
            if (req.method == "GET") {
                std::lock_guard<std::mutex> rd(managed->db_mutex);
                auto col_res = managed->db->collection(col_name);
                if (!col_res.ok()) {
                    return map_error_response(col_res.error());
                }
                auto doc_res = col_res.value()->find_by_id(id_res.value());
                if (!doc_res.ok()) {
                    return map_error_response(doc_res.error());
                }
                return HttpResponse::json(200, "OK", doc_res.value().json().dump());
            }
            if (req.method == "PATCH") {
                if (!role_allows(cred.role, PrincipalRole::Writer)) {
                    return make_api_error(403, "Forbidden", "FORBIDDEN",
                                          "Writer role required to update documents");
                }
                auto body_res = parse_json_body();
                if (!body_res.ok()) {
                    return map_error_response(body_res.error());
                }
                std::lock_guard<std::mutex> wr(managed->db_mutex);
                auto col_res = managed->db->collection(col_name);
                if (!col_res.ok()) {
                    return map_error_response(col_res.error());
                }
                const auto& body = body_res.value();
                Status st = Status::success();
                if (body.contains("$set") || body.contains("$unset")) {
                    DocumentUpdate upd;
                    if (body.contains("$set") && body["$set"].is_object()) {
                        upd.set_fields = body["$set"];
                    }
                    if (body.contains("$unset") && body["$unset"].is_array()) {
                        for (const auto& f : body["$unset"]) {
                            if (f.is_string()) {
                                upd.unset_fields.push_back(f.get<std::string>());
                            }
                        }
                    }
                    st = col_res.value()->update_by_id(id_res.value(), upd);
                } else {
                    st = col_res.value()->update_by_id(id_res.value(), body);
                }
                if (!st.ok()) {
                    return map_error_response(st.error());
                }
                nlohmann::json out = {{"_id", id_res.value().value()}, {"updated", true}};
                if (col_res.value()->last_validation_report().has_value() &&
                    !col_res.value()->last_validation_report()->valid) {
                    out["warnings"] = col_res.value()->last_validation_report()->format_summary();
                }
                return HttpResponse::json(200, "OK", out.dump());
            }
            if (req.method == "DELETE") {
                if (!role_allows(cred.role, PrincipalRole::Writer)) {
                    return make_api_error(403, "Forbidden", "FORBIDDEN",
                                          "Writer role required to delete documents");
                }
                std::lock_guard<std::mutex> wr(managed->db_mutex);
                auto col_res = managed->db->collection(col_name);
                if (!col_res.ok()) {
                    return map_error_response(col_res.error());
                }
                const Status st = col_res.value()->delete_by_id(id_res.value());
                if (!st.ok()) {
                    return map_error_response(st.error());
                }
                return HttpResponse::json(
                    200, "OK",
                    nlohmann::json{{"_id", id_res.value().value()}, {"deleted", true}}.dump());
            }
        }
    }

    // POST /v1/databases/{db}/collections/{col}/query
    if (segs.size() == 6 && segs[5] == "query" && req.method == "POST") {
        auto body_res = parse_json_body();
        if (!body_res.ok()) {
            return map_error_response(body_res.error());
        }
        nlohmann::json q_json = std::move(body_res.value());
        q_json["collection"] = col_name;

        QueryLimits limits;
        limits.default_limit = (std::min)(limits.default_limit, config_.max_query_limit);
        limits.max_limit = config_.max_query_limit;

        auto parsed = QueryParser::from_json(q_json, limits);
        if (!parsed.ok()) {
            return map_error_response(parsed.error());
        }

        std::lock_guard<std::mutex> rd(managed->db_mutex);
        auto res = managed->db->execute_query(parsed.value());
        if (!res.ok()) {
            return map_error_response(res.error());
        }
        nlohmann::json out = {
            {"documents", res.value().documents},
            {"explain", res.value().explain.to_json()},
        };
        return HttpResponse::json(200, "OK", out.dump());
    }

    // Indexes: /v1/databases/{db}/collections/{col}/indexes...
    if (segs.size() >= 6 && segs[5] == "indexes") {
        if (segs.size() == 6 && req.method == "GET") {
            std::lock_guard<std::mutex> rd(managed->db_mutex);
            auto col_res = managed->db->collection(col_name);
            if (!col_res.ok()) {
                return map_error_response(col_res.error());
            }
            nlohmann::json arr = nlohmann::json::array();
            for (const auto& meta : col_res.value()->list_indexes()) {
                arr.push_back({
                    {"name", meta.name},
                    {"field_path", meta.field_path},
                    {"type", std::string(to_string(meta.type))},
                    {"unique", meta.unique},
                });
            }
            return HttpResponse::json(200, "OK", nlohmann::json{{"indexes", arr}}.dump());
        }
        if (segs.size() == 6 && req.method == "POST") {
            if (!role_allows(cred.role, PrincipalRole::Admin)) {
                emit_audit(cred.principal_id, req.method, req.path, 403, "forbidden");
                return make_api_error(403, "Forbidden", "FORBIDDEN",
                                      "Admin role required to create indexes");
            }
            auto body_res = parse_json_body();
            if (!body_res.ok()) {
                return map_error_response(body_res.error());
            }
            const auto& b = body_res.value();
            if (!b.contains("name") || !b["name"].is_string() || !b.contains("field_path") ||
                !b["field_path"].is_string() || !b.contains("type") || !b["type"].is_string()) {
                return make_api_error(400, "Bad Request", "INVALID_ARGUMENT",
                                      "Index requires string fields 'name', 'field_path', 'type'");
            }
            const std::string t_str = b["type"].get<std::string>();
            IndexType t = IndexType::Hash;
            if (t_str == "hash") {
                t = IndexType::Hash;
            } else if (t_str == "btree") {
                t = IndexType::BPlusTree;
            } else {
                return make_api_error(400, "Bad Request", "INVALID_INDEX_DEFINITION",
                                      "Index type must be 'hash' or 'btree'");
            }
            const bool unique =
                (b.contains("unique") && b["unique"].is_boolean()) ? b["unique"].get<bool>() : false;

            std::lock_guard<std::mutex> wr(managed->db_mutex);
            auto col_res = managed->db->collection(col_name);
            if (!col_res.ok()) {
                return map_error_response(col_res.error());
            }
            const Status st = col_res.value()->create_index(
                b["name"].get<std::string>(), b["field_path"].get<std::string>(), t, unique);
            if (!st.ok()) {
                return map_error_response(st.error());
            }
            emit_audit(cred.principal_id, req.method, req.path, 201,
                       "create_index:" + b["name"].get<std::string>());
            return HttpResponse::json(201, "Created",
                                      nlohmann::json{{"name", b["name"]}, {"created", true}}.dump());
        }
        if (segs.size() == 7 && req.method == "DELETE") {
            if (!role_allows(cred.role, PrincipalRole::Admin)) {
                emit_audit(cred.principal_id, req.method, req.path, 403, "forbidden");
                return make_api_error(403, "Forbidden", "FORBIDDEN",
                                      "Admin role required to drop indexes");
            }
            std::lock_guard<std::mutex> wr(managed->db_mutex);
            auto col_res = managed->db->collection(col_name);
            if (!col_res.ok()) {
                return map_error_response(col_res.error());
            }
            const Status st = col_res.value()->drop_index(segs[6]);
            if (!st.ok()) {
                return map_error_response(st.error());
            }
            emit_audit(cred.principal_id, req.method, req.path, 200, "drop_index:" + segs[6]);
            return HttpResponse::json(200, "OK", nlohmann::json{{"dropped", segs[6]}}.dump());
        }
    }

    // Schema routes: /v1/databases/{db}/collections/{col}/schema...
    if (segs.size() >= 6 && segs[5] == "schema") {
        if (segs.size() == 6 && req.method == "GET") {
            std::lock_guard<std::mutex> rd(managed->db_mutex);
            auto col_res = managed->db->collection(col_name);
            if (!col_res.ok()) {
                return map_error_response(col_res.error());
            }
            nlohmann::json out = {
                {"observed", col_res.value()->observed_schema().to_json()},
                {"enforced", col_res.value()->enforced_schema().to_json()},
                {"sample_policy", std::string(to_string(col_res.value()->schema_sample_policy()))},
            };
            return HttpResponse::json(200, "OK", out.dump());
        }
        if (segs.size() == 7 && segs[6] == "rules" && req.method == "PUT") {
            if (!role_allows(cred.role, PrincipalRole::Admin)) {
                emit_audit(cred.principal_id, req.method, req.path, 403, "forbidden");
                return make_api_error(403, "Forbidden", "FORBIDDEN",
                                      "Admin role required to modify schema rules");
            }
            auto body_res = parse_json_body();
            if (!body_res.ok()) {
                return map_error_response(body_res.error());
            }
            auto sch_res = EnforcedSchema::from_json(body_res.value());
            if (!sch_res.ok()) {
                return map_error_response(sch_res.error());
            }
            std::lock_guard<std::mutex> wr(managed->db_mutex);
            auto col_res = managed->db->collection(col_name);
            if (!col_res.ok()) {
                return map_error_response(col_res.error());
            }
            const Status st = col_res.value()->set_enforced_schema(std::move(sch_res.value()));
            if (!st.ok()) {
                return map_error_response(st.error());
            }
            emit_audit(cred.principal_id, req.method, req.path, 200,
                       "set_schema_rules:" + col_name);
            return HttpResponse::json(200, "OK",
                                      col_res.value()->enforced_schema().to_json().dump());
        }
        if (segs.size() == 7 && segs[6] == "drift" && req.method == "GET") {
            std::lock_guard<std::mutex> rd(managed->db_mutex);
            auto col_res = managed->db->collection(col_name);
            if (!col_res.ok()) {
                return map_error_response(col_res.error());
            }
            nlohmann::json arr = nlohmann::json::array();
            for (const auto& ev : col_res.value()->drift_events()) {
                arr.push_back(ev.to_json());
            }
            return HttpResponse::json(200, "OK", nlohmann::json{{"drift_events", arr}}.dump());
        }
    }

    return make_api_error(404, "Not Found", "ROUTE_NOT_FOUND", "Unknown API endpoint");
}

}  // namespace nexus
