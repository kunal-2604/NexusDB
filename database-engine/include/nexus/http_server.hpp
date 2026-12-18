#pragma once

#include "nexus/error.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace nexus {

struct HttpRequest {
    std::string method;
    std::string raw_target;
    std::string path;
    std::unordered_map<std::string, std::string> query_params;
    std::unordered_map<std::string, std::string> headers;  // Lowercased header names.
    std::string body;
    std::string remote_addr;
};

struct HttpResponse {
    int status_code{200};
    std::string status_text{"OK"};
    std::unordered_map<std::string, std::string> headers;
    std::string body;

    [[nodiscard]] static HttpResponse json(int code, std::string status, std::string json_body);
};

struct HttpServerConfig {
    std::string host{"127.0.0.1"};
    std::uint16_t port{8080};
    std::size_t max_request_bytes{2U * 1024U * 1024U};
    std::size_t max_header_bytes{16U * 1024U};
    std::uint32_t io_timeout_ms{15000};
    std::string cors_origin;
};

/// Lightweight portable HTTP/1.1 JSON server built over Winsock2 / POSIX sockets.
class HttpServer {
public:
    using RequestHandler = std::function<HttpResponse(const HttpRequest&)>;

    HttpServer(HttpServerConfig config, RequestHandler handler);
    ~HttpServer();

    HttpServer(const HttpServer&) = delete;
    HttpServer& operator=(const HttpServer&) = delete;

    [[nodiscard]] Status start();
    void stop();

    [[nodiscard]] bool is_running() const noexcept {
        return running_.load();
    }

    [[nodiscard]] std::uint16_t bound_port() const noexcept {
        return bound_port_;
    }

private:
    struct WorkerSlot {
        std::thread thread;
        std::atomic<bool> done{false};
    };

    void accept_loop();
    void handle_client(std::uintptr_t raw_sock, std::string remote_addr);

    HttpServerConfig config_;
    RequestHandler handler_;
    std::atomic<bool> running_{false};
    std::uint16_t bound_port_{0};
    std::uintptr_t listen_sock_{static_cast<std::uintptr_t>(~0ULL)};
    std::thread accept_thread_;
    std::mutex workers_mutex_;
    std::vector<std::unique_ptr<WorkerSlot>> worker_threads_;
};

}  // namespace nexus
