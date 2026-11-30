#pragma once
// PORT-ONLY (not in the original; checkpoint 134web1, research/ONLINE_DEPLOY.md §14): omega_server's web admin page.
// The original Medius servers had their own operator tools, which were never on the disc; this is port-made. It is a
// small HTTP/1.1 server of our own (no third-party code) inside omega_server's event loop, off by default
// (web_admin=1), on loopback only in this version (reached over an SSH tunnel), with one self-contained HTML page
// (no CDN) and JSON endpoints. Every action calls OmegaServer::admin_command, the code path of `omega_server admin`
// and the console, with the signed-in admin's name in the audit line.
//
// Transport independent like OmegaServer: the caller feeds the bytes of each connection and gets bytes to send and
// closes through callbacks, so the unit tests drive it in memory and omega_server_main.cpp over a raw TcpServer.

#include "online_server.hpp"

#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace omega::online {

// ---- HTTP/1.1, the subset the page needs ------------------------------------------------------------------------
constexpr std::size_t kHttpMaxHeader = 8192;   // the request line and headers, with their blank line
constexpr std::size_t kHttpMaxBody = 16384;    // a POST's body (Content-Length; no chunked bodies)
constexpr std::size_t kHttpMaxHeaders = 64;
constexpr std::size_t kHttpMaxTarget = 2048;

struct HttpRequest {
    std::string method, target, path, query, version;
    std::vector<std::pair<std::string, std::string>> headers;  // names lower-cased, values trimmed
    std::string body;
    const std::string* header(std::string_view lower_name) const;  // the first; null when absent
};

// Incremental request parser: feed the bytes as they arrive. Strict: CRLF line ends, no obs-fold, one
// Content-Length, no Transfer-Encoding (501), Host required on HTTP/1.1. Errors: 400, 413 (body too long), 431
// (headers too long or too many), 501, 505 (an HTTP version other than 1.0 / 1.1).
class HttpParser {
public:
    enum class State { Incomplete, Done, Error };
    State feed(std::span<const std::uint8_t> bytes);
    State feed(std::string_view text) {
        return feed(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()), text.size()));
    }
    State state() const { return state_; }
    int error_status() const { return error_; }
    const HttpRequest& request() const { return req_; }

private:
    State fail(int status) {
        error_ = status;
        return state_ = State::Error;
    }
    bool parse_head(std::string_view head);
    State state_ = State::Incomplete;
    int error_ = 0;
    bool head_done_ = false;
    std::size_t content_length_ = 0;
    std::string buf_;
    HttpRequest req_;
};

struct HttpResponse {
    int status = 200;
    std::string content_type = "application/json; charset=utf-8";
    std::vector<std::pair<std::string, std::string>> headers;  // extra headers, in order
    std::string body;
    // The status line, Content-Type, Content-Length, Connection: close, the fixed security headers (Cache-Control:
    // no-store, X-Content-Type-Options: nosniff, X-Frame-Options: DENY, Referrer-Policy: no-referrer), the extra
    // headers, the blank line and the body (not for HEAD).
    std::vector<std::uint8_t> bytes(bool head_only = false) const;
};
std::string_view http_reason(int status);
// Percent-decoding; plus_is_space for form bodies. ok false on a bad escape (the text is then unusable).
std::string url_decode(std::string_view text, bool plus_is_space, bool* ok);
// application/x-www-form-urlencoded (also a query string); a repeated key keeps its last value.
std::map<std::string, std::string> parse_form(std::string_view text, bool* ok);
std::string cookie_value(std::string_view cookie_header, std::string_view name);  // "" when absent
std::string json_escape(std::string_view text);  // with the quotes; <, >, & and controls as \u00XX

// A compact JSON writer (commas placed for the caller).
class JsonWriter {
public:
    JsonWriter& begin_object();
    JsonWriter& end_object();
    JsonWriter& begin_array();
    JsonWriter& end_array();
    JsonWriter& key(std::string_view k);
    JsonWriter& str(std::string_view v);
    JsonWriter& boolean(bool v);
    JsonWriter& null();
    template <class T>
        requires(std::is_integral_v<T> && !std::is_same_v<T, bool>)
    JsonWriter& num(T v) {
        comma();
        out_ += std::to_string(v);
        return *this;
    }
    JsonWriter& real(double v);
    const std::string& text() const { return out_; }

private:
    void comma();
    std::string out_;
    std::vector<bool> first_;
    bool after_key_ = false;
};

// ---- The web admin ------------------------------------------------------------------------------------------------
struct WebAdminConfig {
    bool enabled = false;                // web_admin=1 / --web-admin
    std::uint16_t port = 10081;          // web_port= / --web-port (0: a system-picked port, logged)
    std::string bind = "127.0.0.1";      // web_bind= / --web-bind: loopback only in this version
    std::uint64_t session_idle = 1800;   // web_session_idle= (seconds without a request before a sign-out)
    std::uint64_t session_max = 43200;   // a session's longest life (seconds)
    std::size_t max_sessions = 32;       // the oldest goes first
    std::size_t max_connections = 16;    // HTTP connections open at once (more are closed at once)
    std::uint64_t request_timeout = 10;  // seconds for a whole request to arrive
    std::size_t log_lines = 500;         // the log tail kept for the page
};
// True for 127.0.0.0/8 and "localhost" (the only binds this version accepts; the sockets are IPv4).
bool is_loopback_bind(std::string_view bind);
// Reads web_admin, web_port, web_bind, web_session_idle from parse_server_config's extra keys onto `cfg`. Throws
// std::runtime_error on a bad value, and on a bind that is not loopback (refused in this version: put an SSH tunnel
// or a TLS-terminating proxy in front; ONLINE_DEPLOY.md §14).
void apply_web_admin_config(const std::map<std::string, std::string>& extra, WebAdminConfig& cfg);

class WebAdmin {
public:
    using SendFn = std::function<void(std::uint32_t conn, std::vector<std::uint8_t> bytes)>;
    using CloseFn = std::function<void(std::uint32_t conn)>;
    using LogFn = std::function<void(const std::string& line)>;
    using ClockFn = std::function<std::uint64_t()>;  // Unix seconds

    static constexpr const char* kCookie = "omega_admin_session";

    WebAdmin(WebAdminConfig cfg, SendFn send, CloseFn close, LogFn log, ClockFn clock);
    // The server of this life (omega_server_main rebuilds it at a restart); null detaches. A change answers the
    // requests still waiting on the old one (a sign-in's password work) with 503 and signs everybody out.
    void attach(OmegaServer* server);
    void set_port(std::uint16_t port) { cfg_.port = port; }  // the port the Host header must name
    void set_version(std::string v) { version_ = std::move(v); }
    void set_process_info(std::function<std::string()> f) { process_info_ = std::move(f); }
    // Any thread: one stamped log line for the page's log tail.
    void note_log(const std::string& line);

    void on_connect(std::uint32_t conn, std::uint32_t peer_ip);
    void on_bytes(std::uint32_t conn, std::span<const std::uint8_t> bytes);
    void on_disconnect(std::uint32_t conn);
    void tick();  // request timeouts, idle sessions

    // One parsed request (the tests call it directly); `respond` may run later (a sign-in's password work).
    void handle(const HttpRequest& req, std::uint32_t peer_ip, std::function<void(HttpResponse)> respond);
    std::size_t session_count() const { return sessions_.size(); }
    std::size_t connection_count() const { return conns_.size(); }
    const WebAdminConfig& config() const { return cfg_; }
    // The status document /api/status answers (the tests check its shape).
    std::string status_json() const;
    // Authenticated, explicitly requested account page; never includes password material.
    std::string accounts_json(std::string_view search, std::size_t page, std::size_t limit) const;
    std::string log_json(std::uint64_t after) const;
    // The page (HTML with its CSS and script inline; `nonce` goes into the CSP and the two tags).
    static std::string page(std::string_view nonce);

private:
    struct Session {
        std::string who, csrf;
        std::uint32_t account_id = 0;
        std::uint32_t ip = 0;
        std::uint64_t created = 0, last = 0;
    };
    struct Conn {
        std::uint32_t ip = 0;
        std::uint64_t opened = 0;
        HttpParser parser;
        bool waiting = false;  // a response will come later (sign-in)
        bool head = false;
        std::uint64_t serial = 0;
    };
    bool host_allowed(const HttpRequest& req) const;
    Session* session_of(const HttpRequest& req);
    std::string action(const std::map<std::string, std::string>& form, const std::string& who, bool* ok, int* status);
    void finish(std::uint32_t conn, std::uint64_t serial, const HttpResponse& r);

    WebAdminConfig cfg_;
    SendFn send_;
    CloseFn close_;
    LogFn log_;
    ClockFn clock_;
    OmegaServer* server_ = nullptr;
    std::uint64_t attach_serial_ = 0;
    std::string version_;
    std::function<std::string()> process_info_;
    std::map<std::string, Session> sessions_;  // by the cookie's token
    std::map<std::uint32_t, Conn> conns_;
    std::uint64_t next_serial_ = 1;
    mutable std::mutex log_mutex_;
    std::deque<std::pair<std::uint64_t, std::string>> log_lines_;
    std::uint64_t log_seq_ = 0;
};

}  // namespace omega::online
