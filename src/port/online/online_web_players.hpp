#pragma once

// Separate, loopback-only player portal listener. HTTP primitives are shared
// with the admin listener, but cookies, routes and authorization are separate.
#include "online_web_admin.hpp"

#include <cstdint>
#include <functional>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace omega::online {

struct WebPlayersConfig {
    bool enabled = false;
    std::uint16_t port = 10082;
    std::string bind = "127.0.0.1";
    std::uint64_t session_idle = 1800;
    std::uint64_t session_max = 43200;
    std::size_t max_sessions = 128;
    std::size_t max_connections = 32;
    std::uint64_t request_timeout = 10;
};

class WebPlayers {
public:
    using SendFn = WebAdmin::SendFn;
    using CloseFn = WebAdmin::CloseFn;
    using LogFn = WebAdmin::LogFn;
    using ClockFn = WebAdmin::ClockFn;
    static constexpr const char* kCookie = "omega_player_session";

    WebPlayers(WebPlayersConfig cfg, SendFn send, CloseFn close, LogFn log, ClockFn clock);
    void set_port(std::uint16_t port) { cfg_.port = port; }
    void attach(OmegaServer* server);
    void on_connect(std::uint32_t conn, std::uint32_t peer_ip);
    void on_bytes(std::uint32_t conn, std::span<const std::uint8_t> bytes);
    void on_disconnect(std::uint32_t conn);
    void tick();
    void handle(const HttpRequest& req, std::uint32_t peer_ip, std::function<void(HttpResponse)> respond);
    std::size_t session_count() const { return sessions_.size(); }
    std::size_t connection_count() const { return conns_.size(); }
    const WebPlayersConfig& config() const { return cfg_; }

private:
    struct Session {
        std::uint32_t account_id = 0;  // zero: anonymous CSRF session
        std::string csrf;
        std::uint32_t ip = 0;
        std::uint64_t created = 0, last = 0;
    };
    struct Conn {
        std::uint32_t ip = 0;
        std::uint64_t opened = 0, serial = 0;
        HttpParser parser;
        bool waiting = false, head = false;
    };
    bool host_allowed(const HttpRequest& req) const;
    Session* session_of(const HttpRequest& req, std::uint32_t ip);
    std::string player_json(std::uint32_t account_id) const;
    std::string players_json(std::string_view query, std::size_t offset, std::size_t limit) const;
    std::string cells_json(std::string_view query, std::size_t offset, std::size_t limit) const;
    void finish(std::uint32_t conn, std::uint64_t serial, const HttpResponse& response);
    WebPlayersConfig cfg_;
    SendFn send_;
    CloseFn close_;
    LogFn log_;
    ClockFn clock_;
    OmegaServer* server_ = nullptr;
    std::uint64_t attach_serial_ = 0, next_serial_ = 1;
    std::map<std::string, Session> sessions_;
    std::map<std::uint32_t, Conn> conns_;
};

}  // namespace omega::online
