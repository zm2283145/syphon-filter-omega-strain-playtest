// PORT-ONLY (checkpoint 134x1): OriginalTransport; see original_transport.hpp and research/ORIGINAL_P2P_WIRE.md.
#include "original_transport.hpp"
#include <algorithm>
#include <iterator>
#include <cstdlib>

namespace omega::lan {

using namespace orig;

namespace {
constexpr int kStateFree = 0, kStateReset = 1, kStateTimedOut = 2, kStateClosed = 3, kStateGone = 4,
              kStateDisconnecting = 5, kStateError = 6, kStateIncoming = 7, kStateAccepted = 8,
              kStateConnecting = 9, kStateJustConnected = 11, kStateConnected = 12;
constexpr int kPeerFree = 0, kPeerToHost = 1, kPeerConnecting = 2, kPeerConnected = 3, kPeerHost = 4,
              kPeerMeJoining = 5, kPeerMe = 6, kPeerMeHost = 7;

std::uint32_t next_sequence(std::uint32_t& counter) {
    // rt_udp_setup_packet_header 0x00308a58: use, then increment, skipping 0.
    const std::uint32_t s = counter;
    if (++counter == 0) ++counter;
    return s;
}

std::string ip_text(std::uint32_t ip) {
    return std::to_string(ip >> 24) + "." + std::to_string((ip >> 16) & 255) + "." + std::to_string((ip >> 8) & 255) +
           "." + std::to_string(ip & 255);
}
}  // namespace

OriginalTransport::OriginalTransport(OriginalTransportConfig config) : config_(std::move(config)) {
    if (config_.max_peers == 0) config_.max_peers = 1;
}

OriginalTransport::~OriginalTransport() { close(); }

std::uint32_t OriginalTransport::random_nonzero() {
    if (config_.random) {
        std::uint32_t v = config_.random();
        return v ? v : 1;
    }
    // xorshift64*: deterministic per instance unless the caller supplies its own source.
    std::uint32_t v = 0;
    while (v == 0) {
        random_state_ ^= random_state_ >> 12;
        random_state_ ^= random_state_ << 25;
        random_state_ ^= random_state_ >> 27;
        v = static_cast<std::uint32_t>((random_state_ * 0x2545F4914F6CDD1Dull) >> 32);
    }
    return v;
}

void OriginalTransport::reset_all() {
    conns_.clear();
    peers_.assign(config_.max_peers, Peer{});
    backlog_.fill(Backlog{});
    events_.clear();
    local_index_ = 0;
}

bool OriginalTransport::host(std::uint16_t port) {
    close();
    reset_all();
    socket_ = config_.socket_factory();
    if (!socket_ || !socket_->open(port, {})) {
        socket_.reset();
        return false;
    }
    if (config_.random == nullptr) random_state_ ^= (std::uint64_t{socket_->local_port()} << 32) | 0x7;
    peers_[0].type = kPeerMeHost;  // rt_p2p_host 0x003030b0
    local_index_ = 0;
    state_ = OriginalTransportState::Hosting;
    return true;
}

bool OriginalTransport::connect(const LanAddress& internal_in, const LanAddress& external, std::uint16_t local_port) {
    close();
    reset_all();
    socket_ = config_.socket_factory();
    if (!socket_ || !socket_->open(local_port, {})) {
        socket_.reset();
        return false;
    }
    if (config_.random == nullptr) random_state_ ^= (std::uint64_t{socket_->local_port()} << 32) | 0x9;
    LanAddress internal = internal_in;
    if (internal == external) internal = {};  // rt_p2p_connect: equal addresses -> the internal one is dropped
    Peer& host = peers_[0];
    host = Peer{};
    if (external.ip && external.port) {
        host.conn_external = rt_connect(external, 0, false);
        if (host.conn_external >= 0) host.type = kPeerToHost;
    }
    if (internal.ip && internal.port) {
        host.conn_internal = rt_connect(internal, 0, false);
        if (host.conn_internal >= 0) host.type = kPeerToHost;
    }
    if (host.type != kPeerToHost) {
        socket_.reset();
        state_ = OriginalTransportState::Failed;
        return false;
    }
    state_ = OriginalTransportState::Connecting;
    return true;
}

void OriginalTransport::close() {
    if (socket_) {
        // rt_p2p_disconnect 0x00303598: rt_udp_disconnect on each peer connection (a 0x14 for a connected one).
        for (std::size_t i = 0; i < conns_.size(); ++i) {
            Conn& c = conns_[i];
            if (c.state == kStateConnected || c.state == kStateClosed) {
                rt_disconnect(static_cast<int>(i));
                const std::uint64_t now = config_.clock();
                for (auto& o : c.queue) {
                    if (o.count == 0) {
                        transmit(c.address, o.datagram);
                        transmit(c.address, o.datagram);  // PORT-ONLY: twice, nothing resends after close
                        o.count = 2;
                        o.sent_ms = now;
                    }
                }
            }
        }
        socket_->close();
        socket_.reset();
    }
    if (state_ != OriginalTransportState::Idle) state_ = OriginalTransportState::Disconnected;
    conns_.clear();
    peers_.clear();
    events_.clear();
}

std::uint16_t OriginalTransport::local_port() const { return socket_ ? socket_->local_port() : 0; }

std::vector<std::uint16_t> OriginalTransport::clients() const {
    std::vector<std::uint16_t> out;
    for (std::size_t i = 0; i < peers_.size(); ++i)
        if (peers_[i].type == kPeerConnected || peers_[i].type == kPeerHost) out.push_back(static_cast<std::uint16_t>(i));
    return out;
}

LanAddress OriginalTransport::peer_address(std::uint16_t peer) const {
    if (peer >= peers_.size()) return {};
    const Peer& p = peers_[peer];
    const int conn = p.ok_internal ? p.conn_internal : p.ok_external ? p.conn_external
                                   : p.conn_internal >= 0 ? p.conn_internal : p.conn_external;
    if (conn >= 0 && conn < static_cast<int>(conns_.size())) return conns_[conn].address;
    return {};
}

void OriginalTransport::transmit(const LanAddress& to, std::span<const std::uint8_t> datagram) {
    if (!socket_) return;
    if (config_.datagram_log) config_.datagram_log(true, to, datagram);
    socket_->send_to(to, datagram);
    ++stats_.datagrams_sent;
}

// ---- rt_udp ---------------------------------------------------------------------------------------------------

int OriginalTransport::new_conn() {
    // rt_udp_find_free_connection 0x003089b0: the first free slot (the original has 0x100).
    for (std::size_t i = 0; i < conns_.size(); ++i)
        if (conns_[i].state == kStateFree) {
            conns_[i] = Conn{};
            return static_cast<int>(i);
        }
    if (conns_.size() >= 0x100) return -1;
    conns_.emplace_back();
    return static_cast<int>(conns_.size() - 1);
}

int OriginalTransport::rt_connect(const LanAddress& to, int peer, bool passive) {
    if (socket_ && to.port == socket_->local_port() && (to.ip == 0 || to.ip == kLanLoopbackIp)) return -1;  // 0x15
    const int index = new_conn();
    if (index < 0) return -1;
    Conn& c = conns_[index];
    const std::uint64_t now = config_.clock();
    c.state = kStateConnecting;  // rt_udp_connect 0x003076e0
    c.id = random_nonzero();
    c.sequenced_next = random_nonzero();
    c.reliable_next = random_nonzero();
    c.address = to;
    c.last_recv_ms = c.last_send_ms = c.state_ms = now;
    c.rto = config_.initial_rto_ms;
    c.peer = peer;
    queue_packet(c, rt::kReliable | rt::kData, {}, false);
    if (passive) {
        // rt_udp_pre_accept 0x003083e8: connection id 0, also in the queued connect's header.
        c.id = 0;
        auto& d = c.queue.front().datagram;
        std::fill(d.begin() + 4, d.begin() + 8, std::uint8_t{0});
    }
    return index;
}

void OriginalTransport::rt_accept(int index) {
    Conn* c = conn_at(index);
    if (!c || c->state != kStateIncoming) return;
    c->state = kStateAccepted;  // rt_udp_accept 0x00308278
    c->state_ms = config_.clock();
    queue_packet(*c, rt::kReliable | rt::kData, {}, false);
}

void OriginalTransport::rt_deny(int index) {
    // rt_udp_deny 0x00308380 (matched medius_308380.c, 134x2): only a connection in state 7 (incoming, not accepted):
    // state 4 (disconnected, freed 10 s later by the check) and a reset to the peer (rt_udp_send_reset).
    Conn* c = conn_at(index);
    if (!c || c->state != kStateIncoming) return;
    c->state = kStateGone;
    c->state_ms = config_.clock();
    send_reset(c->address, c->id);
}

void OriginalTransport::rt_disconnect(int index) {
    Conn* c = conn_at(index);
    if (!c || c->state == kStateFree) return;
    // rt_udp_disconnect 0x00307928
    if (c->state == kStateConnected || c->state == kStateClosed) {
        c->state = kStateDisconnecting;
        c->state_ms = config_.clock();
        queue_packet(*c, rt::kReliable | rt::kDisconnect, {}, false);
    } else {
        c->state = kStateGone;
        c->state_ms = config_.clock();
    }
}

void OriginalTransport::queue_packet(Conn& c, std::uint8_t flags, std::span<const std::uint8_t> payload, bool) {
    RtHeader h;
    h.flags = flags;
    h.channel = config_.channel;
    h.connection = c.id;
    // rt_udp_setup_packet_header 0x00308a58 (on the flags before 0x40 / 0x10 are or-ed in, which do not matter)
    if (rt_is_reliable(flags)) h.sequence = next_sequence(c.reliable_next);
    else if (flags & rt::kSequenced) h.sequence = next_sequence(c.sequenced_next);
    Out o;
    o.datagram = rt_packet(h, payload);
    o.flags = flags;
    o.sequence = h.sequence;
    o.length = static_cast<std::uint16_t>(payload.size());
    // rt_udp_send 0x00307a20: the first reliable sequence while none is timed is the RTT sample (+0x64).
    if (c.rtt_sequence == 0 && rt_is_reliable(flags) && !payload.empty()) c.rtt_sequence = h.sequence;
    c.queue.push_back(std::move(o));
}

void OriginalTransport::send_ack(Conn& c, const RtHeader& received) {
    // rt_udp_send_ack 0x0030ac40: buffered like any packet, sent once (no reliable bit), not sequenced.
    RtHeader h;
    h.flags = rt::kAck;
    h.channel = config_.channel;
    h.connection = c.id;
    const auto body = encode_rt_ack({received.flags, received.sequence});
    transmit(c.address, rt_packet(h, body));
    c.last_send_ms = config_.clock();
    ++stats_.acks_sent;
}

void OriginalTransport::send_reset(const LanAddress& to, std::uint32_t id) {
    RtHeader h;
    h.flags = rt::kReset;
    h.channel = config_.channel;
    h.connection = id;
    transmit(to, rt_packet(h, {}));
}

bool OriginalTransport::rt_send(int index, std::uint8_t flags, std::span<const std::uint8_t> payload) {
    Conn* c = conn_at(index);
    if (!c || c->state != kStateConnected) return false;  // rt_udp_send: state 12 only
    if (payload.empty() || payload.size() > kRtMaxPayload) return false;
    queue_packet(*c, static_cast<std::uint8_t>((flags & 7) | rt::kData), payload, true);
    pump(*c, config_.clock());
    return true;
}

void OriginalTransport::pump(Conn& c, std::uint64_t now) {
    if (c.state == kStateFree) return;
    // rt_udp_send_messages 0x003091b8: a packet never sent goes now; a sent reliable one again once
    // retry base * count ms passed (the count is 2 after the first send, then +1 per resend).
    for (auto it = c.queue.begin(); it != c.queue.end();) {
        bool expired = false;
        if (it->count) {
            expired = now - it->sent_ms > c.rto * it->count;
            if (!expired) {
                ++it;
                continue;
            }
        }
        transmit(c.address, it->datagram);
        if (expired) ++stats_.resends;
        if (it->sequence == c.rtt_sequence && rt_is_reliable(it->flags)) {
            if (expired) c.rtt_sequence = 0;  // Karn: a resent packet gives no sample
            else c.rtt_start_ms = now;
        }
        c.last_send_ms = now;
        if (rt_is_reliable(it->flags)) {
            it->count = it->count ? it->count + 1 : 2;
            it->sent_ms = now;
            ++it;
        } else {
            it = c.queue.erase(it);
        }
    }
    // rt_udp_event_process 0x003084b8: a heartbeat after 5 s without a send.
    if (c.state == kStateConnected && now - c.last_send_ms > config_.heartbeat_ms) {
        RtHeader h;
        h.channel = config_.channel;
        h.connection = c.id;
        transmit(c.address, rt_packet(h, {}));
        c.last_send_ms = now;
        ++stats_.heartbeats_sent;
    }
}

int OriginalTransport::find_conn(const LanAddress& from, std::uint32_t id) const {
    // rt_udp_find_connection 0x0030a9d8: the address and the connection id; a connection in state 8 / 9 with
    // either id 0 is the fallback.
    int fallback = -1;
    for (std::size_t i = 0; i < conns_.size(); ++i) {
        const Conn& c = conns_[i];
        if (c.state == kStateFree || !(c.address == from)) continue;
        if (c.id == id) return static_cast<int>(i);
        if ((c.state == kStateAccepted || c.state == kStateConnecting) && (id == 0 || c.id == 0))
            fallback = static_cast<int>(i);
    }
    return fallback;
}

void OriginalTransport::handle_datagram(const LanAddress& from, std::span<const std::uint8_t> datagram,
                                        std::uint64_t now) {
    ++stats_.datagrams_received;
    const auto packet = decode_rt_packet(datagram);
    if (!packet) {
        ++stats_.dropped;
        return;
    }
    const RtHeader& h = packet->header;
    if (packet->encrypted) {  // GetUDPSecurityMode() != 1: the original returns 0x13
        ++stats_.encrypted_dropped;
        return;
    }
    const int index = find_conn(from, h.connection);
    if (index < 0) {
        // rt_udp_process_message 0x003095e8, no connection
        if (h.length == 0) {
            if (h.flags & rt::kData) {
                if (h.connection == 0) return;  // process_new_connect ignores id 0
                const int n = new_conn();
                if (n < 0) return;
                Conn& c = conns_[n];
                c.id = h.connection;
                c.sequenced_next = random_nonzero();
                c.reliable_next = random_nonzero();
                c.address = from;
                c.reliable_last = h.sequence;
                c.last_recv_ms = c.last_send_ms = c.state_ms = now;
                c.rto = config_.initial_rto_ms;
                c.state = kStateIncoming;  // +0x44 == 0: no auto-accept, no acknowledgement yet
            } else if (!(h.flags & rt::kDisconnect) && (h.flags & rt::kReset)) {
                return;
            } else {
                send_reset(from, h.connection);
            }
        } else {
            ++stats_.dropped;  // unconnected data (flags 0) or a stray packet
        }
        return;
    }
    Conn& c = conns_[index];
    if (h.length == 0) {
        if (h.flags & rt::kData) process_connect(c, h);
        else if (h.flags & rt::kDisconnect) process_disconnect(c, h);
        else if (h.flags & rt::kReset) {
            if (c.state != kStateGone) {  // rt_udp_process_reset 0x0030a300
                c.state = kStateReset;
                c.queue.clear();
                c.received.clear();
            }
        } else {
            // rt_udp_process_heartbeat 0x0030a368: exactly {0, channel, 0, id, 0} in state 12.
            if (h.flags == 0 && h.channel == config_.channel && h.connection == c.id && h.sequence == 0 &&
                c.state == kStateConnected)
                c.last_recv_ms = now;
        }
        return;
    }
    if (h.flags & rt::kAck) process_ack(c, packet->payload, now);
    if (h.flags & rt::kData) process_data(c, h, packet->payload, now);
}

void OriginalTransport::process_connect(Conn& c, const RtHeader& h) {
    // rt_udp_process_connect 0x00309e70
    if (h.sequence == 0) return;
    if (c.id == 0 && (c.state == kStateAccepted || c.state == kStateConnecting)) {
        c.id = h.connection;
        c.reliable_last = h.sequence;
        if (c.queue.empty()) {
            c.state = kStateError;
            send_reset(c.address, c.id);
            return;
        }
        auto& d = c.queue.front().datagram;  // the queued connect takes the id
        for (int i = 0; i < 4; ++i) d[4 + i] = static_cast<std::uint8_t>(c.id >> (8 * i));
    }
    if (c.state == kStateIncoming) return;
    switch (c.state) {
    case kStateAccepted:
    case kStateConnecting:
    case kStateJustConnected:
    case kStateConnected:
        if (c.reliable_last == 0) c.reliable_last = h.sequence;
        send_ack(c, h);
        break;
    default:
        c.state = kStateReset;
        send_reset(c.address, c.id);
        break;
    }
}

void OriginalTransport::process_ack(Conn& c, std::span<const std::uint8_t> payload, std::uint64_t now) {
    const auto ack = decode_rt_ack(payload);
    if (!ack) return;
    // rt_udp_calculate_rto 0x0030ae88
    if (rt_is_reliable(ack->flags) && c.rtt_sequence != 0 && ack->sequence == c.rtt_sequence) {
        const auto elapsed = static_cast<std::uint32_t>(now - c.rtt_start_ms);
        if (c.srtt == 0) {
            c.srtt = elapsed;
            c.rttvar = elapsed >> 1;
        } else {
            const std::uint32_t diff = c.srtt > elapsed ? c.srtt - elapsed : elapsed - c.srtt;
            c.rttvar = (c.rttvar * 3 + diff) >> 2;
            c.srtt = (c.srtt * 7 + elapsed) >> 3;
        }
        std::uint64_t rto = std::uint64_t{c.srtt} + (c.rttvar ? c.rttvar : 1);
        c.rto = std::min<std::uint64_t>(rto, config_.max_rto_ms);
        c.rtt_sequence = 0;
    }
    // rt_udp_process_acknowlege 0x0030a440: the queued packet with the same flags and sequence.
    for (auto it = c.queue.begin(); it != c.queue.end(); ++it) {
        if (it->flags != ack->flags) continue;
        if (it->sequence != ack->sequence) continue;
        const bool connect = it->length == 0 && (it->flags & rt::kData);
        const bool disconnect = it->length == 0 && (it->flags & rt::kDisconnect);
        c.queue.erase(it);
        if (connect) c.state = kStateJustConnected;
        if (disconnect) c.state = kStateGone;
        c.last_recv_ms = now;
        return;
    }
}

bool OriginalTransport::is_duplicate(Conn& c, const RtHeader& h) {
    // rt_udp_is_duplicate_packet 0x0030acd8
    if (rt_is_reliable(h.flags)) {
        if (c.reliable_last != 0 && static_cast<std::int32_t>(c.reliable_last - h.sequence) >= 0) return true;
        return std::any_of(c.received.begin(), c.received.end(), [&](const Conn::Received& p) {
            return rt_is_reliable(p.flags) && p.sequence == h.sequence;
        });
    }
    if (h.flags & rt::kSequenced) {
        if (static_cast<std::int32_t>(c.sequenced_last - h.sequence) >= 0) {
            if (c.sequenced_last <= 0x7ffffffe && static_cast<std::int32_t>(h.sequence) < 0) {
                c.sequenced_last = h.sequence;
                return false;
            }
            return true;
        }
    }
    return false;
}

void OriginalTransport::process_data(Conn& c, const RtHeader& h, std::span<const std::uint8_t> payload,
                                     std::uint64_t now) {
    // rt_udp_process_data 0x0030a5c8
    c.last_recv_ms = now;
    if (is_duplicate(c, h)) {
        ++stats_.duplicates;
        if (h.flags & rt::kReliable) send_ack(c, h);
        return;
    }
    if (rt_is_reliable(h.flags)) {
        // 0030a5c8: only reliable entries update the insertion predecessor;
        // unreliable entries remain in this same list, not a separate ready queue.
        auto position = c.received.end();
        auto after_previous = c.received.begin();
        for (auto it = c.received.begin(); it != c.received.end(); ++it) {
            if (!rt_is_reliable(it->flags)) continue;
            if (static_cast<std::int32_t>(it->sequence - h.sequence) > 0 &&
                ((it->sequence <= 0x7ffffffe) == (h.sequence <= 0x7ffffffe))) {
                position = after_previous;
                break;
            }
            after_previous = std::next(it);
        }
        c.received.insert(position, {h.flags, h.sequence, orig::Bytes(payload.begin(), payload.end())});
        send_ack(c, h);
        return;
    }
    if (h.flags & rt::kSequenced) c.sequenced_last = h.sequence;
    c.received.push_back({h.flags, h.sequence, orig::Bytes(payload.begin(), payload.end())});
}

void OriginalTransport::process_disconnect(Conn& c, const RtHeader& h) {
    // rt_udp_process_disconnect 0x0030a218
    if (is_duplicate(c, h)) {
        send_ack(c, h);
        return;
    }
    if (rt_is_reliable(h.flags)) c.reliable_last = h.sequence;
    if (c.state == kStateConnected) {
        c.state = kStateClosed;
        send_ack(c, h);
    } else if (c.state == kStateGone || c.state == kStateDisconnecting) {
        send_ack(c, h);
    } else {
        c.state = kStateReset;
        send_reset(c.address, c.id);
    }
}

void OriginalTransport::event_check(std::uint64_t now) {
    // rt_udp_event_check 0x003085d8, its callbacks into rt_udp_event_cb 0x003039b8 -> rt_p2p_handle_*.
    for (std::size_t i = 0; i < conns_.size(); ++i) {
        const int index = static_cast<int>(i);
        Conn& c = conns_[i];
        switch (c.state) {
        case kStateReset:      // event 7 (reset)
        case kStateTimedOut:   // event 6 (timeout)
        case kStateClosed:     // event 8 (closed)
        case kStateError: {    // event 9 (error)
            const bool timed_out = c.state == kStateTimedOut;
            c.state = kStateGone;
            c.state_ms = now;
            // 134x2 (matched medius_304388.c): rt_p2p_handle_reset_event 0x00304388, _closed_event 0x003043a8 and
            // _error_event 0x003043c8 each return rt_p2p_generic_disconnect at once; only the timeout handler
            // 0x003041b0 keeps a peer whose other connection is still open.
            if (timed_out) on_lost(index, LanLeaveReason::Timeout);
            else generic_disconnect(index, LanLeaveReason::Closed);
            break;
        }
        case kStateGone:
            if (now - c.state_ms > 10000) conns_[i] = Conn{};
            break;
        case kStateDisconnecting:
            if (now - c.state_ms > config_.timeout_ms) c.state = kStateTimedOut;
            break;
        case kStateIncoming:
            on_connect_event(index, now);
            break;
        case kStateAccepted:
        case kStateConnecting:
            if (now - c.last_recv_ms > config_.timeout_ms) c.state = kStateTimedOut;
            break;
        case kStateJustConnected:
            c.state = kStateConnected;
            on_connected_event(index);
            break;
        case kStateConnected:
            if (now - c.last_recv_ms > config_.timeout_ms) c.state = kStateTimedOut;
            break;
        default: break;
        }
    }
}

// ---- rt_p2p ---------------------------------------------------------------------------------------------------

void OriginalTransport::my_status(int& type, int& index) const {
    // rt_p2p_get_my_peer_status 0x00304578
    type = 0;
    index = -2;
    for (std::size_t i = 0; i < peers_.size(); ++i) {
        const int t = peers_[i].type;
        if (t == kPeerMe || t == kPeerMeHost || t == kPeerMeJoining) {
            type = t;
            index = static_cast<int>(i);
            return;
        }
    }
}

int OriginalTransport::peer_by_conn(int conn) const {
    if (conn < 0) return -2;
    for (std::size_t i = 0; i < peers_.size(); ++i)
        if (peers_[i].conn_internal == conn || peers_[i].conn_external == conn) return static_cast<int>(i);
    return -2;
}

int OriginalTransport::free_peer() {
    for (std::size_t i = 0; i < peers_.size(); ++i)
        if (peers_[i].type == kPeerFree) {
            peers_[i] = Peer{};
            return static_cast<int>(i);
        }
    return -2;
}

void OriginalTransport::clear_peer(int index) {
    if (index >= 0 && index < static_cast<int>(peers_.size())) peers_[index] = Peer{};
}

bool OriginalTransport::p2p_isend(int peer, std::span<const std::uint8_t> payload, std::uint8_t flags) {
    // rt_p2p_isend 0x00305170
    if (peer < 0 || peer >= static_cast<int>(peers_.size())) return false;
    const Peer& p = peers_[peer];
    if (p.conn_internal >= 0 && p.ok_internal) return rt_send(p.conn_internal, flags, payload);
    if (p.conn_external >= 0 && p.ok_external) return rt_send(p.conn_external, flags, payload);
    return false;
}

P2pPeerRecord OriginalTransport::peer_record(int peer) {
    // rt_p2p_fill_new_peer_struct 0x003046c8 (the public key: zeros, no RT security here)
    P2pPeerRecord r;
    r.peer = peer;
    int type = 0, me = -2;
    my_status(type, me);
    if (peer == me) {
        r.sender_is_peer = true;
        r.internal_ip = config_.internal_ip;
        r.external_ip = config_.external_ip;
        r.internal_port = r.external_port = local_port();
        return r;
    }
    const Peer& p = peers_[peer];
    auto fill = [&](int conn, std::string& ip, std::uint16_t& port) {
        if (const Conn* c = conn_at(conn); c && conn >= 0) {
            ip = ip_text(c->address.ip);
            port = c->address.port;
        } else {
            ip = p.address;
            port = p.port;
        }
    };
    fill(p.conn_internal, r.internal_ip, r.internal_port);
    fill(p.conn_external, r.external_ip, r.external_port);
    return r;
}

void OriginalTransport::on_connect_event(int conn, std::uint64_t now) {
    // rt_p2p_handle_connect_event 0x00303bb8 (called each check while the connection waits in state 7)
    int type = 0, me = -2;
    my_status(type, me);
    if (type == kPeerMeHost) {
        const int index = free_peer();
        if (index < 0 || (config_.admit_peer && !config_.admit_peer())) {
            rt_deny(conn);
            return;
        }
        Peer& p = peers_[index];
        p.type = kPeerConnecting;
        p.conn_internal = conn;
        p.conn_external = -1;
        conns_[conn].peer = index;
        rt_accept(conn);
        return;
    }
    std::size_t free_slot = backlog_.size();
    for (std::size_t i = 0; i < backlog_.size(); ++i) {
        if (backlog_[i].conn == conn) {
            if (now - backlog_[i].since_ms <= config_.backlog_ms) return;
            rt_deny(conn);
            backlog_[i] = Backlog{};
            return;
        }
        if (backlog_[i].conn == -1 && free_slot == backlog_.size()) free_slot = i;
    }
    if (free_slot != backlog_.size()) backlog_[free_slot] = Backlog{conn, now};
    else rt_deny(conn);
}

void OriginalTransport::on_connected_event(int conn) {
    // rt_p2p_handle_connected_event 0x00303d98
    int type = 0, me = -2;
    my_status(type, me);
    const int index = peer_by_conn(conn);
    if (index < 0) {
        rt_disconnect(conn);
        return;
    }
    Peer& p = peers_[index];
    auto mark = [&] {
        if (p.conn_internal == conn) p.ok_internal = true;
        else if (p.conn_external == conn) p.ok_external = true;
    };
    const auto flag = encode_p2p_broadcast_flag(config_.receive_broadcasts);
    if (type == kPeerMeHost) {
        if (p.type != kPeerConnecting) {
            mark();
            return;
        }
        p.type = kPeerConnected;
        mark();
        if (me != 0) p2p_isend(index, encode_p2p_peer_record(peer_record(me)), kP2pSendFlags);
        for (std::size_t i = 0; i < peers_.size(); ++i)
            if (peers_[i].type == kPeerConnected && static_cast<int>(i) != index)
                p2p_isend(index, encode_p2p_peer_record(peer_record(static_cast<int>(i))), kP2pSendFlags);
        P2pPeerRecord own = peer_record(index);
        own.receiver_is_peer = true;
        p2p_isend(index, encode_p2p_peer_record(own), kP2pSendFlags);
        const auto rec = encode_p2p_peer_record(peer_record(index));
        for (std::size_t i = 0; i < peers_.size(); ++i)
            if (peers_[i].type == kPeerConnected && static_cast<int>(i) != index)
                p2p_isend(static_cast<int>(i), rec, kP2pSendFlags);
        p2p_isend(index, flag, kP2pSendFlags);
        return;
    }
    if (p.type == kPeerConnecting) {
        p.type = kPeerConnected;
        mark();
        p2p_isend(index, flag, kP2pSendFlags);
    } else if (p.type == kPeerToHost) {
        p.type = kPeerHost;
        mark();
        p2p_isend(index, flag, kP2pSendFlags);
    } else {
        mark();
    }
}

void OriginalTransport::on_lost(int conn, LanLeaveReason reason) {
    // rt_p2p_handle_timeout_event 0x003041b0: a peer with its other connection still open only drops this one (the
    // reset / closed / error events go to generic_disconnect directly, event_check).
    const int index = peer_by_conn(conn);
    if (index < 0) {
        generic_disconnect(conn, reason);
        return;
    }
    Peer& p = peers_[index];
    const Conn* c = conn_at(conn);
    if (c) {
        p.address = ip_text(c->address.ip);
        p.port = c->address.port;
    }
    if (conn == p.conn_internal) {
        if (p.conn_external == -1) generic_disconnect(conn, reason);
        else {
            rt_disconnect(conn);
            p.conn_internal = -1;
            p.ok_internal = false;
        }
    } else if (conn == p.conn_external) {
        if (p.conn_internal == -1) generic_disconnect(conn, reason);
        else {
            rt_disconnect(conn);
            p.conn_external = -1;
            p.ok_external = false;
        }
    }
}

void OriginalTransport::leave(int peer, LanLeaveReason reason) {
    if (peer < 0 || peer >= static_cast<int>(peers_.size())) return;
    if (peers_[peer].joined) events_.push_back({Event::Type::Leave, static_cast<std::uint16_t>(peer), 0, reason, {}});
    peers_[peer].joined = false;
}

void OriginalTransport::generic_disconnect(int conn, LanLeaveReason reason) {
    // rt_p2p_generic_disconnect 0x00305268
    int type = 0, me = -2;
    const int index = peer_by_conn(conn);
    my_status(type, me);
    if (index < 0) {
        rt_disconnect(conn);
        if (type == kPeerMeJoining || type == 0) {
            if (state_ == OriginalTransportState::Connecting) state_ = OriginalTransportState::Failed;
        }
        return;
    }
    if (type == kPeerMeJoining || type == 0) {
        // the join failed (p2p_connect_cb(-2, 0, 6))
        for (std::size_t i = 0; i < conns_.size(); ++i) rt_disconnect(static_cast<int>(i));
        state_ = OriginalTransportState::Failed;
        return;
    }
    Peer& p = peers_[index];
    if (p.conn_internal >= 0) rt_disconnect(p.conn_internal);
    if (p.conn_external >= 0) rt_disconnect(p.conn_external);
    leave(index, reason);  // cb1A4(idx, 1): p2p_peer_update_cb -> RemoteClientDisconnectEvent
    int new_host = -2;
    if (p.type == kPeerHost) {
        // rt_p2p_determine_new_host 0x00305420: the first connected peer becomes the host (type 4), or me (7).
        for (std::size_t i = 0; i < peers_.size(); ++i) {
            if (peers_[i].type == kPeerConnected) {
                new_host = static_cast<int>(i);
                peers_[i].type = kPeerHost;
                break;
            }
            if (peers_[i].type == kPeerMe) {
                new_host = static_cast<int>(i);
                peers_[i].type = kPeerMeHost;
                break;
            }
        }
    }
    clear_peer(index);
    // rt_p2p_send_broadcast_disconnect 0x003054c8(o, me, index): only when no connected peer lies between.
    int i = 0;
    bool found = false;
    if (me) {
        if (index < me) i = me - 1;
    } else {
        i = static_cast<int>(peers_.size()) - 1;
    }
    for (; index < i; --i)
        if (peers_[i].type == kPeerConnected || peers_[i].type == kPeerHost) found = true;
    if (!found) {
        const auto msg = encode_p2p_broadcast_disconnect(index);
        for (std::size_t k = 0; k < peers_.size(); ++k)
            if (peers_[k].type == kPeerConnected || peers_[k].type == kPeerHost)
                p2p_isend(static_cast<int>(k), msg, kP2pSendFlags);
    }
    (void)new_host;  // p2p_host_change_cb: the DME's session-master change (not a transport event)
}

bool OriginalTransport::find_backlog(const P2pPeerRecord& rec, Peer& out) {
    // rt_p2p_find_backlog_connection 0x003055e8
    for (auto& slot : backlog_) {
        if (slot.conn < 0) continue;
        Conn* c = conn_at(slot.conn);
        if (!c) {
            slot = Backlog{};
            continue;
        }
        const std::string ip = ip_text(c->address.ip);
        const std::uint16_t port = c->address.port;
        if (ip == rec.internal_ip && port == rec.internal_port && port != 0) {
            c->peer = rec.peer;
            rt_accept(slot.conn);
            out.address = rec.external_ip;
            out.port = rec.external_port;
            out.conn_internal = slot.conn;
            out.type = kPeerConnecting;
            slot = Backlog{};
            return true;
        }
        if (ip == rec.external_ip && port == rec.external_port && port != 0) {
            c->peer = rec.peer;
            rt_accept(slot.conn);
            out.address = rec.internal_ip;
            out.port = rec.internal_port;
            out.conn_external = slot.conn;
            out.type = kPeerConnecting;
            slot = Backlog{};
            return true;
        }
    }
    return false;
}

void OriginalTransport::process_internal(int from, std::span<const std::uint8_t> payload, std::uint64_t) {
    // rt_p2p_process_internal_message 0x00304a98
    const P2pKind kind = classify_p2p(payload);
    int type = 0, me = -2;
    my_status(type, me);
    if (kind == P2pKind::PeerRecord) {
        const auto rec = decode_p2p_peer_record(payload);
        if (!rec || rec->peer < 0 || rec->peer >= static_cast<int>(peers_.size())) return;
        Peer& e = peers_[rec->peer];
        auto connect_both = [&](bool passive) {
            if (find_backlog(*rec, e)) return;
            if (!rec->internal_ip.empty() && rec->internal_port) {
                const auto ip = lan_parse_ipv4(rec->internal_ip);
                const int c = ip ? rt_connect({*ip, rec->internal_port}, rec->peer, passive) : -1;
                if (c >= 0) {
                    e.conn_internal = c;
                    e.type = kPeerConnecting;
                }
            }
            if (!rec->external_ip.empty() && rec->external_port) {
                const auto ip = lan_parse_ipv4(rec->external_ip);
                const int c = ip ? rt_connect({*ip, rec->external_port}, rec->peer, passive) : -1;
                if (c >= 0) {
                    e.conn_external = c;
                    e.type = kPeerConnecting;
                }
            }
        };
        if (type == 0 || type == kPeerMeJoining) {
            if (rec->sender_is_peer && rec->peer != 0) {
                // the host is not index 0: its entry moves to its own index
                e = peers_[0];
                peers_[0] = Peer{};
                for (const int c : {e.conn_internal, e.conn_external})
                    if (Conn* cc = conn_at(c)) cc->peer = rec->peer;
                return;
            }
            if (type == 0 && rec->receiver_is_peer) {
                e.type = kPeerMeJoining;  // KM_SetLocalClientID: this is my index
                local_index_ = static_cast<std::uint16_t>(rec->peer);
                return;
            }
            connect_both(type != 0);
            return;
        }
        if (type == kPeerMe) connect_both(true);
        return;
    }
    if (kind == P2pKind::Complete) {
        if (type == kPeerMe || type == kPeerMeHost) {
            if (!peers_[from].joined) {
                peers_[from].joined = true;
                events_.push_back({Event::Type::Join, static_cast<std::uint16_t>(from), 0, LanLeaveReason::Closed, {}});
            }
            return;
        }
        peers_[from].complete_seen = true;
        return;
    }
    if (kind == P2pKind::BroadcastFlag) {
        peers_[from].broadcast = payload[4];  // fn1B4: p2p_broadcast_update_cb (the DME's client update)
        return;
    }
    if (kind == P2pKind::BroadcastDisconnect) {
        const auto k = decode_p2p_broadcast_disconnect(payload);
        if (!k || *k < 0 || *k >= static_cast<int>(peers_.size())) return;
        if (peers_[*k].conn_internal != -1) generic_disconnect(peers_[*k].conn_internal, LanLeaveReason::Closed);
        else if (peers_[*k].conn_external != -1) generic_disconnect(peers_[*k].conn_external, LanLeaveReason::Closed);
    }
}

void OriginalTransport::complete_connection() {
    // rt_p2p_complete_connection 0x00304fc8
    int pending = 0, connected = 0, own = -2;
    for (std::size_t i = 0; i < peers_.size(); ++i) {
        switch (peers_[i].type) {
        case kPeerToHost:
        case kPeerConnecting: ++pending; break;
        case kPeerConnected:
        case kPeerHost: ++connected; break;
        case kPeerMeJoining: own = static_cast<int>(i); break;
        default: break;
        }
    }
    if (own < 0 || pending != 0 || connected == 0) return;
    peers_[own].type = kPeerMe;
    local_index_ = static_cast<std::uint16_t>(own);
    state_ = OriginalTransportState::Connected;
    events_.push_back({Event::Type::Connected, static_cast<std::uint16_t>(own),
                       static_cast<std::uint16_t>(connected + 1), LanLeaveReason::Closed, {}});
    const auto complete = encode_p2p_complete();
    for (std::size_t i = 0; i < peers_.size(); ++i) {
        if (peers_[i].type != kPeerConnected && peers_[i].type != kPeerHost) continue;
        p2p_isend(static_cast<int>(i), complete, kP2pSendFlags);
        if (peers_[i].complete_seen) {
            peers_[i].complete_seen = false;
            if (!peers_[i].joined) {
                peers_[i].joined = true;
                events_.push_back({Event::Type::Join, static_cast<std::uint16_t>(i), 0, LanLeaveReason::Closed, {}});
            }
        }
    }
}

void OriginalTransport::receive(std::uint64_t now) {
    // rt_p2p_receive_messages 0x00304800
    for (std::size_t i = 0; i < peers_.size(); ++i) {
        for (const int conn : {peers_[i].conn_internal, peers_[i].conn_external}) {
            Conn* c = conn_at(conn);
            // rt_udp_recv reads only a connection in state 12 (data that arrived earlier waits in its list).
            if (!c || conn < 0 || c->state != kStateConnected) continue;
            while (c && c->state == kStateConnected && !c->received.empty()) {
                // 00307dd8: scan past reliable gaps, permitting unreliable delivery.
                // Advance the reliable watermark only when the record is consumed.
                auto it = std::find_if(c->received.begin(), c->received.end(), [&](const Conn::Received& p) {
                    return !rt_is_reliable(p.flags) || c->reliable_last == 0 || p.sequence == c->reliable_last + 1;
                });
                if (it == c->received.end()) break;
                if (rt_is_reliable(it->flags))
                    c->reliable_last = it->sequence == 0xffffffffu ? 0 : it->sequence;
                orig::Bytes payload = std::move(it->payload);
                c->received.erase(it);
                if (classify_p2p(payload) == P2pKind::Application)
                    events_.push_back({Event::Type::Recv, static_cast<std::uint16_t>(i), 0, LanLeaveReason::Closed,
                                       std::move(payload)});
                else
                    process_internal(static_cast<int>(i), payload, now);
                c = conn_at(conn);  // process_internal may grow conns_
                if (peer_by_conn(conn) != static_cast<int>(i)) break;
            }
        }
    }
}

LanSendResult OriginalTransport::send(std::uint16_t recipient, std::span<const std::uint8_t> payload,
                                      std::uint8_t flags) {
    if (!socket_) return LanSendResult::NotConnected;
    if (payload.empty() || payload.size() > kRtMaxPayload) return LanSendResult::TooLarge;
    if (recipient == kLanAll) {
        // rt_p2p_send(-1): every connected peer whose broadcast flag is set
        bool any = false;
        for (std::size_t i = 0; i < peers_.size(); ++i) {
            const Peer& p = peers_[i];
            if (!p.broadcast) continue;
            if (p.type == kPeerConnected || p.type == kPeerHost) any |= p2p_isend(static_cast<int>(i), payload, flags);
        }
        return any ? LanSendResult::Sent : LanSendResult::NotConnected;
    }
    if (recipient >= peers_.size()) return LanSendResult::BadRecipient;
    const Peer& p = peers_[recipient];
    if (p.type != kPeerConnected && p.type != kPeerHost) return LanSendResult::NotConnected;
    return p2p_isend(recipient, payload, flags) ? LanSendResult::Sent : LanSendResult::NotConnected;
}

void OriginalTransport::set_receive_broadcasts(std::uint8_t receive) {
    config_.receive_broadcasts = receive;
    const auto msg = encode_p2p_broadcast_flag(receive);
    for (std::size_t i = 0; i < peers_.size(); ++i)
        if (peers_[i].type == kPeerConnected || peers_[i].type == kPeerHost)
            p2p_isend(static_cast<int>(i), msg, kP2pSendFlags);
}

void OriginalTransport::poll(const OriginalTransportHandlers& handlers) {
    if (socket_) {
        const std::uint64_t now = config_.clock();
        std::array<std::uint8_t, 2048> buffer{};
        LanAddress from;
        while (const auto n = socket_->receive_from(from, buffer)) {
            const std::span<const std::uint8_t> datagram(buffer.data(), *n);
            if (config_.datagram_log) config_.datagram_log(false, from, datagram);
            handle_datagram(from, datagram, now);
        }
        // rt_p2p_update 0x003036b8: rt_udp_event_check (which pumps the sends first), the receive, the completion.
        for (auto& c : conns_) pump(c, now);
        event_check(now);
        receive(now);
        complete_connection();
        for (auto& c : conns_) pump(c, now);
    }
    auto events = std::move(events_);
    events_.clear();
    for (auto& e : events) {
        switch (e.type) {
        case Event::Type::Recv:
            if (handlers.on_recv) handlers.on_recv(e.peer, e.bytes);
            break;
        case Event::Type::Join:
            if (handlers.on_join) handlers.on_join(e.peer);
            break;
        case Event::Type::Leave:
            if (handlers.on_leave) handlers.on_leave(e.peer, e.reason);
            break;
        case Event::Type::Connected:
            if (handlers.on_connected) handlers.on_connected(e.peer, e.count);
            break;
        }
    }
}

// ---- OriginalLanTransport (134x2) ------------------------------------------------------------------------------

namespace {
OriginalTransportConfig with_admission(OriginalTransportConfig c, std::function<bool()> admit) {
    c.admit_peer = std::move(admit);
    return c;
}
}  // namespace

OriginalLanTransport::OriginalLanTransport(OriginalLanConfig config)
    : config_(std::move(config)),
      transport_(with_admission(config_.transport, [this] { return accepting_ && (!admission_ || admission_()); })) {}

bool OriginalLanTransport::host(std::uint16_t port) {
    announced_.fill(false);
    connects_seen_.fill(false);
    return transport_.host(port);
}

bool OriginalLanTransport::connect(const LanAddress& internal, const LanAddress& external, std::uint16_t local_port) {
    announced_.fill(false);
    connects_seen_.fill(false);
    return transport_.connect(internal, external, local_port);
}

void OriginalLanTransport::close() { transport_.close(); }

LanSendResult OriginalLanTransport::send(std::uint16_t recipient, std::span<const std::uint8_t> bytes, std::uint8_t flags) {
    return transport_.send(recipient, bytes, flags);
}

LanTransportState OriginalLanTransport::state() const {
    switch (transport_.state()) {
    case OriginalTransportState::Hosting: return LanTransportState::Hosting;
    case OriginalTransportState::Connecting: return LanTransportState::Connecting;
    case OriginalTransportState::Connected: return LanTransportState::Connected;
    case OriginalTransportState::Failed: return LanTransportState::Rejected;  // with join_error() Timeout
    case OriginalTransportState::Disconnected: return LanTransportState::Disconnected;
    default: return LanTransportState::Idle;
    }
}

LanJoinError OriginalLanTransport::join_error() const {
    return transport_.state() == OriginalTransportState::Failed ? LanJoinError::Timeout : LanJoinError::None;
}

std::string OriginalLanTransport::client_name(std::uint16_t client) const {
    return client < names_.size() ? names_[client] : std::string{};
}

// RemoteClientConnects 0x002dd5b8 on the connected world, once per peer: ClientConnects, then SendMyClientStatus
// (status 2: the level start has not run; LanDme sends the later statuses itself).
void OriginalLanTransport::announce(std::uint16_t peer) {
    if (peer >= announced_.size() || announced_[peer]) return;
    announced_[peer] = true;
    if (config_.log)
        config_.log("Original wire: to peer " + std::to_string(peer) + " (" + ip_text(transport_.peer_address(peer).ip) +
                    ":" + std::to_string(transport_.peer_address(peer).port) +
                    "): DME ClientConnects + UpdateClientStatus (status 2), RemoteClientConnects 0x002dd5b8");
    DmeClientConnects cc;
    cc.slot = 0;
    cc.client = static_cast<std::uint8_t>(transport_.local_index());
    cc.ip = config_.local_ip;
    auto payload = dme_message(dme::kClassDme, dme::kClientConnects, encode_client_connects(cc));
    DmeClientStatus st;
    st.status = 2;  // MyClientConnectsPeerToPeer 0x002dfae8: the client info's +0x14 = 2
    st.client = cc.client;
    const auto st_msg = dme_message(dme::kClassDme, dme::kUpdateClientStatus, encode_client_status(st));
    payload.insert(payload.end(), st_msg.begin(), st_msg.end());
    transport_.send(peer, payload, dme_transport_flags(dme::kDmeSendMode));
}

// The leading class-0 messages of fixed size (the DME's lobby half arrives as {ClientConnects, UpdateClientStatus},
// one payload): ClientConnects answers with the connect half (ClientConnectsPacketHandler 0x002e6aa8 runs
// RemoteClientConnects for a sender it has no record of), ClientUpdate gives the peer's name. The walk stops at the
// first message whose length only the registered callbacks know; the payload itself is delivered unchanged.
void OriginalLanTransport::peek(std::uint16_t peer, std::span<const std::uint8_t> payload) {
    std::size_t pos = 0;
    while (pos + 2 <= payload.size() && payload[pos] == dme::kClassDme) {
        const std::uint8_t id = payload[pos + 1];
        const auto size = dme_fixed_body_size(id);
        if (!size || pos + 2 + *size > payload.size()) break;
        const auto body = payload.subspan(pos + 2, *size);
        if (id == dme::kClientConnects && peer < connects_seen_.size()) {
            if (config_.log && !connects_seen_[peer]) {
                const auto cc = decode_client_connects(body);
                config_.log("Original wire: from peer " + std::to_string(peer) + ": DME ClientConnects client " +
                            std::to_string(cc ? cc->client : 0xff) + " ip " +
                            (cc ? std::to_string(cc->ip[0]) + "." + std::to_string(cc->ip[1]) + "." +
                                      std::to_string(cc->ip[2]) + "." + std::to_string(cc->ip[3])
                                : std::string("?")));
            }
            connects_seen_[peer] = true;
            announce(peer);
        } else if (id == dme::kClientUpdate && peer < names_.size()) {
            if (const auto u = decode_client_update(body)) names_[peer] = u->name;
        }
        pos += 2 + *size;
    }
}

void OriginalLanTransport::poll(const LanTransportHandlers& handlers) {
    OriginalTransportHandlers h;
    h.on_connected = [&](std::uint16_t index, std::uint16_t peers) {
        if (config_.log)
            config_.log("Original wire: rt_p2p join complete: local index " + std::to_string(index) + ", " +
                        std::to_string(peers) + " peer(s) (p2p_connect_cb -> MyClientConnectsPeerToPeer)");
    };
    h.on_join = [&](std::uint16_t peer) {  // p2p_peer_update_cb(peer, 0) -> RemoteClientConnects
        if (config_.log)
            config_.log("Original wire: peer " + std::to_string(peer) + " complete (" +
                        ip_text(transport_.peer_address(peer).ip) + ":" + std::to_string(transport_.peer_address(peer).port) +
                        ", p2p_peer_update_cb(peer, 0))");
        announce(peer);
        if (handlers.on_join) handlers.on_join(peer);
    };
    h.on_leave = [&](std::uint16_t peer, LanLeaveReason reason) {
        if (config_.log)
            config_.log("Original wire: peer " + std::to_string(peer) + " left (" +
                        (reason == LanLeaveReason::Timeout ? "timeout" : "closed") + ")");
        if (peer < announced_.size()) {
            announced_[peer] = false;
            connects_seen_[peer] = false;
            names_[peer].clear();
        }
        if (handlers.on_leave) handlers.on_leave(peer, reason);
    };
    h.on_recv = [&](std::uint16_t peer, std::span<const std::uint8_t> payload) {
        peek(peer, payload);
        if (handlers.on_recv) {
            handlers.on_recv(peer, payload);
            return;
        }
        // 134x3: nothing receives it yet (the front end): kept for the level's LanDme (the header).
        if (held_.size() >= kMaxHeld) {
            held_.pop_front();
            if (held_dropped_++ == 0 && config_.log)
                config_.log("Original wire: more than " + std::to_string(kMaxHeld) +
                            " payloads held before the level (PORT-ONLY): the oldest dropped");
        }
        held_.emplace_back(peer, std::vector<std::uint8_t>(payload.begin(), payload.end()));
    };
    if (handlers.on_recv)  // 134x3: the held payloads first, in their arrival order
        while (!held_.empty()) {
            auto [peer, bytes] = std::move(held_.front());
            held_.pop_front();
            handlers.on_recv(peer, bytes);
        }
    transport_.poll(h);
}

std::optional<OriginalLanTransport::HeldMessage> OriginalLanTransport::take_held(std::uint8_t category, std::uint8_t id,
                                                                                  std::size_t size) {
    for (auto it = held_.begin(); it != held_.end(); ++it) {
        auto& bytes = it->second;
        std::size_t pos = 0;
        while (pos + 2 <= bytes.size()) {
            const std::uint8_t c = bytes[pos], i = bytes[pos + 1];
            const std::size_t rest = bytes.size() - pos - 2;
            if (c == category && i == id) {
                if (rest < size) break;
                HeldMessage out;
                out.peer = it->first;
                out.body.assign(bytes.begin() + static_cast<std::ptrdiff_t>(pos + 2),
                                bytes.begin() + static_cast<std::ptrdiff_t>(pos + 2 + size));
                bytes.erase(bytes.begin() + static_cast<std::ptrdiff_t>(pos),
                            bytes.begin() + static_cast<std::ptrdiff_t>(pos + 2 + size));
                if (bytes.empty()) held_.erase(it);
                return out;
            }
            if (c != dme::kClassDme) break;
            if (i == dme::kPacketFragment) {
                if (rest < 0x14) break;
                const std::size_t len = bytes[pos + 4] | bytes[pos + 5] << 8;
                if (rest < 0x14 + len) break;
                pos += 2 + 0x14 + len;
                continue;
            }
            const auto fixed = dme_fixed_body_size(i);
            if (!fixed || rest < *fixed) break;
            pos += 2 + *fixed;
        }
    }
    return std::nullopt;
}

}  // namespace omega::lan
