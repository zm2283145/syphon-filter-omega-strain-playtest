// PORT-ONLY tool (checkpoint 134x1): omega_rt_probe, a stand-alone peer on the ORIGINAL in-level wire
// (OriginalTransport, research/ORIGINAL_P2P_WIRE.md). It joins (or hosts) an original client's game over
// rt_udp + rt_p2p, answers the DME's connect step the way the original does (RemoteClientConnects 0x002dd5b8:
// ClientConnects then UpdateClientStatus to each peer that completes), and logs every datagram in both directions
// with a decode, so a PCSX2 session yields a capture of the real console's packets (the replay input of
// tests/original_wire_tests.cpp, OMEGA_ORIGINAL_CAPTURE).
//
//   omega_rt_probe --connect 10.1.1.146:6976 [--internal a.b.c.d:port] [--bind-port 0] [--seconds 120]
//                  [--log capture.txt] [--broadcast] [--name probe] [--bind a.b.c.d]
//   omega_rt_probe --host 3658 [--seconds 300] [--log capture.txt]
//
// Log lines: "<ms> <in|out> <a.b.c.d:port> <hex> | <decode>", plus "# ..." event lines.
#include "lan_socket.hpp"
#include "original_transport.hpp"
#include "original_wire.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <set>
#include <iostream>
#include <string>
#include <thread>

using namespace omega::lan;
using namespace omega::lan::orig;

namespace {

std::optional<LanAddress> parse_endpoint(const std::string& text) {
    const auto colon = text.find(':');
    if (colon == std::string::npos) return std::nullopt;
    const auto ip = lan_parse_ipv4(text.substr(0, colon));
    const int port = std::atoi(text.substr(colon + 1).c_str());
    if (!ip || port <= 0 || port > 65535) return std::nullopt;
    return LanAddress{*ip, static_cast<std::uint16_t>(port)};
}

std::string ip_of(std::uint32_t ip) {
    return std::to_string(ip >> 24) + "." + std::to_string((ip >> 16) & 255) + "." + std::to_string((ip >> 8) & 255) +
           "." + std::to_string(ip & 255);
}

int usage() {
    std::cerr << "usage: omega_rt_probe --connect ip:port [--internal ip:port] [--bind-port N] [--seconds N]\n"
                 "                      [--log file] [--broadcast] [--name text] [--bind ip]\n"
                 "       omega_rt_probe --host port [--seconds N] [--log file]\n";
    return 2;
}

}  // namespace

int main(int argc, char** argv) {
    std::optional<LanAddress> external, internal;
    int host_port = -1;
    int bind_port = 0;
    int seconds = 120;
    bool broadcast = false;
    std::string log_path, name = "probe";
    std::optional<std::uint32_t> bind_ip;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto next = [&]() -> std::string { return i + 1 < argc ? argv[++i] : std::string(); };
        if (a == "--connect") external = parse_endpoint(next());
        else if (a == "--internal") internal = parse_endpoint(next());
        else if (a == "--host") host_port = std::atoi(next().c_str());
        else if (a == "--bind-port") bind_port = std::atoi(next().c_str());
        else if (a == "--seconds") seconds = std::atoi(next().c_str());
        else if (a == "--log") log_path = next();
        else if (a == "--broadcast") broadcast = true;
        else if (a == "--name") name = next();
        else if (a == "--bind") bind_ip = lan_parse_ipv4(next());
        else return usage();
    }
    if (!external && host_port < 0) return usage();

    std::ofstream file;
    if (!log_path.empty()) file.open(log_path, std::ios::app);
    const auto start = std::chrono::steady_clock::now();
    auto ms = [&] {
        return static_cast<long long>(
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count());
    };
    auto out = [&](const std::string& line) {
        std::cout << line << std::endl;
        if (file) file << line << std::endl;
    };

    OriginalTransportConfig cfg;
    if (bind_ip) cfg.socket_factory = lan_udp_socket_factory(*bind_ip);  // one local address only
    cfg.random = [] {
        static std::uint64_t s = static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count()) | 1;
        s ^= s << 13;
        s ^= s >> 7;
        s ^= s << 17;
        return static_cast<std::uint32_t>(s) | 1u;
    };
    cfg.datagram_log = [&](bool outgoing, const LanAddress& peer, std::span<const std::uint8_t> d) {
        out(std::to_string(ms()) + (outgoing ? " out " : " in ") + ip_of(peer.ip) + ":" + std::to_string(peer.port) +
            " " + hex(d) + " | " + describe_datagram(d));
    };
    OriginalTransport transport(cfg);
    if (host_port >= 0) {
        if (!transport.host(static_cast<std::uint16_t>(host_port))) {
            out("# host: cannot bind UDP port " + std::to_string(host_port));
            return 1;
        }
        out("# hosting on UDP " + std::to_string(transport.local_port()) + " (rt_p2p peer 0)");
    } else {
        if (!transport.connect(internal.value_or(LanAddress{}), *external, static_cast<std::uint16_t>(bind_port))) {
            out("# connect: cannot start");
            return 1;
        }
        out("# connecting from UDP " + std::to_string(transport.local_port()) + " to " + ip_of(external->ip) + ":" +
            std::to_string(external->port));
    }

    OriginalTransportHandlers h;
    h.on_connected = [&](std::uint16_t index, std::uint16_t peers) {
        out("# CONNECTED: rt_p2p join complete, local index " + std::to_string(index) + ", " + std::to_string(peers) +
            " peers (p2p_connect_cb -> MyClientConnectsPeerToPeer)");
        if (broadcast) transport.set_receive_broadcasts(1);
    };
    std::set<std::uint16_t> announced;
    // RemoteClientConnects 0x002dd5b8 on a connected world, once per peer (its client info +0x28 then 1):
    // ClientConnects, then SendMyClientStatus. The original runs it on a peer's p2p "complete" and on the peer's
    // own ClientConnects (ClientConnectsPacketHandler 0x002e6aa8), whichever comes first.
    auto announce = [&](std::uint16_t peer) {
        if (!announced.insert(peer).second) return;
        DmeClientConnects cc;
        cc.slot = 0;
        cc.client = static_cast<std::uint8_t>(transport.local_index());
        const auto cc_msg = dme_message(dme::kClassDme, dme::kClientConnects, encode_client_connects(cc));
        DmeClientStatus st;
        st.status = 2;  // MyClientConnectsPeerToPeer: the client info's +0x14 = 2
        st.client = static_cast<std::uint8_t>(transport.local_index());
        auto payload = cc_msg;
        const auto st_msg = dme_message(dme::kClassDme, dme::kUpdateClientStatus, encode_client_status(st));
        payload.insert(payload.end(), st_msg.begin(), st_msg.end());
        transport.send(peer, payload, dme_transport_flags(dme::kDmeSendMode));
        out("# to peer " + std::to_string(peer) + ": DME ClientConnects + UpdateClientStatus (status 2)");
    };
    h.on_join = [&](std::uint16_t peer) {
        out("# peer " + std::to_string(peer) + " complete (p2p_peer_update_cb(peer, 0) -> RemoteClientConnects)");
        announce(peer);
    };
    h.on_leave = [&](std::uint16_t peer, LanLeaveReason reason) {
        out("# peer " + std::to_string(peer) + " left (" + (reason == LanLeaveReason::Timeout ? "timeout" : "closed") + ")");
    };
    h.on_recv = [&](std::uint16_t peer, std::span<const std::uint8_t> payload) {
        const auto split = split_dme_messages(payload);
        for (const auto& m : split.messages) {
            std::string extra;
            if (m.cls == dme::kClassDme && m.id == dme::kClientConnects) {
                announce(peer);
                if (const auto cc = decode_client_connects(m.body))
                    extra = " client=" + std::to_string(cc->client) + " ip=" + std::to_string(cc->ip[0]) + "." +
                            std::to_string(cc->ip[1]) + "." + std::to_string(cc->ip[2]) + "." + std::to_string(cc->ip[3]);
            } else if (m.cls == dme::kClassDme && m.id == dme::kUpdateClientStatus) {
                if (const auto st = decode_client_status(m.body))
                    extra = " status=" + std::to_string(st->status) + " client=" + std::to_string(st->client) +
                            " order=" + std::to_string(st->migrate_order);
            }
            out("# from peer " + std::to_string(peer) + ": DME [" + std::to_string(m.cls) + "," + std::to_string(m.id) +
                "] " + dme_message_name(m.cls, m.id) + " " + std::to_string(m.body.size()) + " bytes" + extra);
        }
    };
    OriginalTransportState last = transport.state();
    while (ms() < static_cast<long long>(seconds) * 1000) {
        transport.poll(h);
        if (transport.state() != last) {
            last = transport.state();
            out("# state " + std::to_string(static_cast<int>(last)));
            if (last == OriginalTransportState::Failed) break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    const auto& s = transport.stats();
    out("# done: sent " + std::to_string(s.datagrams_sent) + ", received " + std::to_string(s.datagrams_received) +
        ", resends " + std::to_string(s.resends) + ", encrypted dropped " + std::to_string(s.encrypted_dropped));
    transport.close();
    return transport.state() == OriginalTransportState::Failed ? 1 : 0;
}
