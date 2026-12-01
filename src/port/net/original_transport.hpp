#pragma once
// PORT-ONLY (checkpoint 134x1): OriginalTransport, the in-level transport that speaks the ORIGINAL client's
// peer-to-peer wire (SCE-RT rt_udp 01.02.0052 + rt_p2p, research/ORIGINAL_P2P_WIRE.md), beside LanTransport (the
// port-only wire of LAN_PLAY.md option M). It is selected per game when an original client (PS2 hardware or
// PCSX2) is in it; port-only games keep LanTransport. Its surface mirrors LanTransport's (host / connect / send /
// poll), so the layer above (LanDme and the game's NetMsg / DME objects) stays as it is; what it delivers is the
// original's application payload, the DME message list of original_wire.hpp, not LanDme's frames.
//
// What is re-implemented, from the matched decomp (the state numbers are the original's):
//   rt_udp, one connection per peer address:
//     connect: rt_udp_connect 0x003076e0 (state 9, random nonzero connection id and sequences, retry base 1000 ms,
//       a queued 0x44 connect); passive connect rt_udp_pre_accept 0x003083e8 (connection id 0 until the peer's
//       connect names one, rt_udp_process_connect 0x00309e70); an unknown 0x44 opens state 7
//       (rt_udp_process_new_connect 0x00309fd8, the instance does not auto-accept: +0x44 is 0) until rt_p2p
//       accepts it (rt_udp_accept 0x00308278: state 8 and its own 0x44) or denies it.
//     reliability: the reliable counter (flags & 4), the sequenced counter (flags 2), duplicate checks
//       (rt_udp_is_duplicate_packet 0x0030acd8), the ordered read (rt_udp_recv 0x00307dd8: seq == last + 1),
//       acknowledgements (rt_udp_send_ack 0x0030ac40, also for duplicates), the resend after retry base * count
//       (rt_udp_send_messages 0x003091b8: the count starts at 2) and the RTO (rt_udp_calculate_rto 0x0030ae88:
//       srtt / rttvar, capped at 500 ms, Karn's rule through the +0x64 sample).
//     a connect acknowledged -> state 11 -> 12 and the connected event; a disconnect acknowledged -> 4.
//     heartbeat after 5 s without a send (rt_udp_event_process 0x003084b8); 30 s of silence in states 8 / 9 / 12
//       -> state 2, the timeout event (rt_udp_event_check 0x003085d8); disconnect 0x14 (rt_udp_disconnect
//       0x00307928) and reset 0x08 (rt_udp_send_reset 0x0030ab20 / rt_udp_reset 0x0030aba8).
//   rt_p2p, the peer table (types: 1 connecting to the host, 2 connecting to a peer, 3 a connected peer, 4 the
//   connected host, 5 me while joining, 6 me connected, 7 me hosting):
//     rt_p2p_host 0x003030b0, rt_p2p_connect 0x00303348 (the internal and the external address, each its own
//     rt_udp connection; equal addresses keep only the external one), rt_p2p_handle_connect_event 0x00303bb8 (a
//     host takes the lowest free index; a client keeps the connection in a 32-slot backlog for 30 s,
//     rt_p2p_find_backlog_connection 0x003055e8), rt_p2p_handle_connected_event 0x00303d98 (the host's records to
//     the new peer, its own with +0x2d, the new peer's to the others, the broadcast flag),
//     rt_p2p_process_internal_message 0x00304a98, rt_p2p_complete_connection 0x00304fc8 (type 5 -> 6 once no peer
//     is pending: the connected callback with the peer count, then "complete" to each peer),
//     rt_p2p_send 0x00303710 (peer -1: every connected peer whose broadcast flag is set), rt_p2p_isend 0x00305170
//     (the internal connection if it connected, else the external one), rt_p2p_generic_disconnect 0x00305268,
//     rt_p2p_determine_new_host 0x00305420, rt_p2p_send_broadcast_disconnect 0x003054c8.
// Not re-implemented: the RT security (KM_* keys, peer key exchange, RC encryption): the PCSX2 setup patches
// DISABLE_SECURITY on (tools/pcsx2/SCUS-97264_D5605611.pnach), so GetUDPSecurityMode 0x00306d88 is 0 and an
// encrypted datagram is dropped and logged; the public key fields go out as zeros. Not re-implemented: rt_udp's
// send aggregation (each send is one datagram; the receiver treats a datagram's payload as a list either way),
// UPnP / the NAT service (the online layer's job, ONLINE.md 8.7).
//
// Events (poll): on_connected(local index, peer count) when the join completes (p2p_connect_cb 0x002e6120 ->
// MyClientConnectsPeerToPeer 0x002dfae8); on_join(peer) when the original calls p2p_peer_update_cb(peer, 0)
// 0x002e63f0 (-> RemoteClientConnects 0x002dd5b8); on_leave(peer, reason) at its cb(peer, 1)
// (-> RemoteClientDisconnectEvent); on_recv(peer, payload) for every application payload
// (p2p_incoming_data_cb 0x002e64e0 -> ParseMessageList).
#include "lan_socket.hpp"
#include "lan_transport.hpp"
#include "original_wire.hpp"

#include <array>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace omega::lan {

struct OriginalTransportConfig {
    std::uint16_t max_peers = 4;            // rt_p2p_set_max_peers (the connect / host parameters' +4)
    std::uint8_t channel = 0;               // the rt_udp shared-channel index in every header (+1)
    std::uint64_t heartbeat_ms = 5000;      // rt_udp_event_process
    std::uint64_t timeout_ms = 30000;       // rt_udp_event_check, states 8 / 9 / 12
    std::uint64_t initial_rto_ms = 1000;    // rt_udp_connect / process_new_connect: +0x70 = 1000
    std::uint64_t max_rto_ms = 500;         // rt_udp_calculate_rto's cap
    std::uint64_t backlog_ms = 30000;       // rt_p2p_handle_connect_event's backlog slot life
    std::uint8_t receive_broadcasts = 0;    // rt_p2p +0x195 (NetISetMyClientReceiveBroadcast sets 1 at the start)
    // The addresses a host reports for itself when its record is sent (rt_udp_get_local_address /
    // rt_udp_get_resolved_address); the joiners learn them only from the host's own record, which the original
    // sends only when the host is not index 0.
    std::string internal_ip;
    std::string external_ip;
    std::function<std::uint32_t()> random;  // randomNoneZero 0x00306de0; unset: a seeded generator (never 0)
    LanClock clock = lan_steady_clock();
    LanSocketFactory socket_factory = lan_udp_socket_factory();
    // PORT-ONLY (134x2): the host's say on a new peer's connect (unset admits); false denies it as a full table does.
    std::function<bool()> admit_peer;
    // PORT-ONLY capture hook: every datagram sent (outgoing true) and received, before any check.
    std::function<void(bool outgoing, const LanAddress& peer, std::span<const std::uint8_t> datagram)> datagram_log;
};

enum class OriginalTransportState { Idle, Hosting, Connecting, Connected, Failed, Disconnected };

struct OriginalTransportHandlers {
    std::function<void(std::uint16_t peer, std::span<const std::uint8_t> payload)> on_recv;
    std::function<void(std::uint16_t peer)> on_join;
    std::function<void(std::uint16_t peer, LanLeaveReason reason)> on_leave;
    std::function<void(std::uint16_t local_index, std::uint16_t peers)> on_connected;
};

struct OriginalTransportStats {
    std::uint64_t datagrams_sent = 0, datagrams_received = 0, resends = 0, duplicates = 0, acks_sent = 0,
                  dropped = 0, encrypted_dropped = 0, heartbeats_sent = 0;
};

class OriginalTransport {
public:
    explicit OriginalTransport(OriginalTransportConfig config);
    ~OriginalTransport();
    OriginalTransport(const OriginalTransport&) = delete;
    OriginalTransport& operator=(const OriginalTransport&) = delete;

    // rt_p2p_host: the local peer is index 0, type 7. port 0 = ephemeral (tests); the original binds 3658.
    bool host(std::uint16_t port);
    // rt_p2p_connect: to the host's internal and external address (NetConnect_PeerToPeerUDP 0x002e0760 takes the
    // ConnectInfo's address typed 2 and the one typed 1; a zero port is 3658). Either may be {0, 0}. local_port 0
    // binds an ephemeral port.
    bool connect(const LanAddress& internal, const LanAddress& external, std::uint16_t local_port = 0);
    bool connect(const LanAddress& host_address) { return connect({}, host_address); }
    void close();  // rt_p2p_disconnect: a disconnect on every connection

    // rt_p2p_send: recipient a peer index or kLanAll (peer -1). flags: the rt flags (dme_transport_flags of the
    // game's send mode; 4 reliable, 2 sequenced, 1 unreliable). The payload is one DME message list.
    LanSendResult send(std::uint16_t recipient, std::span<const std::uint8_t> payload, std::uint8_t flags);
    // rt_p2p_receive_broadcasts 0x00303858: the flag to every connected peer.
    void set_receive_broadcasts(std::uint8_t receive);
    void poll(const OriginalTransportHandlers& handlers);

    OriginalTransportState state() const { return state_; }
    bool is_host() const { return state_ == OriginalTransportState::Hosting; }
    std::uint16_t local_index() const { return local_index_; }
    std::uint16_t local_port() const;
    std::vector<std::uint16_t> clients() const;  // peers of type 3 / 4
    int peer_type(std::uint16_t peer) const { return peer < peers_.size() ? peers_[peer].type : 0; }
    std::uint8_t peer_broadcast(std::uint16_t peer) const { return peer < peers_.size() ? peers_[peer].broadcast : 0; }
    LanAddress peer_address(std::uint16_t peer) const;
    const OriginalTransportStats& stats() const { return stats_; }

private:
    struct Out {
        orig::Bytes datagram;
        std::uint8_t flags = 0;
        std::uint32_t sequence = 0;
        std::uint16_t length = 0;
        std::uint32_t count = 0;   // the send header's count byte (0 = never sent)
        std::uint64_t sent_ms = 0;
    };
    struct Conn {
        struct Received {
            std::uint8_t flags;
            std::uint32_t sequence;
            orig::Bytes payload;
        };
        int state = 0;
        LanAddress address;
        std::uint32_t id = 0;            // +0x74
        std::uint32_t sequenced_next = 0;  // +0x78
        std::uint32_t reliable_next = 0;   // +0x7c
        std::uint32_t sequenced_last = 0;  // +0x80
        std::uint32_t reliable_last = 0;   // +0x84
        int peer = -1;                     // +0x8c (rt_udp_set_peer_id)
        std::deque<Out> queue;             // +0x1c, sent and waiting for an acknowledgement (reliable) or not sent
        std::deque<Received> received;     // +0x34, shared reliable/unreliable receive list
        std::uint64_t last_recv_ms = 0;    // +0x4c
        std::uint64_t last_send_ms = 0;    // +0x54
        std::uint64_t rtt_start_ms = 0;    // +0x5c
        std::uint32_t rtt_sequence = 0;    // +0x64
        std::uint32_t rttvar = 0, srtt = 0;
        std::uint64_t rto = 1000;          // +0x70
        std::uint64_t state_ms = 0;
    };
    struct Peer {
        int type = 0;
        int conn_internal = -1, conn_external = -1;   // +4 / +8
        bool ok_internal = false, ok_external = false;  // +0xc / +0xd
        std::uint8_t broadcast = 0;                     // +0x10
        bool complete_seen = false;                     // +0x11
        bool joined = false;                            // PORT-ONLY: on_join reported (pairs on_leave)
        std::string address;
        std::uint16_t port = 0;
    };
    struct Backlog {
        int conn = -1;
        std::uint64_t since_ms = 0;
    };
    struct Event {
        enum class Type { Recv, Join, Leave, Connected } type = Type::Recv;
        std::uint16_t peer = 0;
        std::uint16_t count = 0;
        LanLeaveReason reason = LanLeaveReason::Closed;
        orig::Bytes bytes;
    };

    std::uint32_t random_nonzero();
    void transmit(const LanAddress& to, std::span<const std::uint8_t> datagram);
    Conn* conn_at(int index) { return index >= 0 && index < static_cast<int>(conns_.size()) ? &conns_[index] : nullptr; }
    int new_conn();
    int rt_connect(const LanAddress& to, int peer, bool passive);
    void rt_accept(int index);
    void rt_deny(int index);
    void rt_disconnect(int index);
    void queue_packet(Conn& c, std::uint8_t flags, std::span<const std::uint8_t> payload, bool counted);
    void send_ack(Conn& c, const orig::RtHeader& received);
    void send_reset(const LanAddress& to, std::uint32_t id);
    bool rt_send(int index, std::uint8_t flags, std::span<const std::uint8_t> payload);
    void pump(Conn& c, std::uint64_t now);
    int find_conn(const LanAddress& from, std::uint32_t id) const;
    void handle_datagram(const LanAddress& from, std::span<const std::uint8_t> datagram, std::uint64_t now);
    void process_connect(Conn& c, const orig::RtHeader& h);
    void process_ack(Conn& c, std::span<const std::uint8_t> payload, std::uint64_t now);
    void process_data(Conn& c, const orig::RtHeader& h, std::span<const std::uint8_t> payload, std::uint64_t now);
    void process_disconnect(Conn& c, const orig::RtHeader& h);
    bool is_duplicate(Conn& c, const orig::RtHeader& h);
    void event_check(std::uint64_t now);

    void my_status(int& type, int& index) const;
    int peer_by_conn(int conn) const;
    int free_peer();
    void clear_peer(int index);
    bool p2p_isend(int peer, std::span<const std::uint8_t> payload, std::uint8_t flags);
    orig::P2pPeerRecord peer_record(int peer);
    void on_connect_event(int conn, std::uint64_t now);
    void on_connected_event(int conn);
    void on_lost(int conn, LanLeaveReason reason);
    void generic_disconnect(int conn, LanLeaveReason reason);
    void process_internal(int peer, std::span<const std::uint8_t> payload, std::uint64_t now);
    bool find_backlog(const orig::P2pPeerRecord& rec, Peer& out);
    void complete_connection();
    void receive(std::uint64_t now);
    void leave(int peer, LanLeaveReason reason);
    void reset_all();

    OriginalTransportConfig config_;
    std::unique_ptr<LanSocket> socket_;
    OriginalTransportState state_ = OriginalTransportState::Idle;
    std::uint16_t local_index_ = 0;
    std::vector<Conn> conns_;
    std::vector<Peer> peers_;
    std::array<Backlog, 32> backlog_{};
    std::vector<Event> events_;
    std::uint64_t random_state_ = 0x134a1d00c0ffee01ull;
    OriginalTransportStats stats_{};
};

// PORT-ONLY (checkpoint 134x2): OriginalLanTransport, OriginalTransport behind the LanGameTransport interface that
// LanSession, LanDme and LanNetCore hold (lan_transport.hpp), so the port's play runs on the original wire. What it adds
// to OriginalTransport is the DME's own connect half, which the original runs in the library whatever the game does
// (RemoteClientConnects 0x002dd5b8 and ClientConnectsPacketHandler 0x002e6aa8): to each peer whose p2p "complete"
// arrives (on_join) or whose ClientConnects arrives first, once, ClientConnects {slot 0, the local index, the local
// IPv4, zero key} and then the local client status (SendMyClientStatus 0x002dca70: status 2 before the level start,
// MyClientConnectsPeerToPeer 0x002dfae8). Without it the original's handlers refuse every later DME message from the
// port (ArbitrateJoinPacketHandler 0x002e8228 and UpdateClientStatusPacketHandler 0x002e8338 want the sender's client
// info +0x28 == 1, which only ClientConnects sets). It also keeps each peer's name from its ClientUpdate (the 0x24-byte
// body's +0x16, NetISendMyClientUpdate 0x002db550) for 002eb9a8. Everything else is LanDme's (lan_dme.hpp, the
// original-wire mode).
// Join admission: the original's host answers the server's join (Callback_ServerJoinGame 004451b0, the MGCL JoinGame
// omega_server asks of an original host); rt_p2p itself accepts every connect. set_accepting_joins(false) and an
// admission that refuses make this host deny new rt_udp connects (rt_udp_deny 0x00308380: state 4 and a reset).
struct OriginalLanConfig {
    OriginalTransportConfig transport;
    std::uint64_t session_id = 0;          // host: LanDme's commit log id; a joiner learns none (0)
    std::array<std::uint8_t, 4> local_ip{};  // ClientConnects' IPv4 (NetIIpStringToBinary 0x002dd380: the dotted order)
    // PORT-ONLY: one line per event ("Original wire: ..." on the log: the rt_p2p join, each peer's complete /
    // ClientConnects / leave); LanSession sets it for the game, the tests leave it off.
    std::function<void(const std::string&)> log;
};

class OriginalLanTransport final : public LanGameTransport {
public:
    explicit OriginalLanTransport(OriginalLanConfig config);
    bool host(std::uint16_t port);
    bool connect(const LanAddress& internal, const LanAddress& external, std::uint16_t local_port = 0);

    void close() override;
    LanSendResult send(std::uint16_t recipient, std::span<const std::uint8_t> bytes, std::uint8_t flags) override;
    void poll(const LanTransportHandlers& handlers) override;
    void set_accepting_joins(bool accepting) override { accepting_ = accepting; }
    void set_join_admission(std::function<bool()> admit) override { admission_ = std::move(admit); }
    LanTransportState state() const override;
    bool is_host() const override { return transport_.is_host(); }
    std::uint16_t local_index() const override { return transport_.local_index(); }
    LanJoinError join_error() const override;
    const std::string& join_detail() const override { return detail_; }
    std::uint16_t local_port() const override { return transport_.local_port(); }
    std::vector<std::uint16_t> clients() const override { return transport_.clients(); }
    std::string client_name(std::uint16_t client) const override;
    std::uint64_t session_id() const override { return config_.session_id; }
    std::int64_t host_clock_offset_ms() const override { return clock_offset_; }
    bool original_wire() const override { return true; }
    void set_receive_broadcasts(std::uint8_t receive) override { transport_.set_receive_broadcasts(receive); }
    void set_host_clock_offset_ms(std::int64_t offset) override { clock_offset_ = offset; }

    OriginalTransport& raw() { return transport_; }
    const OriginalTransport& raw() const { return transport_; }
    // Diagnostics: the peers the DME connect half was sent to, and the ClientConnects received per peer.
    bool announced(std::uint16_t peer) const { return peer < announced_.size() && announced_[peer]; }
    bool client_connects_seen(std::uint16_t peer) const { return peer < connects_seen_.size() && connects_seen_[peer]; }

    // PORT-ONLY (checkpoint 134x3): the payloads that arrive while nothing receives them (a poll without on_recv:
    // LanSession::pump in the front end, the joiner's join wait 0033e5b0 before the level's LanDme exists). The
    // original's DME library dispatches every payload at once whatever the GUI shows; the port's LanDme exists only from
    // the level load on, so the transport keeps them in their arrival order and hands them to the first poll that has a
    // receiver (before that poll's own arrivals). take_held takes one game message out of them: the first {category,
    // id} message with at least `size` bytes after its pair that the walk reaches (a payload is walked over its leading
    // messages whose length is known without the registry: the class-0 DME messages of fixed size and PacketFragment;
    // the walk stops at any other message). The message's pair and `size` bytes are removed, an emptied payload with
    // them. The joiner's join wait takes the host's NetLevelInfoMsg so (its receive cNetLevelInfoMsg_NetReceive
    // 0x00440370 runs in the GUI's wait, as the original's DME update 00429d30 dispatches it there).
    struct HeldMessage {
        std::uint16_t peer = 0;
        std::vector<std::uint8_t> body;
    };
    std::optional<HeldMessage> take_held(std::uint8_t category, std::uint8_t id, std::size_t size);
    std::size_t held() const { return held_.size(); }
    std::size_t held_dropped() const { return held_dropped_; }
    static constexpr std::size_t kMaxHeld = 1024;

private:
    void announce(std::uint16_t peer);
    void peek(std::uint16_t peer, std::span<const std::uint8_t> payload);
    std::deque<std::pair<std::uint16_t, std::vector<std::uint8_t>>> held_;
    std::size_t held_dropped_ = 0;

    OriginalLanConfig config_;
    OriginalTransport transport_;
    bool accepting_ = true;
    std::function<bool()> admission_;
    std::int64_t clock_offset_ = 0;
    std::string detail_;
    std::array<bool, 8> announced_{};
    std::array<bool, 8> connects_seen_{};
    std::array<std::string, 8> names_{};
};

}  // namespace omega::lan
