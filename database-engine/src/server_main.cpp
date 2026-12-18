#include "nexus/http_server.hpp"
#include "nexus/server_engine.hpp"
#include "nexus/version.hpp"

#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <string_view>
#include <thread>

namespace {

std::atomic<bool> g_stop_requested{false};

std::string read_env_var(const char* name) {
#ifdef _WIN32
    char* raw = nullptr;
    std::size_t len = 0;
    if (_dupenv_s(&raw, &len, name) != 0 || raw == nullptr) {
        return "";
    }
    std::string out(raw);
    std::free(raw);
    return out;
#else
    const char* raw = std::getenv(name);
    return raw != nullptr ? std::string(raw) : "";
#endif
}

void signal_handler(int) {
    g_stop_requested.store(true);
}

void print_usage() {
    std::cout
        << nexus::format_version_banner() << " (Server)\n"
        << "Usage:\n"
        << "  nexus_server --data-dir <dir> [options]\n\n"
        << "Options:\n"
        << "  --host <ipv4>              Listen address (default: 127.0.0.1)\n"
        << "  --port <port>              TCP port (default: 8080; 0 = ephemeral)\n"
        << "  --auth-config <json_file>  JSON array/object of hashed API keys and roles\n"
        << "  --dev-admin-key-env <var>  Env var containing dev admin API key (hashed at load)\n"
        << "  --allow-anonymous          Disable authentication (isolated dev/test only)\n"
        << "  --max-request-bytes <N>    Max HTTP body bytes (default: 2097152)\n"
        << "  --max-query-limit <N>      Max query result limit (default: 1000)\n"
        << "  --rate-limit <N>           Max requests/minute per principal (0 = unlimited)\n"
        << "  --cors-origin <origin>     Optional Access-Control-Allow-Origin header\n";
}

bool load_auth_config(const std::filesystem::path& path,
                      std::vector<nexus::ApiKeyCredential>& out) {
    std::ifstream in(path);
    if (!in.is_open()) {
        std::cerr << "Failed to open auth config: " << path.string() << '\n';
        return false;
    }
    nlohmann::json j = nlohmann::json::parse(in, nullptr, false);
    if (j.is_discarded()) {
        std::cerr << "Malformed JSON in auth config\n";
        return false;
    }
    const nlohmann::json& arr = j.is_object() && j.contains("keys") ? j["keys"] : j;
    if (!arr.is_array()) {
        std::cerr << "Auth config must contain an array of key descriptors\n";
        return false;
    }
    for (const auto& item : arr) {
        if (!item.is_object() || !item.contains("principal_id") ||
            !item["principal_id"].is_string() || !item.contains("role") ||
            !item["role"].is_string()) {
            std::cerr << "Invalid key descriptor in auth config\n";
            return false;
        }
        auto role_res = nexus::parse_principal_role(item["role"].get<std::string>());
        if (!role_res.ok()) {
            std::cerr << role_res.error().format() << '\n';
            return false;
        }
        std::set<std::string> dbs;
        if (item.contains("allowed_databases") && item["allowed_databases"].is_array()) {
            for (const auto& d : item["allowed_databases"]) {
                if (d.is_string()) {
                    dbs.insert(d.get<std::string>());
                }
            }
        }
        std::set<std::string> cols;
        if (item.contains("allowed_collections") && item["allowed_collections"].is_array()) {
            for (const auto& c : item["allowed_collections"]) {
                if (c.is_string()) {
                    cols.insert(c.get<std::string>());
                }
            }
        }
        if (item.contains("key_sha256") && item["key_sha256"].is_string()) {
            nexus::ApiKeyCredential cred;
            cred.principal_id = item["principal_id"].get<std::string>();
            cred.key_sha256 = item["key_sha256"].get<std::string>();
            cred.role = role_res.value();
            cred.allowed_databases = std::move(dbs);
            cred.allowed_collections = std::move(cols);
            out.push_back(std::move(cred));
        } else if (item.contains("raw_key_env") && item["raw_key_env"].is_string()) {
            const std::string env_val = read_env_var(item["raw_key_env"].get<std::string>().c_str());
            if (!env_val.empty()) {
                out.push_back(nexus::ApiKeyCredential::from_raw_key(
                    item["principal_id"].get<std::string>(), env_val, role_res.value(),
                    std::move(dbs), std::move(cols)));
            }
        } else {
            std::cerr << "Key descriptor must supply 'key_sha256' or 'raw_key_env'\n";
            return false;
        }
    }
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    nexus::ServerEngineConfig engine_cfg;
    nexus::HttpServerConfig http_cfg;
    std::filesystem::path auth_config_path;
    std::string dev_admin_env;

    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg == "--help" || arg == "-h") {
            print_usage();
            return 0;
        } else if (arg == "--data-dir" && i + 1 < argc) {
            engine_cfg.data_dir = argv[++i];
        } else if (arg == "--host" && i + 1 < argc) {
            http_cfg.host = argv[++i];
        } else if (arg == "--port" && i + 1 < argc) {
            http_cfg.port = static_cast<std::uint16_t>(std::stoul(argv[++i]));
        } else if (arg == "--auth-config" && i + 1 < argc) {
            auth_config_path = argv[++i];
        } else if (arg == "--dev-admin-key-env" && i + 1 < argc) {
            dev_admin_env = argv[++i];
        } else if (arg == "--allow-anonymous") {
            engine_cfg.auth_enabled = false;
        } else if (arg == "--max-request-bytes" && i + 1 < argc) {
            const std::size_t bytes = std::stoull(argv[++i]);
            engine_cfg.max_request_bytes = bytes;
            http_cfg.max_request_bytes = bytes;
        } else if (arg == "--max-query-limit" && i + 1 < argc) {
            engine_cfg.max_query_limit = std::stoull(argv[++i]);
        } else if (arg == "--rate-limit" && i + 1 < argc) {
            engine_cfg.rate_limit_per_minute = std::stoull(argv[++i]);
        } else if (arg == "--cors-origin" && i + 1 < argc) {
            http_cfg.cors_origin = argv[++i];
        }
    }

    if (engine_cfg.data_dir.empty()) {
        print_usage();
        return 1;
    }
    if (!auth_config_path.empty() && !load_auth_config(auth_config_path, engine_cfg.credentials)) {
        return 1;
    }
    if (!dev_admin_env.empty()) {
        const std::string val = read_env_var(dev_admin_env.c_str());
        if (!val.empty()) {
            engine_cfg.credentials.push_back(nexus::ApiKeyCredential::from_raw_key(
                "dev_admin", val, nexus::PrincipalRole::Admin));
        }
    }
    if (engine_cfg.auth_enabled && engine_cfg.credentials.empty()) {
        std::cerr << "Auth is enabled but no API keys loaded. Supply --auth-config, "
                     "--dev-admin-key-env, or --allow-anonymous.\n";
        return 1;
    }

    auto engine_res = nexus::ServerEngine::create(std::move(engine_cfg));
    if (!engine_res.ok()) {
        std::cerr << engine_res.error().format() << '\n';
        return 1;
    }
    auto engine = std::move(engine_res.value());

    nexus::HttpServer server(http_cfg, [&engine](const nexus::HttpRequest& req) {
        return engine->handle(req);
    });
    const nexus::Status st = server.start();
    if (!st.ok()) {
        std::cerr << st.error().format() << '\n';
        return 1;
    }

    std::signal(SIGINT, signal_handler);
    std::signal(SIGTERM, signal_handler);

    std::cout << "NexusDB Server listening on http://" << http_cfg.host << ':'
              << server.bound_port() << " (auth=" << (engine ? "ready" : "off") << ")"
              << std::endl;

    while (!g_stop_requested.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    server.stop();
    (void)engine->shutdown();
    return 0;
}
