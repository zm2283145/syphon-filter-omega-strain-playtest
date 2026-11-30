// PORT-ONLY (checkpoint 134web1): see online_web_admin.hpp (research/ONLINE_DEPLOY.md §14).
#include "online_web_admin.hpp"

#include "online_hash.hpp"
#include "online_stats.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>

namespace omega::online {

namespace {

std::string lower(std::string_view s) {
    std::string out(s);
    for (char& ch : out) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return out;
}

std::string_view trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.remove_suffix(1);
    return s;
}

bool is_tchar(unsigned char c) {
    return std::isalnum(c) || std::string_view("!#$%&'*+-.^_`|~").find(static_cast<char>(c)) != std::string_view::npos;
}

bool all_digits(std::string_view s) {
    return !s.empty() && std::all_of(s.begin(), s.end(), [](char c) { return c >= '0' && c <= '9'; });
}

std::string random_token(std::size_t bytes) { return to_hex(random_bytes(bytes)); }

bool same_text(std::string_view a, std::string_view b) {  // constant time in the content (lengths may differ)
    const Sha256Digest x = sha256(a), y = sha256(b);
    return equal_digest(x, y);
}

HttpResponse json_response(int status, std::string body) {
    HttpResponse r;
    r.status = status;
    r.body = std::move(body);
    return r;
}

HttpResponse error_json(int status, std::string_view error) {
    return json_response(status, JsonWriter().begin_object().key("ok").boolean(false).key("error").str(error).end_object().text());
}

// One line of admin_command text: control characters (a CR / LF would start another command nowhere, but the audit
// log is one line per command) become spaces, then trimmed and capped.
std::string one_line(std::string_view s, std::size_t max) {
    std::string out;
    for (const unsigned char c : s) out += (c < 0x20 || c == 0x7f) ? ' ' : static_cast<char>(c);
    const std::string_view t = trim(out);
    return std::string(t.substr(0, max));
}

// The policy file uses section lines as delimiters and trims trailing space.
// Accept only text that its existing parser can reload without changing it.
bool valid_policy_text(std::string_view s, std::size_t max, bool empty_ok) {
    if (s.size() > max || (!empty_ok && s.empty())) return false;
    if (!s.empty() && (std::isspace(static_cast<unsigned char>(s.front())) ||
                       std::isspace(static_cast<unsigned char>(s.back())))) return false;
    for (unsigned char c : s)
        if ((c < 0x20 && c != '\n') || c == 0x7f) return false;
    for (std::size_t pos = 0; pos <= s.size();) {
        const auto end = s.find('\n', pos);
        const auto line = trim(s.substr(pos, end == std::string_view::npos ? end : end - pos));
        if (line == "[usage]" || line == "[privacy]" || line == "[announcement]") return false;
        if (end == std::string_view::npos) break;
        pos = end + 1;
    }
    return true;
}

std::string admin_text(std::string_view s) {
    std::string out;
    for (char c : s) {
        if (c == '\n') out += "\\n";
        else if (c == '\\') out += "\\\\";
        else out += c;
    }
    return out;
}

bool valid_player_name(std::string_view s) {
    if (s.empty() || s.size() > kMaxAccountName) return false;
    return std::none_of(s.begin(), s.end(), [](char c) { return static_cast<unsigned char>(c) <= 0x20 || c == 0x7f; });
}

std::string kind_name(ClientKind k) { return k == ClientKind::Original ? "original" : "port"; }

}  // namespace

// ---- HTTP -----------------------------------------------------------------------------------------------------------

const std::string* HttpRequest::header(std::string_view lower_name) const {
    for (const auto& [k, v] : headers)
        if (k == lower_name) return &v;
    return nullptr;
}

HttpParser::State HttpParser::feed(std::span<const std::uint8_t> bytes) {
    if (state_ != State::Incomplete) return state_;
    buf_.append(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    if (!head_done_) {
        // RFC 9112 2.2: empty lines before the request line are skipped.
        std::size_t lead = 0;
        while (buf_.compare(lead, 2, "\r\n") == 0) lead += 2;
        if (lead) buf_.erase(0, lead);
        const std::size_t end = buf_.find("\r\n\r\n");
        if (end == std::string::npos) {
            if (buf_.size() > kHttpMaxHeader) return fail(431);
            return state_;
        }
        if (end + 4 > kHttpMaxHeader) return fail(431);
        if (!parse_head(std::string_view(buf_).substr(0, end))) return state_;
        buf_.erase(0, end + 4);
        head_done_ = true;
    }
    if (buf_.size() < content_length_) return state_;
    req_.body = buf_.substr(0, content_length_);  // bytes after it (a pipelined request) are not read: one per connection
    buf_.clear();
    return state_ = State::Done;
}

bool HttpParser::parse_head(std::string_view head) {
    std::vector<std::string_view> lines;
    for (std::size_t pos = 0;;) {
        const std::size_t e = head.find("\r\n", pos);
        lines.push_back(head.substr(pos, e == std::string_view::npos ? std::string_view::npos : e - pos));
        if (e == std::string_view::npos) break;
        pos = e + 2;
    }
    for (const auto line : lines)
        for (const unsigned char c : line)
            if (c == '\r' || c == '\n' || c == 0) return fail(400), false;  // a bare CR / LF or a NUL
    // The request line: method SP target SP version.
    const std::string_view rl = lines[0];
    const std::size_t s1 = rl.find(' '), s2 = s1 == std::string_view::npos ? s1 : rl.find(' ', s1 + 1);
    if (s1 == std::string_view::npos || s2 == std::string_view::npos || rl.find(' ', s2 + 1) != std::string_view::npos)
        return fail(400), false;
    const std::string_view method = rl.substr(0, s1), target = rl.substr(s1 + 1, s2 - s1 - 1), version = rl.substr(s2 + 1);
    if (method.empty() || method.size() > 16 || !std::all_of(method.begin(), method.end(), [](char c) { return c >= 'A' && c <= 'Z'; }))
        return fail(400), false;
    if (target.empty() || target.size() > kHttpMaxTarget || target[0] != '/') return fail(target.size() > kHttpMaxTarget ? 431 : 400), false;
    for (const unsigned char c : target)
        if (c <= 0x20 || c >= 0x7f) return fail(400), false;
    if (version != "HTTP/1.1" && version != "HTTP/1.0") return fail(version.substr(0, 5) == "HTTP/" ? 505 : 400), false;
    req_.method.assign(method);
    req_.target.assign(target);
    req_.version.assign(version);
    const std::size_t q = target.find('?');
    req_.path.assign(target.substr(0, q));
    if (q != std::string_view::npos) req_.query.assign(target.substr(q + 1));
    if (lines.size() - 1 > kHttpMaxHeaders) return fail(431), false;
    bool have_length = false;
    for (std::size_t i = 1; i < lines.size(); ++i) {
        const std::string_view line = lines[i];
        if (line.empty() || line[0] == ' ' || line[0] == '\t') return fail(400), false;  // obs-fold
        const std::size_t colon = line.find(':');
        if (colon == std::string_view::npos || colon == 0) return fail(400), false;
        const std::string_view name = line.substr(0, colon);
        if (!std::all_of(name.begin(), name.end(), [](char c) { return is_tchar(static_cast<unsigned char>(c)); }))
            return fail(400), false;  // includes whitespace before the colon (RFC 9112 5.1)
        const std::string key = lower(name);
        const std::string value(trim(line.substr(colon + 1)));
        if (key == "transfer-encoding") return fail(501), false;
        if (key == "content-length") {
            if (!all_digits(value) || value.size() > 9) return fail(400), false;
            const std::size_t n = static_cast<std::size_t>(std::strtoul(value.c_str(), nullptr, 10));
            if (have_length && n != content_length_) return fail(400), false;
            have_length = true;
            content_length_ = n;
            if (n > kHttpMaxBody) return fail(413), false;
        }
        req_.headers.emplace_back(key, value);
    }
    if (req_.version == "HTTP/1.1" && !req_.header("host")) return fail(400), false;
    return true;
}

std::string_view http_reason(int status) {
    switch (status) {
    case 200: return "OK";
    case 400: return "Bad Request";
    case 401: return "Unauthorized";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 408: return "Request Timeout";
    case 413: return "Content Too Large";
    case 429: return "Too Many Requests";
    case 431: return "Request Header Fields Too Large";
    case 500: return "Internal Server Error";
    case 501: return "Not Implemented";
    case 503: return "Service Unavailable";
    case 505: return "HTTP Version Not Supported";
    default: return "Unknown";
    }
}

std::vector<std::uint8_t> HttpResponse::bytes(bool head_only) const {
    std::string out = "HTTP/1.1 " + std::to_string(status) + " " + std::string(http_reason(status)) + "\r\n";
    out += "Content-Type: " + content_type + "\r\n";
    out += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    out += "Connection: close\r\n"
           "Cache-Control: no-store\r\n"
           "X-Content-Type-Options: nosniff\r\n"
           "X-Frame-Options: DENY\r\n"
           "Referrer-Policy: no-referrer\r\n";
    for (const auto& [k, v] : headers) out += k + ": " + v + "\r\n";
    out += "\r\n";
    if (!head_only) out += body;
    return {out.begin(), out.end()};
}

std::string url_decode(std::string_view text, bool plus_is_space, bool* ok) {
    std::string out;
    bool good = true;
    auto hexval = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (c == '+' && plus_is_space) {
            out += ' ';
        } else if (c == '%') {
            const int h = i + 2 < text.size() ? hexval(text[i + 1]) : -1;
            const int l = i + 2 < text.size() ? hexval(text[i + 2]) : -1;
            if (h < 0 || l < 0) {
                good = false;
                break;
            }
            out += static_cast<char>(h * 16 + l);
            i += 2;
        } else {
            out += c;
        }
    }
    if (ok) *ok = good;
    return good ? out : std::string();
}

std::map<std::string, std::string> parse_form(std::string_view text, bool* ok) {
    std::map<std::string, std::string> out;
    bool good = true;
    std::size_t pos = 0;
    while (pos <= text.size() && !text.empty()) {
        const std::size_t amp = text.find('&', pos);
        const std::string_view pair = text.substr(pos, amp == std::string_view::npos ? std::string_view::npos : amp - pos);
        if (!pair.empty()) {
            const std::size_t eq = pair.find('=');
            bool k_ok = false, v_ok = true;
            const std::string k = url_decode(pair.substr(0, eq), true, &k_ok);
            std::string v;
            if (eq != std::string_view::npos) v = url_decode(pair.substr(eq + 1), true, &v_ok);
            if (!k_ok || !v_ok) good = false;
            else out[k] = std::move(v);
        }
        if (amp == std::string_view::npos) break;
        pos = amp + 1;
    }
    if (ok) *ok = good;
    return out;
}

std::string cookie_value(std::string_view header, std::string_view name) {
    std::size_t pos = 0;
    while (pos < header.size()) {
        const std::size_t semi = header.find(';', pos);
        const std::string_view item = trim(header.substr(pos, semi == std::string_view::npos ? std::string_view::npos : semi - pos));
        const std::size_t eq = item.find('=');
        if (eq != std::string_view::npos && item.substr(0, eq) == name) return std::string(item.substr(eq + 1));
        if (semi == std::string_view::npos) break;
        pos = semi + 1;
    }
    return {};
}

std::string json_escape(std::string_view text) {
    std::string out = "\"";
    for (const unsigned char c : text) {
        if (c == '"') out += "\\\"";
        else if (c == '\\') out += "\\\\";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c == '\t') out += "\\t";
        else if (c < 0x20 || c == '<' || c == '>' || c == '&' || c == 0x7f) {
            char b[8];
            std::snprintf(b, sizeof b, "\\u%04x", c);
            out += b;
        } else {
            out += static_cast<char>(c);
        }
    }
    return out + "\"";
}

void JsonWriter::comma() {
    if (after_key_) {
        after_key_ = false;
        return;
    }
    if (!first_.empty()) {
        if (!first_.back()) out_ += ',';
        first_.back() = false;
    }
}
JsonWriter& JsonWriter::begin_object() {
    comma();
    out_ += '{';
    first_.push_back(true);
    return *this;
}
JsonWriter& JsonWriter::end_object() {
    first_.pop_back();
    out_ += '}';
    return *this;
}
JsonWriter& JsonWriter::begin_array() {
    comma();
    out_ += '[';
    first_.push_back(true);
    return *this;
}
JsonWriter& JsonWriter::end_array() {
    first_.pop_back();
    out_ += ']';
    return *this;
}
JsonWriter& JsonWriter::key(std::string_view k) {
    comma();
    out_ += json_escape(k);
    out_ += ':';
    after_key_ = true;
    return *this;
}
JsonWriter& JsonWriter::str(std::string_view v) {
    comma();
    out_ += json_escape(v);
    return *this;
}
JsonWriter& JsonWriter::boolean(bool v) {
    comma();
    out_ += v ? "true" : "false";
    return *this;
}
JsonWriter& JsonWriter::null() {
    comma();
    out_ += "null";
    return *this;
}
JsonWriter& JsonWriter::real(double v) {
    comma();
    char b[32];
    std::snprintf(b, sizeof b, "%.3f", v);
    out_ += b;
    return *this;
}

// ---- Configuration --------------------------------------------------------------------------------------------------

bool is_loopback_bind(std::string_view bind) {
    if (bind == "localhost") return true;  // omega_server's sockets are IPv4: no ::1
    // 127.0.0.0/8 as exactly four dotted decimal parts
    std::vector<std::string_view> parts;
    for (std::size_t pos = 0;;) {
        const std::size_t dot = bind.find('.', pos);
        parts.push_back(bind.substr(pos, dot == std::string_view::npos ? std::string_view::npos : dot - pos));
        if (dot == std::string_view::npos) break;
        pos = dot + 1;
    }
    if (parts.size() != 4) return false;
    for (const auto p : parts)
        if (!all_digits(p) || p.size() > 3 || std::strtoul(std::string(p).c_str(), nullptr, 10) > 255) return false;
    return parts[0] == "127";
}

void apply_web_admin_config(const std::map<std::string, std::string>& extra, WebAdminConfig& cfg) {
    if (auto it = extra.find("web_admin"); it != extra.end()) {
        const std::string v = lower(it->second);
        if (v == "1" || v == "on" || v == "true" || v == "yes") cfg.enabled = true;
        else if (v == "0" || v == "off" || v == "false" || v == "no") cfg.enabled = false;
        else throw std::runtime_error("bad web_admin '" + it->second + "' (0 or 1)");
    }
    if (auto it = extra.find("web_port"); it != extra.end()) {
        if (!all_digits(it->second) || std::strtoul(it->second.c_str(), nullptr, 10) > 65535)
            throw std::runtime_error("bad web_port '" + it->second + "'");
        cfg.port = static_cast<std::uint16_t>(std::strtoul(it->second.c_str(), nullptr, 10));
    }
    if (auto it = extra.find("web_bind"); it != extra.end()) cfg.bind = it->second;
    if (auto it = extra.find("web_session_idle"); it != extra.end()) {
        const auto d = parse_ban_duration(it->second);
        if (!d || *d == kBanForever || *d < 60) throw std::runtime_error("bad web_session_idle '" + it->second + "' (60 s or more)");
        cfg.session_idle = *d;
    }
    if (!is_loopback_bind(cfg.bind))
        throw std::runtime_error("web_bind " + cfg.bind +
                                 " is not a loopback address: this version of the web admin serves plain HTTP on "
                                 "loopback only (reach it over an SSH tunnel; ONLINE_DEPLOY.md 14)");
}

// ---- The web admin --------------------------------------------------------------------------------------------------

WebAdmin::WebAdmin(WebAdminConfig cfg, SendFn send, CloseFn close, LogFn log, ClockFn clock)
    : cfg_(std::move(cfg)), send_(std::move(send)), close_(std::move(close)), log_(std::move(log)), clock_(std::move(clock)) {}

void WebAdmin::attach(OmegaServer* server) {
    if (server == server_) return;
    server_ = server;
    ++attach_serial_;
    sessions_.clear();  // a restart signs everybody out (the sessions name admins of the old server's stores)
    std::vector<std::uint32_t> waiting;
    for (auto& [id, c] : conns_)
        if (c.waiting) waiting.push_back(id);
    for (const auto id : waiting) {
        Conn& c = conns_.at(id);
        finish(id, c.serial, error_json(503, "the server restarted; sign in again"));
    }
}

void WebAdmin::note_log(const std::string& line) {
    std::lock_guard<std::mutex> lock(log_mutex_);
    log_lines_.emplace_back(++log_seq_, line);
    while (log_lines_.size() > cfg_.log_lines) log_lines_.pop_front();
}

void WebAdmin::on_connect(std::uint32_t conn, std::uint32_t peer_ip) {
    if (conns_.size() >= cfg_.max_connections) {
        if (log_) log_("web admin: connection from " + ipv4_text(peer_ip) + " closed (max " + std::to_string(cfg_.max_connections) + " open)");
        if (close_) close_(conn);
        return;
    }
    Conn c;
    c.ip = peer_ip;
    c.opened = clock_ ? clock_() : 0;
    c.serial = next_serial_++;
    conns_.emplace(conn, std::move(c));
}

void WebAdmin::on_disconnect(std::uint32_t conn) { conns_.erase(conn); }

void WebAdmin::finish(std::uint32_t conn, std::uint64_t serial, const HttpResponse& r) {
    auto it = conns_.find(conn);
    if (it == conns_.end() || it->second.serial != serial) return;  // gone meanwhile
    const bool head = it->second.head;
    conns_.erase(it);
    if (send_) send_(conn, r.bytes(head));
    if (close_) close_(conn);
}

void WebAdmin::on_bytes(std::uint32_t conn, std::span<const std::uint8_t> bytes) {
    auto it = conns_.find(conn);
    if (it == conns_.end() || it->second.waiting) return;
    Conn& c = it->second;
    const auto state = c.parser.feed(bytes);
    if (state == HttpParser::State::Incomplete) return;
    const std::uint64_t serial = c.serial;
    if (state == HttpParser::State::Error) {
        finish(conn, serial, error_json(c.parser.error_status(), http_reason(c.parser.error_status())));
        return;
    }
    c.waiting = true;
    c.head = c.parser.request().method == "HEAD";
    const HttpRequest req = c.parser.request();
    handle(req, c.ip, [this, conn, serial](HttpResponse r) { finish(conn, serial, r); });
}

void WebAdmin::tick() {
    const std::uint64_t now = clock_ ? clock_() : 0;
    std::vector<std::pair<std::uint32_t, std::uint64_t>> late;
    for (const auto& [id, c] : conns_)
        if (now >= c.opened + (c.waiting ? 3 * cfg_.request_timeout : cfg_.request_timeout)) late.emplace_back(id, c.serial);
    for (const auto& [id, serial] : late) finish(id, serial, error_json(408, "request timeout"));
    for (auto it = sessions_.begin(); it != sessions_.end();)
        if (now >= it->second.last + cfg_.session_idle || now >= it->second.created + cfg_.session_max) {
            if (log_) log_("web admin: session of " + it->second.who + " expired");
            it = sessions_.erase(it);
        } else {
            ++it;
        }
}

bool WebAdmin::host_allowed(const HttpRequest& req) const {
    // DNS rebinding: a page of another site whose name resolves to 127.0.0.1 sends its own Host; only the loopback
    // names with this port are answered.
    const std::string* host = req.header("host");
    if (!host) return false;  // HTTP/1.0 without Host too
    const std::string port = ":" + std::to_string(cfg_.port);
    const std::string h = lower(*host);
    for (const char* name : {"127.0.0.1", "localhost"})
        if (h == std::string(name) + port) return true;
    return h == lower(cfg_.bind) + port;  // another loopback address the operator bound
}

WebAdmin::Session* WebAdmin::session_of(const HttpRequest& req) {
    const std::string* cookie = req.header("cookie");
    if (!cookie) return nullptr;
    const std::string token = cookie_value(*cookie, kCookie);
    if (token.size() != 64) return nullptr;
    auto it = sessions_.find(token);
    if (it == sessions_.end()) return nullptr;
    const std::uint64_t now = clock_ ? clock_() : 0;
    if (now >= it->second.last + cfg_.session_idle || now >= it->second.created + cfg_.session_max) {
        sessions_.erase(it);
        return nullptr;
    }
    if (it->second.account_id) {
        const auto* a = server_ ? server_->accounts_view().find(it->second.account_id) : nullptr;
        if (!a || !a->admin || a->banned_at(now)) { sessions_.erase(it); return nullptr; }
    }
    it->second.last = now;
    return &it->second;
}

void WebAdmin::handle(const HttpRequest& req, std::uint32_t peer_ip, std::function<void(HttpResponse)> respond) {
    if (!host_allowed(req)) return respond(error_json(403, "bad Host header (use http://127.0.0.1:" + std::to_string(cfg_.port) + "/)"));
    const bool get = req.method == "GET" || req.method == "HEAD";
    const bool post = req.method == "POST";
    if (!get && !post) {
        HttpResponse r = error_json(405, "method not allowed");
        r.headers.emplace_back("Allow", "GET, HEAD, POST");
        return respond(r);
    }
    if (req.path == "/" || req.path == "/index.html") {
        if (!get) return respond(error_json(405, "method not allowed"));
        const std::string nonce = random_token(16);
        HttpResponse r;
        r.content_type = "text/html; charset=utf-8";
        r.body = page(nonce);
        r.headers.emplace_back("Content-Security-Policy",
                               "default-src 'none'; script-src 'nonce-" + nonce + "'; style-src 'nonce-" + nonce +
                                   "'; connect-src 'self'; img-src 'self' data:; form-action 'self'; "
                                   "frame-ancestors 'none'; base-uri 'none'");
        return respond(r);
    }
    if (!server_) return respond(error_json(503, "the server is not running"));
    if (post) {
        // A cross-site form cannot set this header, and a cross-site script that sets it needs a CORS preflight this
        // server never grants; with the Origin check and the SameSite=Strict cookie, the CSRF token below is the
        // third and main defence.
        const std::string* marker = req.header("x-omega-admin");
        if (!marker || *marker != "1") return respond(error_json(403, "missing X-Omega-Admin header"));
        if (const std::string* origin = req.header("origin"); origin && lower(*origin) != "http://" + lower(*req.header("host")))
            return respond(error_json(403, "cross-origin request refused"));
        const std::string* type = req.header("content-type");
        if (!type || lower(*type).rfind("application/x-www-form-urlencoded", 0) != 0)
            return respond(error_json(400, "form body expected (application/x-www-form-urlencoded)"));
    }
    bool form_ok = true;
    const auto form = post ? parse_form(req.body, &form_ok) : std::map<std::string, std::string>{};
    if (!form_ok) return respond(error_json(400, "bad form body"));
    const std::uint64_t now = clock_ ? clock_() : 0;

    if (req.path == "/api/login") {
        if (!post) return respond(error_json(405, "POST expected"));
        auto it_name = form.find("name"), it_pw = form.find("password");
        const std::string name = it_name == form.end() ? "" : std::string(trim(it_name->second));
        const std::string password = it_pw == form.end() ? "" : it_pw->second;
        if (password.empty() || password.size() > 256 || name.size() > kMaxAccountName)
            return respond(error_json(400, "name (empty: the admin token) and password expected"));
        const std::uint64_t serial = attach_serial_;
        server_->admin_sign_in(peer_ip, name, password, [this, serial, peer_ip, respond, name](OmegaServer::AdminSignIn r) {
            if (serial != attach_serial_) return;  // a restart meanwhile (attach answered it)
            if (!r.ok) return respond(error_json(403, r.error.empty() ? "denied" : r.error));
            const std::uint64_t at = clock_ ? clock_() : 0;
            while (sessions_.size() >= cfg_.max_sessions) {
                auto oldest = std::min_element(sessions_.begin(), sessions_.end(),
                                               [](const auto& a, const auto& b) { return a.second.last < b.second.last; });
                sessions_.erase(oldest);
            }
            Session s;
            s.who = r.who;
            if (!name.empty()) {
                if (const auto* a = server_->accounts_view().find(r.who)) s.account_id = a->id;
                else return respond(error_json(403, "account deleted"));
            }
            s.csrf = random_token(32);
            s.ip = peer_ip;
            s.created = s.last = at;
            const std::string token = random_token(32);
            HttpResponse out = json_response(
                200, JsonWriter().begin_object().key("ok").boolean(true).key("who").str(s.who).key("csrf").str(s.csrf).end_object().text());
            out.headers.emplace_back("Set-Cookie", std::string(kCookie) + "=" + token + "; Path=/; HttpOnly; SameSite=Strict");
            if (log_) log_("web admin: " + s.who + " signed in from " + ipv4_text(peer_ip));
            sessions_.emplace(token, std::move(s));
            respond(out);
        });
        return;
    }
    Session* s = session_of(req);
    if (req.path == "/api/session") {
        if (!get) return respond(error_json(405, "GET expected"));
        JsonWriter w;
        w.begin_object().key("signed_in").boolean(s != nullptr);
        if (s) w.key("who").str(s->who).key("csrf").str(s->csrf);
        w.key("server").str(server_->config().server_name).end_object();
        return respond(json_response(200, w.text()));
    }
    if (req.path != "/api/status" && req.path != "/api/accounts" && req.path != "/api/log" &&
        req.path != "/api/logout" && req.path != "/api/action")
        return respond(error_json(404, "not found"));
    if (!s) return respond(error_json(401, "sign in first"));
    if (post) {
        const auto it = form.find("csrf");
        const std::string* header = req.header("x-csrf-token");
        const std::string token = header ? *header : it != form.end() ? it->second : std::string();
        if (token.empty() || !same_text(token, s->csrf)) return respond(error_json(403, "bad CSRF token"));
    }
    if (req.path == "/api/status") {
        if (!get) return respond(error_json(405, "GET expected"));
        return respond(json_response(200, status_json()));
    }
    if (req.path == "/api/accounts") {
        if (!get) return respond(error_json(405, "GET expected"));
        bool ok = true;
        const auto q = parse_form(req.query, &ok);
        if (!ok) return respond(error_json(400, "bad account query"));
        const auto value = [&](const char* key) {
            const auto it = q.find(key);
            return it == q.end() ? std::string() : it->second;
        };
        const std::string search = std::string(trim(value("q")));
        const std::string page_text = value("page"), limit_text = value("limit");
        if (search.size() > 64 || (!page_text.empty() && (!all_digits(page_text) || page_text.size() > 7)) ||
            (!limit_text.empty() && (!all_digits(limit_text) || limit_text.size() > 2)))
            return respond(error_json(400, "bad account query"));
        const std::size_t page = page_text.empty() ? 0 : static_cast<std::size_t>(std::strtoul(page_text.c_str(), nullptr, 10));
        const std::size_t limit = limit_text.empty() ? 25 : static_cast<std::size_t>(std::strtoul(limit_text.c_str(), nullptr, 10));
        if (page > 1000000 || limit < 1 || limit > 50) return respond(error_json(400, "bad account page or limit"));
        return respond(json_response(200, accounts_json(search, page, limit)));
    }
    if (req.path == "/api/log") {
        if (!get) return respond(error_json(405, "GET expected"));
        bool ok = true;
        const auto q = parse_form(req.query, &ok);
        std::uint64_t after = 0;
        if (auto it = q.find("after"); it != q.end() && all_digits(it->second) && it->second.size() < 19)
            after = std::strtoull(it->second.c_str(), nullptr, 10);
        return respond(json_response(200, log_json(after)));
    }
    if (!post) return respond(error_json(405, "POST expected"));
    if (req.path == "/api/logout") {
        const std::string who = s->who;
        for (auto it = sessions_.begin(); it != sessions_.end(); ++it)
            if (&it->second == s) {
                sessions_.erase(it);
                break;
            }
        if (log_) log_("web admin: " + who + " signed out");
        HttpResponse r = json_response(200, "{\"ok\":true}");
        r.headers.emplace_back("Set-Cookie", std::string(kCookie) + "=; Path=/; HttpOnly; SameSite=Strict; Max-Age=0");
        return respond(r);
    }
    // /api/action
    bool ok = false;
    int status = 200;
    const std::string out = action(form, s->who, &ok, &status);
    (void)now;
    return respond(json_response(status, JsonWriter().begin_object().key("ok").boolean(ok).key("output").str(out).end_object().text()));
}

// The action's admin command line, run through OmegaServer::admin_command (the console's and `omega_server admin`'s
// code path) as "web:<who>": the audit lines name the admin.
std::string WebAdmin::action(const std::map<std::string, std::string>& form, const std::string& who, bool* ok, int* status) {
    auto field = [&](const char* k) {
        const auto it = form.find(k);
        return it == form.end() ? std::string() : it->second;
    };
    const std::string act = field("action");
    std::string line;
    const std::string name = std::string(trim(field("name")));
    const std::string text = one_line(field("text"), 200);
    const std::string reason = one_line(field("reason"), 120);
    auto bad = [&](const std::string& why) {
        *ok = false;
        *status = 400;
        return why;
    };
    if (act == "delete_account") {
        const auto id_text = field("account_id");
        if (!valid_player_name(name) || field("confirm_name") != name || !all_digits(id_text) || id_text.size() > 10)
            return bad("delete_account: exact name and account id confirmation required");
        const auto id = std::strtoull(id_text.c_str(), nullptr, 10);
        if (!id || id >= UINT32_MAX) return bad("delete_account: invalid account id");
        const auto result = server_->delete_account(static_cast<std::uint32_t>(id), name, who);
        *ok = result.rfind("delete_account:", 0) != 0;
        *status = *ok ? 200 : 400;
        return result;
    } else if (act == "announce") {
        if (text.empty()) return bad("announce: text expected");
        line = "broadcast " + text;
    } else if (act == "message") {
        if (!valid_player_name(name) || text.empty()) return bad("message: name and text expected");
        line = "msg " + name + " " + text;
    } else if (act == "kick") {
        if (!valid_player_name(name)) return bad("kick: name expected");
        line = "kick " + name + (reason.empty() ? "" : " " + reason);
    } else if (act == "ban") {
        const std::string duration = std::string(trim(field("duration")));
        if (!valid_player_name(name)) return bad("ban: name expected");
        if (!parse_ban_duration(duration)) return bad("ban: duration expected (30m, 2h, 7d, seconds or perm)");
        line = "ban " + name + " " + duration + (reason.empty() ? "" : " " + reason);
    } else if (act == "unban") {
        if (!valid_player_name(name)) return bad("unban: name expected");
        line = "unban " + name;
    } else if (act == "close") {
        const std::string world = std::string(trim(field("world")));
        if (!all_digits(world) || world.size() > 9) return bad("close: world id expected");
        line = "close " + world;
    } else if (act == "shutdown" || act == "restart") {
        const std::string when = std::string(trim(field("seconds")));
        const auto d = when == "now" ? std::optional<std::uint64_t>(0) : parse_ban_duration(when);
        if (!d || *d == kBanForever || *d > 86400) return bad(act + ": seconds expected (now, 0 .. 86400, 30s, 5m)");
        line = act + " " + (when == "now" ? std::string("now") : std::to_string(*d)) + (reason.empty() ? "" : " " + reason);
    } else if (act == "cancel") {
        line = "shutdown cancel";
    } else if (act == "dnas") {
        const std::string op = field("operation");
        if (op != "status" && op != "start" && op != "stop" && op != "restart")
            return bad("dnas: status, start, stop or restart expected");
        line = "dnas " + op;
    } else if (act == "policy_text") {
        const std::string part = field("part");
        const std::string value = field("value");
        if (part != "usage" && part != "privacy") return bad("policy: usage or privacy expected");
        if (!valid_policy_text(value, 8192, part == "privacy"))
            return bad("policy: text is empty, too long, contains controls or a section delimiter, or has boundary whitespace");
        line = part == "privacy" && value.empty() ? "policy privacy clear" :
               "policy " + part + " -- " + admin_text(value);
    } else if (act == "policy_announcement") {
        const std::string op = field("operation");
        const std::string index = field("index");
        if (op == "add" || op == "set") {
            const std::string value = field("value");
            if (!valid_policy_text(value, 2048, false))
                return bad("announcement: text is empty, too long, contains controls or a section delimiter, or has boundary whitespace");
            if (op == "set" && (!all_digits(index) || index.empty() || index.size() > 9 || index == "0"))
                return bad("announcement: index expected");
            line = "announce " + op + (op == "set" ? " " + index : "") + " " + admin_text(value);
        } else if (op == "del") {
            if (!all_digits(index) || index.empty() || index.size() > 9 || index == "0")
                return bad("announcement: index expected");
            line = "announce del " + index;
        } else if (op == "clear") {
            line = "announce clear";
        } else {
            return bad("announcement: add, set, del or clear expected");
        }
    } else {
        return bad("unknown action '" + one_line(act, 32) + "'");
    }
    const std::string cmd = line.substr(0, line.find(' '));
    const std::string out = server_->admin_command(line, "web:" + who);
    // admin_command's refusals start with the command's name and a colon ("kick: 'x' is not online"), or are these.
    *ok = !(out.rfind(cmd + ":", 0) == 0 || out.rfind("msg:", 0) == 0 || out.rfind("unknown or incomplete", 0) == 0 ||
            out == "nothing to cancel");
    *status = 200;
    return out;
}

std::string WebAdmin::log_json(std::uint64_t after) const {
    JsonWriter w;
    w.begin_object();
    std::lock_guard<std::mutex> lock(log_mutex_);
    w.key("next").num(log_seq_).key("lines").begin_array();
    std::size_t n = 0;
    for (const auto& [seq, line] : log_lines_) {
        if (seq <= after) continue;
        if (++n > 300) break;
        w.begin_object().key("seq").num(seq).key("text").str(line).end_object();
    }
    w.end_array().end_object();
    return w.text();
}

std::string WebAdmin::accounts_json(std::string_view search, std::size_t page, std::size_t limit) const {
    const std::string needle = lower(search);
    std::vector<const Account*> matches;
    for (const auto& a : server_->accounts_view().accounts())
        if (needle.empty() || lower(a.name).find(needle) != std::string::npos) matches.push_back(&a);
    std::sort(matches.begin(), matches.end(), [](const Account* a, const Account* b) {
        return a->id < b->id || (a->id == b->id && a->name < b->name);
    });
    const std::size_t first = std::min(page * limit, matches.size());
    const std::size_t end = first + std::min(limit, matches.size() - first);
    const std::uint64_t now = clock_ ? clock_() : 0;
    JsonWriter w;
    w.begin_object().key("query").str(search).key("page").num(page).key("limit").num(limit)
        .key("total").num(matches.size()).key("accounts").begin_array();
    for (std::size_t i = first; i < end; ++i) {
        const Account& a = *matches[i];
        w.begin_object().key("id").num(a.id).key("name").str(a.name).key("created").num(a.created)
            .key("admin").boolean(a.admin).key("banned").boolean(a.banned_at(now));
        if (a.ban_until == kBanForever) w.key("ban_until").null();
        else w.key("ban_until").num(a.ban_until);
        w.key("ban_reason").str(a.ban_reason.substr(0, 256)).end_object();
    }
    w.end_array().end_object();
    return w.text();
}

std::string WebAdmin::status_json() const {
    const OmegaServer& srv = *server_;
    const std::uint64_t now = clock_ ? clock_() : 0;
    const auto sessions = srv.admin_sessions();
    std::map<std::uint32_t, const OmegaServer::AdminSessionView*> by_account;
    std::size_t port = 0, original = 0, logged_in = 0;
    for (const auto& v : sessions) {
        (v.kind == ClientKind::Original ? original : port)++;
        if (v.account_id) {
            ++logged_in;
            by_account[v.account_id] = &v;
        }
    }
    auto account_name = [&](std::uint32_t id) {
        if (const Account* a = srv.accounts_view().find(id)) return a->name;
        return "#" + std::to_string(id);
    };
    JsonWriter w;
    w.begin_object();
    // -- server
    w.key("server").begin_object();
    w.key("name").str(srv.config().server_name).key("version").str(version_);
    w.key("now").num(now).key("started_at").num(srv.started_at()).key("uptime_s").num(now > srv.started_at() ? now - srv.started_at() : 0);
    w.key("connections").begin_object().key("total").num(sessions.size()).key("port").num(port).key("original").num(original).end_object();
    w.key("logged_in").num(logged_in).key("games").num(srv.games().size()).key("channels").num(srv.channel_count());
    std::size_t banned = 0;
    for (const auto& a : srv.accounts_view().accounts())
        if (a.banned_at(now)) ++banned;
    w.key("accounts").num(srv.accounts_view().accounts().size()).key("banned").num(banned);
    w.key("memory").str(process_info_ ? process_info_() : std::string());
    w.key("dnas").str(srv.dnas_status());
    const auto t = srv.tick_summary();
    w.key("tick").begin_object().key("iterations").num(t.ticks).key("p50_ms").real(t.p50_ms).key("p99_ms").real(t.p99_ms).key("max_ms").real(t.max_ms).end_object();
    w.key("password_jobs_pending").num(srv.password_jobs_pending());
    if (srv.lifecycle_pending() == OmegaServer::Lifecycle::None) {
        w.key("pending").null();
    } else {
        w.key("pending").begin_object()
            .key("kind").str(srv.lifecycle_pending() == OmegaServer::Lifecycle::Restart ? "restart" : "shutdown")
            .key("seconds_left").num(srv.stop_due() > now ? srv.stop_due() - now : 0)
            .key("reason").str(srv.stop_reason())
            .end_object();
    }
    w.key("allow_cheats").boolean(srv.config().allow_cheats).key("mod_policy").str(mod_policy_name(srv.config().mod_policy));
    w.key("web_sessions").num(sessions_.size());
    w.end_object();
    // Authenticated /api/status only: exact current texts, so an editor can
    // load them without parsing the console's human-readable `policy` output.
    w.key("policy").begin_object()
        .key("version").num(srv.config().policy_version)
        .key("usage").str(srv.config().usage_policy)
        .key("privacy").str(srv.config().privacy_policy)
        .key("announcements").begin_array();
    for (const auto& a : srv.config().announcements) w.str(a);
    w.end_array().end_object();
    // -- players (every connection; logged_in false for one that has not logged in yet)
    w.key("players").begin_array();
    for (const auto& v : sessions) {
        w.begin_object();
        w.key("conn").num(v.conn).key("logged_in").boolean(v.account_id != 0).key("name").str(v.name).key("account_id").num(v.account_id);
        w.key("platform").str(v.platform_label).key("platform_reported").str(platform_name(v.platform)).key("os").str(v.os);
        w.key("build").num(v.build).key("kind").str(kind_name(v.kind)).key("address").str(ipv4_text(v.peer_ip));
        std::string where = "-";
        if (v.world_id) where = "in game";
        else if (v.channel_id) where = "channel " + (v.channel_name.empty() ? std::to_string(v.channel_id) : v.channel_name);
        else if (v.in_lobby) where = "lobby";
        w.key("lobby").str(where).key("world_id").num(v.world_id);
        std::string game;
        if (const auto g = srv.games().find(v.world_id); v.world_id && g != srv.games().end()) game = g->second.game_name;
        w.key("game").str(game).key("connected_since").num(v.connected_at).key("connected_s").num(now > v.connected_at ? now - v.connected_at : 0);
        w.key("admin").boolean(v.admin).key("note").str(v.note);
        w.end_object();
    }
    w.end_array();
    // -- games
    w.key("games").begin_array();
    for (const auto& [id, g] : srv.games()) {
        w.begin_object().key("world_id").num(id);
        const auto fields = parse_game_name(g.game_name);
        w.key("name").str(fields ? fields->name : g.game_name).key("game_name_raw").str(g.game_name);
        if (fields) w.key("name_fields").begin_array().num(fields->a).num(fields->b).num(fields->c).num(fields->d).end_array();
        else w.key("name_fields").null();
        // The host's own statistics record at the game's entry carries the game's mission (+f9) and filter (+f8)
        // (ONLINE.md 3.6: the create 0044e960 writes them); null until that record arrived.
        const auto host_result = g.results.find(g.host_account);
        if (host_result != g.results.end() && valid_stats(host_result->second.entry)) {
            const StatsFields f = decode_stats(host_result->second.entry);
            w.key("mission").num(static_cast<unsigned>(f.mission)).key("filter").num(static_cast<unsigned>(f.filter));
        } else {
            w.key("mission").null().key("filter").null();
        }
        w.key("host").str(account_name(g.host_account)).key("host_address").str(ipv4_text(g.host_ip) + ":" + std::to_string(g.host_port));
        w.key("original_host").boolean(g.mgcl_conn != 0);
        w.key("players").begin_array();
        for (const auto a : g.players) {
            const auto p = by_account.find(a);
            w.begin_object().key("name").str(account_name(a)).key("platform").str(p != by_account.end() ? p->second->platform_label : "offline").end_object();
        }
        w.end_array();
        w.key("max_players").num(g.max_players).key("status").num(g.world_status).key("password").boolean(!g.password.empty());
        w.key("created").num(g.created).key("age_s").num(now > g.created ? now - g.created : 0);
        w.end_object();
    }
    w.end_array();
    // -- recent results (newest first) and the statistics store
    w.key("results").begin_array();
    const auto& results = srv.stats_view().results();
    std::size_t shown = 0;
    for (auto it = results.rbegin(); it != results.rend() && shown < 20; ++it, ++shown) {
        w.begin_object().key("ended").num(it->ended).key("world").num(it->world).key("seconds").num(it->seconds);
        w.key("host").str(account_name(it->host)).key("game_name").str(it->game_name).key("why").str(it->why);
        w.key("players").begin_array();
        for (const auto& p : it->players)
            w.begin_object().key("name").str(p.name).key("result").str(describe_stats(p.final)).key("change").str(describe_stats_change(p.entry, p.final)).end_object();
        w.end_array().end_object();
    }
    w.end_array();
    w.key("stats").begin_object().key("records").num(srv.stats_view().records().size()).key("results").num(results.size()).end_object();
    // -- bans
    w.key("bans").begin_array();
    for (const auto& a : srv.accounts_view().accounts()) {
        if (!a.banned_at(now)) continue;
        w.begin_object().key("name").str(a.name);
        if (a.ban_until == kBanForever) w.key("until").null();
        else w.key("until").num(a.ban_until);
        w.key("reason").str(a.ban_reason).end_object();
    }
    w.end_array();
    w.end_object();
    return w.text();
}

}  // namespace omega::online
