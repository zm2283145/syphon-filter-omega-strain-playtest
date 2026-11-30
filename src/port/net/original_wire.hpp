#pragma once
// PORT-ONLY codec of the ORIGINAL in-level peer-to-peer wire (checkpoint 134x1): the byte layouts the PS2 game
// puts on UDP between consoles, so the port can talk to an original client (PS2 hardware or PCSX2) in a mission.
// Every layout here is read from the decomp's matched C (research/ORIGINAL_P2P_WIRE.md has the full spec with the
// addresses); nothing here is invented. The layers, bottom up:
//
//   rt_udp 01.02.0052 (0x00306e10..0x0030b220): one UDP datagram = a 12-byte header + payload.
//     rt_udp_setup_packet_header 0x00308a58 / rt_udp_process_message 0x003095e8:
//       +0 u8 flags   0x01 unreliable, 0x02 sequenced, 0x04 reliable (ordered), 0x08 reset, 0x10 disconnect,
//                     0x20 acknowledgement, 0x40 data / connect, 0x80 encrypted (a u32 hash follows the payload)
//       +1 u8 channel the rt_udp instance's shared-channel index (rt_udp_create_shared_channel_data 0x0030af68,
//                     index < 8 multiplexes one socket: process_message selects D_00529860[id & 0x7f]); the DME's
//                     peer-to-peer instance is index 0
//       +2 u16 length payload bytes (little-endian, as every field: the EE is little-endian)
//       +4 u32 connection the connector's random nonzero id (rt_udp_connect 0x003076e0: randomNoneZero); both
//                     directions of one connection carry it (process_new_connect 0x00309fd8 copies it)
//       +8 u32 sequence reliable (flags & 4, or (flags & 6) == 6): the per-connection reliable counter, random
//                     nonzero start, 0 skipped on wrap; flags & 2 alone: the sequenced counter; otherwise 0
//     connect: flags 0x44, length 0 (rt_udp_connect / rt_udp_accept 0x00308278), consumes a reliable sequence;
//     acknowledgement: flags 0x20, length 5, sequence 0, payload {u8 the acked packet's flags, u32 its sequence}
//     (rt_udp_send_ack 0x0030ac40); heartbeat: flags 0, length 0, sequence 0, after 5 s without a send
//     (rt_udp_event_process 0x003084b8); reset: flags 0x08, length 0 (rt_udp_send_reset 0x0030ab20); disconnect:
//     flags 0x14, length 0 (rt_udp_disconnect 0x00307928); data: flags | 0x40 (rt_udp_send 0x00307a20).
//
//   rt_p2p (0x00302698..0x003055e8): over rt_udp, the peer mesh. A payload starting with the magic 0xEFF0CDAB is
//     an internal message (rt_p2p_receive_messages 0x00304800), told apart by its LENGTH
//     (rt_p2p_process_internal_message 0x00304a98): 0x70 a peer record, 4 "my connection is complete", 8 the
//     receive-broadcast flag, 12 a peer's disconnect. Internal messages go with rt flags 7 (reliable). Any other
//     payload is application data for the DME (p2p_incoming_data_cb 0x002e64e0 -> ParseMessageList 0x002def08).
//
//   DME 1.32.0089: an application payload is a LIST of messages {u8 class, u8 id, body}, each body's length
//     known only to its receive callback (rt_parse_execute 0x00305a48: the callback returns the bytes it used).
//     Class 0 is the DME's own messages (RegisterDMEmessages 0x002e8a00, ids in registration order), class 2 the
//     game's (NetSendMessage 0x002ea0a0 -> NetISendMessage 0x002de398), class 3 MGCL, class 1 / 4 Medius (TCP).
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace omega::lan::orig {

using Bytes = std::vector<std::uint8_t>;

// ---- rt_udp ---------------------------------------------------------------------------------------------------
constexpr std::size_t kRtHeaderSize = 12;
constexpr std::size_t kRtMaxPayload = 0x59e;        // rt_udp_create 0x00306e10: the default max message size
constexpr std::size_t kRtMaxDatagram = 0x5aa;       // the receive buffer (rt_udp_receive_messages 0x00309518)
constexpr std::uint16_t kDmePeerPort = 3658;        // D_0058C0B0 (NetConnect_PeerToPeerUDP: a zero port -> it)

namespace rt {
constexpr std::uint8_t kUnreliable = 0x01;
constexpr std::uint8_t kSequenced = 0x02;
constexpr std::uint8_t kReliable = 0x04;
constexpr std::uint8_t kReset = 0x08;
constexpr std::uint8_t kDisconnect = 0x10;
constexpr std::uint8_t kAck = 0x20;
constexpr std::uint8_t kData = 0x40;
constexpr std::uint8_t kEncrypted = 0x80;
}  // namespace rt

// Whether a packet with these flags is on the reliable counter: rt_udp_setup_packet_header 0x00308a58 /
// rt_udp_is_duplicate_packet 0x0030acd8 test "(flags & 6) == 6 || (flags & 4)", which is just flags & 4.
constexpr bool rt_is_reliable(std::uint8_t flags) { return (flags & rt::kReliable) != 0; }

struct RtHeader {
    std::uint8_t flags = 0;
    std::uint8_t channel = 0;
    std::uint16_t length = 0;
    std::uint32_t connection = 0;
    std::uint32_t sequence = 0;
    friend bool operator==(const RtHeader&, const RtHeader&) = default;
};

void encode_rt_header(const RtHeader& header, Bytes& out);
Bytes rt_packet(const RtHeader& header, std::span<const std::uint8_t> payload);  // sets header.length

struct RtPacket {
    RtHeader header;
    std::span<const std::uint8_t> payload;
    bool encrypted = false;          // flags 0x80 with a payload: a u32 hash followed (stripped from payload)
    std::uint32_t hash = 0;
};
// rt_udp_process_message 0x003095e8's checks: at least 12 bytes; with flags 0x80 and a length, the last 4 bytes are
// the hash; the remaining payload must equal the length field (else the original returns 5 and drops it).
std::optional<RtPacket> decode_rt_packet(std::span<const std::uint8_t> datagram);

// rt_udp_send_ack 0x0030ac40's payload.
struct RtAck {
    std::uint8_t flags = 0;
    std::uint32_t sequence = 0;
};
Bytes encode_rt_ack(const RtAck& ack);
std::optional<RtAck> decode_rt_ack(std::span<const std::uint8_t> payload);

// The kind of a packet as rt_udp_process_message dispatches it (for logs and the tests).
enum class RtKind { Connect, Disconnect, Reset, Heartbeat, Ack, Data, AckAndData, Unconnected, PeerKey, Invalid };
RtKind classify_rt(const RtHeader& header);
const char* rt_kind_name(RtKind kind);

// ---- rt_p2p ---------------------------------------------------------------------------------------------------
constexpr std::uint32_t kP2pMagic = 0xeff0cdab;
constexpr std::size_t kP2pPeerRecordSize = 0x70;
constexpr std::uint8_t kP2pSendFlags = 7;           // every rt_p2p_isend of an internal message

enum class P2pKind { PeerRecord, Complete, BroadcastFlag, BroadcastDisconnect, UnknownInternal, Application };
// rt_p2p_receive_messages 0x00304800 + rt_p2p_process_internal_message 0x00304a98: the magic, then the length.
P2pKind classify_p2p(std::span<const std::uint8_t> payload);
const char* p2p_kind_name(P2pKind kind);

// rt_p2p_fill_new_peer_struct 0x003046c8 (the 0x70-byte record, sent by rt_p2p_handle_connected_event 0x00303d98):
//   +0x00 u32 magic, +0x04 char[16] internal address text (rt_p2p_get_peer_address mode 0 / get_my_address 0),
//   +0x14 char[16] external address text (mode 1), +0x24 u16 internal port, +0x26 u16 external port,
//   +0x28 i32 peer index, +0x2c u8 "the record is the sender's own", +0x2d u8 "the record is the receiver's own"
//   (set only on the copy the host sends a new peer about itself), +0x2e 2 bytes 0, +0x30 64-byte public key.
struct P2pPeerRecord {
    std::string internal_ip;
    std::string external_ip;
    std::uint16_t internal_port = 0;
    std::uint16_t external_port = 0;
    std::int32_t peer = 0;
    bool sender_is_peer = false;
    bool receiver_is_peer = false;
    std::array<std::uint8_t, 64> public_key{};
    friend bool operator==(const P2pPeerRecord&, const P2pPeerRecord&) = default;
};
Bytes encode_p2p_peer_record(const P2pPeerRecord& record);
std::optional<P2pPeerRecord> decode_p2p_peer_record(std::span<const std::uint8_t> payload);
Bytes encode_p2p_complete();                                  // rt_p2p_complete_connection 0x00304fc8: magic only
Bytes encode_p2p_broadcast_flag(std::uint8_t receive);        // rt_p2p_send_my_broadcast_flag 0x00305230 (8 bytes)
Bytes encode_p2p_broadcast_disconnect(std::int32_t peer);     // rt_p2p_send_broadcast_disconnect 0x003054c8 (12)
std::optional<std::uint8_t> decode_p2p_broadcast_flag(std::span<const std::uint8_t> payload);
std::optional<std::int32_t> decode_p2p_broadcast_disconnect(std::span<const std::uint8_t> payload);

// ---- DME ------------------------------------------------------------------------------------------------------
// Class-0 ids: the registration order of RegisterDMEmessages 0x002e8a00 (rt_parse_register 0x00305998 numbers each
// class from 0; the three anonymous registrations at 6..8 and the one at 17 hold their numbers). The port runs that
// function natively, so these are also the values at D_005983D8..D_00598428 in its EE memory.
namespace dme {
constexpr std::uint8_t kClassDme = 0;
constexpr std::uint8_t kClassGame = 2;
constexpr std::uint8_t kServerVersion = 0;         // D_005983E8, ServerVersionPacketHandler 0x002e6bc0: 0x10
constexpr std::uint8_t kPing = 1;                  // D_005983DC, PingPacketHandler 0x002e7118: 8
constexpr std::uint8_t kPacketFragment = 2;        // D_005983EC, PacketFragmentPacketHandler 0x002e7328: 0x14 + n
constexpr std::uint8_t kFieldUpdate = 3;           // D_005983F0, FieldUpdatePacketHandler 0x002e7b60: variable
constexpr std::uint8_t kNetObjectFullUpdate = 4;   // D_005983F4, 0x002e76d0: 0x24 + the class's field bytes
constexpr std::uint8_t kDataStreamEnd = 5;         // D_005983F8, 0x002e80d0: 1
constexpr std::uint8_t kAcceptClient = 9;          // D_005983FC, AcceptClientPacketHandler 0x002e6f40: 8
constexpr std::uint8_t kDeleteNetObject = 10;      // D_00598400, 0x002e74c0 (NetFreeLocalObject sends 2)
constexpr std::uint8_t kRequestOwnership = 11;     // D_00598404, 0x002e74e8: 2
constexpr std::uint8_t kGrantOwnership = 12;       // D_005983E0, 0x002e7608: 4
constexpr std::uint8_t kReleaseOwnership = 13;     // D_00598408, 0x002e7670: 2
constexpr std::uint8_t kDataStreamUpdate = 14;     // D_0059840C, 0x002e7dc8: variable
constexpr std::uint8_t kClientUpdate = 15;         // D_00598410, ClientUpdatePacketHandler 0x002e6c78: 0x24
constexpr std::uint8_t kClientConnects = 16;       // D_00598414, ClientConnectsPacketHandler 0x002e6aa8: 0x48
constexpr std::uint8_t kClientLeaves = 18;         // D_00598418, 0x002e6c30: 1
constexpr std::uint8_t kRequestServers = 19;       // D_0059841C, 0x002e6dc8: 4
constexpr std::uint8_t kServerResponse = 20;       // D_005983D8, 0x002e6ed8: 8
constexpr std::uint8_t kArbitrateJoin = 21;        // D_005983E4, ArbitrateJoinPacketHandler 0x002e8228: 4
constexpr std::uint8_t kUpdateClientStatus = 22;   // D_00598420, UpdateClientStatusPacketHandler 0x002e8338: 0x10
constexpr std::uint8_t kSMMigrateOrder = 23;       // D_00598424, SMMigrateOrderPacketHandler 0x002e85b8: 4
constexpr std::uint8_t kStreamMediaClientInfo = 24;  // D_00598428, 0x002e86a8: 0x1c
// NetSendDmeMessage 0x002de880's send mode for every DME message: 0x50 (NetConvertTransportFlags 0x002e60c0:
// 0x40 -> rt 4, 0x10 -> rt 2), i.e. rt flags 6, reliable.
constexpr std::uint8_t kDmeSendMode = 0x50;
// Checkpoint 134x3: the game's NetLevelInfoMsg (class 2): its type id is the registry's (cNetMsg_InitNet 004402e0's
// NetRegisterMessage(&0x00583998, 2, 00440370) in 00165bc0's order: *0x00583998 = 62, as the PS2 host's capture of
// 2026-11-02 shows: [2,62 b83c1500 00000000 00000000]). Its body is NetLevelInfoMsg_Send 00440450's 12 bytes: 003c9ca0's
// header word and key, then the level index (+8, the message's +0x24 = 0x00494198). test_two_games_original_wire checks
// the id against LanNetCore's registry; the capture replay (OMEGA_ORIGINAL_CAPTURE) checks a captured one's layout.
constexpr std::uint8_t kNetLevelInfoMsgId = 62;
constexpr std::size_t kNetLevelInfoMsgSize = 12;
}  // namespace dme

const char* dme_message_name(std::uint8_t cls, std::uint8_t id);
// The body size of a class-0 message whose size does not depend on the registered object classes, or nullopt.
std::optional<std::size_t> dme_fixed_body_size(std::uint8_t id);
// NetConvertTransportFlags 0x002e60c0: the game's send mode byte -> rt flags.
std::uint8_t dme_transport_flags(std::uint8_t send_mode);

struct DmeMessage {
    std::uint8_t cls = 0;
    std::uint8_t id = 0;
    std::span<const std::uint8_t> body;
};
// The length a body has, given the bytes from its start to the payload's end; nullopt when unknown (the split
// stops there and returns the rest as one undecoded message). The class-0 fixed sizes are tried first.
using DmeBodyLength = std::function<std::optional<std::size_t>(std::uint8_t cls, std::uint8_t id,
                                                               std::span<const std::uint8_t> rest)>;
struct DmeSplit {
    std::vector<DmeMessage> messages;
    bool complete = true;  // false: the last message's length was unknown and it holds the rest of the payload
};
// rt_parse_execute 0x00305a48's walk, with `length` standing in for the receive callbacks.
DmeSplit split_dme_messages(std::span<const std::uint8_t> payload, const DmeBodyLength& length = {});
Bytes dme_message(std::uint8_t cls, std::uint8_t id, std::span<const std::uint8_t> body);

// ClientConnects (RemoteClientConnects 0x002dd5b8 / ClientConnectsPacketHandler 0x002e6aa8), 0x48 bytes:
//   +0 u8 the connection index (the world slot, 0), +1 u8 the sender's client index, +2 4 bytes the sender's IPv4
//   (NetIIpStringToBinary of its address text: the dotted bytes in order), +6 2 bytes 0, +8 64-byte public key.
struct DmeClientConnects {
    std::uint8_t slot = 0;
    std::uint8_t client = 0;
    std::array<std::uint8_t, 4> ip{};
    std::array<std::uint8_t, 64> public_key{};
    friend bool operator==(const DmeClientConnects&, const DmeClientConnects&) = default;
};
Bytes encode_client_connects(const DmeClientConnects& m);
std::optional<DmeClientConnects> decode_client_connects(std::span<const std::uint8_t> body);

// UpdateClientStatus (SendMyClientStatus 0x002dca70 / UpdateClientStatusPacketHandler 0x002e8338), 0x10 bytes:
//   +0 u8 the sender's status (client info +0x14: 2 connected, 3 start requested, 4 started, 5 session master),
//   +1 u8 the sender's client index, +2 u8 / +3 u8 its object and stream counts (+0x18 / +0x1c, the low bytes),
//   +4 i32 its persistent object count (NetGetMyPersistantObjectCount 0x002dcc08), +8 i32 its migrate order
//   (+0x24), +0xc i32 the world's +0x448 (the connect parameters' +0x120).
struct DmeClientStatus {
    std::uint8_t status = 0;
    std::uint8_t client = 0;
    std::uint8_t objects = 0;
    std::uint8_t streams = 0;
    std::int32_t persistent_objects = 0;
    std::int32_t migrate_order = 0;
    std::int32_t world_tag = 0;
    friend bool operator==(const DmeClientStatus&, const DmeClientStatus&) = default;
};
Bytes encode_client_status(const DmeClientStatus& m);
std::optional<DmeClientStatus> decode_client_status(std::span<const std::uint8_t> body);

// ArbitrateJoin (the start request, UpdateClientStatusPacketHandler's answer / ArbitrateJoinPacketHandler
// 0x002e8228), 4 bytes: +0 u8 status (3), +1 u8 the sender's client index, +2 / +3 u8 its object / stream counts.
struct DmeArbitrateJoin {
    std::uint8_t status = 3;
    std::uint8_t client = 0;
    std::uint8_t objects = 0;
    std::uint8_t streams = 0;
    friend bool operator==(const DmeArbitrateJoin&, const DmeArbitrateJoin&) = default;
};
Bytes encode_arbitrate_join(const DmeArbitrateJoin& m);
std::optional<DmeArbitrateJoin> decode_arbitrate_join(std::span<const std::uint8_t> body);

// AcceptClient (AcceptClientIntoGame 0x002e8c50 / AcceptClientPacketHandler 0x002e6f40), 8 bytes: +0 i32 the
// session clock (D_0058806C), +4 u16 the client's object handle base, +6 u16 its data-stream base.
struct DmeAcceptClient {
    std::uint32_t clock = 0;
    std::uint16_t object_base = 0;
    std::uint16_t stream_base = 0;
    friend bool operator==(const DmeAcceptClient&, const DmeAcceptClient&) = default;
};
Bytes encode_accept_client(const DmeAcceptClient& m);
std::optional<DmeAcceptClient> decode_accept_client(std::span<const std::uint8_t> body);

// ClientUpdate (NetISendMyClientUpdate 0x002db550 / ClientUpdatePacketHandler 0x002e6c78), 0x24 bytes: +0 u8 the
// client index, +1 7 bytes 0, +8 u16 x5 the client record's +4 / +6 / +8 / +0xa / +0xc (handle count, object base,
// object count, stream base, stream count), +0x12 4 bytes 0, +0x16 the name (strcpy, at most 0xe bytes kept here).
struct DmeClientUpdate {
    std::uint8_t client = 0;
    std::array<std::uint16_t, 5> words{};
    std::string name;
    friend bool operator==(const DmeClientUpdate&, const DmeClientUpdate&) = default;
};
Bytes encode_client_update(const DmeClientUpdate& m);
std::optional<DmeClientUpdate> decode_client_update(std::span<const std::uint8_t> body);

// The IPv4 dotted text -> the 4 bytes NetIIpStringToBinary 0x002dd380 writes (a.b.c.d -> {a, b, c, d}).
std::array<std::uint8_t, 4> ip_text_bytes(const std::string& text);

// One-line human-readable decode of a datagram (rt header, rt_p2p kind, DME messages) for the capture log.
std::string describe_datagram(std::span<const std::uint8_t> datagram, const DmeBodyLength& length = {});
std::string hex(std::span<const std::uint8_t> bytes);
std::optional<Bytes> unhex(const std::string& text);

}  // namespace omega::lan::orig
