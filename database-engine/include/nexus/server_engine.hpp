#pragma once

#include "nexus/database.hpp"
#include "nexus/error.hpp"
#include "nexus/http_server.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace nexus {

enum class PrincipalRole {
    Reader = 1,
    Writer = 2,
    Admin = 3,
};

[[nodiscard]] Result<PrincipalRole> parse_principal_role(std::string_view text);

struct ApiKeyCredential {
    std::string principal_id;
    std::string key_sha256;
    PrincipalRole role{PrincipalRole::Reader};
    std::set<std::string> allowed_databases;
    std::set<std::string> allowed_collections;

    [[nodiscard]] static ApiKeyCredential from_raw_key(std::string principal_id,
                                                       std::string_view raw_key,
                                                       PrincipalRole role,
                                                       std::set<std::string> allowed_dbs = {},
                                                       std::set<std::string> allowed_cols = {});
};

struct ServerEngineConfig {
    std::filesystem::path data_dir;
    std::size_t buffer_pool_frames{Collection::kDefaultBufferPoolFrames};
    bool auth_enabled{true};
    std::vector<ApiKeyCredential> credentials;
    std::size_t max_query_limit{1000};
    std::size_t max_request_bytes{2U * 1024U * 1024U};
    std::size_t rate_limit_per_minute{0};  // 0 = disabled.
    std::function<void(std::string_view)> audit_sink;
};

/// Multi-database thread-safe HTTP API coordinator enforcing auth, RBAC, limits, and safe errors.
class ServerEngine {
public:
    [[nodiscard]] static Result<std::unique_ptr<ServerEngine>> create(ServerEngineConfig config);

    ~ServerEngine();
    ServerEngine(const ServerEngine&) = delete;
    ServerEngine& operator=(const ServerEngine&) = delete;

    [[nodiscard]] HttpResponse handle(const HttpRequest& req);
    [[nodiscard]] Status shutdown();

    [[nodiscard]] static nlohmann::json build_openapi_spec();

private:
    struct ManagedDatabase {
        std::mutex db_mutex;
        std::unique_ptr<Database> db;
    };

    explicit ServerEngine(ServerEngineConfig config);
    [[nodiscard]] Status open_existing_databases();

    [[nodiscard]] Result<ApiKeyCredential> authenticate(const HttpRequest& req) const;
    [[nodiscard]] bool check_rate_limit(const std::string& bucket_key);
    void emit_audit(std::string_view principal_id, std::string_view method, std::string_view path,
                    int status_code, std::string_view note = "") const;

    [[nodiscard]] std::shared_ptr<ManagedDatabase> find_database(const std::string& name);
    [[nodiscard]] HttpResponse map_error_response(const Error& err) const;

    ServerEngineConfig config_;
    std::mutex registry_mutex_;
    std::map<std::string, std::shared_ptr<ManagedDatabase>, std::less<>> databases_;

    std::mutex rate_mutex_;
    std::unordered_map<std::string, std::deque<std::chrono::steady_clock::time_point>>
        rate_buckets_;
};

}  // namespace nexus
