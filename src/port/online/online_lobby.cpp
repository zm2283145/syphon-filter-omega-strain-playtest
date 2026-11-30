// PORT-ONLY (checkpoint 132on2): see online_lobby.hpp.
#include "online_lobby.hpp"

#include <algorithm>

namespace omega::online {

bool OnlineLobby::start() {
    // PORT-ONLY (134p5n1): each step is traced (net_trace: the PS5 log), so a hang names its step.
    net_trace("start: connecting to " + options_.server + " (timeout " + std::to_string(options_.timeout_ms) + " ms)");
    end();
    error_.clear();
    if (!client_.connect(options_.server, &error_, options_.timeout_ms)) {
        if (error_.empty()) error_ = "cannot connect to " + options_.server;
        net_trace("start: connect failed: " + error_);
        return false;
    }
    net_trace("start: connected");
    if (options_.hello) {
        client_.hello(options_.platform, options_.build, options_.caps);
        if (options_.mod_report) client_.send_ext(ext::ModReport, encode_mod_report(options_.mod_report()));
        net_trace("start: hello sent");
    }
    // 0044c620: SessionBegin's MessageID is the lobby's serial; 00446d00 copies the response's SessionKey (+15) to
    // lobby +2429 and tests its status (+2c).
    client_.send_medius(mid::SessionBegin, request::session_begin("sb" + std::to_string(++message_serial_)));
    net_trace("start: SessionBegin sent, waiting for its response");
    const auto r = client_.wait_for(mid::SessionBeginResponse, options_.timeout_ms);
    net_trace(r ? "start: SessionBegin response (" + std::to_string(r->body.size()) + " bytes)"
                : "start: no SessionBegin response (" + (client_.connected() ? std::string("timed out, still connected") : std::string("connection closed")) + ")");
    if (!r || r->body.size() < msize::SessionBeginResponse) {
        error_ = "no SessionBegin response from " + options_.server;
        client_.disconnect();
        return false;
    }
    if (get_i32(r->body, 0x2c) != status::Success) {
        error_ = "SessionBegin refused (status " + std::to_string(get_i32(r->body, 0x2c)) + ")";
        client_.disconnect();
        return false;
    }
    session_key_ = get_str(r->body, kSessionKeyOffset, kSessionKeyLength);
    // 133on1: SFOLobby_Authenticate 0044d510 ends with 0044d3d0: SetLocalizationParams (163) waited for its answer
    // (164, 00445f40); no answer is error 2, a status other than 0 error 1 (either fails the connect).
    client_.send_medius(mid::SetLocalizationParams, request::set_localization(session_key_));
    net_trace("start: SetLocalizationParams sent, waiting for its response");
    const auto loc = client_.wait_for(mid::SetLocalizationParamsResponse, options_.timeout_ms);
    net_trace(loc ? "start: SetLocalizationParams response (" + std::to_string(loc->body.size()) + " bytes)"
                  : "start: no SetLocalizationParams response (" + (client_.connected() ? std::string("timed out, still connected") : std::string("connection closed")) + ")");
    if (!loc || loc->body.size() < msize::SetLocalizationParamsResponse ||
        get_i32(loc->body, kStatusOffset) != status::Success) {
        error_ = !loc ? "no SetLocalizationParams response from " + options_.server
                      : "SetLocalizationParams refused (status " + std::to_string(get_i32(loc->body, kStatusOffset)) + ")";
        client_.disconnect();
        session_key_.clear();
        return false;
    }
    started_ = true;
    net_trace("start: done");
    return true;
}

void OnlineLobby::end() {
    if (client_.connected()) client_.disconnect();
    started_ = false;
    session_key_.clear();
    account_id_ = 0;
    account_name_.clear();
}

namespace {
std::optional<std::int32_t> status_of(const std::optional<Frame>& r, std::size_t size) {
    if (!r || r->body.size() < size) return std::nullopt;
    return get_i32(r->body, kStatusOffset);
}
}  // namespace

std::optional<std::int32_t> OnlineLobby::login(const std::string& name, const std::string& password) {
    if (!session()) return std::nullopt;
    client_.send_medius(mid::AccountLogin, request::login(session_key_, name, password));
    const auto r = client_.wait_for(mid::AccountLoginResponse, options_.timeout_ms);
    const auto st = status_of(r, msize::AccountLoginResponse);
    if (st && *st == status::Success) {
        account_id_ = static_cast<std::uint32_t>(get_i32(r->body, 0x1c));
        account_name_ = name;
    }
    if (!st) error_ = "no AccountLogin response";
    return st;
}

std::optional<std::int32_t> OnlineLobby::register_account(const std::string& name, const std::string& password) {
    if (!session()) return std::nullopt;
    client_.send_medius(mid::AccountRegistration, request::registration(session_key_, name, password));
    const auto st = status_of(client_.wait_for(mid::AccountRegistrationResponse, options_.timeout_ms),
                              msize::AccountRegistrationResponse);
    if (!st) error_ = "no AccountRegistration response";
    return st;
}

std::optional<std::int32_t> OnlineLobby::logout() {
    if (!session()) return std::nullopt;
    client_.send_medius(mid::AccountLogout, request::logout(session_key_));
    const auto st = status_of(client_.wait_for(mid::AccountLogoutResponse, options_.timeout_ms), msize::AccountLogoutResponse);
    account_id_ = 0;
    account_name_.clear();
    fetched_game_infos_.clear();
    if (!st) error_ = "no AccountLogout response";
    return st;
}

std::optional<std::int32_t> OnlineLobby::account_update_stats(std::span<const std::uint8_t> blob) {
    if (!session()) return std::nullopt;
    client_.send_medius(mid::AccountUpdateStats, request::account_update_stats(session_key_, blob));
    const auto st = status_of(client_.wait_for(mid::AccountUpdateStatsResponse, options_.timeout_ms),
                              msize::AccountUpdateStatsResponse);
    if (!st) error_ = "no AccountUpdateStats response";
    if (st && *st == status::Success && account_id_ && blob.size() >= kStatsBlobSize)
        cache_stats(account_id_, account_name_, blob);
    return st;
}

std::optional<std::int32_t> OnlineLobby::get_account_stats(std::uint32_t account, StatsBlob* out) {
    if (!session()) return std::nullopt;
    client_.send_medius(mid::GetAccountStats,
                        request::get_account_stats(session_key_, static_cast<std::int32_t>(account)));
    const auto r = client_.wait_for(mid::GetAccountStatsResponse, options_.timeout_ms);
    const auto st = status_of(r, msize::GetAccountStatsResponse);
    if (!st) {
        error_ = "no GetAccountStats response";
        return st;
    }
    // 00446db0 keeps the whole response (session +a88: the name at +1c, the record at +48); 004467d0 hands the name and
    // the record to the cache (00450880), which keeps only version-0xb records.
    if (*st == status::Success) {
        const std::span<const std::uint8_t> rec(r->body.data() + 0x48, kStatsBlobSize);
        cache_stats(account, get_str(r->body, 0x1c, 32), rec);
        if (out) std::copy(rec.begin(), rec.end(), out->begin());
    }
    return st;
}

void OnlineLobby::cache_stats(std::uint32_t account, const std::string& name, std::span<const std::uint8_t> blob) {
    if (!valid_stats(blob)) return;  // 00450880: byte 0 must be 0xb
    CachedStats& c = stats_cache_[account];
    c.name = name;
    std::copy_n(blob.begin(), kStatsBlobSize, c.blob.begin());
    c.when = std::chrono::steady_clock::now();
}

const OnlineLobby::CachedStats* OnlineLobby::cached_stats(std::uint32_t account) const {
    const auto it = stats_cache_.find(account);
    return it == stats_cache_.end() ? nullptr : &it->second;
}

void OnlineLobby::send_player_report(std::int32_t world, std::span<const std::uint8_t> blob) {
    if (!logged_in()) return;
    client_.send_medius(mid::PlayerReport, request::player_report(session_key_, world, blob));
    if (blob.size() >= kStatsBlobSize) cache_stats(account_id_, account_name_, blob);
}

void OnlineLobby::send_world_report(const WorldReportFields& w) {
    if (!logged_in()) return;
    client_.send_medius(mid::WorldReport, request::world_report(session_key_, w));
}

bool OnlineLobby::policy(bool privacy, std::vector<std::string>& chunks) {
    if (!session()) return false;
    client_.send_medius(mid::GetPolicy, request::policy(session_key_, privacy));
    const auto frames = client_.wait_for_list(mid::GetPolicyResponse, 0x11c, options_.timeout_ms);
    bool ended = false;
    for (const Frame& f : frames) {
        if (f.body.size() < msize::GetPolicyResponse) continue;
        ended = f.body[0x11c] != 0;
        if (get_i32(f.body, kStatusOffset) != status::Success) break;  // 004473c0: nothing appended
        chunks.push_back(get_str(f.body, 0x1c, 256));
    }
    if (!ended) error_ = "policy download incomplete";
    return ended;
}

bool OnlineLobby::announcements(std::vector<std::pair<std::int32_t, std::string>>& rows) {
    if (!session()) return false;
    client_.send_medius(mid::GetAnnouncements, request::announcements(session_key_));
    const auto frames = client_.wait_for_list(mid::GetAnnouncementsResponse, 0x408, options_.timeout_ms);
    bool ended = false;
    static constexpr std::string_view settings_tag = "{SFOLOBBY_SETTINGS}";
    for (const Frame& f : frames) {
        if (f.body.size() < msize::GetAnnouncementsResponse) continue;
        ended = f.body[0x408] != 0;
        if (get_i32(f.body, kStatusOffset) != status::Success) break;
        std::string text = get_str(f.body, 0x20, 1000);
        if (text.compare(0, settings_tag.size(), settings_tag) == 0) {
            settings_rows_.push_back(std::move(text));
            continue;
        }
        rows.emplace_back(get_i32(f.body, 0x1c), std::move(text));
    }
    if (!ended) error_ = "announcement download incomplete";
    return ended;
}

void OnlineLobby::send_create_game(const std::string& game_name) {
    if (session()) client_.send_medius(mid::CreateGame, request::create_game(session_key_, game_name));
}

void OnlineLobby::send_game_list() {
    if (session()) client_.send_medius(mid::GameList, request::game_list(session_key_));
}

void OnlineLobby::send_join_game(std::uint32_t world, const std::string& password) {
    if (session()) client_.send_medius(mid::JoinGame, request::join_game(session_key_, world, password));
}

// 00451050's sends: TextFilter (its response is the sender's own echo, 00447bb0), then ChatMessage unless the
// target is the account itself.
void OnlineLobby::send_chat(const std::string& text, std::int32_t target) {
    if (!session()) return;
    client_.send_medius(mid::TextFilter, request::text_filter(session_key_, text, target));
    if (target != static_cast<std::int32_t>(account_id_))
        client_.send_medius(mid::ChatMessage, request::chat(session_key_, text, target));
}

void OnlineLobby::send_player_list(std::int32_t world) {
    if (session()) client_.send_medius(mid::PlayerList, request::player_list(world));
}

void OnlineLobby::send_buddy_list() {
    if (logged_in()) client_.send_medius(mid::GetBuddyListExtraInfo, request::buddy_list());
}

void OnlineLobby::send_buddy_add(std::int32_t account) {
    if (logged_in()) client_.send_medius(mid::AddToBuddyListConfirmation, request::buddy_add(session_key_, account));
}

std::optional<std::int32_t> OnlineLobby::remove_contact(std::int32_t account) {
    if (!logged_in()) return std::nullopt;
    client_.send_medius(mid::RemoveFromBuddyList, request::buddy_remove(session_key_, account));
    const auto st = status_of(client_.wait_for(mid::RemoveFromBuddyListResponse, options_.timeout_ms),
                              msize::RemoveFromBuddyListResponse);
    if (!st) error_ = "no RemoveFromBuddyList response";
    return st;
}

std::optional<Frame> OnlineLobby::account_get_id(const std::string& name) {
    if (!logged_in()) return std::nullopt;
    client_.send_medius(mid::AccountGetID, request::account_get_id(session_key_, name));
    auto r = client_.wait_for(mid::AccountGetIDResponse, options_.timeout_ms);
    if (!r || r->body.size() < msize::AccountGetIDResponse) {
        error_ = "no AccountGetID response";
        return std::nullopt;
    }
    return r;
}

std::optional<std::int32_t> OnlineLobby::clan_mine(ClanInfo* out) {
    if (!logged_in()) return std::nullopt;
    client_.send_medius(mid::GetMyClans, request::clan_get_mine(session_key_));
    const auto r = client_.wait_for(mid::GetMyClansResponse, options_.timeout_ms);
    const auto st = status_of(r, msize::GetMyClansResponse);
    if (!st) {
        error_ = "no GetMyClans response";
        return st;
    }
    if (*st == status::Success && out) {
        out->id = get_i32(r->body, 0x1c);
        out->name = get_str(r->body, 0x24, 32);
        out->leader = get_i32(r->body, 0x44);
    }
    return st;
}

std::optional<std::int32_t> OnlineLobby::clan_info(std::int32_t clan, ClanInfo* out) {
    if (!logged_in()) return std::nullopt;
    client_.send_medius(mid::GetClanByID,
                        request::clan_get(session_key_, static_cast<std::int32_t>(account_id_), clan));
    const auto r = client_.wait_for(mid::GetClanByIDResponse, options_.timeout_ms);
    const auto st = status_of(r, msize::GetClanByIDResponse);
    if (!st) {
        error_ = "no GetClanByID response";
        return st;
    }
    if (*st == status::Success && out) {
        out->id = clan;
        out->name = get_str(r->body, 0x20, 32);
        out->leader = get_i32(r->body, 0x40);
    }
    return st;
}

std::optional<std::int32_t> OnlineLobby::clan_members(std::int32_t clan, std::vector<ClanMember>& out) {
    out.clear();
    if (!logged_in()) return std::nullopt;
    client_.send_medius(mid::GetClanMemberListExtraInfo, request::clan_members(clan));
    for (;;) {
        const auto r = client_.wait_for(mid::GetClanMemberListExtraInfoResponse, options_.timeout_ms);
        if (!r || r->body.size() < msize::GetClanMemberListExtraInfoResponse) {
            error_ = "no GetClanMemberList_ExtraInfo response";
            return std::nullopt;
        }
        const auto st = get_i32(r->body, kStatusOffset);
        if (st == status::Success)
            out.push_back({get_i32(r->body, 0x1c), get_str(r->body, 0x20, 32), get_i32(r->body, 0x140)});
        if (r->body[0x1d8]) return st == status::Success || !out.empty() ? status::Success : st;
    }
}

std::optional<std::int32_t> OnlineLobby::clan_message(std::int32_t clan, std::string* out) {
    if (!logged_in()) return std::nullopt;
    client_.send_medius(mid::GetMyClanMessages, request::clan_get_message(session_key_, clan));
    const auto r = client_.wait_for(mid::GetMyClanMessagesResponse, options_.timeout_ms);
    const auto st = status_of(r, msize::GetMyClanMessagesResponse);
    if (!st) {
        error_ = "no GetMyClanMessages response";
        return st;
    }
    if (*st == status::Success && out) *out = get_str(r->body, 0x20, 200);
    return st;
}

std::optional<std::int32_t> OnlineLobby::clan_create(const std::string& name) {
    if (!logged_in()) return std::nullopt;
    client_.send_medius(mid::CreateClan, request::clan_create(session_key_, name));
    const auto st = status_of(client_.wait_for(mid::CreateClanResponse, options_.timeout_ms), msize::CreateClanResponse);
    if (!st) error_ = "no CreateClan response";
    return st;
}

std::optional<std::int32_t> OnlineLobby::clan_disband(std::int32_t clan) {
    if (!logged_in()) return std::nullopt;
    client_.send_medius(mid::DisbandClan, request::clan_disband(session_key_, clan));
    const auto st =
        status_of(client_.wait_for(mid::DisbandClanResponse, options_.timeout_ms), msize::DisbandClanResponse);
    if (!st) error_ = "no DisbandClan response";
    return st;
}

std::optional<std::int32_t> OnlineLobby::clan_invite(std::int32_t account, const std::string& message) {
    if (!logged_in()) return std::nullopt;
    client_.send_medius(mid::InvitePlayerToClan, request::clan_invite(session_key_, account, message));
    const auto st = status_of(client_.wait_for(mid::InvitePlayerToClanResponse, options_.timeout_ms),
                              msize::InvitePlayerToClanResponse);
    if (!st) error_ = "no InvitePlayerToClan response";
    return st;
}

std::optional<std::int32_t> OnlineLobby::clan_remove(std::int32_t account, std::int32_t clan) {
    if (!logged_in()) return std::nullopt;
    client_.send_medius(mid::RemovePlayerFromClan, request::clan_remove(session_key_, account, clan));
    const auto st = status_of(client_.wait_for(mid::RemovePlayerFromClanResponse, options_.timeout_ms),
                              msize::RemovePlayerFromClanResponse);
    if (!st) error_ = "no RemovePlayerFromClan response";
    return st;
}

// 133on1: SFOLobby_CellSetMessage 0044a420's order: GetAllClanMessages (waited to its EndOfList +ec), a
// DeleteClanMessage for each row of status 0 (its ClanMessageID +1c), then SendClanMessage. The server's TextFilter
// that 0044a420 runs first (SFOLobby_ServerTextFilter) is not sent: the server filters the stored message itself.
std::optional<std::int32_t> OnlineLobby::clan_set_message(const std::string& message) {
    if (!logged_in()) return std::nullopt;
    client_.send_medius(mid::GetAllClanMessages, request::clan_get_all_messages(session_key_));
    for (const Frame& row : client_.wait_for_list(mid::GetAllClanMessagesResponse, 0xec, options_.timeout_ms)) {
        if (row.body.size() < msize::GetAllClanMessagesResponse || get_i32(row.body, kStatusOffset) != status::Success)
            continue;
        client_.send_medius(mid::DeleteClanMessage, request::clan_delete_message(session_key_, get_i32(row.body, 0x1c)));
        if (!status_of(client_.wait_for(mid::DeleteClanMessageResponse, options_.timeout_ms),
                       msize::DeleteClanMessageResponse))
            break;  // 0044a420 stops deleting on a timeout (i = 999) and still sends
    }
    client_.send_medius(mid::SendClanMessage, request::clan_set_message(session_key_, message));
    const auto st =
        status_of(client_.wait_for(mid::SendClanMessageResponse, options_.timeout_ms), msize::SendClanMessageResponse);
    if (!st) error_ = "no SendClanMessage response";
    return st;
}

std::optional<std::int32_t> OnlineLobby::clan_answer(std::int32_t invitation, bool accept) {
    if (!logged_in()) return std::nullopt;
    client_.send_medius(mid::RespondToClanInvitation, request::clan_answer(session_key_, invitation, accept));
    const auto st = status_of(client_.wait_for(mid::RespondToClanInvitationResponse, options_.timeout_ms),
                              msize::RespondToClanInvitationResponse);
    if (!st) error_ = "no RespondToClanInvitation response";
    return st;
}

void OnlineLobby::game_password(std::uint32_t world, const std::string& password) {
    if (session() && (client_.caps() & cap::GamePassword))
        client_.send_ext(ext::GamePassword, ExtWriter().u32(world).str(password).bytes());
}

std::optional<Frame> OnlineLobby::game_info(std::uint32_t world) {
    if (!session()) return std::nullopt;
    client_.send_medius(mid::GameInfo, request::game_info(session_key_, world));
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(options_.timeout_ms);
    for (;;) {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
        auto r = client_.wait_for(mid::GameInfoResponse, static_cast<int>(std::max<std::int64_t>(0, left.count())));
        if (r && r->body.size() >= msize::GameInfoResponse && get_str(r->body, kMessageIdOffset, kMessageIdLength) == "1") {
            fetched_game_infos_.push_back(std::move(*r));  // 0044ebd0's (132on2i): not this request's
            continue;
        }
        if (!r || r->body.size() < msize::GameInfoResponse) {
            error_ = "no GameInfo response";
            return std::nullopt;
        }
        return r;
    }
}

void OnlineLobby::send_game_info_fetch(std::uint32_t world) {
    if (!session()) return;
    auto r = request::game_info(session_key_, world);
    put_str(r, kMessageIdOffset, kMessageIdLength, "1");  // 004c0ef0
    client_.send_medius(mid::GameInfo, r);
}

std::vector<Frame> OnlineLobby::take_game_info_fetches() {
    while (auto f = client_.wait_for(mid::GameInfoResponse, 0))
        if (f->body.size() >= msize::GameInfoResponse) fetched_game_infos_.push_back(std::move(*f));
    auto out = std::move(fetched_game_infos_);
    fetched_game_infos_.clear();
    return out;
}

void OnlineLobby::host_endpoint(std::uint32_t world, std::uint16_t port, std::uint16_t external_port,
                                const std::string& external_ip) {
    if (!session() || !(client_.caps() & cap::HostEndpoint)) return;
    ExtWriter w;
    w.u32(world).u16(port);
    if (external_port != 0) w.u16(external_port).str(external_ip);
    client_.send_ext(ext::HostEndpoint, w.bytes());
}

void OnlineLobby::leave_game() {
    if (session() && (client_.caps() & cap::HostEndpoint)) client_.send_ext(ext::LeaveGame, {});
}

}  // namespace omega::online
