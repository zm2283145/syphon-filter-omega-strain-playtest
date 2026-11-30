// PORT-ONLY: LanSession (see lan_session.hpp).
#include "lan_session.hpp"

#include "lan_wire.hpp"

#include <cstdlib>
#include <fstream>
#include <iostream>
#include <memory>
#include <random>
#include <vector>

namespace omega::lan {

namespace {
std::string dotted(std::uint32_t ip) {
    return std::to_string(ip >> 24) + "." + std::to_string((ip >> 16) & 255) + "." + std::to_string((ip >> 8) & 255) +
           "." + std::to_string(ip & 255);
}

// 134x2: the original wire's transport settings. PORT-ONLY: its events go to the log ("Original wire: ..."), and
// OMEGA_ORIGINAL_WIRE_LOG=<file> appends every datagram in omega_rt_probe's capture format ("<ms> in|out <a.b.c.d:port>
// <hex> | <decode>"), which the tests replay through OMEGA_ORIGINAL_CAPTURE.
OriginalLanConfig original_config(const LanSessionConfig& c, std::uint16_t max_peers, std::uint64_t session,
                                  std::uint32_t local_ip) {
    OriginalLanConfig oc;
    oc.transport.max_peers = max_peers;
    oc.transport.clock = c.clock;
    oc.transport.socket_factory = c.socket_factory;
    oc.session_id = session;
    for (int b = 0; b < 4; ++b) oc.local_ip[b] = static_cast<std::uint8_t>(local_ip >> (24 - 8 * b));
    oc.log = [](const std::string& line) { std::cout << line << std::endl; };
    if (const char* path = std::getenv("OMEGA_ORIGINAL_WIRE_LOG"); path && *path) {
        auto file = std::make_shared<std::ofstream>(path, std::ios::app);
        const auto clock = c.clock;
        const auto start = clock();
        oc.transport.datagram_log = [file, clock, start](bool outgoing, const LanAddress& peer,
                                                         std::span<const std::uint8_t> d) {
            *file << (clock() - start) << (outgoing ? " out " : " in ") << dotted(peer.ip) << ":" << peer.port << " "
                  << orig::hex(d) << " | " << orig::describe_datagram(d) << std::endl;
        };
        std::cout << "Original wire: every datagram is logged to " << path << " (OMEGA_ORIGINAL_WIRE_LOG)" << std::endl;
    }
    return oc;
}
}  // namespace

std::uint32_t lan_build_hash(std::string_view iso_sha256, std::string_view executable_sha256,
                             std::uint16_t protocol_version, std::uint32_t port_revision) {
    std::vector<std::uint8_t> bytes;
    for (char c : std::string_view("SFOSLAN-BUILD")) bytes.push_back(static_cast<std::uint8_t>(c));
    bytes.push_back(0);
    bytes.push_back(static_cast<std::uint8_t>(protocol_version));
    bytes.push_back(static_cast<std::uint8_t>(protocol_version >> 8));
    for (int i = 0; i < 4; ++i) bytes.push_back(static_cast<std::uint8_t>(port_revision >> (8 * i)));
    for (std::string_view digest : {iso_sha256, executable_sha256}) {
        for (char c : digest) {
            const char l = c >= 'A' && c <= 'F' ? static_cast<char>(c - 'A' + 'a') : c;
            bytes.push_back(static_cast<std::uint8_t>(l));
        }
        bytes.push_back(0);
    }
    return lan_crc32(bytes);
}

std::uint64_t lan_random_session_id() {
    std::random_device rd;
    std::uint64_t v = 0;
    while (v == 0) v = (static_cast<std::uint64_t>(rd()) << 32) ^ static_cast<std::uint64_t>(rd());
    return v;
}

LanSession::LanSession(LanSessionConfig config) : config_(std::move(config)) {
    config_.discovery.build_hash = config_.build_hash;
    config_.discovery.protocol_version = kLanProtocolVersion;
}

LanSession::~LanSession() { leave(); }

bool LanSession::host(const LanHostSetup& setup) {
    if (transport_) return false;  // hosting, or joining a game
    if (setup.mission < 0 || setup.mission > 0xff || setup.num_agents < 2 || setup.num_agents > 4 ||
        setup.join_filter > 2)
        return false;
    LanAdvert advert;
    advert.protocol_version = kLanProtocolVersion;
    advert.build_hash = config_.build_hash;
    advert.session_id = config_.session_id ? config_.session_id() : lan_random_session_id();
    advert.host_name = setup.host_name.substr(0, kLanHostNameSize - 1);
    advert.mission_index = static_cast<std::uint8_t>(setup.mission);
    advert.mission_type = 0;  // GuiMissionSetup never reads its mission_type widget (no reference to the name)
    advert.agents_now = 1;
    advert.agents_max = static_cast<std::uint8_t>(setup.num_agents);
    advert.join_filter = setup.join_filter;
    advert.state = LanSessionState::Open;

    LanTransportConfig tc;
    tc.protocol_version = kLanProtocolVersion;
    tc.build_hash = config_.build_hash;
    tc.agent_name = advert.host_name;
    tc.session_id = advert.session_id;
    tc.max_clients = static_cast<std::uint16_t>(setup.num_agents);  // the host and its joiners
    tc.join_filter = config_.join_filter;                             // 132md5
    tc.clock = config_.clock;
    tc.socket_factory = config_.socket_factory;
    // PORT-ONLY (134p5n2): each host step goes to the LAN trace (the PS5's log), so a failed create names its step.
    lan_trace("LanSession host: mission " + std::to_string(setup.mission) + ", agents " +
              std::to_string(setup.num_agents) + ", filter " + std::to_string(setup.join_filter) + ", game port " +
              std::to_string(config_.game_port) + (config_.game_port ? "" : " (system-picked)") +
              (original_wire_ ? ", original wire" : ", port wire"));
    std::unique_ptr<LanGameTransport> transport;
    if (original_wire_) {
        // 134x2: the original wire (OriginalLanTransport); max peers = the host and its joiners (rt_p2p_set_max_peers).
        auto original = std::make_unique<OriginalLanTransport>(
            original_config(config_, static_cast<std::uint16_t>(setup.num_agents), advert.session_id, local_ip_));
        if (!original->host(config_.game_port)) {
            lan_trace("LanSession host: the game socket (UDP " + std::to_string(config_.game_port) +
                      ") could not be opened: not hosted");
            return false;
        }
        transport = std::move(original);
    } else {
        auto lan = std::make_unique<LanTransport>(tc);
        if (!lan->host(config_.game_port)) {
            lan_trace("LanSession host: the game socket (UDP " + std::to_string(config_.game_port) +
                      ") could not be opened: not hosted");
            return false;
        }
        transport = std::move(lan);
    }
    advert.game_port = transport->local_port();
    lan_trace("LanSession host: the game transport is on UDP " + std::to_string(advert.game_port));
    auto discovery = std::make_unique<LanDiscoveryHost>(config_.discovery);
    if (!discovery->start(advert)) {
        lan_trace("LanSession host: the discovery socket (UDP " + std::to_string(config_.discovery.discovery_port) +
                  ") could not be opened: not hosted");
        transport->close();
        return false;
    }
    transport_ = std::move(transport);
    discovery_ = std::move(discovery);
    advert_ = advert;
    hosting_ = true;
    lan_trace("LanSession host: hosting (discovery on UDP " + std::to_string(discovery_->local_port()) +
              (config_.discovery.send_beacons ? ", beacons on)" : ", no beacons)"));
    return true;
}

bool LanSession::continue_hosted_mission(std::int32_t mission) {
    if (!hosting() || !discovery_ || mission < 0 || mission > 0xff) return false;
    advert_.mission_index = static_cast<std::uint8_t>(mission);
    advert_.state = LanSessionState::Open;
    discovery_->update(advert_);
    return true;
}

void LanSession::exit_game() {
    if (!hosting_) return;
    if (transport_) transport_->set_accepting_joins(false);
    if (discovery_) discovery_->stop();
    discovery_.reset();
}

void LanSession::leave() {
    if (discovery_) discovery_->stop();
    if (transport_) transport_->close();
    discovery_.reset();
    transport_.reset();
    hosting_ = false;
    joined_session_ = 0;
}

void LanSession::pump_lobby() {
    if (discovery_) discovery_->pump();
    if (browser_) browser_->pump();
}

void LanSession::pump() {
    if (discovery_) discovery_->pump();
    if (browser_) browser_->pump();
    if (transport_) transport_->poll({});
}

bool LanSession::browse(bool on) {
    if (!on) {
        if (browser_) browser_->stop();
        browser_.reset();
        return true;
    }
    if (browser_) return true;
    auto browser = std::make_unique<LanDiscoveryBrowser>(config_.discovery);
    if (!browser->start()) {
        lan_trace("LanSession browse: the discovery query socket could not be opened");
        return false;
    }
    browser_ = std::move(browser);
    lan_trace("LanSession browse: on");
    return true;
}

std::vector<LanBrowseEntry> LanSession::games() const {
    return browser_ ? browser_->entries() : std::vector<LanBrowseEntry>{};
}

bool LanSession::join(std::uint64_t session_id, const std::string& agent_name) {
    if (transport_ || !browser_) return false;
    const LanBrowseEntry* entry = nullptr;
    for (const auto& e : browser_->entries())
        if (e.advert.session_id == session_id) entry = &e;
    if (!entry || entry->version_mismatch) {
        lan_trace(entry ? "LanSession join: the game's version does not match" : "LanSession join: no such game listed");
        return false;
    }
    LanTransportConfig tc;
    tc.protocol_version = kLanProtocolVersion;
    tc.build_hash = config_.build_hash;
    tc.agent_name = agent_name.substr(0, kLanHostNameSize - 1);
    if (config_.join_extension) tc.join_extension = config_.join_extension();  // 132md5
    tc.clock = config_.clock;
    tc.socket_factory = config_.socket_factory;
    auto transport = std::make_unique<LanTransport>(tc);
    if (!transport->connect(entry->game_address)) {
        lan_trace("LanSession join " + lan_address_text(entry->game_address) + ": the game socket could not be opened");
        return false;
    }
    lan_trace("LanSession join " + lan_address_text(entry->game_address) + ": connecting from UDP " +
              std::to_string(transport->local_port()));
    transport_ = std::move(transport);
    hosting_ = false;
    joined_session_ = session_id;
    return true;
}

bool LanSession::continue_joined_session(std::uint64_t session_id) const {
    return transport_ && !hosting_ && transport_->state() == LanTransportState::Connected &&
           transport_->session_id() == session_id;
}

bool LanSession::join_at(const LanAddress& host_address, const std::string& agent_name) {
    if (transport_) return false;
    LanTransportConfig tc;
    tc.protocol_version = kLanProtocolVersion;
    tc.build_hash = config_.build_hash;
    tc.agent_name = agent_name.substr(0, kLanHostNameSize - 1);
    if (config_.join_extension) tc.join_extension = config_.join_extension();  // 132md5
    tc.clock = config_.clock;
    tc.socket_factory = config_.socket_factory;
    auto transport = std::make_unique<LanTransport>(tc);
    if (!transport->connect(host_address)) {
        lan_trace("LanSession join_at " + lan_address_text(host_address) + ": the game socket could not be opened");
        return false;
    }
    lan_trace("LanSession join_at " + lan_address_text(host_address) + ": connecting from UDP " +
              std::to_string(transport->local_port()));
    transport_ = std::move(transport);
    hosting_ = false;
    joined_session_ = 0;
    return true;
}

bool LanSession::join_original(const LanAddress& internal, const LanAddress& external) {
    if (transport_) return false;
    // NetConnect_PeerToPeerUDP's parameters +4: the game's 4 agents (rt_p2p_set_max_peers).
    auto transport = std::make_unique<OriginalLanTransport>(original_config(config_, kLanMaxClients, 0, local_ip_));
    if (!transport->connect(internal, external)) {
        lan_trace("LanSession join_original " + lan_address_text(internal) + " / " + lan_address_text(external) +
                  ": the game socket could not be opened");
        return false;
    }
    lan_trace("LanSession join_original " + lan_address_text(internal) + " / " + lan_address_text(external) +
              ": connecting from UDP " + std::to_string(transport->local_port()));
    transport_ = std::move(transport);
    hosting_ = false;
    joined_session_ = 0;
    return true;
}

LanJoinState LanSession::join_state() const {
    if (!transport_ || hosting_) return LanJoinState::Idle;
    switch (transport_->state()) {
    case LanTransportState::Connecting: return LanJoinState::Pending;
    case LanTransportState::Connected:
        return joined_session_ == 0 || transport_->session_id() == joined_session_ ? LanJoinState::Accepted
                                                                                  : LanJoinState::Failed;
    case LanTransportState::Rejected:
        return transport_->join_error() == LanJoinError::Timeout ? LanJoinState::Failed : LanJoinState::Rejected;
    case LanTransportState::Disconnected: return LanJoinState::Failed;
    default: return LanJoinState::Idle;
    }
}

std::optional<OriginalLanTransport::HeldMessage> LanSession::take_original_game_message(std::uint8_t category,
                                                                                        std::uint8_t id, std::size_t size) {
    auto* original = dynamic_cast<OriginalLanTransport*>(transport_.get());
    if (!original) return std::nullopt;
    return original->take_held(category, id, size);
}

void LanSession::cancel_join() {
    if (!transport_ || hosting_) return;
    transport_->close();
    transport_.reset();
    joined_session_ = 0;
}

}  // namespace omega::lan
