#include "nexus/http_server.hpp"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <sstream>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif

namespace nexus {

namespace {

#ifdef _WIN32
using NativeSocket = SOCKET;
constexpr NativeSocket kInvalidNativeSocket = INVALID_SOCKET;

struct WinsockGuard {
    WinsockGuard() {
        WSADATA data{};
        (void)WSAStartup(MAKEWORD(2, 2), &data);
    }
    ~WinsockGuard() {
        WSACleanup();
    }
};

void ensure_winsock_initialized() {
    static WinsockGuard guard;
}

void close_native_socket(NativeSocket s) noexcept {
    if (s != INVALID_SOCKET) {
        closesocket(s);
    }
}

void set_socket_timeout(NativeSocket s, std::uint32_t ms) noexcept {
    const DWORD tv = static_cast<DWORD>(ms);
    (void)setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
    (void)setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
}
#else
using NativeSocket = int;
constexpr NativeSocket kInvalidNativeSocket = -1;

void ensure_winsock_initialized() {}

void close_native_socket(NativeSocket s) noexcept {
    if (s >= 0) {
        close(s);
    }
}

void set_socket_timeout(NativeSocket s, std::uint32_t ms) noexcept {
    timeval tv{};
    tv.tv_sec = static_cast<long>(ms / 1000U);
    tv.tv_usec = static_cast<long>((ms % 1000U) * 1000U);
    (void)setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    (void)setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}
#endif

std::string to_lower_ascii(std::string_view sv) {
    std::string out(sv);
    for (char& ch : out) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return out;
}

std::string trim_ascii(std::string_view sv) {
    std::size_t start = 0;
    while (start < sv.size() && (sv[start] == ' ' || sv[start] == '\t' || sv[start] == '\r')) {
        ++start;
    }
    std::size_t end = sv.size();
    while (end > start && (sv[end - 1] == ' ' || sv[end - 1] == '\t' || sv[end - 1] == '\r')) {
        --end;
    }
    return std::string(sv.substr(start, end - start));
}

bool send_all(NativeSocket s, std::string_view data) noexcept {
    std::size_t sent = 0;
    while (sent < data.size()) {
        const int chunk = static_cast<int>((std::min)(data.size() - sent, std::size_t{65536}));
        const auto rc = ::send(s, data.data() + sent, chunk, 0);
        if (rc <= 0) {
            return false;
        }
        sent += static_cast<std::size_t>(rc);
    }
    return true;
}

std::string serialize_http_response(const HttpResponse& resp, std::string_view cors_origin) {
    std::ostringstream out;
    out << "HTTP/1.1 " << resp.status_code << ' ' << resp.status_text << "\r\n";
    out << "Connection: close\r\n";
    out << "Content-Length: " << resp.body.size() << "\r\n";
    out << "X-Content-Type-Options: nosniff\r\n";
    out << "Cache-Control: no-store\r\n";
    if (!cors_origin.empty()) {
        out << "Access-Control-Allow-Origin: " << cors_origin << "\r\n";
        out << "Access-Control-Allow-Headers: Content-Type, Authorization, X-API-Key\r\n";
        out << "Access-Control-Allow-Methods: GET, POST, PUT, PATCH, DELETE, OPTIONS\r\n";
    }
    bool has_content_type = false;
    for (const auto& [k, v] : resp.headers) {
        if (to_lower_ascii(k) == "content-type") {
            has_content_type = true;
        }
        out << k << ": " << v << "\r\n";
    }
    if (!has_content_type) {
        out << "Content-Type: application/json; charset=utf-8\r\n";
    }
    out << "\r\n" << resp.body;
    return out.str();
}

}  // namespace

HttpResponse HttpResponse::json(int code, std::string status, std::string json_body) {
    HttpResponse resp;
    resp.status_code = code;
    resp.status_text = std::move(status);
    resp.headers["Content-Type"] = "application/json; charset=utf-8";
    resp.body = std::move(json_body);
    return resp;
}

HttpServer::HttpServer(HttpServerConfig config, RequestHandler handler)
    : config_(std::move(config)), handler_(std::move(handler)) {}

HttpServer::~HttpServer() {
    stop();
}

Status HttpServer::start() {
    if (running_.load()) {
        return make_error(ErrorCode::InvalidArgument, "HTTP server is already running");
    }
    ensure_winsock_initialized();

    NativeSocket sock = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (sock == kInvalidNativeSocket) {
        return make_error(ErrorCode::IoError, "Failed to create TCP listen socket");
    }

    int opt = 1;
#ifdef _WIN32
    (void)setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&opt),
                     sizeof(opt));
#else
    (void)setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
#endif

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(config_.port);
    if (::inet_pton(AF_INET, config_.host.c_str(), &addr.sin_addr) != 1) {
        close_native_socket(sock);
        return make_error(ErrorCode::InvalidArgument, "Invalid listen IPv4 host address",
                          config_.host);
    }

    if (::bind(sock, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
        close_native_socket(sock);
        return make_error(ErrorCode::IoError, "Failed to bind HTTP listen socket",
                          config_.host + ":" + std::to_string(config_.port));
    }
    if (::listen(sock, 128) != 0) {
        close_native_socket(sock);
        return make_error(ErrorCode::IoError, "Failed to listen on HTTP socket");
    }

    sockaddr_in bound{};
#ifdef _WIN32
    int bound_len = sizeof(bound);
#else
    socklen_t bound_len = sizeof(bound);
#endif
    if (::getsockname(sock, reinterpret_cast<sockaddr*>(&bound), &bound_len) == 0) {
        bound_port_ = ntohs(bound.sin_port);
    } else {
        bound_port_ = config_.port;
    }

    listen_sock_ = static_cast<std::uintptr_t>(sock);
    running_.store(true);
    accept_thread_ = std::thread([this]() { accept_loop(); });
    return Status::success();
}

void HttpServer::stop() {
    const bool was_running = running_.exchange(false);
    const NativeSocket sock = static_cast<NativeSocket>(listen_sock_);
    listen_sock_ = static_cast<std::uintptr_t>(kInvalidNativeSocket);
    if (sock != kInvalidNativeSocket) {
        close_native_socket(sock);
    }
    if (was_running && accept_thread_.joinable()) {
        accept_thread_.join();
    }
    std::vector<std::unique_ptr<WorkerSlot>> to_join;
    {
        std::lock_guard<std::mutex> lock(workers_mutex_);
        to_join = std::move(worker_threads_);
    }
    for (auto& slot : to_join) {
        if (slot->thread.joinable()) {
            slot->thread.join();
        }
    }
}

void HttpServer::accept_loop() {
    const NativeSocket listen_fd = static_cast<NativeSocket>(listen_sock_);
    while (running_.load()) {
        sockaddr_in client_addr{};
#ifdef _WIN32
        int client_len = sizeof(client_addr);
#else
        socklen_t client_len = sizeof(client_addr);
#endif
        NativeSocket client =
            ::accept(listen_fd, reinterpret_cast<sockaddr*>(&client_addr), &client_len);
        if (client == kInvalidNativeSocket) {
            if (!running_.load()) {
                break;
            }
            continue;
        }

        char ip_buf[64]{};
        const char* ip_ptr =
            ::inet_ntop(AF_INET, &client_addr.sin_addr, ip_buf, sizeof(ip_buf));
        std::string remote = (ip_ptr != nullptr) ? std::string(ip_ptr) : "unknown";

        std::lock_guard<std::mutex> lock(workers_mutex_);
        worker_threads_.erase(
            std::remove_if(worker_threads_.begin(), worker_threads_.end(),
                           [](const std::unique_ptr<WorkerSlot>& slot) {
                               if (slot->done.load()) {
                                   if (slot->thread.joinable()) {
                                       slot->thread.join();
                                   }
                                   return true;
                               }
                               return false;
                           }),
            worker_threads_.end());
        auto slot = std::make_unique<WorkerSlot>();
        WorkerSlot* slot_ptr = slot.get();
        slot->thread = std::thread([this, raw = static_cast<std::uintptr_t>(client),
                                    remote = std::move(remote), slot_ptr]() mutable {
            handle_client(raw, std::move(remote));
            slot_ptr->done.store(true);
        });
        worker_threads_.push_back(std::move(slot));
    }
}

void HttpServer::handle_client(std::uintptr_t raw_sock, std::string remote_addr) {
    const NativeSocket sock = static_cast<NativeSocket>(raw_sock);
    set_socket_timeout(sock, config_.io_timeout_ms);

    std::string raw_buf;
    raw_buf.reserve(4096);
    std::size_t header_end = std::string::npos;

    char chunk[4096]{};
    while (header_end == std::string::npos) {
        const auto n = ::recv(sock, chunk, sizeof(chunk), 0);
        if (n <= 0) {
            close_native_socket(sock);
            return;
        }
        raw_buf.append(chunk, static_cast<std::size_t>(n));
        if (raw_buf.size() > config_.max_header_bytes) {
            const HttpResponse err = HttpResponse::json(
                431, "Request Header Fields Too Large",
                R"({"error":{"code":"HEADERS_TOO_LARGE","message":"Request headers exceed limit"}})");
            (void)send_all(sock, serialize_http_response(err, config_.cors_origin));
            close_native_socket(sock);
            return;
        }
        header_end = raw_buf.find("\r\n\r\n");
    }

    const std::string header_block = raw_buf.substr(0, header_end);
    std::string body_part = raw_buf.substr(header_end + 4U);

    std::istringstream hstream(header_block);
    std::string request_line;
    if (!std::getline(hstream, request_line)) {
        close_native_socket(sock);
        return;
    }
    if (!request_line.empty() && request_line.back() == '\r') {
        request_line.pop_back();
    }

    std::istringstream rline_stream(request_line);
    HttpRequest req;
    std::string version;
    if (!(rline_stream >> req.method >> req.raw_target >> version)) {
        const HttpResponse err = HttpResponse::json(
            400, "Bad Request",
            R"({"error":{"code":"INVALID_REQUEST","message":"Malformed HTTP request line"}})");
        (void)send_all(sock, serialize_http_response(err, config_.cors_origin));
        close_native_socket(sock);
        return;
    }
    req.remote_addr = std::move(remote_addr);

    const std::size_t qmark = req.raw_target.find('?');
    if (qmark == std::string::npos) {
        req.path = req.raw_target;
    } else {
        req.path = req.raw_target.substr(0, qmark);
        const std::string qs = req.raw_target.substr(qmark + 1U);
        std::istringstream qstream(qs);
        std::string pair;
        while (std::getline(qstream, pair, '&')) {
            const std::size_t eq = pair.find('=');
            if (eq == std::string::npos) {
                req.query_params[pair] = "";
            } else {
                req.query_params[pair.substr(0, eq)] = pair.substr(eq + 1U);
            }
        }
    }

    std::size_t content_length = 0;
    std::string hline;
    while (std::getline(hstream, hline)) {
        if (!hline.empty() && hline.back() == '\r') {
            hline.pop_back();
        }
        const std::size_t colon = hline.find(':');
        if (colon == std::string::npos) {
            continue;
        }
        const std::string key = to_lower_ascii(trim_ascii(hline.substr(0, colon)));
        const std::string val = trim_ascii(hline.substr(colon + 1U));
        req.headers[key] = val;
        if (key == "content-length") {
            try {
                content_length = std::stoull(val);
            } catch (...) {
                const HttpResponse err = HttpResponse::json(
                    400, "Bad Request",
                    R"({"error":{"code":"INVALID_REQUEST","message":"Invalid Content-Length"}})");
                (void)send_all(sock, serialize_http_response(err, config_.cors_origin));
                close_native_socket(sock);
                return;
            }
        }
    }

    if (content_length > config_.max_request_bytes) {
        const HttpResponse err = HttpResponse::json(
            413, "Payload Too Large",
            R"({"error":{"code":"PAYLOAD_TOO_LARGE","message":"Request body exceeds maximum allowed size"}})");
        (void)send_all(sock, serialize_http_response(err, config_.cors_origin));
        close_native_socket(sock);
        return;
    }

    while (body_part.size() < content_length) {
        const auto n = ::recv(sock, chunk, sizeof(chunk), 0);
        if (n <= 0) {
            const HttpResponse err = HttpResponse::json(
                408, "Request Timeout",
                R"({"error":{"code":"REQUEST_TIMEOUT","message":"Timed out reading request body"}})");
            (void)send_all(sock, serialize_http_response(err, config_.cors_origin));
            close_native_socket(sock);
            return;
        }
        body_part.append(chunk, static_cast<std::size_t>(n));
        if (body_part.size() > config_.max_request_bytes) {
            const HttpResponse err = HttpResponse::json(
                413, "Payload Too Large",
                R"({"error":{"code":"PAYLOAD_TOO_LARGE","message":"Request body exceeds maximum allowed size"}})");
            (void)send_all(sock, serialize_http_response(err, config_.cors_origin));
            close_native_socket(sock);
            return;
        }
    }
    if (body_part.size() > content_length) {
        body_part.resize(content_length);
    }
    req.body = std::move(body_part);

    if (req.method == "OPTIONS" && !config_.cors_origin.empty()) {
        HttpResponse preflight;
        preflight.status_code = 204;
        preflight.status_text = "No Content";
        (void)send_all(sock, serialize_http_response(preflight, config_.cors_origin));
        close_native_socket(sock);
        return;
    }

    HttpResponse resp;
    try {
        resp = handler_(req);
    } catch (...) {
        resp = HttpResponse::json(
            500, "Internal Server Error",
            R"({"error":{"code":"INTERNAL_ERROR","message":"Unexpected server error"}})");
    }
    (void)send_all(sock, serialize_http_response(resp, config_.cors_origin));
    close_native_socket(sock);
}

}  // namespace nexus
