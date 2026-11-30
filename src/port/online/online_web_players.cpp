#include "online_web_players.hpp"

#include "online_hash.hpp"
#include "online_stats.hpp"
#include "online_web_players_page.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <iterator>
#include <limits>
#include <optional>
#include <set>
#include <stdexcept>

namespace omega::online {
namespace {

std::string lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}
bool digits(std::string_view s) {
    return !s.empty() && std::all_of(s.begin(), s.end(), [](char c) { return c >= '0' && c <= '9'; });
}
std::optional<std::uint32_t> ipv4(std::string_view s) {
    std::uint32_t out = 0;
    for (int part = 0; part < 4; ++part) {
        const auto dot = s.find('.');
        const auto piece = s.substr(0, dot);
        if (!digits(piece) || piece.size() > 3) return std::nullopt;
        const auto n = std::strtoul(std::string(piece).c_str(), nullptr, 10);
        if (n > 255 || (part < 3 && dot == std::string_view::npos) ||
            (part == 3 && dot != std::string_view::npos)) return std::nullopt;
        out = (out << 8) | static_cast<std::uint32_t>(n);
        if (dot != std::string_view::npos) s.remove_prefix(dot + 1);
    }
    return out;
}
bool loopback(std::uint32_t ip) { return (ip >> 24) == 127; }
HttpResponse json(int status, std::string body) { HttpResponse r; r.status = status; r.body = std::move(body); return r; }
HttpResponse error(int status, std::string_view message) {
    JsonWriter w;
    return json(status, w.begin_object().key("ok").boolean(false).key("error").str(message).end_object().text());
}
std::string token() { return to_hex(random_bytes(32)); }
std::string cookie_header(std::string_view value, bool clear = false) {
    return std::string(WebPlayers::kCookie) + "=" + std::string(value) +
           "; Path=/; HttpOnly; SameSite=Strict" + (clear ? "; Max-Age=0" : "");
}
bool number(std::string_view text, std::size_t max_len, std::size_t max_value, std::size_t& out) {
    if (!digits(text) || text.size() > max_len) return false;
    const auto value = std::strtoull(std::string(text).c_str(), nullptr, 10);
    if (value > max_value) return false;
    out = static_cast<std::size_t>(value);
    return true;
}
std::string_view status_of(const std::map<std::uint32_t, std::string_view>& presence, std::uint32_t id) {
    const auto it = presence.find(id);
    return it == presence.end() ? std::string_view("offline") : it->second;
}
std::map<std::uint32_t, std::string_view> presence_of(const OmegaServer& server) {
    std::map<std::uint32_t, std::string_view> out;
    for (const auto& p : server.players()) if (p.account_id) out[p.account_id] = p.world_id ? "in_game" : "online";
    return out;
}
}  // namespace

WebPlayers::WebPlayers(WebPlayersConfig cfg, SendFn send, CloseFn close, LogFn log, ClockFn clock)
    : cfg_(std::move(cfg)), send_(std::move(send)), close_(std::move(close)), log_(std::move(log)), clock_(std::move(clock)) {
    if (!is_loopback_bind(cfg_.bind)) throw std::invalid_argument("player portal bind must be loopback");
}

void WebPlayers::attach(OmegaServer* server) {
    if (server_ == server) return;
    server_ = server;
    ++attach_serial_;
    sessions_.clear();
    std::vector<std::pair<std::uint32_t, std::uint64_t>> pending;
    for (const auto& [id, c] : conns_) if (c.waiting) pending.emplace_back(id, c.serial);
    for (const auto& [id, serial] : pending) finish(id, serial, error(503, "server restarted; sign in again"));
}
void WebPlayers::on_connect(std::uint32_t conn, std::uint32_t peer_ip) {
    if (conns_.size() >= cfg_.max_connections) { if (close_) close_(conn); return; }
    Conn c;
    c.ip = peer_ip;
    c.opened = clock_ ? clock_() : 0;
    c.serial = next_serial_++;
    conns_.emplace(conn, std::move(c));
}
void WebPlayers::on_disconnect(std::uint32_t conn) { conns_.erase(conn); }
void WebPlayers::finish(std::uint32_t conn, std::uint64_t serial, const HttpResponse& response) {
    const auto it = conns_.find(conn);
    if (it == conns_.end() || it->second.serial != serial) return;
    const bool head = it->second.head;
    conns_.erase(it);
    if (send_) send_(conn, response.bytes(head));
    if (close_) close_(conn);
}
void WebPlayers::on_bytes(std::uint32_t conn, std::span<const std::uint8_t> bytes) {
    const auto it = conns_.find(conn);
    if (it == conns_.end() || it->second.waiting) return;
    Conn& c = it->second;
    const auto state = c.parser.feed(bytes);
    if (state == HttpParser::State::Incomplete) return;
    const auto serial = c.serial;
    if (state == HttpParser::State::Error) return finish(conn, serial, error(c.parser.error_status(), http_reason(c.parser.error_status())));
    c.waiting = true;
    c.head = c.parser.request().method == "HEAD";
    const HttpRequest req = c.parser.request();
    handle(req, c.ip, [this, conn, serial](HttpResponse r) { finish(conn, serial, r); });
}
void WebPlayers::tick() {
    const auto now = clock_ ? clock_() : 0;
    std::vector<std::pair<std::uint32_t, std::uint64_t>> timed_out;
    for (const auto& [id, c] : conns_)
        if (now >= c.opened + (c.waiting ? 3 * cfg_.request_timeout : cfg_.request_timeout))
            timed_out.emplace_back(id, c.serial);
    for (const auto& [id, serial] : timed_out) finish(id, serial, error(408, "request timeout"));
    for (auto it = sessions_.begin(); it != sessions_.end();)
        if (now >= it->second.last + cfg_.session_idle || now >= it->second.created + cfg_.session_max)
            it = sessions_.erase(it);
        else ++it;
}
bool WebPlayers::host_allowed(const HttpRequest& req) const {
    const auto* host = req.header("host");
    if (!host) return false;
    const std::string h = lower(*host), suffix = ":" + std::to_string(cfg_.port);
    return h == "127.0.0.1" + suffix || h == "localhost" + suffix || h == lower(cfg_.bind) + suffix;
}
WebPlayers::Session* WebPlayers::session_of(const HttpRequest& req, std::uint32_t ip) {
    const auto* header = req.header("cookie");
    if (!header) return nullptr;
    const auto key = cookie_value(*header, kCookie);
    if (key.size() != 64) return nullptr;
    const auto it = sessions_.find(key);
    if (it == sessions_.end()) return nullptr;
    const auto now = clock_ ? clock_() : 0;
    Session& s = it->second;
    if (s.ip != ip || now >= s.last + cfg_.session_idle || now >= s.created + cfg_.session_max ||
        (s.account_id && (!server_ || !server_->accounts_view().find(s.account_id) ||
                          server_->accounts_view().find(s.account_id)->banned_at(now)))) {
        sessions_.erase(it);
        return nullptr;
    }
    s.last = now;
    return &s;
}

void WebPlayers::handle(const HttpRequest& req, std::uint32_t peer_ip, std::function<void(HttpResponse)> respond) {
    if (!loopback(peer_ip)) return respond(error(403, "player portal accepts loopback connections only"));
    if (!host_allowed(req)) return respond(error(403, "bad Host header"));
    const bool get = req.method == "GET" || req.method == "HEAD", post = req.method == "POST";
    if (!get && !post) return respond(error(405, "method not allowed"));
    if (req.path == "/" || req.path == "/index.html") {
        if (!get) return respond(error(405, "GET expected"));
        const std::string nonce = to_hex(random_bytes(16));
        HttpResponse r;
        r.content_type = "text/html; charset=utf-8";
        r.body = player_portal_page(nonce);
        r.headers.emplace_back("Content-Security-Policy", "default-src 'none'; script-src 'nonce-" + nonce +
            "'; style-src 'nonce-" + nonce + "'; connect-src 'self'; form-action 'self'; frame-ancestors 'none'; base-uri 'none'");
        return respond(r);
    }
    if (!server_) return respond(error(503, "server unavailable"));
    std::uint32_t ip = peer_ip;
    if (const auto* real = req.header("x-real-ip")) {
        if (!loopback(peer_ip)) return respond(error(403, "untrusted forwarded address"));
        const auto parsed = ipv4(*real);
        if (!parsed) return respond(error(400, "bad forwarded address"));
        ip = *parsed;
    }
    if (post) {
        const auto* origin = req.header("origin");
        const auto* marker = req.header("x-omega-player");
        const auto* type = req.header("content-type");
        if (!origin || lower(*origin) != "http://" + lower(*req.header("host")))
            return respond(error(403, "cross-origin request refused"));
        if (!marker || *marker != "1") return respond(error(403, "missing player request marker"));
        if (!type || lower(*type).rfind("application/x-www-form-urlencoded", 0) != 0)
            return respond(error(400, "form body expected"));
    }
    Session* s = session_of(req, ip);
    const auto now = clock_ ? clock_() : 0;
    if (req.path == "/api/session") {
        if (!get) return respond(error(405, "GET expected"));
        std::string key;
        if (!s) {
            while (sessions_.size() >= cfg_.max_sessions) {
                const auto oldest = std::min_element(sessions_.begin(), sessions_.end(),
                    [](const auto& a, const auto& b) { return a.second.last < b.second.last; });
                sessions_.erase(oldest);
            }
            Session fresh;
            fresh.ip = ip;
            fresh.created = fresh.last = now;
            fresh.csrf = token();
            key = token();
            s = &sessions_.emplace(key, std::move(fresh)).first->second;
        }
        JsonWriter w;
        w.begin_object().key("authenticated").boolean(s->account_id != 0).key("csrf").str(s->csrf).key("account");
        if (s->account_id) {
            const auto* a = server_->accounts_view().find(s->account_id);
            w.begin_object().key("id").num(a->id).key("name").str(a->name).end_object();
        } else w.null();
        w.end_object();
        HttpResponse r = json(200, w.text());
        if (!key.empty()) r.headers.emplace_back("Set-Cookie", cookie_header(key));
        return respond(r);
    }
    if (req.path == "/api/policy") {
        if (!get) return respond(error(405, "GET expected"));
        const auto& c = server_->config();
        JsonWriter w;
        w.begin_object().key("version").num(c.policy_version).key("usage").str(c.usage_policy)
            .key("privacy").str(c.privacy_policy).key("announcement")
            .str(c.announcements.empty() ? std::string_view{} : std::string_view(c.announcements.front())).end_object();
        return respond(json(200, w.text()));
    }
    if (post) {
        if (!s) return respond(error(401, "open a session first"));
        const auto* csrf = req.header("x-csrf-token");
        if (!csrf || *csrf != s->csrf) return respond(error(403, "bad CSRF token"));
    }
    if (req.path == "/api/login" || req.path == "/api/register") {
        if (!post) return respond(error(405, "POST expected"));
        bool valid = true;
        const auto f = parse_form(req.body, &valid);
        if (!valid) return respond(error(400, "bad form"));
        const auto field = [&](const char* k) { const auto it = f.find(k); return it == f.end() ? std::string() : it->second; };
        const auto name = field("name"), password = field("password");
        if (!AccountStore::valid_name(name) || !AccountStore::valid_password(password))
            return respond(error(400, "invalid name or password"));
        const bool registration = req.path == "/api/register";
        std::uint32_t policy_version = 0;
        if (registration) {
            std::size_t version = 0;
            const auto text = field("policy_version");
            if (field("accept") != "yes" || !number(text, 10, std::numeric_limits<std::uint32_t>::max(), version) ||
                version != server_->config().policy_version)
                return respond(error(400, "accept the current policy first"));
            policy_version = static_cast<std::uint32_t>(version);
        }
        const auto serial = attach_serial_;
        const auto old_key = cookie_value(*req.header("cookie"), kCookie);
        auto done = [this, serial, old_key, ip, registration, respond](OmegaServer::PlayerSignIn result) {
            if (serial != attach_serial_) return;
            if (!sessions_.contains(old_key)) return respond(error(401, "session expired; try again"));
            if (!result.ok) return respond(error(result.throttled ? 429 : 403, result.error.empty() ? "denied" : result.error));
            JsonWriter w;
            w.begin_object().key("ok").boolean(true).end_object();
            HttpResponse r = json(200, w.text());
            if (!registration) {
                sessions_.erase(old_key);
                while (sessions_.size() >= cfg_.max_sessions) {
                    const auto oldest = std::min_element(sessions_.begin(), sessions_.end(),
                        [](const auto& a, const auto& b) { return a.second.last < b.second.last; });
                    sessions_.erase(oldest);
                }
                Session auth;
                auth.account_id = result.account_id;
                auth.ip = ip;
                auth.created = auth.last = clock_ ? clock_() : 0;
                auth.csrf = token();
                const auto key = token();
                sessions_.emplace(key, std::move(auth));
                r.headers.emplace_back("Set-Cookie", cookie_header(key));
            }
            respond(r);
        };
        if (registration) server_->player_register(ip, name, password, policy_version, std::move(done));
        else server_->player_sign_in(ip, name, password, std::move(done));
        return;
    }
    if (req.path == "/api/logout") {
        if (!post) return respond(error(405, "POST expected"));
        if (const auto* c = req.header("cookie")) sessions_.erase(cookie_value(*c, kCookie));
        HttpResponse r = json(200, "{\"ok\":true}");
        r.headers.emplace_back("Set-Cookie", cookie_header({}, true));
        return respond(r);
    }
    if (!get) return respond(error(405, "GET expected"));
    if (req.path != "/api/me" && req.path != "/api/player" && req.path != "/api/players" && req.path != "/api/cells")
        return respond(error(404, "not found"));
    if (!s || !s->account_id) return respond(error(401, "sign in first"));
    if (req.path == "/api/me") return respond(json(200, player_json(s->account_id)));
    bool valid = true;
    const auto q = parse_form(req.query, &valid);
    if (!valid) return respond(error(400, "bad query"));
    if (req.path == "/api/player") {
        const auto it = q.find("id");
        std::size_t id = 0;
        if (it == q.end() || !number(it->second, 10, std::numeric_limits<std::uint32_t>::max(), id))
            return respond(error(400, "bad player id"));
        if (!server_->accounts_view().find(static_cast<std::uint32_t>(id))) return respond(error(404, "player not found"));
        return respond(json(200, player_json(static_cast<std::uint32_t>(id))));
    }
    const auto field = [&](const char* k) { const auto it = q.find(k); return it == q.end() ? std::string() : it->second; };
    const auto search = field("q"), offset_text = field("offset"), limit_text = field("limit");
    std::size_t offset = 0, limit = 25;
    if (search.size() > 64 || (!offset_text.empty() && !number(offset_text, 8, 10000000, offset)) ||
        (!limit_text.empty() && !number(limit_text, 2, 50, limit)) || limit == 0)
        return respond(error(400, "bad page query"));
    return respond(json(200, req.path == "/api/players" ? players_json(search, offset, limit)
                                                        : cells_json(search, offset, limit)));
}

std::string WebPlayers::player_json(std::uint32_t id) const {
    const Account* a = server_->accounts_view().find(id);
    const auto presence = presence_of(*server_);
    const auto* cell = server_->social_view().clan_for(id);
    JsonWriter w;
    w.begin_object().key("id").num(a->id).key("name").str(a->name).key("status").str(status_of(presence, id)).key("cell");
    if (cell) w.begin_object().key("id").num(cell->id).key("name").str(cell->name.substr(0, 64)).end_object();
    else w.null();
    w.key("stats");
    if (const auto* record = server_->stats_view().find(id); record && valid_stats(record->blob)) {
        const auto f = decode_stats(record->blob);
        w.begin_object().key("rank").num(f.rank).key("kills").num(f.kills).key("deaths").num(f.deaths)
            .key("shots").num(f.shots).key("hits").num(f.hits).key("accuracy").num(f.accuracy)
            .key("aim_accuracy").num(f.aim_accuracy).key("ratings").num(f.ratings)
            .key("updated").num(record->updated).key("games").num(record->games).end_object();
    } else w.null();
    w.end_object();
    return w.text();
}
std::string WebPlayers::players_json(std::string_view query, std::size_t offset, std::size_t limit) const {
    const auto needle = lower(query);
    std::vector<const Account*> matched;
    for (const auto& a : server_->accounts_view().accounts())
        if (needle.empty() || lower(a.name).find(needle) != std::string::npos) matched.push_back(&a);
    std::sort(matched.begin(), matched.end(), [](const Account* a, const Account* b) { return a->id < b->id; });
    const auto presence = presence_of(*server_);
    JsonWriter w;
    w.begin_object().key("total").num(matched.size()).key("offset").num(offset).key("limit").num(limit)
        .key("players").begin_array();
    for (std::size_t i = std::min(offset, matched.size()), end = std::min(matched.size(), i + limit); i < end; ++i) {
        // The player object is built from an allowlist; no account secrets or addresses.
        // JsonWriter has no raw JSON insertion, so the small object is appended below.
        const Account& a = *matched[i];
        const auto* cell = server_->social_view().clan_for(a.id);
        w.begin_object().key("id").num(a.id).key("name").str(a.name).key("status").str(status_of(presence, a.id)).key("cell");
        if (cell) w.begin_object().key("id").num(cell->id).key("name").str(cell->name.substr(0, 64)).end_object(); else w.null();
        w.key("stats");
        if (const auto* r = server_->stats_view().find(a.id); r && valid_stats(r->blob)) {
            const auto f = decode_stats(r->blob);
            w.begin_object().key("rank").num(f.rank).key("kills").num(f.kills).key("deaths").num(f.deaths)
                .key("shots").num(f.shots).key("hits").num(f.hits).key("accuracy").num(f.accuracy)
                .key("aim_accuracy").num(f.aim_accuracy).key("ratings").num(f.ratings)
                .key("updated").num(r->updated).key("games").num(r->games).end_object();
        } else w.null();
        w.end_object();
    }
    w.end_array().end_object();
    return w.text();
}
std::string WebPlayers::cells_json(std::string_view query, std::size_t offset, std::size_t limit) const {
    const auto needle = lower(query);
    std::map<std::uint32_t, const SocialStore::Clan*> found;
    for (const auto& a : server_->accounts_view().accounts())
        if (const auto* c = server_->social_view().clan_for(a.id))
            if (needle.empty() || lower(c->name).find(needle) != std::string::npos) found[c->id] = c;
    const auto presence = presence_of(*server_);
    JsonWriter w;
    w.begin_object().key("total").num(found.size()).key("offset").num(offset).key("limit").num(limit)
        .key("cells").begin_array();
    auto it = found.begin();
    std::advance(it, static_cast<std::ptrdiff_t>(std::min(offset, found.size())));
    for (std::size_t n = 0; it != found.end() && n < limit; ++it, ++n) {
        const auto& c = *it->second;
        const auto* leader = server_->accounts_view().find(c.leader);
        w.begin_object().key("id").num(c.id).key("name").str(c.name.substr(0, 64)).key("leader");
        if (leader) w.begin_object().key("id").num(leader->id).key("name").str(leader->name).end_object();
        else w.null();
        w.key("members").begin_array();
        std::size_t members = 0;
        for (const auto member : c.members) {
            if (members++ >= 200) break;  // a single imported Cell cannot make a response unbounded
            if (const auto* a = server_->accounts_view().find(member))
                w.begin_object().key("id").num(a->id).key("name").str(a->name)
                    .key("status").str(status_of(presence, a->id)).end_object();
        }
        w.end_array().key("message").str(c.message.substr(0, 1024)).end_object();
    }
    w.end_array().end_object();
    return w.text();
}
}  // namespace omega::online
