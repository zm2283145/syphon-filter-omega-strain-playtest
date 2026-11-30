// PORT-ONLY codec of the original in-level peer-to-peer wire (checkpoint 134x1); see original_wire.hpp.
#include "original_wire.hpp"

#include "lan_socket.hpp"
#include "lan_wire.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace omega::lan::orig {

namespace {

void put_text(Bytes& out, std::size_t offset, const std::string& text, std::size_t size) {
    // strncpy(dst, src, size) as rt_p2p_fill_new_peer_struct's callees do: up to size bytes, NUL padded.
    for (std::size_t i = 0; i < size && i < text.size(); ++i) out[offset + i] = static_cast<std::uint8_t>(text[i]);
}

std::string get_text(std::span<const std::uint8_t> in, std::size_t offset, std::size_t size) {
    std::string text;
    for (std::size_t i = 0; i < size && in[offset + i] != 0; ++i) text.push_back(static_cast<char>(in[offset + i]));
    return text;
}

void put16(Bytes& out, std::size_t o, std::uint16_t v) {
    out[o] = static_cast<std::uint8_t>(v);
    out[o + 1] = static_cast<std::uint8_t>(v >> 8);
}
void put32(Bytes& out, std::size_t o, std::uint32_t v) {
    for (int i = 0; i < 4; ++i) out[o + i] = static_cast<std::uint8_t>(v >> (8 * i));
}
std::uint16_t get16(std::span<const std::uint8_t> in, std::size_t o) {
    return static_cast<std::uint16_t>(in[o] | (in[o + 1] << 8));
}
std::uint32_t get32(std::span<const std::uint8_t> in, std::size_t o) {
    return std::uint32_t{in[o]} | (std::uint32_t{in[o + 1]} << 8) | (std::uint32_t{in[o + 2]} << 16) |
           (std::uint32_t{in[o + 3]} << 24);
}

bool has_magic(std::span<const std::uint8_t> payload) {
    return payload.size() >= 4 && get32(payload, 0) == kP2pMagic;
}

Bytes magic_message(std::size_t size) {
    Bytes out(size, 0);
    put32(out, 0, kP2pMagic);
    return out;
}

}  // namespace

// ---- rt_udp ---------------------------------------------------------------------------------------------------

void encode_rt_header(const RtHeader& header, Bytes& out) {
    LanWriter w(out);
    w.u8(header.flags);
    w.u8(header.channel);
    w.u16(header.length);
    w.u32(header.connection);
    w.u32(header.sequence);
}

Bytes rt_packet(const RtHeader& header, std::span<const std::uint8_t> payload) {
    RtHeader h = header;
    h.length = static_cast<std::uint16_t>(payload.size());
    Bytes out;
    out.reserve(kRtHeaderSize + payload.size());
    encode_rt_header(h, out);
    out.insert(out.end(), payload.begin(), payload.end());
    return out;
}

std::optional<RtPacket> decode_rt_packet(std::span<const std::uint8_t> datagram) {
    if (datagram.size() < kRtHeaderSize) return std::nullopt;
    RtPacket p;
    LanReader r(datagram);
    p.header.flags = r.u8();
    p.header.channel = r.u8();
    p.header.length = r.u16();
    p.header.connection = r.u32();
    p.header.sequence = r.u32();
    std::size_t len = datagram.size() - kRtHeaderSize;
    if (p.header.length != 0 && (p.header.flags & rt::kEncrypted)) {
        if (len < 4) return std::nullopt;
        p.hash = get32(datagram, datagram.size() - 4);
        len -= 4;
        p.encrypted = true;
    }
    if (len != p.header.length) return std::nullopt;  // process_message returns 5
    p.payload = datagram.subspan(kRtHeaderSize, len);
    return p;
}

Bytes encode_rt_ack(const RtAck& ack) {
    Bytes out(5, 0);
    out[0] = ack.flags;
    put32(out, 1, ack.sequence);
    return out;
}

std::optional<RtAck> decode_rt_ack(std::span<const std::uint8_t> payload) {
    if (payload.size() < 5) return std::nullopt;
    return RtAck{payload[0], get32(payload, 1)};
}

RtKind classify_rt(const RtHeader& h) {
    // rt_udp_process_message 0x003095e8's branches for a known connection.
    // (w & 0xffff8000) == 0x408000 on the little-endian first word: length 0x40 and channel bit 7.
    if ((h.channel & 0x80) && h.length == 0x40) return RtKind::PeerKey;
    if (h.length == 0) {
        if (h.flags & rt::kData) return RtKind::Connect;
        if (h.flags & rt::kDisconnect) return RtKind::Disconnect;
        if (h.flags & rt::kReset) return RtKind::Reset;
        return RtKind::Heartbeat;
    }
    const bool ack = (h.flags & rt::kAck) != 0, data = (h.flags & rt::kData) != 0;
    if (ack && data) return RtKind::AckAndData;
    if (ack) return RtKind::Ack;
    if (data) return RtKind::Data;
    if (h.flags == 0) return RtKind::Unconnected;
    return RtKind::Invalid;
}

const char* rt_kind_name(RtKind kind) {
    switch (kind) {
    case RtKind::Connect: return "connect";
    case RtKind::Disconnect: return "disconnect";
    case RtKind::Reset: return "reset";
    case RtKind::Heartbeat: return "heartbeat";
    case RtKind::Ack: return "ack";
    case RtKind::Data: return "data";
    case RtKind::AckAndData: return "ack+data";
    case RtKind::Unconnected: return "unconnected";
    case RtKind::PeerKey: return "peerkey";
    case RtKind::Invalid: return "invalid";
    }
    return "?";
}

// ---- rt_p2p ---------------------------------------------------------------------------------------------------

P2pKind classify_p2p(std::span<const std::uint8_t> payload) {
    if (!has_magic(payload)) return P2pKind::Application;
    switch (payload.size()) {
    case kP2pPeerRecordSize: return P2pKind::PeerRecord;
    case 4: return P2pKind::Complete;
    case 8: return P2pKind::BroadcastFlag;
    case 12: return P2pKind::BroadcastDisconnect;
    default: return P2pKind::UnknownInternal;  // the original ignores it (no branch of 0x00304a98 matches)
    }
}

const char* p2p_kind_name(P2pKind kind) {
    switch (kind) {
    case P2pKind::PeerRecord: return "p2p-peer-record";
    case P2pKind::Complete: return "p2p-complete";
    case P2pKind::BroadcastFlag: return "p2p-broadcast-flag";
    case P2pKind::BroadcastDisconnect: return "p2p-peer-disconnect";
    case P2pKind::UnknownInternal: return "p2p-unknown-internal";
    case P2pKind::Application: return "app";
    }
    return "?";
}

Bytes encode_p2p_peer_record(const P2pPeerRecord& rec) {
    Bytes out = magic_message(kP2pPeerRecordSize);
    put_text(out, 0x04, rec.internal_ip, 16);
    put_text(out, 0x14, rec.external_ip, 16);
    put16(out, 0x24, rec.internal_port);
    put16(out, 0x26, rec.external_port);
    put32(out, 0x28, static_cast<std::uint32_t>(rec.peer));
    out[0x2c] = rec.sender_is_peer ? 1 : 0;
    out[0x2d] = rec.receiver_is_peer ? 1 : 0;
    std::copy(rec.public_key.begin(), rec.public_key.end(), out.begin() + 0x30);
    return out;
}

std::optional<P2pPeerRecord> decode_p2p_peer_record(std::span<const std::uint8_t> in) {
    if (in.size() != kP2pPeerRecordSize || !has_magic(in)) return std::nullopt;
    P2pPeerRecord rec;
    rec.internal_ip = get_text(in, 0x04, 16);
    rec.external_ip = get_text(in, 0x14, 16);
    rec.internal_port = get16(in, 0x24);
    rec.external_port = get16(in, 0x26);
    rec.peer = static_cast<std::int32_t>(get32(in, 0x28));
    rec.sender_is_peer = in[0x2c] != 0;
    rec.receiver_is_peer = in[0x2d] != 0;
    std::copy(in.begin() + 0x30, in.begin() + 0x70, rec.public_key.begin());
    return rec;
}

Bytes encode_p2p_complete() { return magic_message(4); }

Bytes encode_p2p_broadcast_flag(std::uint8_t receive) {
    // UpnpPkt_230 {u32 magic; u8 b}: 8 bytes, bytes 5..7 are the struct's padding (left as stack bytes by the
    // original; zero here).
    Bytes out = magic_message(8);
    out[4] = receive;
    return out;
}

Bytes encode_p2p_broadcast_disconnect(std::int32_t peer) {
    Bytes out = magic_message(12);  // UpnpMsg3 {magic, n, pad}: pad is a stack leftover in the original
    put32(out, 4, static_cast<std::uint32_t>(peer));
    return out;
}

std::optional<std::uint8_t> decode_p2p_broadcast_flag(std::span<const std::uint8_t> in) {
    if (classify_p2p(in) != P2pKind::BroadcastFlag) return std::nullopt;
    return in[4];
}

std::optional<std::int32_t> decode_p2p_broadcast_disconnect(std::span<const std::uint8_t> in) {
    if (classify_p2p(in) != P2pKind::BroadcastDisconnect) return std::nullopt;
    return static_cast<std::int32_t>(get32(in, 4));
}

// ---- DME ------------------------------------------------------------------------------------------------------

const char* dme_message_name(std::uint8_t cls, std::uint8_t id) {
    if (cls == dme::kClassGame) return "game";
    if (cls == 3) return "mgcl";
    if (cls != dme::kClassDme) return "class";
    switch (id) {
    case dme::kServerVersion: return "ServerVersion";
    case dme::kPing: return "Ping";
    case dme::kPacketFragment: return "PacketFragment";
    case dme::kFieldUpdate: return "FieldUpdate";
    case dme::kNetObjectFullUpdate: return "NetObjectFullUpdate";
    case dme::kDataStreamEnd: return "DataStreamEnd";
    case dme::kAcceptClient: return "AcceptClient";
    case dme::kDeleteNetObject: return "DeleteNetObject";
    case dme::kRequestOwnership: return "RequestOwnership";
    case dme::kGrantOwnership: return "GrantOwnership";
    case dme::kReleaseOwnership: return "ReleaseOwnership";
    case dme::kDataStreamUpdate: return "DataStreamUpdate";
    case dme::kClientUpdate: return "ClientUpdate";
    case dme::kClientConnects: return "ClientConnects";
    case dme::kClientLeaves: return "ClientLeaves";
    case dme::kRequestServers: return "RequestServers";
    case dme::kServerResponse: return "ServerResponse";
    case dme::kArbitrateJoin: return "ArbitrateJoin";
    case dme::kUpdateClientStatus: return "UpdateClientStatus";
    case dme::kSMMigrateOrder: return "SMMigrateOrder";
    case dme::kStreamMediaClientInfo: return "StreamMediaClientInfo";
    default: return "dme?";
    }
}

std::optional<std::size_t> dme_fixed_body_size(std::uint8_t id) {
    switch (id) {
    case dme::kServerVersion: return 0x10;
    case dme::kPing: return 8;
    case dme::kDataStreamEnd: return 1;
    case dme::kAcceptClient: return 8;
    case dme::kDeleteNetObject: return 2;
    case dme::kRequestOwnership: return 2;
    case dme::kGrantOwnership: return 4;
    case dme::kReleaseOwnership: return 2;
    case dme::kClientUpdate: return 0x24;
    case dme::kClientConnects: return 0x48;
    case dme::kClientLeaves: return 1;
    case dme::kRequestServers: return 4;
    case dme::kServerResponse: return 8;
    case dme::kArbitrateJoin: return 4;
    case dme::kUpdateClientStatus: return 0x10;
    case dme::kSMMigrateOrder: return 4;
    case dme::kStreamMediaClientInfo: return 0x1c;
    default: return std::nullopt;  // PacketFragment / FieldUpdate / NetObjectFullUpdate / DataStreamUpdate
    }
}

std::uint8_t dme_transport_flags(std::uint8_t mode) {
    std::uint8_t out = 0;
    if (mode & 0x10) out = rt::kSequenced;
    if (mode & 0x40) out |= rt::kReliable;
    if (mode & 0x80) out |= rt::kUnreliable;
    return out;
}

DmeSplit split_dme_messages(std::span<const std::uint8_t> payload, const DmeBodyLength& length) {
    DmeSplit split;
    std::size_t off = 0;
    while (off < payload.size()) {
        if (payload.size() - off < 2) {
            split.complete = false;
            break;
        }
        DmeMessage m;
        m.cls = payload[off];
        m.id = payload[off + 1];
        off += 2;
        const auto rest = payload.subspan(off);
        std::optional<std::size_t> n;
        if (m.cls == dme::kClassDme) n = dme_fixed_body_size(m.id);
        if (m.cls == dme::kClassDme && !n && m.id == dme::kPacketFragment && rest.size() >= 4)
            n = 0x14 + get16(rest, 2);  // NetHdr: +2 u16 the chunk length (NetISendMessage 0x002de398)
        if (!n && length) n = length(m.cls, m.id, rest);
        if (!n || *n > rest.size()) {
            m.body = rest;
            split.messages.push_back(m);
            split.complete = false;
            break;
        }
        m.body = rest.first(*n);
        split.messages.push_back(m);
        off += *n;
    }
    return split;
}

Bytes dme_message(std::uint8_t cls, std::uint8_t id, std::span<const std::uint8_t> body) {
    Bytes out{cls, id};
    out.insert(out.end(), body.begin(), body.end());
    return out;
}

Bytes encode_client_connects(const DmeClientConnects& m) {
    Bytes out(0x48, 0);
    out[0] = m.slot;
    out[1] = m.client;
    std::copy(m.ip.begin(), m.ip.end(), out.begin() + 2);
    std::copy(m.public_key.begin(), m.public_key.end(), out.begin() + 8);
    return out;
}

std::optional<DmeClientConnects> decode_client_connects(std::span<const std::uint8_t> in) {
    if (in.size() < 0x48) return std::nullopt;
    DmeClientConnects m;
    m.slot = in[0];
    m.client = in[1];
    std::copy(in.begin() + 2, in.begin() + 6, m.ip.begin());
    std::copy(in.begin() + 8, in.begin() + 0x48, m.public_key.begin());
    return m;
}

Bytes encode_client_status(const DmeClientStatus& m) {
    Bytes out(0x10, 0);
    out[0] = m.status;
    out[1] = m.client;
    out[2] = m.objects;
    out[3] = m.streams;
    put32(out, 4, static_cast<std::uint32_t>(m.persistent_objects));
    put32(out, 8, static_cast<std::uint32_t>(m.migrate_order));
    put32(out, 0xc, static_cast<std::uint32_t>(m.world_tag));
    return out;
}

std::optional<DmeClientStatus> decode_client_status(std::span<const std::uint8_t> in) {
    if (in.size() < 0x10) return std::nullopt;
    DmeClientStatus m;
    m.status = in[0];
    m.client = in[1];
    m.objects = in[2];
    m.streams = in[3];
    m.persistent_objects = static_cast<std::int32_t>(get32(in, 4));
    m.migrate_order = static_cast<std::int32_t>(get32(in, 8));
    m.world_tag = static_cast<std::int32_t>(get32(in, 0xc));
    return m;
}

Bytes encode_arbitrate_join(const DmeArbitrateJoin& m) { return Bytes{m.status, m.client, m.objects, m.streams}; }

std::optional<DmeArbitrateJoin> decode_arbitrate_join(std::span<const std::uint8_t> in) {
    if (in.size() < 4) return std::nullopt;
    return DmeArbitrateJoin{in[0], in[1], in[2], in[3]};
}

Bytes encode_accept_client(const DmeAcceptClient& m) {
    Bytes out(8, 0);
    put32(out, 0, m.clock);
    put16(out, 4, m.object_base);
    put16(out, 6, m.stream_base);
    return out;
}

std::optional<DmeAcceptClient> decode_accept_client(std::span<const std::uint8_t> in) {
    if (in.size() < 8) return std::nullopt;
    return DmeAcceptClient{get32(in, 0), get16(in, 4), get16(in, 6)};
}

Bytes encode_client_update(const DmeClientUpdate& m) {
    Bytes out(0x24, 0);
    out[0] = m.client;
    for (std::size_t i = 0; i < 5; ++i) put16(out, 8 + 2 * i, m.words[i]);
    put_text(out, 0x16, m.name.substr(0, 0xd), 0xe);
    return out;
}

std::optional<DmeClientUpdate> decode_client_update(std::span<const std::uint8_t> in) {
    if (in.size() < 0x24) return std::nullopt;
    DmeClientUpdate m;
    m.client = in[0];
    for (std::size_t i = 0; i < 5; ++i) m.words[i] = get16(in, 8 + 2 * i);
    m.name = get_text(in, 0x16, 0xe);
    return m;
}

std::array<std::uint8_t, 4> ip_text_bytes(const std::string& text) {
    std::array<std::uint8_t, 4> out{};
    if (const auto ip = lan_parse_ipv4(text))
        out = {static_cast<std::uint8_t>(*ip >> 24), static_cast<std::uint8_t>(*ip >> 16),
               static_cast<std::uint8_t>(*ip >> 8), static_cast<std::uint8_t>(*ip)};
    return out;
}

std::string hex(std::span<const std::uint8_t> bytes) {
    static const char* digits = "0123456789abcdef";
    std::string s;
    s.reserve(bytes.size() * 2);
    for (const auto b : bytes) {
        s.push_back(digits[b >> 4]);
        s.push_back(digits[b & 15]);
    }
    return s;
}

std::optional<Bytes> unhex(const std::string& text) {
    if (text.size() % 2) return std::nullopt;
    Bytes out;
    auto nib = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (std::size_t i = 0; i < text.size(); i += 2) {
        const int h = nib(text[i]), l = nib(text[i + 1]);
        if (h < 0 || l < 0) return std::nullopt;
        out.push_back(static_cast<std::uint8_t>(h * 16 + l));
    }
    return out;
}

std::string describe_datagram(std::span<const std::uint8_t> datagram, const DmeBodyLength& length) {
    const auto p = decode_rt_packet(datagram);
    if (!p) return "not-rt len=" + std::to_string(datagram.size());
    char head[160];
    std::snprintf(head, sizeof head, "rt %s flags=%02x ch=%02x len=%u conn=%08x seq=%08x",
                  rt_kind_name(classify_rt(p->header)), p->header.flags, p->header.channel, p->header.length,
                  p->header.connection, p->header.sequence);
    std::string s = head;
    if (p->encrypted) return s + " encrypted";
    const RtKind kind = classify_rt(p->header);
    if (kind == RtKind::Ack) {
        if (const auto a = decode_rt_ack(p->payload)) {
            char b[64];
            std::snprintf(b, sizeof b, " acks{flags=%02x seq=%08x}", a->flags, a->sequence);
            s += b;
        }
        return s;
    }
    if (p->payload.empty()) return s;
    const P2pKind pk = classify_p2p(p->payload);
    s += std::string(" ") + p2p_kind_name(pk);
    if (pk == P2pKind::PeerRecord) {
        if (const auto r = decode_p2p_peer_record(p->payload))
            s += " peer=" + std::to_string(r->peer) + " int=" + r->internal_ip + ":" + std::to_string(r->internal_port) +
                 " ext=" + r->external_ip + ":" + std::to_string(r->external_port) +
                 (r->sender_is_peer ? " sender" : "") + (r->receiver_is_peer ? " you" : "");
        return s;
    }
    if (pk == P2pKind::BroadcastFlag) return s + " value=" + std::to_string(p->payload[4]);
    if (pk == P2pKind::BroadcastDisconnect) return s + " peer=" + std::to_string(get32(p->payload, 4));
    if (pk != P2pKind::Application) return s;
    const auto split = split_dme_messages(p->payload, length);
    for (const auto& m : split.messages) {
        s += std::string(" [") + std::to_string(m.cls) + "," + std::to_string(m.id) + " " +
             dme_message_name(m.cls, m.id) + " " + hex(m.body) + "]";
    }
    if (!split.complete) s += " (rest undecoded)";
    return s;
}

}  // namespace omega::lan::orig
