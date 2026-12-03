#include "generic_timer_message.hpp"
#include "network_message_queue.hpp"
#include "message_order.hpp"
#include "lan_net_core.hpp"

#include "dme_library.hpp"
#include "net_registrations.hpp"
#include "npc_generator.hpp"
#include "spawned_npc_msg.hpp"
#include "ai_component_bind.hpp"
#include "spawned_actor_ai_base.hpp"
#include "player_camera.hpp"
#include "static_instance.hpp"
#include "team_setup.hpp"
#include "weapon_inventory.hpp"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <iterator>
#include <limits>
#include <sstream>
#include <stdexcept>

namespace omega::lan {
namespace {
std::string hex8(std::uint32_t v) {
    char text[16];
    std::snprintf(text, sizeof text, "%08x", v);
    return text;
}

[[noreturn]] void unhosted(std::uint32_t address, const std::string& what) {
    throw std::runtime_error("unhosted(0x" + hex8(address) + "): " + what);
}

struct Frame {  // the caller's $sp for a native function; its callees go lower
    std::uint32_t& sp;
    std::uint32_t caller;
    explicit Frame(std::uint32_t& s, std::uint32_t size = 0x200) : sp(s), caller(s) { sp -= size; }
    ~Frame() { sp = caller; }
};

bool raw_script_types_prepared(const LevelLoadMemory& m) {
    if (!m.read(0x554f10,1)) return false;
    const auto types=m.read(0x554f28);
    if (!types || m.read(types+4)>m.read(types)) return false;
    return !m.read(types) || m.read(types+8)!=0;
}

// TIM0 at BUSCLK / 256 (147.456 MHz / 256 = 576 kHz), compare 0x24a with the count cleared by 004292b0.
constexpr double kTimerEventMs = 586.0 / 576.0;
}  // namespace

LanNetCore::LanNetCore(LanGameTransport& transport, LanClock clock, bool host_role) : transport_(transport) {
    dme_ = std::make_unique<LanDme>(transport, std::move(clock),
                                    [this](LevelLoadMemory& m, std::uint32_t function, std::uint32_t arg) {
                                        if (function == dme::kSyncCallback) dme_sync_callback_00429c00(m, arg);
                                        else if (function == dme::kClientJoinedGame) dme_remote_client_joined_003faab0(m, *this, arg);
                                        else if (function == 0x429920) call(m, 0x429920, {arg});
                                        else if (function == 0x429a90) {
                                            dme_client_joined_00429a90(m, arg);
                                            // PORT-ONLY (LanTransport only): 00429d30 would send the slot's queued
                                            // NetLevelInfoMsg (vtable 004e1180 through 00440450) and leave it
                                            // 0xffffffff; LanSession's advertisement carries the level, so the slot
                                            // is left as after that send (0042b5d0's reservation is taken, 0042b4e0
                                            // idle). 134x3: on the original wire the joiner's join wait needs the
                                            // message (00440370 answers its 0x1e), so 00429d30 sends it as the
                                            // original does.
                                            const auto c = m.read(arg + 4, 4);
                                            if (!transport_.original_wire() && c >= 1 && c <= 3 &&
                                                m.read(0x572424 + c * 4, 4) == 0x0ffffffeU)
                                                m.write(0x572424 + c * 4, 4, 0xffffffffU);
                                        }
                                        else if (function == 0x2d7620) receive_objective_message(arg);
                                        else unhosted(function, "a DME callback that is not ported");
                                    },
                                    [this](LevelLoadMemory& m, std::uint32_t address, std::initializer_list<std::uint32_t> args) {
                                        return call(m, address, args);
                                    });
    auto& m = memory_;
    m.write(0x493c28, 4, 1);  // original unique-insertion result table
    // 134eq1 batch 2: the host answers each join with the game's 0042b5d0 (the original's Medius server join callback
    // Callback_ServerJoinGame 004451b0, the only caller) while this level's network state exists.
    transport_.set_join_admission([this] { return join_admission(); });
    // The executable's initial .data values that the DME.cc code reads.
    m.write(dme::kLocalSlot, 4, 0xffffffffU);
    m.write(0x494198, 4, 0xffffffffU);
    m.write(0x494180, 4, 4);  // 134eq1b2: the game's player limit (DME_11.c's .data 4; SFOLobby_CreateGame 0044e960 sets it)
    for (std::uint32_t k = 0; k < 4; ++k) m.write(0x493a10 + k, 1, 2);
    m.write(0x497540, 1, 1);
    m.copy(0x4bfa10, "Foo");
    m.copy(0x4bd168, "cMessage");
    m.copy(0x4bd3c8, "game::%s");
    m.copy(0x4bd3d8, "_");
    for (std::uint32_t c='A';c<='Z';++c) m.write(0x499c71+c,1,1);
    m.write(0x48a100, 1, 1);  // the team setup latch (0016a970 / 0016aa80)
    m.write(0x48c450, 4, 4);  // the DME's current world: none until the barrier 002e15e0
    m.write(0x497578, 4, 0xffffffffU);  // the GenInfo object handle: none (00439560 sets it, 0043ace0 resets it)
    // 004d6aa0, the static constructors: the NetMap 0x0055c7a0 (003fcca0) is empty, its leftmost node its header.
    m.write(dme::kNetMap + 0xc, 4, dme::kNetMap + 4);
    // Raw callbacks own their nodes; typed gameplay retains its own scheduler.
    pointer_list_construct_00139070(m, 0x55a2e0);
    m.write(0x4dfe28, 4, 0x3cb530);
    m.write(0x4dfe2c, 4, 0x3cb590);
    m.write(0x4dfe30, 4, 0x3cb4f0);
    m.write(0x4dff50 + 0x90, 4, 0x3cdff0);
    m.write(0x4d95b0 + 0x90, 4, 0x3cdff0);
    m.write(0x4d95b0 + 8, 4, 0x15c2f0);
    m.write(0x4dff50 + 8, 4, 0x3cef20);
    m.write(0x4dfda0 + 8, 4, 0x3cad70);
    m.write(0x4dfde0 + 8, 4, 0x3cb330);
    m.write(0x4d96c0 + 8, 4, 0x15d170);
    m.write(0x4d90a0 + 8, 4, 0x135ad0);
    m.write(0x4d9100 + 8, 4, 0x1384e0);
    m.write(0x4da2f0 + 8, 4, 0x134e00);  // ELF word 004da2f8: cLosRequest provider vtable +8 (00134e00)
    m.write(0x4df640 + 8, 4, 0x36e600);
    m.write(0x4df640 + 0x4c, 4, 0x36f210);
    m.write(0x4df640 + 0x54, 4, 0x36f110);
    m.write(0x4e06c0 + 8, 4, 0x3ea5b0);
    m.write(0x4e06c0 + 0x8c, 4, 0x3ccf20);
    m.write(0x4dba20 + 8, 4, 0x2301e0);
    m.write(0x4dba20 + 0x8c, 4, 0x2300d0);
    m.write(0x4d9890 + 8, 4, 0x16f550);
    m.write(0x4d9890 + 0x8c, 4, 0x2300d0);
    m.write(0x4d9890 + 0x54, 4, 0x12f370);
    m.write(0x4d9890 + 0x68, 4, 0x15b800);
    m.write(0x4d9890 + 0xa0, 4, 0x16f490);
    m.write(0x4de530 + 8, 4, 0x2d8570);
    m.write(0x4de530 + 0x8c, 4, 0x2300d0);
    m.write(0x4de530 + 0x68, 4, 0x2d7c80);
    m.write(0x4df6a0 + 8, 4, 0x36fc80);
    m.write(0x4df6a0 + 0xc, 4, 0x131c10);
    m.write(0x4df6a0 + 0x44, 4, 0x36f190);
    m.write(0x4df640 + 0xc, 4, 0x36f920);
    m.write(0x4df640 + 0x44, 4, 0x36ecd0);
    m.write(0x4df640 + 0x58, 4, 0x36ecf0);
    // 004d7544 / 004d7574 (00431380 / 004313a0): the network object maps 0x00582700 / 0x00582720 are empty.
    m.write(0x58270c, 4, 0x582704);
    m.write(0x58272c, 4, 0x582724);
    // The three transfer maps that 0042e6d0 resets also start empty in the executable's static state.
    for (const auto map : {0x5826a0U, 0x5826c0U, 0x5826e0U}) m.write(map + 0xc, 4, map + 4);
    m.write(0x497568, 1, 1);            // the headset library's first-call latch (00438340)
    m.write(0x497548, 4, 0xffffffffU);  // the headset device: none
    // 004d8c10 / 00472380: cNetMsgThrottle's map 0x00588020 is empty, its leftmost node (+0xc) its header (+4).
    m.write(0x58802c, 4, 0x588024);
    // 004d6c40 / 004d6c60 / 004d6cc0, the static constructors of the message class keys: the action message's
    // 0x0055d480 = 0x004be540, cDisableMsg's 0x0055d498 = 0x004be570, cEnableMsg's 0x0055d4b8 = 0x004be5b0. 003fb020
    // drops a message whose key's word equals 0x0055d480's (the actions it keeps local); with the keys left 0 every
    // message matched, and a cEnableMsg with +24 = 1 or 2 (a joiner's own client index) read as action 1 / 2.
    m.write(0x55d480, 4, 0x4be540);
    m.write(0x55d498, 4, 0x4be570);
    m.write(0x55d4b8, 4, 0x4be5b0);
    // 132ln5h13: 004cd730's generator message keys: "Generator Message" 0x004a4a68 = 0x004a4ab0, "GeneratorBase
    // Message" 0x004a4a70 = 0x004a4ad0, "GeneratorData Message" 0x004a4a78 = 0x004a4af0 (00221610 compares the words).
    m.write(0x4a4a68, 4, 0x4a4ab0);
    m.write(0x4a4a70, 4, 0x4a4ad0);
    m.write(0x4a4a78, 4, 0x4a4af0);
    m.write(0x4a4a80, 4, 0x4a4b60);
    m.write(0x4a4a88, 4, 0x4a4b90);
    // 004d3600: MSGGAME_NET_OBJECTIVE_MESSAGE's class name is distinct from the action class.
    // Only pointer identity is used here; this port address stands in for its rodata string.
    m.write(0x51f0b0, 4, 0x4de4f0);
    m.write(0x4de4f0 + 0x10, 4, 0x2d7580);
    // SFOLib's ActivateMsg and DeactivateMsg class-name pointers and pack slots.
    m.write(0x572188, 4, 0x4e0e60);
    m.write(0x572198, 4, 0x4e0e80);
    m.write(0x4e0e60 + 0x10, 4, 0x428cd0);
    m.write(0x4e0e80 + 0x10, 4, 0x429150);
    // Both Objective vtables use cSystem_SendCreated at +0x1c. The matched
    // 0012ed00 simply returns 1, so 003fa940 creates no objective snapshot.
    m.write(0x4db790 + 0x1c, 4, 0x12ed00);
    m.write(0x4db7d0 + 0x1c, 4, 0x12ed00);
    m.write(0x4db7d0 + 0x20, 4, 0x228ff0);
    m.write(0x4db7d0 + 0x24, 4, 0x228fe0);
    for (const auto table : {0x4db790U, 0x4db7d0U}) {
        m.write(table + 0x28, 4, 0x12ed30);
        m.write(table + 0x2c, 4, 0x12ed40);
    }
    m.write(0x4ffc04, 4, kGuiApp);  // PORT-ONLY: the GUI app pointer (the front end's), read only for nonzero
    // The session state LanSession's host / join leave in place of 0042a870 / 00429790 (see the header).
    m.write(dme::kNetworkGame, 1, 1);
    m.write(dme::kHostRole, 1, host_role ? 1U : 0U);
    m.write(dme::kWorld, 4, 0);
    if (!dme_timer_install_00429430(m, *this)) throw std::runtime_error("LanNetCore: the TIM0 handler was not installed");
    // 00165bc0 (the first network start): the DME init 0042af00 and the 72 message / object registrations on the
    // native DME library; the init leaves 0x005724b0 = 1, the state LanSession's host / join replace (6).
    net_registry_image(m);
    call(m, 0x165bc0, {});
    if (!m.read(dme::kMessagesReady, 1)) throw std::runtime_error("LanNetCore: 00165bc0 did not register the network messages");
    // The generic cNetMsg inner IDs cNetMsg::RegisterMsg 002824d0 hands out at boot, in the .ctors order (ascending
    // __sinit address): 004c3700's cNetAgentUpdateMsg first (ID 0), StaticInit_human's cEquipGogglesMsg 2 and
    // cNetUpdateStatsMsg 6, StaticInit_hud's cNetTimerMsg 16, ..., 004d8c60's cActivateBodyTossMsg 33; the counter
    // 0x005061d8 ends at 34. 134x3c: the retail words (the PCSX2 savestate: *004ea0a0 = 0, *005061d8 = 34) and the
    // wire (a PS2's AgentUpdate arrives as inner ID 0, 0xf0 bytes). The interpreter boot (tools/ee/ee_boot.py runs
    // .ctors in reverse) gave 32 / 33, which a PS2 reads as 004d8b40's cNetInventoryMsg. These static constructors
    // are outside this network core.
    m.write(0x4ef010, 4, 6);
    m.write(0x4eee88, 4, 2);  // 133on2: StaticInit_human's cEquipGogglesMsg, generic ID 2 (the savestate's word)
    m.write(0x4eeea0, 4, 3);  // StaticInit_human: cNetSetFlagMsg (00199190).
    m.write(0x4eeed8, 4, 4);  // 004c6c40: cNetThrowStarMsg.
    m.write(0x4eeef0, 4, 5);  // 004c6c40: cNetMeleeAttackMsg.
    m.write(0x4ef038, 4, 7);  // 004c6c40: cNetForceHolsterMsg.
    m.write(0x4f5400, 4, 11); // 004cca80: cMaxActiveNpcCountMsg.
    m.write(0x5061b8, 4, 22);  // 004d27c0: cNetBackpackMsg's registered inner ID.
    m.write(0x4f7ea8, 4, 17);  // 004cfd50: cCrateInteractMsg's v05 reads RegisterMsg's outId.
    m.write(0x4f7eb0, 4, 17);  // StaticInit also stores the returned ID.
    m.write(0x4f7ee8, 4, 18);  // cInventoryMsg's v05 outId.
    m.write(0x4f7ef0, 4, 18);
    m.write(0x504058, 4, 20);  // 004d26f0: cNetTaserMsg.
    m.write(0x504070, 4, 21);  // 004d2730: cNetGrenadeMsg.
    m.write(0x5329c8, 4, 29);  // 134lt12: 004d3840's cNetAddObjectiveMsg, generic ID 29 (*005329c8 = *005329d0, the savestate's words)
    m.write(0x5329d0, 4, 29);
    m.write(0x52ace0, 4, 27);  // 134on3: cNetQuickChatMsg's generic ID 27 (*0052ace0 = *0052ace8, the savestate's words)
    m.write(0x52ace8, 4, 27);
    m.write(0x586160, 4, 30); // cDisplayClientInteractMsg, 004d7e20.
    m.write(0x586178, 4, 31); // cClearClientInteractMsg, 004d7e20.
    m.write(0x587fc8, 4, 32); // cNetInventoryMsg, 004d8b40.
    m.write(0x588040, 4, 33); // cActivateBodyTossMsg, 004d8c60.
    m.write(0x4f7dc8, 4, 16);
    m.write(0x4f8588, 4, 19);
    m.write(0x4f8580,4,0x4a8480); // original cNetLocalTimerMsg type identity
    m.copy(0x4a8480,"cNetLocalTimerMsg");
    m.write(0x4ea0a0, 4, 0);
    m.write(0x4ee938, 4, 1);  // 004c6a80: cHumanSeenMsg, generic inner ID 1.
    m.write(0x506218, 4, 23); // 004d2800: cBeamMsg out descriptor.
    m.write(0x506220, 4, 23); // cNetMsg_RegisterMsg return copy.
    m.write(0x506448, 4, 26); // 004d2fb0: cNetKickMsg descriptor ID.
    m.write(0x506450, 4, 26); // StaticInit's RegisterMsg return copy.
    m.write(0x4ef080, 4, 8);  // 004c6c40: cNetShockMsg, generic inner ID 8.
    m.write(0x4f2cf0, 4, 9);  // 004c7500: cStopAllQuipsMsg.
    m.write(0x4f2d08, 4, 10); // 004c7500: cPlayQuipMsg.
    m.write(0x4f5418, 4, 12); // 004cca80: cAtmosphericEffectMsg.
    m.write(0x4f7a10, 4, 13); // 004cef60: cTimerExpiredMsg descriptor ID (0022efe0).
    m.write(0x4f7a18, 4, 13); // StaticInit's copy of cNetMsg_RegisterMsg's return value.
    m.write(0x52af18, 4, 28); // 004d3730: cEnableSuperJumpMsg descriptor ID.
    m.write(0x52af20, 4, 28); // StaticInit registration return copy.
    m.write(0x506250, 4, 24); // 004d28b0: cNetCreateTankMsg descriptor ID.
    m.write(0x506258, 4, 24); // StaticInit registration return copy.
    m.write(0x506268, 4, 25); // 004d28b0: cNetUpdateTankMsg descriptor ID.
    m.write(0x506270, 4, 25); // StaticInit registration return copy.
    m.write(0x4f7bf0, 4, 14); // 004cf110: cNetSpawnParticleMsg.
    m.write(0x4f7c08, 4, 15); // 004cf110: cNetSpawnLightMsg.
    m.write(0x5061d8, 4, 34);
    m.write(dme::kState, 1, 6);
    // 00227ed0 ran during static World_Construct with multiplayer off. The
    // persistent objective manager has no NetMap key; 001350e0 resets category
    // counters before each level's objectives take keys starting at F60001.
    // 132ln5f: the .data the character send 00185a30 reads: the default weapon list 0x0048a2f8 (twelve 0xff bytes)
    // and the player vtable 0x004da690's +0x1c (00185a30 itself).
    for (std::uint32_t k = 0; k < 12; k += 4) m.write(0x48a2f8 + k, 4, 0xffffffffU);
    m.write(0x4da690 + 0x1c, 4, 0x185a30);
    // PORT-ONLY: the characters' stand-ins (the header). The character list 0x004ffd44 is a nonzero block that
    // 0040b6d0 / 0040b790 identify; the game's list is not mirrored.
    m.write(kHumanVtable + 0xc, 4, 0x1b3b60);
    m.write(kHumanVtable + 0x14, 4, 0x15c060);
    m.write(kHumanVtable + 0x20, 4, kFnNop);
    // 132ln5h14c: the human's virtual +0x18 (00184cc0: networked), as 0x004da690's: 002c6b70's 003cc990(.., 0)
    // sends the remote human's health message.
    m.write(kHumanVtable + 0x18, 4, 0x184cc0);
    m.write(kComponentVtable + 0xc, 4, kFnNop);
    m.write(kComponentVtable + 0x58, 4, kFnNop);
    m.write(kRemoteControllerVtable + 0x88, 4, kFnRemote);
    m.write(kPlayerControllerVtable + 0x54, 4, kFnHuman);
    m.write(0x4dcb90+8,4,0x267980);
    m.write(0x4dcb90+0xc,4,0x2699f0);
    m.write(0x4dcb90+0x10,4,0x2823e0);
    m.write(0x4dcb90+0x18,4,0x269880);
    m.write(0x4dcb90+0x1c,4,0x2699e0);
    m.write(kRemoteComponent, 4, kComponentVtable);
    m.write(kRemoteComponent + 0x50, 1, 0);
    m.write(0x4ffd44, 4, kCharacters);
    // 132ln5g: the leave (see the header). 0042a870 / 00429790 give the world 00429920 as its client-left
    // callback; LanSession creates the world, so it is set here. 004d6aa0's static constructors leave the client map
    // 0x0055c770 empty (003fb750 reads it; its inserts 003fb9c0 come from the stubbed 001ae450, so it stays empty).
    dme_->set_client_left_callback(0x429920);
    dme_->set_client_world_joined_callback(0x429a90);  // 134eq1b2: its slot write takes 0042b5d0's reservation
    m.write(0x55c77c, 4, 0x55c774);
    // NPCInfo's static list/tree constructors: an empty list links both ends
    // to its sentinel. Native cleanup must not traverse a zero next pointer.
    for (const auto list : {0x582ab0U, 0x582ad0U, 0x582af0U, 0x582b10U, 0x582b30U}) {
        m.write(list + 4, 4, list + 4);
        m.write(list + 8, 4, list + 4);
    }
    m.write(0x582b5c, 4, 0x582b54);
    // The GenInfo queues (static construction's state: empty): the lists 0x005838b8 / 0x005838d8 (header +4: prev
    // +4, next +8) and the map 0x00583900 (root +4, leftmost +0xc = the header +4).
    m.write(0x5838bc, 4, 0x5838bc);
    m.write(0x5838c0, 4, 0x5838bc);
    m.write(0x5838dc, 4, 0x5838dc);
    m.write(0x5838e0, 4, 0x5838dc);
    m.write(0x58390c, 4, 0x583904);
    m.write(kRemoteControllerVtable + 0x54, 4, kFnHuman);  // the remote controller's +0x54 (0014a6b0): nonzero
    m.write(kHumanVtable + 0x60, 4, kFnLeave);
    m.copy(0x4bf9d0, "HOST_DISCONNECT");  // 00429920's text (.rodata)
    m.copy(0x4bfa00, "GAME_DISCONNECT");  // 00429d30's text (.rodata)
    m.copy(0x4bfa18, "F_TO_JOINGAME");    // 0042a1b0's failure text (.rodata)
    m.copy(0x49e8b0, "PLAYER_LEFTGAME");  // 001b2e90's text key (.rodata)
    // 132ln5h3: the locomotion replication (research/NET_INLEVEL.md 4.14). The locomotion message's vtable
    // 0x004e0100 (+8 the destructor, +0xc the clone, +0x10 the serialiser; .data) and the player vtable's entries
    // 001770f0's message reads: +0xf4 the placement (00132280), +0xf8 the floor plane (0014d3d0), +0x110 the floor
    // object (0013e020), +0x18 (00184cc0: 1, a networked actor).
    m.write(0x4e0100 + 0x8, 4, 0x14d270);
    m.write(0x4e0100 + 0xc, 4, 0x3e5d70);
    m.write(0x4e0100 + 0x10, 4, 0x3e57b0);
    m.write(0x4da690 + 0xf4, 4, 0x132280);
    m.write(0x4da690 + 0xf8, 4, 0x14d3d0);
    m.write(0x4da690 + 0x110, 4, 0x13e020);
    m.write(kFloorRecord + 0x64, 4, kFloorSource);  // PORT-ONLY (134lt5): no floor GOB until the play names one
    m.write(kFloorSource, 4, 0);
    m.write(0x4da690 + 0x18, 4, 0x184cc0);
    m.write(0x4da690 + 0xc, 4, 0x1b3b60);
    m.write(0x4dfde0 + 0xc, 4, 0x3cb210);
    m.write(0x4da690 + 0x14, 4, 0x15c060);
    m.write(0x4d9300 + 0x8, 4, 0x15ac10);
    m.write(0x4d9300 + 0xc, 4, 0x15b470);
    m.write(0x4d9300 + 0x10, 4, 0x3c9ca0);
    // 132ln5h: the remote human's controller (the header). The vtable 0x004de530's entries 002d83c0 reads or
    // 002c6b70's callees call (.data), the shot latch 0x0048c0c0 (.data: 1; 002c4f20 clears it).
    m.write(0x4de530 + 0x40, 4, 0x2d83c0);
    m.write(0x4de530 + 0x54, 4, 0x2d7c70);
    m.write(0x4de530 + 0x60, 4, 0x22f5b0);
    m.write(0x4de530 + 0x88, 4, 0x2d7c60);
    m.write(0x48c0c0, 1, 1);
    // PORT-ONLY: the life state virtual +0x108 of the objects 0040c540 answers (the player's 001872f0, a remote
    // human's, the NPC proxy's) answers 0 (alive): the play checks the target it resolves.
    m.write(0x4da690 + 0x108, 4, kFnNop);
    m.write(kHumanVtable + 0x108, 4, kFnNop);
    m.write(kProxyVtable + 0x108, 4, kFnNop);
    // 132ln5h stage 2: the local player's network block +0x3584 is its cNetHuman's data (002d1ff0 from the player
    // update's network tail, linked by 002d1dc0). PORT-ONLY: the player controller's type (virtual +0x88) answers
    // 1, neither the remote human's 4 nor the 2 whose +0x1e0 / +0x1e4 00316980 / 002c4ea0 set (not decoded).
    m.write(kPlayerControllerVtable + 0x88, 4, kFnHuman);
    // 132ln5h4: the controllers' virtual +0x58 / +0x5c the network section 001b1710 asks (the player controller
    // 0x004d9cf0's and the remote controller 0x004de530's: 00140e10 / 001535d0, both answer 0; .data).
    for (const auto vtable : {0x4de530U, kRemoteControllerVtable, kPlayerControllerVtable}) {
        m.write(vtable + 0x58, 4, 0x140e10);
        m.write(vtable + 0x5c, 4, 0x1535d0);
    }
    // 132ln5h11: the generators' messages: cDisableMsg 0x004e0860 / cEnableMsg 0x004e0880 (+8 the destructor
    // 0016fc70 / 0016fd90, +0xc the clone 003ff3b0 / 003ff690, +0x10 the serialiser 003ff570 / 003ff850; .data);
    // PORT-ONLY: the generator blocks' vtable and the players' position virtual +0xc0 (003ce850, the header).
    m.write(0x4e0860 + 0x8, 4, 0x16fc70);
    m.write(0x4e0860 + 0xc, 4, 0x3ff3b0);
    m.write(0x4e0860 + 0x10, 4, 0x3ff570);
    m.write(0x4e0880 + 0x8, 4, 0x16fd90);
    m.write(0x4e0880 + 0xc, 4, 0x3ff690);
    m.write(0x4e0880 + 0x10, 4, 0x3ff850);
    m.write(kGeneratorVtable + 0xc, 4, 0x221610);
    m.write(kGeneratorVtable + 0x28, 4, kFnGenEnable);
    m.write(kGeneratorVtable + 0x2c, 4, kFnGenDisable);
    m.write(kGeneratorVtable + 0x20, 4, 0x2212d0);
    m.write(kGeneratorVtable + 0x24, 4, 0x221420);
    m.write(kGeneratorVtable + 0x1c, 4, kFnGenSendCreated);
    m.write(kGeneratorVtable + 0xc0, 4, kFnGenPosition);
    // 134lt6: the particle placements' blocks (register_particle): NetEnable / NetDisable stand-ins.
    m.write(kParticleVtable + 0x28, 4, kFnParticleEnable);
    m.write(kParticleVtable + 0x2c, 4, kFnParticleDisable);
    m.write(kParticleVtable + 0x20, 4, 0x3ce810);
    m.write(kParticleVtable + 0x24, 4, 0x3ce7d0);
    // 004daa10's +0x1c, cSystem_SendCreated 0012ed00 (returns 1): 003fa940 calls it for the host's placements (+0x14 set)
    // when a client finishes loading into the running level.
    m.write(kParticleVtable + 0x1c, 4, 0x12ed00);
    // 134lt6: cNetNPCMsgs 0x004de4d0 (+8 the destructor 002d6380, +0xc the clone 002d6250, +0x10 the serialiser 002d7100).
    m.write(0x4de4d0 + 0x8, 4, 0x2d6380);
    m.write(0x4de4d0 + 0xc, 4, 0x2d6250);
    m.write(0x4de4d0 + 0x10, 4, 0x2d7100);
    // 134lt6: what 0042eb20 asks of a terrain-activation entry: the remote NPC controller's +0x94 (002d2ab0) and the
    // NPC block's +0x20 (001b4f40), both PORT-ONLY stand-ins answered by the play (NpcTerrainHosts).
    m.write(0x4de2a0 + 0x94, 4, kFnNpcNodeActive);
    // 134lt7: the NPC block's +0x20 is cHuman_NetActivate 001b4f40 itself (npc_net_activate_001b4f40) and +0x24
    // cHuman_NetDeactivate 001b4970 (cDeactivateMsg's receive 00429190 calls it).
    m.write(0x4da690 + 0x20, 4, 0x1b4f40);
    m.write(0x4da690 + 0x24, 4, 0x1b4970);
    m.write(0x4da690 + 0x28, 4, 0x1b3a60);
    m.write(0x4da690 + 0x2c, 4, 0x1b3960);
    m.write(0x4da690 + 0x5c, 4, 0x1b53d0);
    m.write(0x4da690 + 0x64, 4, 0x15bf80);
    m.write(0x4da690 + 0x68, 4, 0x15bf90);
    // 134lt7: cNetTerrainActivation 0x004e0f00's serialiser +0x10 (00431ea0; 003fb020 calls only that slot, so the
    // destructor 001576f0 and the clone 00431c50 are not hosted) and its class name 0x00582760 (the type word *0x00582758
    // is the registration 00431e00's).
    m.write(0x4e0f00 + 0x10, 4, 0x431ea0);
    m.write(0x582760, 4, 0x4e0f00);
    m.write(0x4da690 + 0xc0, 4, kFnHumanPosition);
    m.write(kHumanVtable + 0xc0, 4, kFnHumanPosition);
    // 132ln5h12: the spawn message 0x004de240 (+8 the destructor 0021df80, +0xc the clone 002d0ee0, +0x10 the
    // serialiser 002d1100; .data), the generator's virtual +0x18 (00222870: networked) and the NPC controllers'
    // entries (0x004d9380 the AI's, 0x004de2a0 the remote NPC's; .data) the network paths call.
    m.write(0x4de240 + 0x8, 4, 0x21df80);
    m.write(0x4de240 + 0xc, 4, 0x2d0ee0);
    m.write(0x4de240 + 0x10, 4, 0x2d1100);
    // 132ln5h13: the "Generator Message" vtable 0x004db600 (+8 the destructor 00157d20, +0xc the clone 00222410,
    // +0x10 the serialiser 0021d370; .data).
    m.write(0x4db600 + 0x8, 4, 0x157d20);
    m.write(0x4db600 + 0xc, 4, 0x222410);
    m.write(0x4db600 + 0x10, 4, 0x21d370);
    for (const auto& row : {std::array<std::uint32_t,4>{0x4db660,0x157d90,0x222750,0x21d580},
                           std::array<std::uint32_t,4>{0x4db640,0x21da00,0x222640,0x21d4d0},
                           std::array<std::uint32_t,4>{0x4db620,0x21d990,0x222530,0x21d420}}) {
        m.write(row[0]+8,4,row[1]);m.write(row[0]+12,4,row[2]);m.write(row[0]+16,4,row[3]);
    }
    for (const auto& row : {std::array<std::uint32_t,5>{0x4dcc30,0x188070,0x2708c0,0x26f360,0x26ed40},
                           std::array<std::uint32_t,5>{0x4dcc50,0x252610,0x2709d0,0x26f570,0x26ed80},
                           std::array<std::uint32_t,5>{0x4dcc70,0x1a0780,0x270ae0,0x26f7a0,0x26ee00},
                           std::array<std::uint32_t,5>{0x4dcc90,0x16dab0,0x270c00,0x26f9e0,0x26ef20},
                           std::array<std::uint32_t,5>{0x4dccb0,0x152b10,0x270d20,0x26fc80,0x26ef60},
                           std::array<std::uint32_t,5>{0x4dccd0,0x152b80,0x270e40,0x26ff60,0x26efa0},
                           std::array<std::uint32_t,5>{0x4dccf0,0x14f910,0x270f60,0x270180,0x26f090},
                           std::array<std::uint32_t,5>{0x4dcd10,0x16f160,0x271070,0x270330,0x26f0c0},
                           std::array<std::uint32_t,5>{0x4dcd30,0x16f260,0x271170,0x270500,0x26f100}}) {
        for(unsigned offset:{0U,4U,0x18U,0x1cU})m.write(row[0]+offset,4,0);
        for(unsigned slot=1;slot<5;++slot)m.write(row[0]+4+slot*4,4,row[slot]);
    }
    // 134x3c: nMSGGAME::cGeneratorDataMessage's vtable 0x004db5e0 (Generator_2.c D_004DB5E0: +8 the destructor
    // 0021c940, +0xc the clone 0021c830, +0x10 the serialiser 0021d110; .data).
    m.write(0x4db5e0 + 0x8, 4, 0x21c940);
    m.write(0x4db5e0 + 0xc, 4, 0x21c830);
    m.write(0x4db5e0 + 0x10, 4, 0x21d110);
    // 132ln5h14: the despawn message vtable 0x004de260 (+8 the destructor 00220350, +0xc the clone 002d15c0, +0x10
    // the serialiser 002d1790; .data).
    m.write(0x4de260 + 0x8, 4, 0x220350);
    m.write(0x4de260 + 0xc, 4, 0x2d15c0);
    m.write(0x4de260 + 0x10, 4, 0x2d1790);
    m.write(0x4de510 + 8, 4, 0x1606c0);
    m.write(0x4de510 + 0xc, 4, 0x2d7780);
    m.write(0x4de510 + 0x10, 4, 0x2d79d0);
    m.write(0x4de510 + 0x14, 4, 0x3c8c60);
    // 132ln5h14c: the health message vtable 0x004e0ee0 (+8 the destructor 003cc670, +0xc the clone 00431960, +0x10
    // the serialiser 00431bc0; .data).
    m.write(0x4e0ee0 + 0x8, 4, 0x3cc670);
    m.write(0x4e0ee0 + 0xc, 4, 0x431960);
    m.write(0x4e0ee0 + 0x10, 4, 0x431bc0);
    // 134lt16: cNetActivateAndControlMsg 0x004e0ea0 (+8 the destructor 0042ca40, +0xc the clone 0042caa0, +0x10 the
    // serialiser 0042cc40; .data, NetActivateAndControlMsg.c's D_004E0EA0).
    m.write(0x4e0ea0 + 0x8, 4, 0x42ca40);
    m.write(0x4e0ea0 + 0xc, 4, 0x42caa0);
    m.write(0x4e0ea0 + 0x10, 4, 0x42cc40);
    // 134eq1: the NetPlayGameMsg vtable 0x004e0ec0 (+8 the destructor 00429ba0, +0xc the clone 00431750, +0x10 the
    // serialiser 00431900; .data, DME_5.c's D_004E0EC0).
    m.write(0x4e0ec0 + 0x8, 4, 0x429ba0);
    m.write(0x4e0ec0 + 0xc, 4, 0x431750);
    m.write(0x4e0ec0 + 0x10, 4, 0x431900);
    // 132ln5h14c: the damage message MSGLIB_DAMAGE_REQUEST vtable 0x004e08a0 (+8 the destructor 001880e0, +0xc the
    // clone 00407f40, +0x10 the serialiser 004083d0; .data). PORT-ONLY: the damage virtual +0x100 (003ccb00) of the
    // objects 004081e0 reaches (the players, the remote humans, the NPC blocks, the proxy) is kFnDamage (the play's).
    m.write(0x4e08a0 + 0x8, 4, 0x1880e0);
    m.write(0x4e08a0 + 0xc, 4, 0x407f40);
    m.write(0x4e08a0 + 0x10, 4, 0x4083d0);
    // 132ln5h14c: the death action vtable 0x004e01e0 (+8 the destructor 00184eb0, +0xc the clone 003e7370, +0x10 the
    // serialiser 003e6270; .data).
    m.write(0x4e01e0 + 0x8, 4, 0x184eb0);
    m.write(0x4e01e0 + 0xc, 4, 0x3e7370);
    m.write(0x4e01e0 + 0x10, 4, 0x3e6270);
    m.write(0x4da690 + 0x100, 4, kFnDamage);
    m.write(kHumanVtable + 0x100, 4, kFnDamage);
    m.write(kProxyVtable + 0x100, 4, kFnDamage);
    m.write(kGeneratorVtable + 0x18, 4, 0x222870);
    for (const auto& [vtable, entries] : {std::pair{0x4d9380U, std::array<std::uint32_t, 5>{0x12f370, 0x15b7e0, 0x1535d0, 0x1489c0, 0x157a40}},
                                          std::pair{0x4de2a0U, std::array<std::uint32_t, 5>{0x2d2a90, 0x2d2aa0, 0x2d2b20, 0x2d2a80, 0x157a40}}}) {
        m.write(vtable + 0x54, 4, entries[0]);
        m.write(vtable + 0x58, 4, entries[1]);
        m.write(vtable + 0x5c, 4, entries[2]);
        m.write(vtable + 0x88, 4, entries[3]);
        m.write(vtable + 0x44, 4, entries[4]);
        // 134lt11: the transfer slots (.data): +50 0015b820, +90 00158350, +98 0015b810.
        m.write(vtable + 0x50, 4, 0x15b820);
        m.write(vtable + 0x90, 4, 0x158350);
        m.write(vtable + 0x98, 4, 0x15b810);
    }
    m.write(0x4d9380 + 0x68, 4, 0x15b800);
    m.write(0x4d9380 + 0x9c, 4, 0x15b850);   // the AI's apply_message: nothing
    m.write(0x4de2a0 + 0x9c, 4, 0x2d29c0);   // the cNetNPC's: 002d29c0
    m.write(0x4de2a0 + 0x68, 4, 0x2d5ea0);
    // 134lt11: the cNetCopyMsg vtable 0x004de110 (+8 the destructor 002c5460, +0xc the clone 002c54c0, +0x10 the
    // serialiser 002c5c80; .data).
    m.write(0x4de110 + 0x8, 4, 0x2c5460);
    m.write(0x4de110 + 0xc, 4, 0x2c54c0);
    m.write(0x4de110 + 0x10, 4, 0x2c5c80);
    // 134lt13: the cNetTransferRecvMsg vtable 0x004e1160 (+8 the destructor 0042ced0, +0xc the clone 0043ff70, +0x10
    // the serialiser 00440160; func_0042CE10.c's D_004E1160).
    m.write(0x4e1160 + 0x8, 4, 0x42ced0);
    m.write(0x4e1160 + 0xc, 4, 0x43ff70);
    m.write(0x4e1160 + 0x10, 4, 0x440160);
    // 134lt13: the slots the transfer reaches (.data): the human's +60 001b5190 and +7c 00184cd0 (lbu +3598); both NPC
    // controllers' +c8 Activate(int) 00157940 and +f0 cNPC_GetClosestPlayer 0014afd0.
    m.write(0x4da690 + 0x60, 4, 0x1b5190);
    m.write(0x4da690 + 0x7c, 4, 0x184cd0);
    for (const auto vtable : {0x4d9380U, 0x4de2a0U}) {
        m.write(vtable + 0xc8, 4, 0x157940);
        m.write(vtable + 0xc0, 4, 0x157510);
        m.write(vtable + 0xc4, 4, 0x1577b0);
        m.write(vtable + 0xf0, 4, 0x14afd0);
    }
    // 134lt13: npc.cc's enabled list 0x004ea1b0 (static construction: empty, the header +4 linked to itself).
    m.write(0x4ea1b0, 4, 0);
    m.write(0x4ea1b4, 4, 0x4ea1b4);
    m.write(0x4ea1b8, 4, 0x4ea1b4);
}

// 134lt13 (the header): 0015a440's network half on the NPC's block.
void LanNetCore::npc_critical_net_0015a440(std::uint32_t c, float dt) {
    auto& m = memory_;
    if (pump_.joinable()) throw std::runtime_error("LAN 0015a440 during the background load pump");
    if (!npc_blocks_.contains(c)) return;   // PORT-ONLY: an NPC the network layer never registered has no block
    const auto block = npc_block(c);
    const auto controller = m.read(block + 0x58);
    if (!controller) return;
    const auto copies = m.read(0x5826e0), deactivates = transfer_requests_;
    const auto caller = sp_;
    sp_ -= 0x480;
    try {
        omega::npc_critical_net_0015a440(m, *this, controller, dt, caller);
    } catch (...) {
        sp_ = caller;
        throw;
    }
    sp_ = caller;
    if (m.read(0x5826e0) != copies || transfer_requests_ != deactivates)
        log_.push_back("0015a440: NPC +c 0x" + hex8(c) + ": pending copies " + std::to_string(m.read(0x5826e0)) +
                       ", TransferRequests " + std::to_string(transfer_requests_));
}

// 134lt13 (the header): 00157940 on the NPC's controller.
void LanNetCore::npc_activate_00157940(std::uint32_t c, std::int32_t v) {
    auto& m = memory_;
    if (pump_.joinable()) throw std::runtime_error("LAN 00157940 during the background load pump");
    const auto controller = m.read(npc_block(c) + 0x58);
    if (!controller) unhosted(0x157940, "an NPC block without a controller");
    call(m, 0x157940, {controller, static_cast<std::uint32_t>(v)});
}

// 134lt14 (the header): 00157800 on the NPC's block.
void LanNetCore::npc_activate_00157800(std::uint32_t c, std::uint32_t gobj_key) {
    auto& m = memory_;
    if (pump_.joinable()) throw std::runtime_error("LAN 00157800 during the background load pump");
    const auto controller = m.read(npc_block(c) + 0x58);
    if (!controller) unhosted(0x157800, "an NPC block without a controller");
    const auto caller = sp_;
    sp_ -= 0x40;
    try {
        std::uint32_t gobj = 0;
        if (gobj_key) {
            m.write(sp_ + 0x30, 4, gobj_key);
            gobj = call(m, 0x40c540, {sp_ + 0x30});
            if (!gobj) unhosted(0x3cc820, "the Activate GOBJ 0x" + hex8(gobj_key) + " is no object here");
        }
        call(m, 0x157800, {controller, gobj});
        log_.push_back("00157800: NPC +c 0x" + hex8(c) + " Activate(gobj 0x" + hex8(gobj_key) + "): enabled mask 0x" +
                       hex8(npc_enabled_mask(c)));
    } catch (...) {
        sp_ = caller;
        throw;
    }
    sp_ = caller;
}

// 134lt17 (the header): 001577b0 on the NPC's block, reached from 001b3b60's DisableMsg branch through 001573d0.
bool LanNetCore::npc_deactivate_local_001577b0(std::uint32_t c, std::int32_t slot) {
    auto& m = memory_;
    if (pump_.joinable()) throw std::runtime_error("LAN 001577b0 during the background load pump");
    const auto controller = m.read(npc_block(c) + 0x58);
    if (!controller) unhosted(0x1577b0, "an NPC block without a controller");
    const auto before = npc_enabled_mask(c);
    const auto caller = sp_;
    sp_ -= 0x40;   // 001577b0's frame (0015b220 may allocate the 0x004ea1b0 item)
    bool none = false;
    try {
        none = omega::npc_deactivate_local_001577b0(m, *this, controller, static_cast<std::uint32_t>(slot));
    } catch (...) {
        sp_ = caller;
        throw;
    }
    sp_ = caller;
    log_.push_back("001577b0: NPC +c 0x" + hex8(c) + " DeactivateLocal(" + std::to_string(slot) + "): enabled mask 0x" +
                   hex8(before) + " -> 0x" + hex8(npc_enabled_mask(c)) + (none ? " (none left: +c0 00157510)" : ""));
    return none;
}
void LanNetCore::npc_set_enabled_0015b220(std::uint32_t c, std::int32_t bit, bool set) {
    auto& m = memory_;
    const auto controller = m.read(npc_block(c) + 0x58);
    if (!controller) unhosted(0x15b220, "an NPC block without a controller");
    call(m, 0x15b220, {controller, static_cast<std::uint32_t>(bit), set ? 1U : 0U});
}

// 134lt16 (the header): cHuman_InitHuman 001b5fe0's network part for an NPC (type 2, s2 0): a stack cNPCInfoObject
// (00436c00 .. 00436ba0) around cNPCInfoObject_Add(&+c, LocalId()) (00435f30); no SetOwner (type 1 only).
void LanNetCore::npc_info_add_001b5fe0(std::uint32_t c) {
    auto& m = memory_;
    if (!m.read(dme::kNetworkGame, 1)) return;
    const auto block = npc_block(c);
    const auto caller = sp_;
    sp_ -= 0x40;
    const auto obj = sp_ + 0x30;
    try {
        call(m, 0x436c00, {obj});
        if (m.read(0x494178) == 0xffffffffU) call(m, 0x2ebaf8, {0x494178, m.read(0x5721a8)});
        call(m, 0x435f30, {obj, block + 0xc, m.read(0x494178)});
        call(m, 0x436ba0, {obj, 0xffffffffU});
    } catch (...) {
        sp_ = caller;
        throw;
    }
    sp_ = caller;
    const auto b = npc_info_bytes(c);
    log_.push_back("001b5fe0: NPC +c 0x" + hex8(c) + " cNPCInfoObject_Add(client " + std::to_string(m.read(0x494178)) + "): " +
                   (b ? "entry, owner " + std::to_string(b->owner)
                      : std::string(m.read(0x582780, 1) ? "queued (blocks released)" : "no entry")));
}

bool LanNetCore::npc_active_on_remote_004340c0(std::uint32_t c) {
    return call(memory_, 0x4340c0, {0, npc_block(c) + 0xc}) != 0;
}

std::int32_t LanNetCore::npc_info_owner_00434440(std::uint32_t key){
    if(pump_.joinable())throw std::runtime_error("001573d0 NPC info owner lookup during background load pump");
    auto& m=memory_;const auto caller=sp_;sp_-=0x40;
    const auto info=sp_+0x30,id=sp_+0x34;
    try{
        m.write(id,4,key);call(m,0x436c00,{info});
        const auto owner=call(m,0x434440,{info,id});
        call(m,0x436ba0,{info,0xffffffffU});sp_=caller;
        return std::bit_cast<std::int32_t>(owner);
    }catch(...){sp_=caller;throw;}
}
std::optional<LanNetCore::NpcInfoBytes> LanNetCore::npc_info_bytes(std::uint32_t c) {
    auto& m = memory_;
    const auto found = call(m, 0x4361c0, {npc_block(c) + 0xc, 0});
    if (!found) return std::nullopt;
    NpcInfoBytes b;
    b.owner = static_cast<std::uint8_t>(m.read(found + 4, 1));
    b.previous = static_cast<std::uint8_t>(m.read(found + 5, 1));
    for (std::uint32_t s = 0; s < 4; ++s) {
        b.active[s] = static_cast<std::uint8_t>(m.read(found + 6 + s, 1));
        b.in_terrain[s] = static_cast<std::uint8_t>(m.read(found + 0xa + s, 1));
    }
    return b;
}

std::uint32_t LanNetCore::npc_enabled_mask(std::uint32_t c) const {
    const auto item = npc_enabled_item(memory_, c);
    return item ? memory_.read(item + 4) : 0U;
}
float LanNetCore::npc_enabled_timer(std::uint32_t c) const {
    const auto item = npc_enabled_item(memory_, c);
    return item ? std::bit_cast<float>(memory_.read(item + 8)) : 0.0F;
}
bool LanNetCore::npc_enabled_listed(std::uint32_t c) const { return npc_enabled_item(memory_, c) != 0; }
std::uint32_t LanNetCore::pending_copies() const { return memory_.read(0x5826e0); }

std::uint32_t LanNetCore::local_player_key() const {
    return (static_cast<std::uint32_t>(dme_->local_index()) + 1) << 24 | kLocalPlayerId;
}

void LanNetCore::bind_backpack(std::uint32_t id, std::uint16_t owner, std::uint32_t address) {
    const auto binding = std::pair{owner, address};
    const auto [it, inserted] = backpack_bindings_.emplace(id, binding);
    if (!inserted && it->second != binding)
        throw std::runtime_error("LanNetCore: conflicting NetMap backpack binding 0x" + hex8(id));
    // A preceding type-0 receive already minted the native target's token.
    // A locally constructed backpack has no such pending create.
    if(!backpack_target_tokens_.contains(id))backpack_target_tokens_[id]=++next_backpack_target_token_;
}

void LanNetCore::unbind_backpack(std::uint32_t id, std::uint32_t address) {
    const auto it=backpack_bindings_.find(id);
    if(it!=backpack_bindings_.end()&&it->second.second==address){
        backpack_bindings_.erase(it);
        backpack_target_tokens_.erase(id);
    }
}

bool LanNetCore::backpack_notice_target_current(const RemoteBackpackScriptNotice& n) const {
    if(!n.target_token)return false;
    const auto found=backpack_target_tokens_.find(n.target_key);
    return found!=backpack_target_tokens_.end()&&found->second==n.target_token;
}

void LanNetCore::send_backpack_script_notice(std::uint8_t inner_id,std::uint32_t target_key,
        std::uint32_t who_key,std::int32_t a,std::int32_t b,bool to_host) {
    if(inner_id!=17&&inner_id!=18)
        throw std::runtime_error("backpack script notice: expected generic ID 17 or 18");
    if(pump_.joinable())
        throw std::runtime_error("LAN backpack notice send during background load pump; defer until stop_load_pump");
    auto& m=memory_;
    // 003fb020 tests target > -1 before the low-level send. A population
    // INV crate has +10=-1 and may still queue its host-local script event.
    if(std::bit_cast<std::int32_t>(target_key)<0||!m.read(dme::kNetworkGame,1)||!m.read(dme::kInLevel,1))return;
    const auto envelope=m.read(0x5061c8);
    const auto id=m.read(inner_id==17?0x4f7eb0:0x4f7ef0);
    if(!envelope||id!=inner_id)unhosted(inner_id==17?0x2589e0:0x258600,"backpack notice registration unavailable");
    const auto caller=sp_;
    sp_-=0x80;
    const auto packet=sp_+0x20;
    try {
        m.write(packet,4,call(m,0x42b1a0,{0})<<2);
        m.write(packet+4,4,target_key);
        m.write(packet+8,2,12);
        m.write(packet+0xa,2,id);
        m.write(packet+0xc,4,who_key);
        m.write(packet+0x10,4,static_cast<std::uint32_t>(a));
        m.write(packet+0x14,4,static_cast<std::uint32_t>(b));
        // 003fb020 resolves the flag-2 message's final peer to the current
        // session host. cInventoryMsg's ctor sets +1c=0x40; crate leaves 0.
        call(m,0x3fad50,{envelope,24,packet,to_host?session_host_client():0xffffffffU,
                          inner_id==18?0x40U:0U});
    } catch (...) {sp_=caller;throw;}
    sp_=caller;
}

bool LanNetCore::backpack_notice_who_current(const RemoteBackpackScriptNotice& n) const {
    if(n.who_key==0xffffffffU)return false;
    if(n.who_token)return shock_target_token(n.who_key)==n.who_token;
    return n.who_gobj_generation&&melee_gobj_generation_&&
           melee_gobj_generation_(n.who_key)==n.who_gobj_generation;
}

void LanNetCore::send_backpack(std::uint8_t type, std::uint8_t owner, std::uint32_t id, std::uint32_t target,
                               std::uint16_t recipient, const std::vector<std::uint8_t>& contents) {
    if (!dme_->original_wire()) {
        dme_->send_backpack(type, owner, id, target, recipient, contents);
        return;
    }
    // 00281b40 writes type, owner, ID, then cBackpack_Pack only for 0/3.
    const bool packed = type == 0 || type == 3;
    if (type > 5 || packed != !contents.empty() || contents.size() > LanDme::kBackpackContentsMax)
        throw std::runtime_error("cNetBackpackMsg: invalid type or packed contents");
    if (pump_.joinable())
        throw std::runtime_error("LAN backpack send during background load pump; defer until stop_load_pump");
    auto& m = memory_;
    if (!m.read(dme::kNetworkGame, 1) || !m.read(dme::kInLevel, 1)) return;
    const auto envelope = m.read(0x5061c8), inner_id = m.read(0x5061b8);
    if (!envelope || inner_id != 22) unhosted(0x281b40, "the cNetBackpackMsg registration is unavailable");
    const auto caller = sp_;
    sp_ -= 0x200;
    const auto packet = sp_ + 0x20;
    try {
        m.write(packet, 4, call(m, 0x42b1a0, {0}) << 2);
        m.write(packet + 4, 4, target);
        m.write(packet + 8, 2, static_cast<std::uint32_t>(6 + contents.size()));
        m.write(packet + 0xa, 2, inner_id);
        m.write(packet + 0xc, 1, type);
        m.write(packet + 0xd, 1, owner);
        m.write(packet + 0xe, 4, id);
        for (std::size_t i = 0; i < contents.size(); ++i) m.write(packet + 0x12 + static_cast<std::uint32_t>(i), 1, contents[i]);
        call(m, 0x3fad50, {envelope, static_cast<std::uint32_t>(18 + contents.size()), packet,
                            recipient == kLanAll ? 0xffffffffU : recipient, 0x40U});
    } catch (...) { sp_ = caller; throw; }
    sp_ = caller;
}

std::vector<LanNetCore::RemoteBackpack> LanNetCore::take_remote_backpacks() {
    if (pump_.joinable())
        throw std::runtime_error("LAN backpack access during background load pump; defer until stop_load_pump");
    auto out = dme_->take_backpacks();
    out.insert(out.end(), std::make_move_iterator(retail_backpacks_.begin()),
               std::make_move_iterator(retail_backpacks_.end()));
    retail_backpacks_.clear();
    std::erase_if(remote_backpack_events_,[](const RemoteBackpackEvent& e){return e.backpack.has_value();});
    pending_backpack_creates_.clear();
    return out;
}

std::vector<LanNetCore::RemoteBackpackEvent> LanNetCore::take_backpack_events() {
    if(pump_.joinable())throw std::runtime_error("LAN backpack event access during background load pump");
    std::vector<RemoteBackpackEvent> out;
    for(auto& b:dme_->take_backpacks())out.push_back({std::move(b),std::nullopt});
    out.insert(out.end(),std::make_move_iterator(remote_backpack_events_.begin()),
               std::make_move_iterator(remote_backpack_events_.end()));
    remote_backpack_events_.clear();
    retail_backpacks_.clear();
    pending_backpack_creates_.clear();
    return out;
}

void LanNetCore::require_objective_main_thread() const {
    if (pump_.joinable())
        throw std::runtime_error("LAN objective access during background load pump; defer until stop_load_pump");
}

void LanNetCore::register_objective(std::uint32_t local_script_id) {
    require_objective_main_thread();
    if (!local_script_id) unhosted(0x229900, "an objective with script ID zero");
    if (objective_bindings_.contains(local_script_id))
        unhosted(0x229900, "an objective registered twice (" + std::to_string(local_script_id) + ")");
    // 0040c240: one category counter, incremented by each objective constructor.
    // The original wraps and searches visible GOBJs; this bounded port arena cannot
    // host that many, so fail explicitly before inventing a wrap search.
    if (objective_counter_ == 0xffffU) unhosted(0x40c240, "objective network key counter wrapped");
    ++objective_counter_;
    const auto key = 0x00f60000U | objective_counter_;
    const auto block = next_objective_block_;
    if (block + 0x40 > kNpcBlocks) unhosted(0x229900, "more objectives than the port's blocks hold");
    next_objective_block_ += 0x40;
    auto& m = memory_;
    for (std::uint32_t k = 0; k < 0x40; k += 4) m.write(block + k, 4, 0);
    m.write(block, 4, 0x4db7d0);
    m.write(block + 0xc, 4, key);
    m.write(block + 0x10, 4, key);
    // cSystem_ctor enables the objective; 00229900 clears it on a client.
    m.write(block + 0x14, 1, transport_.is_host() ? 1 : 0);
    // 00229900 calls Activate before assigning the key, then explicitly
    // clears active on a client. No constructor activation packet is sent.
    m.write(block + 0x25, 1, transport_.is_host() ? 1 : 0);
    // cNetObj_AddSystem (00229900) is represented by the existing NetMap object slot.
    // NetObjId: a client binds to the peer-to-peer host, not its local slot.
    call(m, 0x3fb650, {key, transport_.is_host() ? dme_->local_index() : session_host(), block});
    objective_bindings_.emplace(local_script_id, std::pair{key, block});
}

void LanNetCore::register_network_npc_hotbox(std::uint32_t public_id) {
    require_objective_main_thread();
    if (!public_id || npc_hotbox_blocks_.contains(public_id) || call(memory_, 0x3fbb10, {public_id}))
        unhosted(0x170360, "a duplicate or zero received NPC hotbox ID (0x" + hex8(public_id) + ")");
    if (next_npc_hotbox_block_ + kNpcHotboxBlockSize > 0x2500000)
        unhosted(0x170360, "more received NPC hotboxes than the port's blocks hold");
    const auto block = next_npc_hotbox_block_;
    next_npc_hotbox_block_ += kNpcHotboxBlockSize;
    auto& m = memory_;
    for (std::uint32_t k = 0; k < kNpcHotboxBlockSize; k += 4) m.write(block + k, 4, 0);
    m.write(block + 0xc, 4, public_id);
    m.write(block + 0x10, 4, public_id);
    m.write(block + 0x90, 4, 3);
    call(m, 0x3fb650, {public_id, transport_.is_host() ? dme_->local_index() : session_host(), block});
    npc_hotbox_blocks_.emplace(public_id, block);
}

void LanNetCore::unregister_objective(std::uint32_t local_script_id) {
    require_objective_main_thread();
    const auto found = objective_bindings_.find(local_script_id);
    if (found == objective_bindings_.end()) return;
    if (const auto object = call(memory_, 0x3fbb10, {found->second.first}))
        memory_.write(object, 4, 0); // stale packets now fail the original's receiver lookup
    objective_bindings_.erase(found);
}

std::uint32_t LanNetCore::objective_network_key(std::uint32_t local_script_id) const {
    require_objective_main_thread();
    const auto found = objective_bindings_.find(local_script_id);
    return found == objective_bindings_.end() ? 0U : found->second.first;
}

void LanNetCore::send_objective_outcome(std::uint32_t local_script_id, bool success) {
    require_objective_main_thread();
    const auto found = objective_bindings_.find(local_script_id);
    if (found == objective_bindings_.end())
        unhosted(0x225fa0, "an outcome for an objective without a category-0xF6 key");
    if (!memory_.read(dme::kNetworkGame, 1)) return;
    auto& m = memory_;
    const auto caller = sp_;
    sp_ -= 0x100;
    const auto msg = sp_ + 0x40;
    try {
        // 00225fa0 / 002260f0: cNetObjectiveMsg, action 1 / 0, stage -1,
        // flags 4 (all peers), reliable ordered 0x40. The source path uses 003c9420
        // to clone and then reaches the same 003fb020 generic sender; the port has
        // no local objective message queue, so the script host applies locally.
        call(m, 0x3c9e30, {msg, 0x51f0b0});
        m.write(msg, 4, 0x4de4f0);
        m.write(msg + 0x1c, 4, 0x40);
        m.write(msg + 0x20, 1, 4);
        m.write(msg + 0x2c, 1, success ? 1 : 0);
        m.write(msg + 0x30, 4, 0xffffffffU);
        // Succeed/Fail leave +0x34/name uninitialised in the original stack
        // object. They are unused for actions 0/1; use deterministic padding.
        m.write(msg + 0x34, 4, 0);
        for (std::uint32_t i = 0; i < 16; ++i) m.write(msg + 0x38 + i, 1, 0);
        call(m, 0x3fb020, {found->second.first, msg, 0xffffffffU, 0xffffffffU});
        m.write(msg, 4, 0x4de4f0);
        call(m, 0x3c9d60, {msg, 0});
    } catch (...) {
        sp_ = caller;
        throw;
    }
    sp_ = caller;
    if (m.read(dme::kInLevel, 1)) ++objective_sent_;
}

std::uint32_t LanNetCore::receive_objective_message(std::uint32_t data) {
    auto& m = memory_;
    if (!m.read(dme::kBusy, 1)) m.write(dme::kBusy, 1, 1);
    try {
        if (m.read(dme::kInLevel, 1)) {
            // 002d7620 copies every field into cNetObjectiveMsg before looking up
            // d->id in cNetObj. The port queues the outcome for the script host.
            const auto key = m.read(data + 4);
            if (const auto object = call(m, 0x3fbb10, {key}); object && m.read(object)) {
                const auto found = std::find_if(objective_bindings_.begin(), objective_bindings_.end(),
                                                [key](const auto& b) { return b.second.first == key; });
                if (found == objective_bindings_.end())
                    unhosted(0x225cf0, "a known objective-manager packet action outside the implemented outcome bridge");
                const auto action = m.read(data + 8, 1);
                if (action != 0 && action != 1)
                    unhosted(0x228e10, "an objective message action outside Fail / Succeed");
                RemoteObjectiveOutcome outcome;
                outcome.local_script_id = found->first;
                outcome.success = action == 1;
                outcome.network_key = key;
                outcome.timestamp = m.read(data);
                outcome.stage = static_cast<std::int32_t>(m.read(data + 0xc));
                outcome.value = static_cast<std::int32_t>(m.read(data + 0x10));
                for (std::uint32_t i = 0; i < 16; ++i)
                    outcome.name[i] = static_cast<std::uint8_t>(m.read(data + 0x14 + i, 1));
                objective_outcomes_.push_back(outcome);
                ++objective_received_;
            }
        }
    } catch (...) {
        m.write(dme::kBusy, 1, 0);
        throw;
    }
    m.write(dme::kBusy, 1, 0);
    return 0x24;
}

std::vector<LanNetCore::RemoteObjectiveOutcome> LanNetCore::take_objective_outcomes() {
    require_objective_main_thread();
    std::vector<RemoteObjectiveOutcome> out;
    out.swap(objective_outcomes_);
    return out;
}

bool LanNetCore::objective_network_active(std::uint32_t local_script_id) const {
    require_objective_main_thread();
    const auto found = objective_bindings_.find(local_script_id);
    if (found == objective_bindings_.end()) return false;
    return memory_.read(found->second.second + 0x25, 1) != 0;
}

void LanNetCore::send_objective_active(std::uint32_t local_script_id, bool active) {
    require_objective_main_thread();
    const auto found = objective_bindings_.find(local_script_id);
    if (found == objective_bindings_.end())
        unhosted(active ? 0x229000 : 0x229100, "an activation for an objective without a category-0xF6 key");
    auto& m = memory_;
    m.write(found->second.second + 0x25, 1, active ? 1 : 0);
    if (!m.read(dme::kNetworkGame, 1) || !m.read(dme::kInLevel, 1)) return;
    const auto caller = sp_;
    sp_ -= 0x100;
    const auto msg = sp_ + 0x40;
    try {
        call(m, 0x3c9e30, {msg, active ? 0x572188U : 0x572198U});
        m.write(msg, 4, active ? 0x4e0e60U : 0x4e0e80U);
        if (active) {
            // 00229000: the value -1 makes 00428ef0 call only the object's
            // virtual +0x20; +0x28 is state 0, +0x1c reliable ordered.
            m.write(msg + 0x1c, 4, 0x40);
            m.write(msg + 0x24, 4, 0xffffffffU);
            m.write(msg + 0x28, 1, 0);
        }
        // 00428fd0 / 00429200 both swap the target key and message, then
        // call the generic sender with -1 for recipient and mode.
        call(m, 0x3fb020, {found->second.first, msg, 0xffffffffU, 0xffffffffU});
        m.write(msg, 4, active ? 0x4e0e60U : 0x4e0e80U);
        call(m, 0x3c9d60, {msg, 0});
    } catch (...) {
        sp_ = caller;
        throw;
    }
    sp_ = caller;
    ++objective_active_sent_;
}

std::uint32_t LanNetCore::receive_system_active(std::uint32_t data, bool active) {
    const auto available = dme_->incoming_message_remaining();
    if (available != 0xffffffffU && available < (active ? 0x10U : 8U))
        unhosted(active ? 0x428ef0 : 0x429190, "a truncated system activation message");
    auto& m = memory_;
    struct ReceiveHost final : LevelLoadHost {
        LanNetCore& core;
        bool active;
        ReceiveHost(LanNetCore& c, bool a) : core(c), active(a) {}
        std::uint32_t call(LevelLoadMemory& memory, std::uint32_t address,
                           std::initializer_list<std::uint32_t> args) override {
            if (address == 0x40c540) return core.lookup_gobj(memory.read(*args.begin()), false);
            if (!address)
                unhosted(active ? 0x428ef0 : 0x429190, "an object's activation virtual without a live lifecycle receiver");
            return core.call(memory, address, args);
        }
    } host(*this, active);
    Frame frame(sp_);
    return active ? activate_message_receive_00428ef0(m, host, data, frame.caller)
                  : deactivate_message_receive_00429190(m, host, data);
}

std::uint32_t LanNetCore::receive_system_enabled(std::uint32_t data, bool enabled) {
    const auto available = dme_->incoming_message_remaining();
    if (available != 0xffffffffU && available < 12)
        unhosted(enabled ? 0x3ff8b0 : 0x3ff5d0, "a truncated system enable/disable message");
    Frame frame(sp_);
    ++generator_received_;
    return enabled ? enable_message_receive_003ff8b0(memory_, *this, data)
                   : disable_message_receive_003ff5d0(memory_, *this, data);
}

std::uint32_t LanNetCore::lookup_gobj(std::uint32_t id, bool allow_transform) {
    // Receive adapters must use the same original root/scope membership as
    // direct 0040c540 calls when an actual object manager is installed.
    if (original_object_scopes_.contains(memory_.read(0x571740))) {
        Frame frame(sp_, 0x80);
        const auto key = sp_ + 0x40;
        memory_.write(key, 4, id);
        return object_manager_lookup_id_0040c540(memory_, *this, key, sp_);
    }
    if (id == 0 || id == 0xffffffffU) return 0;
    if (id == local_player_key()) return kLocalPlayer;
    for (const auto& [key, human] : remote_keys_)
        if (key == id) return human;
    // Traversal retirement removes GOBJ visibility before NetMap destruction.
    if (const auto gen = npc_generators_.find(id); gen != npc_generators_.end() && gen->second &&
        spawned_npc_visibility_ && !spawned_npc_visibility_(id, shock_target_token(id))) return 0;
    if (const auto npc = npc_blocks_.find(id); npc != npc_blocks_.end()) return npc->second;
    if (const auto gen = generator_blocks_.find(id); gen != generator_blocks_.end()) return gen->second;
    if (const auto particle = particle_blocks_.find(id); particle != particle_blocks_.end()) return particle->second;
    if (id >> 24) return 0;
    if (floor_lookup_) {
        if (const auto transform = floor_lookup_(id)) {
            if (!allow_transform)
                unhosted(0x428ef0, "a placed GOB activation without the live VUM/Pathed resource lifecycle adapter");
            return floor_gob(id, *transform);
        }
    }
    // 0040c540 cannot invent a GOBJ for an absent registry entry. Transform
    // projections above require an explicitly supplied live floor transform.
    return 0;
}

std::vector<LanNetCore::RemoteObjectiveActive> LanNetCore::take_objective_actives() {
    require_objective_main_thread();
    std::vector<RemoteObjectiveActive> out;
    out.swap(objective_actives_);
    return out;
}

void LanNetCore::send_global_timer(float end, std::string_view label_key) {
    if (pump_.joinable())
        throw std::runtime_error("LAN global timer send during background load pump; defer until stop_load_pump");
    if (label_key.size() > 15)
        throw std::runtime_error("LAN global timer: localization key exceeds cNetTimerMsg's 16-byte buffer");
    auto& m = memory_;
    if (!m.read(dme::kNetworkGame, 1) || !m.read(dme::kInLevel, 1) || !transport_.is_host()) return;
    const auto type = m.read(0x5061c8);  // 002824d0's generic category-2 envelope
    const auto id = m.read(0x4f7dc8);    // StaticInit_hud: cNetTimerMsg
    if (!type || id != 16 || m.read(0x5061d8) != 34)
        unhosted(0x245560, "the cNetTimerMsg registrations are unavailable");
    const auto caller = sp_;
    sp_ -= 0x100;
    const auto packet = sp_ + 0x20;
    try {
        const auto text_bytes = static_cast<std::uint32_t>(label_key.size() + 1);
        const auto inner_size = 6U + text_bytes;
        // 002823e0's generic header, followed by 002467d0's exact payload:
        // raw float bits, u16 strlen+1, then the key including its NUL.
        m.write(packet, 4, call(m, 0x42b1a0, {0}) << 2);
        m.write(packet + 4, 4, local_player_key());
        m.write(packet + 8, 2, inner_size);
        m.write(packet + 0xa, 2, id);
        m.write(packet + 0xc, 4, std::bit_cast<std::uint32_t>(end));
        m.write(packet + 0x10, 2, text_bytes);
        for (std::size_t i = 0; i < label_key.size(); ++i)
            m.write(packet + 0x12 + static_cast<std::uint32_t>(i), 1,
                    static_cast<std::uint8_t>(label_key[i]));
        m.write(packet + 0x12 + static_cast<std::uint32_t>(label_key.size()), 1, 0);
        if (call(m, 0x3fad50, {type, inner_size + 0xc, packet, 0xffffffffU, 0x40U}))
            ++global_timers_sent_;
    } catch (...) {
        sp_ = caller;
        throw;
    }
    sp_ = caller;
}

std::vector<LanNetCore::RemoteGlobalTimer> LanNetCore::take_global_timers() {
    if (pump_.joinable())
        throw std::runtime_error("LAN global timer access during background load pump; defer until stop_load_pump");
    std::vector<RemoteGlobalTimer> out;
    out.swap(global_timers_);
    return out;
}

void LanNetCore::send_personal_timer(std::uint16_t recipient, std::uint32_t target_key, float seconds,
                                    std::int32_t localization_key) {
    if (pump_.joinable())
        throw std::runtime_error("LAN personal timer send during background load pump; defer until stop_load_pump");
    auto& m = memory_;
    if (!m.read(dme::kNetworkGame, 1) || !m.read(dme::kInLevel, 1)) return;
    const auto type = m.read(0x5061c8);
    const auto id = m.read(0x4f8588);
    if (!type || id != 19) unhosted(0x267860, "the cNetLocalTimerMsg registration is unavailable");
    const auto caller = sp_;
    sp_ -= 0x200;
    const auto msg=sp_+0x20,packet=sp_+0x60,type_out=sp_+0x1c;
    std::uint32_t clone=0;
    try {
        call(m,0x3c9e30,{msg,0x4f8580});
        m.write(msg,4,0x4dcb90);m.write(msg+0x20,1,8);m.write(msg+0x1c,4,0x40);
        m.write(msg+0x24,4,std::bit_cast<std::uint32_t>(seconds));
        m.write(msg+0x28,4,static_cast<std::uint32_t>(localization_key));
        clone=call(m,0x2699f0,{msg});
        if(clone){
            const auto size=call(m,0x2823e0,{clone,target_key,type_out,0,0,0x10c,packet});
            if(size!=20||m.read(type_out)!=type)unhosted(0x2823e0,"personal timer packing failed");
            if(call(m,0x3fad50,{type,size,packet,recipient,0x40U}))++personal_timers_sent_;
            const auto released=clone;clone=0;release_queued_message(released);
        }
        call(m,0x267980,{msg,0});
    } catch (...) {
        if(clone)release_queued_message(clone);
        call(m,0x267980,{msg,0});
        sp_ = caller;
        throw;
    }
    sp_ = caller;
}

void LanNetCore::route_received_personal_timer(std::uint32_t key,float seconds,
        const std::function<void()>& start_local,const std::function<std::int32_t()>& label_index){
    if(pump_.joinable())throw std::logic_error("Personal timer routing during background load pump");
    auto& m=memory_;
    const auto entry=net_map_field_001bb080(m,key),target=entry?m.read(entry):0;
    if(!target)unhosted(0x2679f0,"a personal timer without a mapped target");
    const auto controller=m.read(target+0x58);
    if(!controller||!call(m,m.read(m.read(controller)+0x54),{controller}))return;
    if(m.read(target+0x14,1)){start_local();return;}
    Frame frame(sp_,0x80);const auto msg=sp_+0x20;
    call(m,0x3c9e30,{msg,0x4f8580});m.write(msg,4,0x4dcb90);
    try{
        m.write(msg+0x24,4,std::bit_cast<std::uint32_t>(seconds));
        m.write(msg+0x28,4,static_cast<std::uint32_t>(label_index()));
        m.write(msg+0x20,1,8);m.write(msg+0x1c,4,0x40);
        call(m,0x3c9420,{msg,target,0});
    }catch(...){call(m,0x267980,{msg,0});throw;}
    call(m,0x267980,{msg,0});
}

std::vector<LanNetCore::RemotePersonalTimer> LanNetCore::take_personal_timers() {
    if (pump_.joinable())
        throw std::runtime_error("LAN personal timer access during background load pump; defer until stop_load_pump");
    std::vector<RemotePersonalTimer> out;
    out.swap(personal_timers_);
    return out;
}

void LanNetCore::send_client_interact(bool clear, std::uint32_t recipient,
                                      std::int32_t localization_index, std::uint8_t button) {
    if (pump_.joinable())
        throw std::runtime_error("LAN client interact send during background load pump; defer until stop_load_pump");
    auto& m = memory_;
    if (!m.read(dme::kNetworkGame, 1) || !m.read(dme::kInLevel, 1)) return;
    const auto envelope = m.read(0x5061c8);
    const auto id = m.read(clear ? 0x586178 : 0x586160);
    if (!envelope || id != (clear ? 31U : 30U))
        unhosted(clear ? 0x45eb70 : 0x45ebc0, "the client interact message registration is unavailable");
    const auto caller = sp_;
    sp_ -= 0x80;
    const auto packet = sp_ + 0x20;
    try {
        // cNetObj_SendMessage(0, message, ..., recipient): no target NetMap key.
        m.write(packet, 4, call(m, 0x42b1a0, {0}) << 2);
        m.write(packet + 4, 4, 0);
        m.write(packet + 8, 2, clear ? 0 : 8);
        m.write(packet + 0xa, 2, id);
        if (!clear) {
            m.write(packet + 0xc, 4, static_cast<std::uint32_t>(localization_index));
            m.write(packet + 0x10, 4, button);
        }
        (void)call(m, 0x3fad50, {envelope, clear ? 12U : 20U, packet, recipient, 0x40U});
    } catch (...) {
        sp_ = caller;
        throw;
    }
    sp_ = caller;
}

void LanNetCore::send_display_client_interact(std::uint32_t recipient,
                                               std::int32_t localization_index, std::uint8_t button) {
    send_client_interact(false, recipient, localization_index, button);
}

void LanNetCore::send_clear_client_interact(std::uint32_t recipient) {
    send_client_interact(true, recipient, -1, 0);
}

std::vector<LanNetCore::RemoteClientInteract> LanNetCore::take_client_interacts() {
    if (pump_.joinable())
        throw std::runtime_error("LAN client interact access during background load pump; defer until stop_load_pump");
    std::vector<RemoteClientInteract> out;
    out.swap(client_interacts_);
    return out;
}

void LanNetCore::send_kill_statistics(std::uint32_t victim_key,std::uint32_t killer_key,
                                      std::uint8_t type,std::uint8_t category) {
    if (pump_.joinable())
        throw std::runtime_error("LAN kill statistics send during background load pump; defer until stop_load_pump");
    auto& m = memory_;
    if (!m.read(dme::kNetworkGame, 1) || !m.read(dme::kInLevel, 1)) return;
    if (!has_npc(victim_key)) unhosted(0x186f30, "cNetUpdateStatsMsg victim is not a registered NPC");
    const auto encoded_client = (killer_key & 0x7f000000U) >> 24;
    if (!encoded_client || encoded_client > 4)
        unhosted(0x186f30, "cNetUpdateStatsMsg killer key has no player client");
    const auto recipient = static_cast<std::uint16_t>(encoded_client - 1);
    if (recipient == local_client_index())
        unhosted(0x186f30, "cNetUpdateStatsMsg remote branch selected the local player");
    const auto envelope = m.read(0x5061c8);
    const auto id = m.read(0x4ef010);
    if (!envelope || id != 6) unhosted(0x186f30, "the cNetUpdateStatsMsg registration is unavailable");
    const auto caller = sp_;
    sp_ -= 0x80;
    const auto packet = sp_ + 0x20;
    try {
        m.write(packet, 4, call(m, 0x42b1a0, {0}) << 2);
        m.write(packet + 4, 4, victim_key);
        m.write(packet + 8, 2, 6);
        m.write(packet + 0xa, 2, id);
        m.write(packet + 0xc, 4, killer_key);
        m.write(packet + 0x10, 1, type);
        m.write(packet + 0x11, 1, category);
        if (call(m, 0x3fad50, {envelope, 18, packet, recipient, 0x40U})) ++kill_statistics_sent_;
    } catch (...) {
        sp_ = caller;
        throw;
    }
    sp_ = caller;
}

void LanNetCore::send_human_flag(std::uint32_t target_key, std::uint8_t selector, std::uint8_t value) {
    if (pump_.joinable())
        throw std::runtime_error("LAN human flag send during background load pump; defer until stop_load_pump");
    const auto entry=net_map_field_001bb080(memory_,target_key);
    send_human_flag_target(entry?memory_.read(entry):0,selector,value);
}

void LanNetCore::send_human_flag_target(std::uint32_t target_object,std::uint8_t selector,std::uint8_t value) {
    if(pump_.joinable())throw std::runtime_error("LAN human flag send during background load pump");
    auto& m = memory_;
    if (!m.read(dme::kNetworkGame, 1) || !m.read(dme::kInLevel, 1) || !target_object) return;
    if(!call(m,m.read(m.read(target_object)+0x18),{target_object}))return;
    const auto target_key=m.read(target_object+0x10);
    const auto envelope = m.read(0x5061c8), id = m.read(0x4eeea0);
    if (!envelope || id != 3) unhosted(0x199190, "the cNetSetFlagMsg registration is unavailable");
    const auto caller = sp_;
    sp_ -= 0x80;
    const auto packet = sp_ + 0x20;
    try {
        m.write(packet, 4, call(m, 0x42b1a0, {0}) << 2);
        m.write(packet + 4, 4, target_key);
        m.write(packet + 8, 2, 2);
        m.write(packet + 0xa, 2, id);
        m.write(packet + 0xc, 1, selector);
        m.write(packet + 0xd, 1, value);
        call(m, 0x3fad50, {envelope, 14, packet, 0xffffffffU, 0x40U});
    } catch (...) { sp_ = caller; throw; }
    sp_ = caller;
}

void LanNetCore::send_shock(std::uint32_t target_key,std::uint8_t lethal,float duration,float value) {
    if (pump_.joinable()) throw std::runtime_error("LAN shock send during background load pump");
    const auto entry=net_map_field_001bb080(memory_,target_key);
    send_shock_target(entry?memory_.read(entry):0,lethal,duration,value);
}

void LanNetCore::send_shock_target(std::uint32_t target_object,std::uint8_t lethal,float duration,float value) {
    if (pump_.joinable()) throw std::runtime_error("LAN shock send during background load pump");
    auto& m=memory_;
    if (!m.read(dme::kNetworkGame,1)||!m.read(dme::kInLevel,1)||!target_object) return;
    if(!call(m,m.read(m.read(target_object)+0x18),{target_object}))return;
    const auto target_key=m.read(target_object+0x10);
    const auto envelope=m.read(0x5061c8),id=m.read(0x4ef080);
    if (!envelope||id!=8) unhosted(0x184ce0,"the cNetShockMsg registration is unavailable");
    const auto caller=sp_;
    sp_-=0x80;
    const auto packet=sp_+0x20;
    try {
        // 003fb020 / 002823e0 header, then 001ba980's byte and raw floats.
        m.write(packet,4,call(m,0x42b1a0,{0})<<2);
        m.write(packet+4,4,target_key);
        m.write(packet+8,2,9);
        m.write(packet+0xa,2,id);
        m.write(packet+0xc,1,lethal);
        m.write(packet+0xd,4,std::bit_cast<std::uint32_t>(duration));
        m.write(packet+0x11,4,std::bit_cast<std::uint32_t>(value));
        // cMessage_ctor leaves kind 5: broadcast bit 4, local bit 1.
        // Local stun has already applied in CombatThrows; send only to peers.
        call(m,0x3fad50,{envelope,21,packet,0xffffffffU,0U});
    } catch (...) {sp_=caller;throw;}
    sp_=caller;
}

std::vector<LanNetCore::RemoteShock> LanNetCore::take_shocks() {
    if (pump_.joinable()) throw std::runtime_error("LAN shock access during background load pump");
    std::vector<RemoteShock> out;out.swap(shocks_);
    std::erase_if(remote_human_lifecycle_,[](const RemoteHumanLifecycle& e){
        return e.kind==RemoteHumanLifecycle::Kind::shock;});
    return out;
}

std::uint64_t LanNetCore::shock_target_token(std::uint32_t key) const {
    // 00184f90's target must already be a human when the generic callback
    // runs. A later creation of this key cannot make a missing receipt valid.
    if (const auto found=shock_target_tokens_.find(key);found!=shock_target_tokens_.end())
        return found->second;
    return 0;
}

std::uint64_t LanNetCore::remote_human_token(std::uint32_t key) const {
    for(const auto& [remote_key,human]:remote_keys_)
        if(remote_key==key&&human)return shock_target_token(key);
    return 0;
}

bool LanNetCore::shock_target_still_current(const RemoteShock& message,std::uint64_t actor_incarnation) const {
    return human_target_still_current(message.target_key,message.target_token,
                                      message.actor_incarnation,actor_incarnation);
}

bool LanNetCore::human_target_still_current(std::uint32_t key,std::uint64_t token,
                                            std::uint64_t receipt_actor,std::uint64_t current_actor) const {
    return token&&shock_target_token(key)==token&&
        (!receipt_actor||receipt_actor==current_actor);
}

bool LanNetCore::melee_target_still_current(const RemoteMeleeAttack& message,
                                            std::uint64_t current_actor_incarnation) const {
    if(message.target_key==0xffffffffU)return false; // the packed null GOBJ
    if(message.target_human_token)return human_target_still_current(message.target_key,
        message.target_human_token,message.target_actor_incarnation,current_actor_incarnation);
    return message.target_gobj_generation&&melee_gobj_generation_&&
        melee_gobj_generation_(message.target_key)==message.target_gobj_generation;
}

bool LanNetCore::taser_target_still_current(const RemoteTaser& message,
                                            std::uint64_t current_actor_incarnation) const {
    if(message.target_key==0xffffffffU)return false;
    if(message.target_human_token)return human_target_still_current(message.target_key,
        message.target_human_token,message.target_actor_incarnation,current_actor_incarnation);
    return message.target_gobj_generation&&melee_gobj_generation_&&
        melee_gobj_generation_(message.target_key)==message.target_gobj_generation;
}

void LanNetCore::send_star_throw(std::uint32_t owner_key,std::uint32_t target_id,
                                 const std::array<float,3>& point) {
    if (pump_.joinable()) throw std::runtime_error("LAN star throw send during background load pump");
    const auto entry=net_map_field_001bb080(memory_,owner_key);
    send_star_throw_target(entry?memory_.read(entry):0,target_id,point);
}

void LanNetCore::send_star_throw_target(std::uint32_t owner_object,std::uint32_t target_id,
                                 const std::array<float,3>& point) {
    if (pump_.joinable()) throw std::runtime_error("LAN star throw send during background load pump");
    auto& m=memory_;
    if (!m.read(dme::kNetworkGame,1) || !m.read(dme::kInLevel,1)) return;
    if(!owner_object||!call(m,m.read(m.read(owner_object)+0x18),{owner_object}))return;
    const auto owner_key=m.read(owner_object+0x10);
    const auto envelope=m.read(0x5061c8), id=m.read(0x4eeed8);
    if (!envelope || id!=4) unhosted(0x1b9900,"the cNetThrowStarMsg registration is unavailable");
    const auto caller=sp_;sp_-=0x80;
    const auto packet=sp_+0x20;
    try {
        m.write(packet,4,call(m,0x42b1a0,{0})<<2);
        m.write(packet+4,4,owner_key);
        m.write(packet+8,2,16);
        m.write(packet+0xa,2,id);
        m.write(packet+0xc,4,target_id);
        for(std::size_t i=0;i<3;++i)m.write(packet+0x10+static_cast<std::uint32_t>(4*i),4,
                                            std::bit_cast<std::uint32_t>(point[i]));
        // 00197140 sets kind 4 and leaves the constructor's routing flags.
        call(m,0x3fad50,{envelope,28,packet,0xffffffffU,0});
    } catch (...) {sp_=caller;throw;}
    sp_=caller;
}

std::vector<LanNetCore::RemoteStarThrow> LanNetCore::take_star_throws() {
    if (pump_.joinable()) throw std::runtime_error("LAN star throw access during background load pump");
    std::vector<RemoteStarThrow> out;out.swap(star_throws_);
    std::erase_if(remote_human_lifecycle_,[](const RemoteHumanLifecycle& e){
        return e.kind==RemoteHumanLifecycle::Kind::star;});
    return out;
}

void LanNetCore::send_melee_attack(std::uint32_t owner_key,std::uint32_t target_key,bool takedown) {
    if (pump_.joinable()) throw std::runtime_error("LAN melee attack send during background load pump");
    const auto entry=net_map_field_001bb080(memory_,owner_key);
    send_melee_attack_target(entry?memory_.read(entry):0,target_key,takedown);
}

void LanNetCore::send_melee_attack_target(std::uint32_t owner_object,std::uint32_t target_key,bool takedown) {
    if (pump_.joinable()) throw std::runtime_error("LAN melee attack send during background load pump");
    auto& m=memory_;
    if (!m.read(dme::kNetworkGame,1) || !m.read(dme::kInLevel,1)) return;
    if(!owner_object||!call(m,m.read(m.read(owner_object)+0x18),{owner_object}))return;
    const auto owner_key=m.read(owner_object+0x10);
    const auto envelope=m.read(0x5061c8), id=m.read(0x4eeef0);
    if (!envelope || id!=5) unhosted(0x1b9bd0,"the cNetMeleeAttackMsg registration is unavailable");
    const auto caller=sp_;sp_-=0x80;
    const auto packet=sp_+0x20;
    try {
        m.write(packet,4,call(m,0x42b1a0,{0})<<2);
        m.write(packet+4,4,owner_key);
        m.write(packet+8,2,5);
        m.write(packet+0xa,2,id);
        m.write(packet+0xc,4,target_key);
        m.write(packet+0x10,1,takedown?1:0);
        // 00196480 sets +1c=0x40, so this packet takes the ordered path.
        call(m,0x3fad50,{envelope,17,packet,0xffffffffU,0x40U});
    } catch (...) {sp_=caller;throw;}
    sp_=caller;
}

std::vector<LanNetCore::RemoteMeleeAttack> LanNetCore::take_melee_attacks() {
    if (pump_.joinable()) throw std::runtime_error("LAN melee attack access during background load pump");
    std::vector<RemoteMeleeAttack> out;out.swap(melee_attacks_);
    std::erase_if(remote_human_lifecycle_,[](const RemoteHumanLifecycle& e){
        return e.kind==RemoteHumanLifecycle::Kind::melee;});
    return out;
}

void LanNetCore::send_force_holster(std::uint32_t target_key) {
    if (pump_.joinable()) throw std::runtime_error("LAN ForceHolster send during background load pump");
    const auto entry=net_map_field_001bb080(memory_,target_key);
    send_force_holster_target(entry?memory_.read(entry):0);
}

void LanNetCore::send_force_holster_target(std::uint32_t target_object) {
    if (pump_.joinable()) throw std::runtime_error("LAN ForceHolster send during background load pump");
    auto& m=memory_;
    // 00185410 sends from the host script only; 003c9420 also requires a
    // networked target in-level and directs kind 8 to its NetMap owner.
    if (!m.read(dme::kNetworkGame,1) || !m.read(dme::kInLevel,1) ||
        !m.read(dme::kHostRole,1)) return;
    if(!target_object||!call(m,m.read(m.read(target_object)+0x18),{target_object}))return;
    const auto target_key=m.read(target_object+0x10);
    const auto owner=call(m,0x3fb340,{target_key});
    if (owner==m.read(dme::kLocalSlot,1) || owner>=4) return;
    const auto envelope=m.read(0x5061c8), id=m.read(0x4ef038);
    if (!envelope || id!=7) unhosted(0x1ba6b0,"the cNetForceHolsterMsg registration is unavailable");
    const auto caller=sp_;sp_-=0x80;
    const auto packet=sp_+0x20;
    try {
        m.write(packet,4,call(m,0x42b1a0,{0})<<2);
        m.write(packet+4,4,target_key);
        m.write(packet+8,2,1);
        m.write(packet+0xa,2,id);
        m.write(packet+0xc,1,0); // 00185410 never initializes +24; receiver ignores it.
        call(m,0x3fad50,{envelope,13,packet,owner,0x40U});
    } catch (...) {sp_=caller;throw;}
    sp_=caller;
}

std::vector<LanNetCore::RemoteForceHolster> LanNetCore::take_force_holsters() {
    if (pump_.joinable()) throw std::runtime_error("LAN ForceHolster access during background load pump");
    std::vector<RemoteForceHolster> out;out.swap(force_holsters_);
    std::erase_if(remote_human_lifecycle_,[](const RemoteHumanLifecycle& e){
        return e.kind==RemoteHumanLifecycle::Kind::force_holster;});
    return out;
}

void LanNetCore::send_player_max_active_npc_count(std::uint32_t target_key,std::int32_t count) {
    if(pump_.joinable())throw std::runtime_error("LAN Player SetMaxActiveNpcCount send during background load pump");
    const auto entry=net_map_field_001bb080(memory_,target_key);
    send_player_max_active_npc_count_target(entry?memory_.read(entry):0,count);
}

void LanNetCore::send_player_max_active_npc_count_target(std::uint32_t target_object,std::int32_t count) {
    if(pump_.joinable())throw std::runtime_error("LAN Player SetMaxActiveNpcCount send during background load pump");
    auto& m=memory_;
    if(!m.read(dme::kNetworkGame,1)||!m.read(dme::kInLevel,1))return;
    // 00175980 does not test host authority. Its target's remote Player
    // controller builds kind 8; 003c9420 directs that to the NetMap owner.
    if(!target_object||!call(m,m.read(m.read(target_object)+0x18),{target_object}))return;
    const auto target_key=m.read(target_object+0x10);
    const auto owner=call(m,0x3fb340,{target_key});
    if(owner==m.read(dme::kLocalSlot,1)||owner>=4)return;
    const auto envelope=m.read(0x5061c8),id=m.read(0x4f5400);
    if(!envelope||id!=11)unhosted(0x2102e0,"the cMaxActiveNpcCountMsg registration is unavailable");
    const auto caller=sp_;sp_-=0x80;
    const auto packet=sp_+0x20;
    try{
        m.write(packet,4,call(m,0x42b1a0,{0})<<2);
        m.write(packet+4,4,target_key);
        m.write(packet+8,2,4);
        m.write(packet+0xa,2,id);
        m.write(packet+0xc,4,static_cast<std::uint32_t>(count));
        // 003c9e30 leaves +1c=0; unlike ID7 this send is unordered.
        call(m,0x3fad50,{envelope,16,packet,owner,0});
    }catch(...){sp_=caller;throw;}
    sp_=caller;
}

std::vector<LanNetCore::RemotePlayerMaxActiveNpcCount> LanNetCore::take_player_max_active_npc_counts(){
    if(pump_.joinable())throw std::runtime_error("LAN Player SetMaxActiveNpcCount access during background load pump");
    std::vector<RemotePlayerMaxActiveNpcCount> out;out.swap(player_max_active_npc_counts_);
    std::erase_if(remote_human_lifecycle_,[](const auto& e){return e.kind==RemoteHumanLifecycle::Kind::max_npc_count;});
    return out;
}

std::vector<LanNetCore::RemoteTimerExpired> LanNetCore::take_timer_expired(){
    if(pump_.joinable())throw std::runtime_error("LAN TimerExpiredMsg access during background load pump");
    std::vector<RemoteTimerExpired> out;out.swap(timer_expired_);
    std::erase_if(remote_human_lifecycle_,[](const auto& e){return e.kind==RemoteHumanLifecycle::Kind::timer_expired;});
    return out;
}

void LanNetCore::deliver_timer_expired_native(const RemoteTimerExpired& expiry){
    if(pump_.joinable())throw std::runtime_error("LAN timer delivery during background load pump");
    if(!queued_actor_native_key(expiry.recipient))return;
    auto& m=memory_;
    Frame frame(sp_,0x80);
    const auto message=sp_+0x20;
    // Reconstitute the receipt-time constructor fields without reading the clock again.
    m.write(message,4,0x4dba00);m.write(message+4,4,0x4f7a08);
    m.write(message+0x18,4,0);m.write(message+0x1c,4,0);
    m.write(message+0xc,4,expiry.receipt_clock);
    m.write(message+0x20,1,1);m.write(message+0x24,4,static_cast<std::uint32_t>(expiry.value));
    // TimerExpiredMsg falls through human -> GOBJ -> system-container children.
    call(m,0x3caca0,{expiry.recipient.target_object,message});
    message_destroy_003c9d60(m,*this,message,0);
}

void LanNetCore::send_super_jump(std::uint32_t target_key,bool enabled){
    if(pump_.joinable())throw std::runtime_error("LAN super jump send during background load pump");
    const auto entry=net_map_field_001bb080(memory_,target_key);
    send_super_jump_target(entry?memory_.read(entry):0,enabled);
}

void LanNetCore::send_super_jump_target(std::uint32_t target_object,bool enabled){
    // 00326af0/00326b80 leave constructor kind 5, set +1c=0x40,
    // and QueueMessage broadcasts to peers while retaining local delivery.
    if(pump_.joinable())throw std::runtime_error("LAN super jump send during background load pump");
    if(!memory_.read(dme::kNetworkGame,1)||!memory_.read(dme::kInLevel,1))return;
    auto& m=memory_;
    if(!target_object||!call(m,m.read(m.read(target_object)+0x18),{target_object}))return;
    const auto target_key=m.read(target_object+0x10);
    const auto inner_id=memory_.read(0x52af18);
    if(inner_id!=28)unhosted(0x326c90,"the cEnableSuperJumpMsg registration is unavailable");
    // The descriptor holds the generic inner ID, not a DME message type.
    // All cNetMsg payloads use the outer registration at 005061c8.
    send_world_packet(0x5061c8,0x326c90,13,
        {{8,2,1},{0xa,2,inner_id},{0xc,1,enabled?1U:0U}},
        target_key,0xffffffffU,0x40);
}

std::vector<LanNetCore::RemoteSuperJump> LanNetCore::take_super_jumps(){
    if(pump_.joinable())throw std::runtime_error("LAN super jump access during background load pump");
    std::vector<RemoteSuperJump> out;out.swap(super_jumps_);
    std::erase_if(remote_human_lifecycle_,[](const auto& e){return e.kind==RemoteHumanLifecycle::Kind::super_jump;});
    return out;
}

void LanNetCore::send_tank_create(std::uint32_t body_key,std::span<const std::uint8_t> body){
    if(body.size()<7||body.size()!=7+((body[4]!=0)?16U:0U)+((body[5]!=0)?44U:0U))
        unhosted(0x284020,"an invalid cNetCreateTankMsg body");
    std::vector<std::array<std::uint32_t,3>> fields{{8,2,static_cast<std::uint32_t>(body.size())},
                                                    {0xa,2,24}};
    for(std::size_t i=0;i<body.size();++i)
        fields.push_back({0xc+static_cast<std::uint32_t>(i),1,body[i]});
    send_world_packet(0x5061c8,0x284020,0xc+static_cast<std::uint32_t>(body.size()),
                      fields,body_key,0xffffffffU,0x40);
}

void LanNetCore::send_tank_update(std::uint32_t tank_key,std::span<const std::uint8_t> body){
    if(body.size()!=9)unhosted(0x283ca0,"an invalid cNetUpdateTankMsg body");
    std::vector<std::array<std::uint32_t,3>> fields{{8,2,9},{0xa,2,25}};
    for(std::size_t i=0;i<body.size();++i)
        fields.push_back({0xc+static_cast<std::uint32_t>(i),1,body[i]});
    send_world_packet(0x5061c8,0x283ca0,21,fields,tank_key,0xffffffffU,0x40);
}

std::vector<LanNetCore::RemoteTankMessage> LanNetCore::take_tank_messages(){
    if(pump_.joinable())throw std::runtime_error("LAN tank message access during background load pump");
    std::vector<RemoteTankMessage> out;out.swap(tank_messages_);
    tank_pending_creates_.clear();return out;
}

void LanNetCore::send_taser(std::uint32_t owner_key, std::uint8_t mode, std::uint32_t target_key,
                            const std::array<float,3>& point, std::int8_t a, bool aim_view, std::int8_t c) {
    if (pump_.joinable()) throw std::runtime_error("LAN taser send during background load pump");
    const auto entry=net_map_field_001bb080(memory_,owner_key);
    send_taser_target(entry?memory_.read(entry):0,mode,target_key,point,a,aim_view,c);
}

void LanNetCore::send_taser_target(std::uint32_t owner_object, std::uint8_t mode, std::uint32_t target_key,
                            const std::array<float,3>& point, std::int8_t a, bool aim_view, std::int8_t c) {
    if (pump_.joinable()) throw std::runtime_error("LAN taser send during background load pump");
    auto& m = memory_;
    if (!m.read(dme::kNetworkGame, 1) || !m.read(dme::kInLevel, 1)) return;
    if(!owner_object||!call(m,m.read(m.read(owner_object)+0x18),{owner_object}))return;
    const auto owner_key=m.read(owner_object+0x10);
    const auto envelope = m.read(0x5061c8), id = m.read(0x504058);
    if (!envelope || id != 20) unhosted(0x27bde0, "the cNetTaserMsg registration is unavailable");
    const auto caller = sp_;
    sp_ -= 0x80;
    const auto packet = sp_ + 0x20;
    try {
        m.write(packet, 4, call(m, 0x42b1a0, {0}) << 2);
        m.write(packet + 4, 4, owner_key);
        m.write(packet + 8, 2, mode == 2 ? 1 : 20);
        m.write(packet + 0xa, 2, id);
        m.write(packet + 0xc, 1, mode);
        if (mode != 2) {
            m.write(packet + 0xd, 4, target_key);
            for (std::size_t i=0;i<3;++i) m.write(packet + 0x11 + static_cast<std::uint32_t>(4*i), 4,
                                                   std::bit_cast<std::uint32_t>(point[i]));
            m.write(packet + 0x1d, 1, static_cast<std::uint8_t>(a));
            m.write(packet + 0x1e, 1, aim_view ? 1 : 0);
            m.write(packet + 0x1f, 1, static_cast<std::uint8_t>(c));
        }
        call(m, 0x3fad50, {envelope, mode == 2 ? 13U : 32U, packet, 0xffffffffU, 0x40U});
    } catch (...) { sp_ = caller; throw; }
    sp_ = caller;
}

std::vector<LanNetCore::RemoteTaser> LanNetCore::take_taser() {
    if (pump_.joinable()) throw std::runtime_error("LAN taser access during background load pump");
    std::vector<RemoteTaser> out; out.swap(tasers_);
    std::erase_if(remote_human_lifecycle_,[](const RemoteHumanLifecycle& e){
        return e.kind==RemoteHumanLifecycle::Kind::taser;});
    return out;
}

void LanNetCore::send_grenade(std::uint32_t owner_key, std::uint32_t target_key,
                               const std::array<float,3>& point, float arc) {
    if (pump_.joinable()) throw std::runtime_error("LAN grenade send during background load pump");
    const auto entry=net_map_field_001bb080(memory_,owner_key);
    send_grenade_target(entry?memory_.read(entry):0,target_key,point,arc);
}

void LanNetCore::send_grenade_target(std::uint32_t owner_object, std::uint32_t target_key,
                               const std::array<float,3>& point, float arc) {
    if (pump_.joinable()) throw std::runtime_error("LAN grenade send during background load pump");
    auto& m = memory_;
    if (!m.read(dme::kNetworkGame, 1) || !m.read(dme::kInLevel, 1)) return;
    if(!owner_object||!call(m,m.read(m.read(owner_object)+0x18),{owner_object}))return;
    const auto owner_key=m.read(owner_object+0x10);
    const auto envelope = m.read(0x5061c8), id = m.read(0x504070);
    if (!envelope || id != 21) unhosted(0x27c1a0, "the cNetGrenadeMsg registration is unavailable");
    const auto caller = sp_;
    sp_ -= 0x80;
    const auto packet = sp_ + 0x20;
    try {
        m.write(packet, 4, call(m, 0x42b1a0, {0}) << 2);
        m.write(packet + 4, 4, owner_key);
        m.write(packet + 8, 2, 20);
        m.write(packet + 0xa, 2, id);
        m.write(packet + 0xc, 4, target_key);
        for (std::size_t i=0;i<3;++i) m.write(packet + 0x10 + static_cast<std::uint32_t>(4*i), 4,
                                               std::bit_cast<std::uint32_t>(point[i]));
        m.write(packet + 0x1c, 4, std::bit_cast<std::uint32_t>(arc));
        call(m, 0x3fad50, {envelope, 32, packet, 0xffffffffU, 0});
    } catch (...) { sp_ = caller; throw; }
    sp_ = caller;
}

std::vector<LanNetCore::RemoteGrenade> LanNetCore::take_grenades() {
    if (pump_.joinable()) throw std::runtime_error("LAN grenade access during background load pump");
    std::vector<RemoteGrenade> out; out.swap(grenades_);
    std::erase_if(remote_human_lifecycle_,[](const RemoteHumanLifecycle& e){
        return e.kind==RemoteHumanLifecycle::Kind::grenade;});
    return out;
}

void LanNetCore::send_item_inventory(std::uint32_t target_key, std::int16_t item,
                                      std::uint8_t count, bool added) {
    if (pump_.joinable())
        throw std::runtime_error("LAN item inventory send during background load pump; defer until stop_load_pump");
    const auto entry=net_map_field_001bb080(memory_,target_key);
    send_item_inventory_target(entry?memory_.read(entry):0,item,count,added);
}

void LanNetCore::send_item_inventory_target(std::uint32_t target_object, std::int16_t item,
                                           std::uint8_t count, bool added) {
    if(pump_.joinable())throw std::runtime_error("LAN item inventory send during background load pump");
    auto& m = memory_;
    if (!m.read(dme::kNetworkGame, 1) || !m.read(dme::kInLevel, 1) || !target_object) return;
    if(!call(m,m.read(m.read(target_object)+0x18),{target_object}))return;
    const auto target_key=m.read(target_object+0x10);
    const auto envelope = m.read(0x5061c8), id = m.read(0x587fc8);
    if (!envelope || id != 32) unhosted(0x470c40, "the cNetInventoryMsg registration is unavailable");
    const auto caller = sp_;
    sp_ -= 0x80;
    const auto packet = sp_ + 0x20;
    try {
        m.write(packet, 4, call(m, 0x42b1a0, {0}) << 2);
        m.write(packet + 4, 4, target_key);
        m.write(packet + 8, 2, 4);
        m.write(packet + 0xa, 2, id);
        m.write(packet + 0xc, 2, static_cast<std::uint16_t>(item));
        m.write(packet + 0xe, 1, count);
        m.write(packet + 0xf, 1, added ? 1 : 0);
        call(m, 0x3fad50, {envelope, 16, packet, 0xffffffffU, 0x40U});
    } catch (...) { sp_ = caller; throw; }
    sp_ = caller;
}

void LanNetCore::set_item_inventory_receiver(std::function<void(const RemoteItemInventory&)> receiver) {
    if(pump_.joinable())throw std::runtime_error("LAN item receiver binding during background load pump");
    if(!item_inventory_.empty())throw std::runtime_error("LAN item receiver binding with pending legacy deliveries");
    item_inventory_receiver_=std::move(receiver);
}

std::vector<LanNetCore::RemoteItemInventory> LanNetCore::take_item_inventory() {
    if (pump_.joinable())
        throw std::runtime_error("LAN item inventory access during background load pump; defer until stop_load_pump");
    std::vector<RemoteItemInventory> out;
    out.swap(item_inventory_);
    std::erase_if(remote_human_lifecycle_,[](const RemoteHumanLifecycle& event){
        return event.kind==RemoteHumanLifecycle::Kind::item_inventory;
    });
    return out;
}

void LanNetCore::send_body_toss(std::uint32_t target_key, bool active) {
    if (pump_.joinable())
        throw std::runtime_error("LAN body toss send during background load pump; defer until stop_load_pump");
    const auto entry=net_map_field_001bb080(memory_,target_key);
    send_body_toss_target(entry?memory_.read(entry):0,active);
}

void LanNetCore::send_body_toss_target(std::uint32_t target_object, bool active) {
    if(pump_.joinable())throw std::runtime_error("LAN body toss send during background load pump");
    auto& m = memory_;
    if (!m.read(dme::kNetworkGame, 1) || !m.read(dme::kInLevel, 1) || !target_object) return;
    if(!call(m,m.read(m.read(target_object)+0x18),{target_object}))return;
    const auto target_key=m.read(target_object+0x10);
    const auto envelope = m.read(0x5061c8), id = m.read(0x588040);
    if (!envelope || id != 33) unhosted(0x476970, "the cActivateBodyTossMsg registration is unavailable");
    const auto caller = sp_;
    sp_ -= 0x80;
    const auto packet = sp_ + 0x20;
    try {
        m.write(packet, 4, call(m, 0x42b1a0, {0}) << 2);
        m.write(packet + 4, 4, target_key);
        m.write(packet + 8, 2, 1);
        m.write(packet + 0xa, 2, id);
        m.write(packet + 0xc, 1, active ? 1 : 0);
        call(m, 0x3fad50, {envelope, 13, packet, 0xffffffffU, 0});
    } catch (...) { sp_ = caller; throw; }
    sp_ = caller;
}

std::vector<LanNetCore::RemoteBodyToss> LanNetCore::take_body_tosses() {
    if (pump_.joinable())
        throw std::runtime_error("LAN body toss access during background load pump; defer until stop_load_pump");
    std::vector<RemoteBodyToss> out;
    out.swap(body_tosses_);
    std::erase_if(remote_human_lifecycle_,[](const RemoteHumanLifecycle& event){
        return event.kind==RemoteHumanLifecycle::Kind::body_toss;
    });
    return out;
}

std::vector<LanNetCore::RemoteHumanFlag> LanNetCore::take_human_flags() {
    if (pump_.joinable())
        throw std::runtime_error("LAN human flag access during background load pump; defer until stop_load_pump");
    std::vector<RemoteHumanFlag> out;
    out.swap(human_flags_);
    std::erase_if(remote_human_lifecycle_,[](const RemoteHumanLifecycle& event){
        return event.kind==RemoteHumanLifecycle::Kind::human_flag;
    });
    return out;
}

void LanNetCore::send_goggles(std::uint32_t target_key, std::uint8_t value) {
    if (pump_.joinable())
        throw std::runtime_error("LAN goggles send during background load pump; defer until stop_load_pump");
    const auto entry=net_map_field_001bb080(memory_,target_key);
    send_goggles_target(entry?memory_.read(entry):0,value);
}

void LanNetCore::send_goggles_target(std::uint32_t target_object, std::uint8_t value) {
    if (pump_.joinable())
        throw std::runtime_error("LAN goggles send during background load pump; defer until stop_load_pump");
    auto& m = memory_;
    // 003c9420: the network branch needs 005721c8 and 005721d0 (in the level).
    if (!m.read(dme::kNetworkGame, 1) || !m.read(dme::kInLevel, 1)) return;
    if(!target_object||!call(m,m.read(m.read(target_object)+0x18),{target_object}))return;
    const auto target_key=m.read(target_object+0x10);
    const auto envelope = m.read(0x5061c8);
    const auto id = m.read(0x4eee88);
    if (!envelope || id != 2) unhosted(0x1992b0, "the cEquipGogglesMsg registration is unavailable");
    const auto caller = sp_;
    sp_ -= 0x80;
    const auto packet = sp_ + 0x20;
    try {
        // 003fb020 -> 002823e0: Event_PackHeader (clock, key), the body length, the inner ID, then 001b97b0's byte.
        m.write(packet, 4, call(m, 0x42b1a0, {0}) << 2);
        m.write(packet + 4, 4, target_key);
        m.write(packet + 8, 2, 1);
        m.write(packet + 0xa, 2, id);
        m.write(packet + 0xc, 1, value);
        if (call(m, 0x3fad50, {envelope, 13, packet, 0xffffffffU, 0x40U})) ++goggles_sent_;
    } catch (...) {
        sp_ = caller;
        throw;
    }
    sp_ = caller;
}

void LanNetCore::send_atmosphere(std::uint8_t kind) {
    if (pump_.joinable())
        throw std::runtime_error("LAN atmosphere send during background load pump; defer until stop_load_pump");
    auto& m = memory_;
    if (!m.read(dme::kNetworkGame, 1) || !m.read(dme::kHostRole, 1) || !m.read(dme::kInLevel, 1)) return;
    const auto envelope = m.read(0x5061c8);
    const auto id = m.read(0x4f5418);
    if (!envelope || id != 12) unhosted(0x232b50, "the cAtmosphericEffectMsg registration is unavailable");
    const auto caller = sp_;
    sp_ -= 0x80;
    const auto packet = sp_ + 0x20;
    try {
        // 003fb020 -> 002823e0 header; 002100c0 writes a full word from the
        // enum byte. 003c9e30's base constructor leaves +0x1c=0; the worker
        // changes only +0x20 to kind 4, so this uses the unordered send lane.
        m.write(packet, 4, call(m, 0x42b1a0, {0}) << 2);
        m.write(packet + 4, 4, local_player_key());
        m.write(packet + 8, 2, 4);
        m.write(packet + 0xa, 2, id);
        m.write(packet + 0xc, 4, kind);
        if (call(m, 0x3fad50, {envelope, 16, packet, 0xffffffffU, 0})) ++atmospheres_sent_;
    } catch (...) {
        sp_ = caller;
        throw;
    }
    sp_ = caller;
}

void LanNetCore::send_add_objective(std::int32_t string_index) {
    if (pump_.joinable())
        throw std::runtime_error("LAN AddObjective send during background load pump; defer until stop_load_pump");
    auto& m = memory_;
    // 00333b90's send needs 005721c8 and a live local player; 003c9420's network branch needs 005721d0.
    if (!m.read(dme::kNetworkGame, 1) || !m.read(dme::kInLevel, 1)) return;
    const auto envelope = m.read(0x5061c8);
    const auto id = m.read(0x5329c8);
    if (!envelope || id != 29) unhosted(0x333b90, "the cNetAddObjectiveMsg registration is unavailable");
    const auto key = local_player_key();
    if (!key) unhosted(0x333b90, "cNetAddObjectiveMsg without the local player's NetMap key");
    const auto caller = sp_;
    sp_ -= 0x80;
    const auto packet = sp_ + 0x20;
    try {
        // 003fb020 -> 002823e0: Event_PackHeader (clock, the player's key), the body length, the inner ID, then
        // 00336f70's word.
        m.write(packet, 4, call(m, 0x42b1a0, {0}) << 2);
        m.write(packet + 4, 4, key);
        m.write(packet + 8, 2, 4);
        m.write(packet + 0xa, 2, id);
        m.write(packet + 0xc, 4, static_cast<std::uint32_t>(string_index));
        if (call(m, 0x3fad50, {envelope, 0x10, packet, 0xffffffffU, 0x40U})) ++add_objectives_sent_;
    } catch (...) {
        sp_ = caller;
        throw;
    }
    sp_ = caller;
}

std::vector<LanNetCore::RemoteAddObjective> LanNetCore::take_add_objectives() {
    if (pump_.joinable())
        throw std::runtime_error("LAN AddObjective access during background load pump; defer until stop_load_pump");
    std::vector<RemoteAddObjective> out;
    out.swap(add_objectives_);
    return out;
}

void LanNetCore::send_label(std::uint8_t kind, std::int32_t object, std::int32_t key0, std::int32_t key1,
                            std::uint32_t recipient) {
    if (pump_.joinable())
        throw std::runtime_error("LAN label send during background load pump; defer until stop_load_pump");
    auto& m = memory_;
    // 003fb020 returns before the send outside the level (005721d0); 003fad50 needs it too.
    if (!m.read(dme::kNetworkGame, 1) || !m.read(dme::kInLevel, 1)) return;
    const auto type = m.read(0x51f090);
    if (!type || type >= 0x100) unhosted(0x2d2920, "the NetLabelMsg registration (*0051f090) is unavailable");
    const auto caller = sp_;
    sp_ -= 0x80;
    const auto packet = sp_ + 0x20;
    try {
        // 002d2920: Event_PackHeader (the clock and NetObj key 0), then +8 kind, +c object, +10 / +14 keys.
        m.write(packet, 4, call(m, 0x42b1a0, {0}) << 2);
        m.write(packet + 4, 4, 0);
        m.write(packet + 8, 1, kind);
        for (std::uint32_t k = 9; k < 0xc; ++k) m.write(packet + k, 1, 0);
        m.write(packet + 0xc, 4, static_cast<std::uint32_t>(object));
        m.write(packet + 0x10, 4, static_cast<std::uint32_t>(key0));
        m.write(packet + 0x14, 4, static_cast<std::uint32_t>(key1));
        if (call(m, 0x3fad50, {type, 0x18, packet, recipient, 0x40U})) ++labels_sent_;
    } catch (...) {
        sp_ = caller;
        throw;
    }
    sp_ = caller;
}

std::vector<LanNetCore::RemoteLabel> LanNetCore::take_labels() {
    if (pump_.joinable())
        throw std::runtime_error("LAN label access during background load pump; defer until stop_load_pump");
    std::vector<RemoteLabel> out;
    out.swap(labels_);
    return out;
}

void LanNetCore::send_remove_hud_objective(std::uint32_t object) {
    // 00275030: event byte 4, every peer; 00324140 sets reliable flags 0x40.
    send_world_packet(0x52acf0, 0x324140, 12, {{8, 4, object}}, 0, 0xffffffffU, 0x40);
}

std::vector<LanNetCore::RemoteRemoveHudObjective> LanNetCore::take_removed_hud_objectives() {
    if (pump_.joinable())
        throw std::runtime_error("LAN HUD removal access during background load pump; defer until stop_load_pump");
    std::vector<RemoteRemoveHudObjective> out;
    out.swap(removed_hud_objectives_);
    return out;
}

std::uint32_t LanNetCore::receive_label(std::uint32_t origin, std::uint32_t data) {
    auto& m = memory_;
    const auto available = dme_->incoming_message_remaining();
    if (available != 0xffffffffU && available < 0x18) unhosted(0x2d2650, "a truncated NetLabelMsg");
    if (!m.read(dme::kInLevel, 1)) return 0x18;  // 002d2650: nothing outside the level
    RemoteLabel label;
    label.origin = static_cast<std::uint16_t>(origin);
    label.kind = static_cast<std::uint8_t>(m.read(data + 8, 1));
    label.object = static_cast<std::int32_t>(m.read(data + 0xc));
    label.key0 = static_cast<std::int32_t>(m.read(data + 0x10));
    label.key1 = static_cast<std::int32_t>(m.read(data + 0x14));
    labels_.push_back(label);
    ++labels_received_;
    return 0x18;
}

void LanNetCore::send_callout(const RemoteCallout& c) {
    if (pump_.joinable())
        throw std::runtime_error("LAN callout send during background load pump; defer until stop_load_pump");
    auto& m = memory_;
    if (!m.read(dme::kNetworkGame, 1) || !m.read(dme::kInLevel, 1)) return;
    const auto type = m.read(0x51ee40);
    if (!type || type >= 0x100) unhosted(0x2c53a0, "the NetCalloutMsg registration (*0051ee40) is unavailable");
    const auto caller = sp_;
    sp_ -= 0x80;
    const auto packet = sp_ + 0x20;
    try {
        // 002c53a0 (DEFINE_MESSAGE_PACK, size 0x20): the header, then the body fields.
        m.write(packet, 4, call(m, 0x42b1a0, {0}) << 2);
        m.write(packet + 4, 4, 0);
        m.write(packet + 8, 1, c.clear ? 1U : 0U);
        m.write(packet + 9, 1, c.byte_48);
        m.write(packet + 0xa, 1, c.byte_49);
        m.write(packet + 0xb, 1, 0);
        m.write(packet + 0xc, 4, static_cast<std::uint32_t>(c.key_index));
        m.write(packet + 0x10, 4, static_cast<std::uint32_t>(c.object));
        m.write(packet + 0x14, 4, std::bit_cast<std::uint32_t>(c.value));
        m.write(packet + 0x18, 4, std::bit_cast<std::uint32_t>(c.colour));
        m.write(packet + 0x1c, 4, static_cast<std::uint32_t>(c.slot));
        if (call(m, 0x3fad50, {type, 0x20, packet, 0xffffffffU, 0x40U})) ++callouts_sent_;
    } catch (...) {
        sp_ = caller;
        throw;
    }
    sp_ = caller;
}

std::vector<LanNetCore::RemoteCallout> LanNetCore::take_callouts() {
    if (pump_.joinable())
        throw std::runtime_error("LAN callout access during background load pump; defer until stop_load_pump");
    std::vector<RemoteCallout> out;
    out.swap(callouts_);
    return out;
}

std::uint32_t LanNetCore::receive_callout(std::uint32_t origin, std::uint32_t data) {
    auto& m = memory_;
    const auto available = dme_->incoming_message_remaining();
    if (available != 0xffffffffU && available < 0x20) unhosted(0x2c50e0, "a truncated NetCalloutMsg");
    if (!m.read(dme::kInLevel, 1)) return 0x20;  // 002c50e0: nothing outside the level
    RemoteCallout c;
    c.origin = static_cast<std::uint16_t>(origin);
    c.clear = static_cast<std::int8_t>(m.read(data + 8, 1)) != 0;
    c.byte_48 = static_cast<std::uint8_t>(m.read(data + 9, 1));
    c.byte_49 = static_cast<std::uint8_t>(m.read(data + 0xa, 1));
    c.key_index = static_cast<std::int32_t>(m.read(data + 0xc));
    c.object = static_cast<std::int32_t>(m.read(data + 0x10));
    c.value = std::bit_cast<float>(m.read(data + 0x14));
    c.colour = std::bit_cast<float>(m.read(data + 0x18));
    c.slot = static_cast<std::int32_t>(m.read(data + 0x1c));
    callouts_.push_back(c);
    ++callouts_received_;
    return 0x20;
}

void LanNetCore::send_quick_chat(std::uint32_t key, std::int32_t a, std::int32_t b, std::uint32_t recipient) {
    if (pump_.joinable())
        throw std::runtime_error("LAN quick chat send during background load pump; defer until stop_load_pump");
    auto& m = memory_;
    if (!m.read(dme::kNetworkGame, 1) || !m.read(dme::kInLevel, 1)) return;
    const auto envelope = m.read(0x5061c8);
    const auto id = m.read(0x52ace0);
    if (!envelope || id != 27) unhosted(0x323d40, "the cNetQuickChatMsg registration is unavailable");
    const auto caller = sp_;
    sp_ -= 0x80;
    const auto packet = sp_ + 0x20;
    try {
        // 003fb020 -> 002823e0: Event_PackHeader (clock, key), the body length, the inner ID, then 00323d40's words.
        m.write(packet, 4, call(m, 0x42b1a0, {0}) << 2);
        m.write(packet + 4, 4, key);
        m.write(packet + 8, 2, 8);
        m.write(packet + 0xa, 2, id);
        m.write(packet + 0xc, 4, static_cast<std::uint32_t>(a));
        m.write(packet + 0x10, 4, static_cast<std::uint32_t>(b));
        if (call(m, 0x3fad50, {envelope, 20, packet, recipient, 0x40U})) ++quick_chats_sent_;
    } catch (...) {
        sp_ = caller;
        throw;
    }
    sp_ = caller;
}

std::vector<LanNetCore::RemoteQuickChat> LanNetCore::take_quick_chats() {
    if (pump_.joinable())
        throw std::runtime_error("LAN quick chat access during background load pump; defer until stop_load_pump");
    std::vector<RemoteQuickChat> out;
    out.swap(quick_chats_);
    return out;
}

std::vector<LanNetCore::RemoteGoggles> LanNetCore::take_goggles() {
    if (pump_.joinable())
        throw std::runtime_error("LAN goggles access during background load pump; defer until stop_load_pump");
    std::vector<RemoteGoggles> out;
    out.swap(goggles_);
    std::erase_if(remote_human_lifecycle_,[](const auto& e){return e.kind==RemoteHumanLifecycle::Kind::goggles;});
    return out;
}

std::vector<LanNetCore::RemoteAtmosphere> LanNetCore::take_atmospheres() {
    if (pump_.joinable())
        throw std::runtime_error("LAN atmosphere access during background load pump; defer until stop_load_pump");
    std::vector<RemoteAtmosphere> out;
    out.swap(atmospheres_);
    return out;
}

std::vector<LanNetCore::RemoteQuipEffect> LanNetCore::take_quip_effects() {
    if (pump_.joinable())
        throw std::runtime_error("LAN quip access during background load pump; defer until stop_load_pump");
    std::vector<RemoteQuipEffect> out;
    out.swap(quip_effects_);
    return out;
}

void LanNetCore::send_spawn_particle(std::uint32_t object_key,std::int8_t particle) {
    send_spec_fx(RemoteSpecFx::Kind::particle,object_key,particle,0.0F,0.0F);
}

void LanNetCore::send_spawn_light(std::uint32_t object_key,float outer,float end) {
    send_spec_fx(RemoteSpecFx::Kind::light,object_key,0,outer,end);
}

void LanNetCore::send_spec_fx(RemoteSpecFx::Kind kind,std::uint32_t object_key,
                              std::int8_t particle,float outer,float end) {
    if(pump_.joinable())throw std::runtime_error("LAN SpecFx send during background load pump; defer until stop_load_pump");
    auto& m=memory_;
    // 002307b0 / 00230660 do the local effect first. Their kind-4 message
    // broadcasts to peers without a host-only gate or a local echo.
    if(!m.read(dme::kNetworkGame,1)||!m.read(dme::kInLevel,1))return;
    const auto envelope=m.read(0x5061c8);
    const auto id=m.read(kind==RemoteSpecFx::Kind::particle?0x4f7bf0:0x4f7c08);
    if(!envelope||id!=(kind==RemoteSpecFx::Kind::particle?14U:15U))
        unhosted(kind==RemoteSpecFx::Kind::particle?0x2307b0:0x230660,"the SpecFx generic registration is unavailable");
    const auto caller=sp_;sp_-=0x80;
    const auto packet=sp_+0x20;
    try{
        m.write(packet,4,call(m,0x42b1a0,{0})<<2);
        m.write(packet+4,4,object_key);
        m.write(packet+8,2,kind==RemoteSpecFx::Kind::particle?5:12);
        m.write(packet+0xa,2,id);
        m.write(packet+0xc,4,object_key); // cNetMsg_PutGOBJ: raw +c, or -1.
        if(kind==RemoteSpecFx::Kind::particle)m.write(packet+0x10,1,static_cast<std::uint8_t>(particle));
        else{
            m.write(packet+0x10,4,std::bit_cast<std::uint32_t>(outer));
            m.write(packet+0x14,4,std::bit_cast<std::uint32_t>(end));
        }
        // The message constructor leaves +1c=0: unordered native lane.
        call(m,0x3fad50,{envelope,kind==RemoteSpecFx::Kind::particle?17U:24U,packet,0xffffffffU,0});
    }catch(...){sp_=caller;throw;}
    sp_=caller;
}

std::vector<LanNetCore::RemoteSpecFx> LanNetCore::take_spec_fx() {
    if(pump_.joinable())throw std::runtime_error("LAN SpecFx access during background load pump");
    if(std::ranges::any_of(spec_fx_,[](const RemoteSpecFx& fx){return fx.pose_after_moves;}))
        unhosted(0x230ce0,"move-dependent remote SpecFx needs ordered lifecycle replay before GetPos");
    std::erase_if(remote_human_lifecycle_,[](const RemoteHumanLifecycle& e){
        return e.kind==RemoteHumanLifecycle::Kind::spec_fx;});
    std::vector<RemoteSpecFx> out;out.swap(spec_fx_);return out;
}

std::vector<LanNetCore::RemoteHumanSeen> LanNetCore::take_human_seen() {
    if (pump_.joinable())
        throw std::runtime_error("LAN human seen access during background load pump; defer until stop_load_pump");
    std::vector<RemoteHumanSeen> out;
    out.swap(human_seen_);
    return out;
}

void LanNetCore::send_beam(std::uint32_t target_key,std::uint32_t who_key){
    if(pump_.joinable())throw std::runtime_error("LAN beam send during background load pump");
    auto& m=memory_;
    if(!m.read(dme::kNetworkGame,1)||!m.read(dme::kInLevel,1)||
       static_cast<std::int32_t>(target_key)<0)return; // 003fb020: signed target > -1
    const auto envelope=m.read(0x5061c8),id=m.read(0x506218);
    if(!envelope||id!=23)unhosted(0x282900,"the cBeamMsg registration is unavailable");
    const auto caller=sp_;sp_-=0x80;const auto packet=sp_+0x20;
    try{
        m.write(packet,4,call(m,0x42b1a0,{0})<<2);
        m.write(packet+4,4,target_key);
        m.write(packet+8,2,4);m.write(packet+0xa,2,id);
        m.write(packet+0xc,4,who_key);
        // 003c9420 kind 2 -> 003fb020 resolves the current session host.
        call(m,0x3fad50,{envelope,16,packet,session_host_client(),0});
    }catch(...){sp_=caller;throw;}
    sp_=caller;
}

std::vector<LanNetCore::RemoteBeam> LanNetCore::take_beams(){
    if(pump_.joinable())throw std::runtime_error("LAN beam access during background load pump");
    std::vector<RemoteBeam> out;out.swap(beams_);return out;
}

std::vector<LanNetCore::RemoteKillStatistics> LanNetCore::take_kill_statistics() {
    if (pump_.joinable())
        throw std::runtime_error("LAN kill statistics access during background load pump; defer until stop_load_pump");
    std::vector<RemoteKillStatistics> out;
    out.swap(kill_statistics_);
    return out;
}

void LanNetCore::send_player_sound(std::uint16_t recipient, bool stop, std::int32_t type, std::string_view name,
                                  std::int32_t priority, std::uint32_t owner_key, std::uint8_t flags) {
    if (pump_.joinable())
        throw std::runtime_error("LAN player sound send during background load pump; defer until stop_load_pump");
    if (name.size() > 15)
        throw std::runtime_error("LAN player sound: name exceeds the retail 16-byte field");
    auto& m = memory_;
    if (!m.read(dme::kNetworkGame, 1) || !m.read(dme::kInLevel, 1)) return;
    const auto id = m.read(stop ? 0x4f53e0 : 0x4f53d0);
    if (!id || id >= 0x100) unhosted(stop ? 0x20e950 : 0x20ee70, "the player sound registration is unavailable");
    const auto caller = sp_;
    sp_ -= 0x80;
    const auto data = sp_ + 0x20;
    try {
        // 134x3c: the retail 0x30-byte records (cPlaySoundMsg's serialiser 0020ef50, Out_EF50; cStopSoundMsg's
        // registration 0020e950): 003c9ca0's header word (the clock << 2) and key 0, +8 the type, +0x10 the 16-byte
        // name, +0x20 the priority (x180); netPlaySoundMsg +0x24 the owner's ID and +0x28 the flags byte (x186),
        // netStopSoundMsg +0x24 the flags byte. Both callbacks consume 0x30 (DEFINE_QUEUE_TWO_MEMBER_MSG); a PS2
        // sends exactly these (the 2026-11-02 capture: [2,21 ... 'A_STREETS_LOUD' ...], 0x30 bytes each). The
        // original's unwritten stack bytes (+0xc, the tail) are zero here.
        for (std::uint32_t k = 0; k < 0x30; k += 4) m.write(data + k, 4, 0);
        m.write(data, 4, call(m, 0x42b1a0, {0}) << 2);
        m.write(data + 8, 4, static_cast<std::uint32_t>(type));
        for (std::uint32_t k = 0; k < 16; ++k)
            m.write(data + 0x10 + k, 1, k < name.size() ? static_cast<std::uint8_t>(name[k]) : 0);
        m.write(data + 0x20, 4, static_cast<std::uint32_t>(priority));
        if (stop) {
            m.write(data + 0x24, 1, flags);
        } else {
            m.write(data + 0x24, 4, owner_key);
            m.write(data + 0x28, 1, flags);
        }
        const auto result = dme_->send_message(m, 0x40, 0, recipient, 2, id, 0x30, data);
        if (result) throw std::runtime_error("LAN player sound send failed with DME error " + std::to_string(result));
        ++player_sounds_sent_;
    } catch (...) {
        sp_ = caller;
        throw;
    }
    sp_ = caller;
}

void LanNetCore::send_sound_object(bool stop,std::int32_t type,std::string_view name,std::uint32_t owner_key) {
    broadcast_sound(stop,false,type,name,0,owner_key,0);
}

void LanNetCore::broadcast_sound(bool stop,bool quip,std::int32_t type,std::string_view name,
                                 std::int32_t priority,std::uint32_t owner_key,std::uint8_t subtitle) {
    if(name.size()>15)throw std::runtime_error("LAN sound: name exceeds the retail field");
    std::vector<std::array<std::uint32_t,3>> fields{{8,4,static_cast<std::uint32_t>(type)},
                                                 {0x20,4,static_cast<std::uint32_t>(priority)}};
    for(std::size_t i=0;i<name.size();++i)
        fields.push_back({0x10+static_cast<std::uint32_t>(i),1,static_cast<std::uint8_t>(name[i])});
    if(stop)fields.push_back({0x24,1,0}); // 0020eba0 initializes immediate +1c0 to zero
    else {fields.push_back({0x24,4,owner_key});fields.push_back({0x28,1,subtitle});}
    // Fresh stack messages have stampKind 0. 003c9420 clones before writing
    // the original's immediate transport, then sends the clone to all peers.
    // SoundGOBJ constructors also send STOP while the background loader is
    // running. Borrow the network state synchronously; the in-level gate
    // below discards those early messages as in the original dispatcher.
    with_load_pump_paused([&]{
        if(send_world_packet(stop?0x4f53e0:(quip?0x4f53d0:0x4f53c0),
                             stop?0x20ea20:(quip?0x20ef50:0x20f620),0x30,
                             fields,0,0xffffffffU,0))++player_sounds_sent_;
    });
}

std::vector<LanNetCore::RemotePlayerSound> LanNetCore::take_player_sounds() {
    if (pump_.joinable())
        throw std::runtime_error("LAN player sound access during background load pump; defer until stop_load_pump");
    std::vector<RemotePlayerSound> out;
    out.swap(player_sounds_);
    return out;
}

std::vector<LanNetCore::RemoteNiShuttle> LanNetCore::take_ni_shuttles() {
    if (pump_.joinable())
        throw std::runtime_error("LAN NI shuttle access during background load pump; defer until stop_load_pump");
    std::vector<RemoteNiShuttle> out;
    out.swap(ni_shuttles_);
    return out;
}

void LanNetCore::send_ni_shuttle(std::uint32_t object, std::int32_t mode) {
    // 0023e720/790/820 default flags5: local queue plus broadcast, priority0.
    // NiEventWorld owns the local half; receipt and internal flags1 never call here.
    with_load_pump_paused([&]{
        send_world_packet(0x4f7c40,0x23fb30,12,{{8,4,static_cast<std::uint32_t>(mode)}},
                          object,0xffffffffU,0);
    });
}

void LanNetCore::send_ni_camera(std::uint32_t object, bool remove) {
    // cNICameraMsg_Pack 0023f920: 12 bytes; +8 is the low byte of +24.
    // 00237780 / 00237650 / 0023f680 all send only from the session host.
    if (!memory_.read(dme::kNetworkGame, 1) || !memory_.read(dme::kHostRole, 1)) return;
    send_world_packet(0x4f7c48, 0x23f920, 12, {{8, 1, remove ? 1U : 0U}},
                      object, 0xffffffffU, 0x40);
}

std::uint32_t LanNetCore::receive_player_sound(std::uint32_t origin, std::uint32_t data, bool stop) {
    auto& m = memory_;
    // 0020edd0 / 0020e8b0 / 0020f4a0 always clear the receive guard,
    // including already-busy and out-of-level entry. Exceptions are port-only.
    if(!m.read(dme::kBusy,1))m.write(dme::kBusy,1,1);
    struct ReceiveEnd {
        LevelLoadMemory& memory;
        ~ReceiveEnd(){memory.write(dme::kBusy,1,0);}
    } receive_end{m};
    // 134x3c: DEFINE_QUEUE_TWO_MEMBER_MSG (0020edd0 / 0020e8b0) consumes 0x30: the record send_player_sound writes.
    const auto size = 0x30U;
    const auto available = dme_->incoming_message_remaining();
    if (available != 0xffffffffU && available < size)
        unhosted(stop ? 0x20e8b0 : 0x20edd0, "a truncated player sound message");
    if (!m.read(dme::kInLevel, 1)) return size;
    RemotePlayerSound sound;
    sound.origin = static_cast<std::uint16_t>(origin);
    sound.stop = stop;
    sound.type = static_cast<std::int32_t>(m.read(data + 8));
    for (std::uint32_t k = 0; k < 16; ++k) {
        const auto c = static_cast<char>(m.read(data + 0x10 + k, 1));
        if (!c) break;
        sound.name.push_back(c);
    }
    if (sound.name.size() == 16 ||
        m.read(data + 0x10 + static_cast<std::uint32_t>(sound.name.size()), 1) != 0)
        unhosted(stop ? 0x20e8b0 : 0x20edd0, "a player sound name without a terminator");
    sound.priority = static_cast<std::int32_t>(m.read(data + 0x20));
    if (stop) {
        sound.flags = static_cast<std::uint8_t>(m.read(data + 0x24, 1));
    } else {
        sound.owner_key = m.read(data + 0x24);
        sound.flags = static_cast<std::uint8_t>(m.read(data + 0x28, 1));
    }
    sound.receipt_order=next_world_message_order();
    player_sounds_.push_back(std::move(sound));
    ++player_sounds_received_;
    return size;
}

void LanNetCore::send_agent_update(std::span<const std::uint8_t> inner) {
    if (pump_.joinable())
        throw std::runtime_error("LAN agent update during background load pump; defer until stop_load_pump");
    if (inner.size() < 3 || inner.size() > 0x100 || inner[0] != dme_->local_index())
        throw std::runtime_error("LAN agent update: invalid local AgentData stream");
    auto& m = memory_;
    const auto type = m.read(0x5061c8);  // 002824d0's DME registration, category 2
    const auto id = m.read(0x4ea0a0);    // 004c3700's generic inner registration
    if (!type || id != 0 || m.read(0x5061d8) != 34)
        unhosted(0x12eee0, "the AgentUpdate message registrations are unavailable");
    const auto caller = sp_;
    sp_ -= 0x200;
    const auto packet = sp_ + 0x20;
    try {
        // 0012eee0 chooses NetObj key 0, flags 4 (all peers). 002823e0
        // writes Event_PackHeader, a 16-bit body length and the registered
        // inner ID, then 00138820 writes the already encoded inner stream.
        // Synthetic bytes are fully defined; the original stack message has
        // uninitialised fields that are not serialized by this path.
        m.write(packet, 4, call(m, 0x42b1a0, {0}) << 2);  // transport +0x18 = 0
        m.write(packet + 4, 4, 0);
        m.write(packet + 8, 2, static_cast<std::uint32_t>(inner.size()));
        m.write(packet + 0xa, 2, id);
        for (std::size_t i = 0; i < inner.size(); ++i) m.write(packet + 0xc + static_cast<std::uint32_t>(i), 1, inner[i]);
        // Full updates set +0x1c=0x40 (ordered). A stats-only message leaves
        // that ctor field zero; 003fad50 still uses the native send path.
        if (call(m, 0x3fad50, {type, static_cast<std::uint32_t>(inner.size() + 0xc), packet,
                               0xffffffffU, inner[1] ? 0U : 0x40U})) ++agent_updates_sent_;
    } catch (...) {
        sp_ = caller;
        throw;
    }
    sp_ = caller;
}

std::uint32_t LanNetCore::receive_generic_message(std::uint32_t origin, std::uint32_t data) {
    auto& m = memory_;
    const auto available = dme_->incoming_message_remaining();
    if (available != 0xffffffffU && available < 0xc)
        unhosted(0x2822f0, "a truncated generic cNetMsg header");
    const auto len = m.read(data + 8, 2);
    if (len > 0x100) unhosted(0x2822f0, "an oversized generic cNetMsg body");
    const auto consumed = len + 0xc;
    if (available != 0xffffffffU && consumed > available)
        unhosted(0x2822f0, "a truncated generic cNetMsg body");
    // 002822f0's guard runs on every callback; before in-level it consumes
    // the packet but does not dispatch the registered inner receiver.
    m.write(dme::kBusy, 1, 1);
    try {
        if (m.read(dme::kInLevel, 1)) {
            const auto id = static_cast<std::int16_t>(m.read(data + 0xa, 2));
            if (id == static_cast<std::int32_t>(m.read(0x4ea0a0))) {
                if (len < 3 || origin >= 4) unhosted(0x12f0d0, "an invalid AgentUpdate stream or origin");
                RemoteAgentUpdate update;
                update.origin = static_cast<std::uint16_t>(origin);
                update.timestamp = m.read(data) >> 2;
                update.target_key = m.read(data + 4);
                update.inner.reserve(len);
                for (std::uint32_t i = 0; i < len; ++i)
                    update.inner.push_back(static_cast<std::uint8_t>(m.read(data + 0xc + i, 1)));
                update.client = update.inner[0];
                if (update.client >= 4) unhosted(0x12f0d0, "an AgentUpdate client outside four slots");
                // 0012f0d0 indexes G+0x1c8 with the declared client byte. It
                // may differ from the immediate origin when the host forwards.
                if(auto receiver=agent_update_receiver_)receiver(update);
                else agent_updates_.push_back(std::move(update));
                ++agent_updates_received_;
            } else if (id == static_cast<std::int32_t>(m.read(0x4ee938))) {
                // 0017a080 reads cNetMsg_GetGOBJ into +24, sets +20=1,
                // and queues to the header's target only if it exists.
                if (len != 4) unhosted(0x17a080, "an invalid cHumanSeenMsg payload size");
                RemoteHumanSeen seen;
                seen.origin=static_cast<std::uint16_t>(origin);
                seen.timestamp=m.read(data)>>2;
                seen.target_key=m.read(data+4);seen.who_key=m.read(data+0xc);
                if(beam_target_generation_)seen.target_generation=beam_target_generation_(seen.target_key);
                if(seen.who_key!=0xffffffffU){
                    seen.who_human_token=shock_target_token(seen.who_key);
                    if(beam_who_generation_)
                        seen.who_gobj_generation=beam_who_generation_(seen.who_key);
                }
                if(seen.target_generation)human_seen_.push_back(seen);
            } else if(id==static_cast<std::int32_t>(m.read(0x506220))){
                if(len!=4)unhosted(0x282880,"an invalid cBeamMsg payload size");
                RemoteBeam beam;
                beam.origin=static_cast<std::uint16_t>(origin);
                beam.timestamp=m.read(data)>>2;
                beam.target_key=m.read(data+4);beam.who_key=m.read(data+0xc);
                if(beam_target_generation_)beam.target_generation=beam_target_generation_(beam.target_key);
                if(beam.who_key!=0xffffffffU){
                    beam.who_human_token=shock_target_token(beam.who_key);
                    if(beam_who_generation_)
                        beam.who_gobj_generation=beam_who_generation_(beam.who_key);
                }
                if(beam.target_generation)beams_.push_back(beam);
            } else if (id == static_cast<std::int32_t>(m.read(0x506448))) {
                // 0029bba0: two cNetMsg_GetInt reads, then a local-human
                // client-index comparison. No header GOBJ lookup or host gate.
                if(len!=8)unhosted(0x29bba0,"an invalid cNetKickMsg payload size");
                const auto kicker=static_cast<std::int32_t>(m.read(data+0xc));
                const auto victim=static_cast<std::int32_t>(m.read(data+0x10));
                if(local_set_&&victim==static_cast<std::int32_t>(local_client_index())) {
                    const RemoteKick event{static_cast<std::uint16_t>(origin),m.read(data)>>2,kicker,victim};
                    if(auto receiver=kick_receiver_)receiver(event);
                    else kicks_.push_back(event);
                }
            } else if (id == static_cast<std::int32_t>(m.read(0x4ef038))) {
                if (len != 1) unhosted(0x185630,"an invalid cNetForceHolsterMsg payload size");
                // 00185630 consumes this byte but ignores its value.
                (void)m.read(data+0xc,1);
                RemoteForceHolster h;
                h.origin=static_cast<std::uint16_t>(origin);
                h.timestamp=m.read(data)>>2;
                h.target_key=m.read(data+4);
                h.target_token=shock_target_token(h.target_key);
                const auto entry=net_map_field_001bb080(m,h.target_key);
                h.target_object=entry?m.read(entry):0;
                if(h.target_token&&h.target_object){
                    h.remote_human=remote_human_token(h.target_key)!=0;
                    h.actor_incarnation=!h.remote_human&&shock_actor_binding_
                        ?shock_actor_binding_(h.target_key):0;
                    force_holsters_.push_back(h);
                    RemoteHumanLifecycle event;
                    event.kind=RemoteHumanLifecycle::Kind::force_holster;
                    event.force_holster=h;
                    append_human_lifecycle(std::move(event));
                }
            } else if (id == static_cast<std::int32_t>(m.read(0x4f5400))) {
                if(len!=4)unhosted(0x2101d0,"an invalid cMaxActiveNpcCountMsg payload size");
                const auto key=m.read(data+4);
                const auto entry=net_map_field_001bb080(m,key);
                const auto target=entry?m.read(entry):0;
                if(target){
                    RemotePlayerMaxActiveNpcCount value{
                        static_cast<std::uint16_t>(origin),m.read(data)>>2,key,
                        static_cast<std::int32_t>(m.read(data+0xc)),shock_target_token(key),
                        shock_actor_binding_?shock_actor_binding_(key):0,capture_queued_actor(key,target)};
                    player_max_active_npc_counts_.push_back(value);
                    RemoteHumanLifecycle event;event.kind=RemoteHumanLifecycle::Kind::max_npc_count;
                    event.max_npc_count=value;append_human_lifecycle(std::move(event));
                }
            } else if (id == static_cast<std::int32_t>(m.read(0x4f7a10))) {
                if(len!=1)unhosted(0x22f210,"an invalid cTimerExpiredMsg payload size");
                const auto key=m.read(data+4);
                const auto entry=net_map_field_001bb080(m,key);
                const auto raw=entry?m.read(entry):0;
                if(raw){
                    RemoteTimerExpired expiry{static_cast<std::uint16_t>(origin),m.read(data)>>2,
                        key,static_cast<std::int32_t>(std::bit_cast<std::int8_t>(static_cast<std::uint8_t>(m.read(data+0xc,1)))),
                        timer_expired_binding(key).value_or(TimerExpiredBinding{}),remote_human_token(key),
                        capture_queued_actor(key,raw)};
                    expiry.receipt_clock=call(m,0x42b1a0,{0});
                    timer_expired_.push_back(expiry);
                    RemoteHumanLifecycle event;event.kind=RemoteHumanLifecycle::Kind::timer_expired;
                    event.timer_expired=expiry;append_human_lifecycle(std::move(event));
                }
            } else if (id == static_cast<std::int32_t>(m.read(0x506250)) ||
                       id == static_cast<std::int32_t>(m.read(0x506268))) {
                const bool create=id==static_cast<std::int32_t>(m.read(0x506250));
                if(create){
                    if(len<7||len!=7+((m.read(data+0x10,1)!=0)?16U:0U)+
                                      ((m.read(data+0x11,1)!=0)?44U:0U))
                        unhosted(0x283da0,"an invalid cNetCreateTankMsg body size");
                }else if(len!=9)unhosted(0x2838b0,"an invalid cNetUpdateTankMsg body size");
                RemoteTankMessage value;
                value.origin=static_cast<std::uint16_t>(origin);
                value.timestamp=m.read(data)>>2;value.target_key=m.read(data+4);
                value.id=static_cast<std::uint8_t>(id);
                bool accepted=true;
                if(create){
                    value.target_generation=tank_target_binding(value.target_key,true);
                    if(!value.target_generation)
                        unhosted(0x283e10,"a received tank create has no live body NIE binding; the native null-body construction is not hosted");
                    const auto tank_id=m.read(data+0xc);
                    value.pending_token=tank_pending_next_++;
                    tank_pending_creates_[tank_id]=value.pending_token;
                }else if(const auto pending=tank_pending_creates_.find(value.target_key);
                         pending!=tank_pending_creates_.end())value.pending_token=pending->second;
                else{
                    value.target_generation=tank_target_binding(value.target_key,false);
                    if(!value.target_generation)accepted=false;
                }
                if(accepted){
                    value.body.reserve(len);
                    for(std::uint32_t i=0;i<len;++i)
                        value.body.push_back(static_cast<std::uint8_t>(m.read(data+0xc+i,1)));
                    tank_messages_.push_back(std::move(value));
                }
            } else if (id == static_cast<std::int32_t>(m.read(0x52af18))) {
                if(len!=1)unhosted(0x326c00,"an invalid cEnableSuperJumpMsg payload size");
                const auto key=m.read(data+4);
                const auto token=shock_target_token(key);
                const auto entry=net_map_field_001bb080(m,key),target=entry?m.read(entry):0;
                if(token&&target){
                    const auto human=remote_human_token(key);
                    const auto actor=human?0:(shock_actor_binding_?shock_actor_binding_(key):0);
                    RemoteSuperJump value{static_cast<std::uint16_t>(origin),m.read(data)>>2,key,
                        m.read(data+0xc,1)!=0,token,actor,human,target};
                    super_jumps_.push_back(value);
                    RemoteHumanLifecycle event;event.kind=RemoteHumanLifecycle::Kind::super_jump;
                    event.super_jump=value;append_human_lifecycle(std::move(event));
                }
            } else if (id == static_cast<std::int32_t>(m.read(0x4ef080))) {
                if (len != 9) unhosted(0x184f90, "an invalid cNetShockMsg payload size");
                const auto key=m.read(data+4);
                const auto token=shock_target_token(key);
                const auto entry=net_map_field_001bb080(m,key);
                const auto target=entry?m.read(entry):0;
                if(token&&target){
                    const auto actor=shock_actor_binding_?shock_actor_binding_(key):0;
                    shocks_.push_back({static_cast<std::uint16_t>(origin),m.read(data)>>2,key,
                        static_cast<std::uint8_t>(m.read(data+0xc,1)!=0),
                        std::bit_cast<float>(m.read(data+0xd)),std::bit_cast<float>(m.read(data+0x11)),token,actor,
                        remote_human_token(key)!=0,target});
                    RemoteHumanLifecycle event;
                    event.kind=RemoteHumanLifecycle::Kind::shock;
                    event.shock=shocks_.back();
                    append_human_lifecycle(std::move(event));
                }
            } else if (id == static_cast<std::int32_t>(m.read(0x4ef010))) {
                if (len != 6) unhosted(0x187230, "an invalid cNetUpdateStatsMsg payload size");
                RemoteKillStatistics statistics;
                statistics.origin = static_cast<std::uint16_t>(origin);
                statistics.timestamp = m.read(data) >> 2;
                statistics.victim_key = m.read(data + 4);
                statistics.killer_key = m.read(data + 0xc);
                statistics.type = static_cast<std::uint8_t>(m.read(data + 0x10, 1));
                statistics.category = static_cast<std::uint8_t>(m.read(data + 0x11, 1));
                // 00186f30 returns with no effect, before reading the victim, unless the killer resolves
                // (0x186f58), has a +0x58 controller (0x186f64) and that controller's +0x54 IsPlayer answers
                // non-zero (0x186f98). Only Player 004d9cf0 (00175330) and cNetPlayer 004de530 (002d7c70)
                // answer 1: the local player and remote humans. Any other killer is the original's no-op.
                const bool local_killer = statistics.killer_key == local_player_key();
                bool remote_killer = false;
                for (const auto& [key, human] : remote_keys_) remote_killer = remote_killer || key == statistics.killer_key;
                if (!local_killer && remote_killer)  // 0x187120: the original re-forwards to the killer's owner
                    unhosted(0x187230, "cNetUpdateStatsMsg does not name this console's local player");
                if (local_killer) {
                    if (!has_npc(statistics.victim_key))
                        unhosted(0x187230, "cNetUpdateStatsMsg victim is not a registered NPC");
                    kill_statistics_.push_back(statistics);
                    ++kill_statistics_received_;
                }

            } else if (id == static_cast<std::int32_t>(m.read(0x4f7dc8))) {
                // 002822f0 dispatches without an origin filter; 00245750 applies
                // the timer regardless of sender slot (a migrated host need not be 0).
                if (len < 7 || len > 22) unhosted(0x245750, "an invalid cNetTimerMsg payload size");
                const auto text_bytes = m.read(data + 0x10, 2);
                if (!text_bytes || text_bytes > 16 || len != 6 + text_bytes ||
                    m.read(data + 0x11 + text_bytes, 1) != 0)
                    unhosted(0x245750, "an invalid cNetTimerMsg localization key");
                RemoteGlobalTimer timer;
                timer.origin = static_cast<std::uint16_t>(origin);
                timer.end = std::bit_cast<float>(m.read(data + 0xc));
                timer.timestamp = m.read(data) >> 2;
                timer.target_key = m.read(data + 4);
                timer.label_key.reserve(text_bytes - 1);
                for (std::uint32_t i = 0; i + 1 < text_bytes; ++i) {
                    const auto byte = static_cast<char>(m.read(data + 0x12 + i, 1));
                    if (!byte) unhosted(0x245750, "an embedded NUL in cNetTimerMsg's localization key");
                    timer.label_key.push_back(byte);
                }
                if(auto receiver=global_timer_receiver_)receiver(timer);
                else global_timers_.push_back(std::move(timer));
                ++global_timers_received_;
            } else if (id == static_cast<std::int32_t>(m.read(0x4f8588))) {
                if (len != 8) unhosted(0x2679f0, "an invalid cNetLocalTimerMsg payload size");
                RemotePersonalTimer timer;
                timer.origin = static_cast<std::uint16_t>(origin);
                timer.seconds = std::bit_cast<float>(m.read(data + 0xc));
                timer.localization_key = static_cast<std::int32_t>(m.read(data + 0x10));
                timer.timestamp = m.read(data) >> 2;
                timer.target_key = m.read(data + 4);
                const auto target_entry=net_map_field_001bb080(m,timer.target_key);
                if(!target_entry||!m.read(target_entry))
                    unhosted(0x2679f0,"a cNetLocalTimerMsg without a mapped target");
                if(auto receiver=personal_timer_receiver_)receiver(timer);
                else personal_timers_.push_back(timer);
                ++personal_timers_received_;
            } else if (id == static_cast<std::int32_t>(m.read(0x4eeea0))) {
                if (len != 2) unhosted(0x199190, "an invalid cNetSetFlagMsg payload size");
                const auto selector = static_cast<std::uint8_t>(m.read(data + 0xc, 1));
                // Unknown selectors are ignored by 00199190, including negative signed bytes.
                const auto entry=net_map_field_001bb080(m,m.read(data+4));
                const auto target=entry?m.read(entry):0;
                if(selector<=2&&target){
                    RemoteHumanFlag flag{m.read(data+4),selector,
                        static_cast<std::uint8_t>(m.read(data+0xd,1)!=0),target};
                    human_flags_.push_back(flag);
                    RemoteHumanLifecycle event;event.kind=RemoteHumanLifecycle::Kind::human_flag;
                    event.human_flag=flag;append_human_lifecycle(std::move(event));
                }
            } else if (id == static_cast<std::int32_t>(m.read(0x4eeed8))) {
                if (len != 16) unhosted(0x197440,"an invalid cNetThrowStarMsg payload size");
                RemoteStarThrow star;
                star.origin=static_cast<std::uint16_t>(origin);
                star.timestamp=m.read(data)>>2;
                star.owner_key=m.read(data+4);
                star.target_id=m.read(data+0xc);
                for(std::size_t i=0;i<3;++i)star.point[i]=std::bit_cast<float>(
                    m.read(data+0x10+static_cast<std::uint32_t>(4*i)));
                const auto entry=net_map_field_001bb080(m,star.owner_key);
                star.owner_object=entry?m.read(entry):0;
                star.owner_token=shock_target_token(star.owner_key);
                if(star.owner_token&&star.owner_object){
                    star.remote_human=remote_human_token(star.owner_key)!=0;
                    star.owner_actor_incarnation=!star.remote_human&&shock_actor_binding_
                        ?shock_actor_binding_(star.owner_key):0;
                    star_throws_.push_back(star);
                    RemoteHumanLifecycle event;
                    event.kind=RemoteHumanLifecycle::Kind::star;
                    event.star=star;append_human_lifecycle(std::move(event));
                }
            } else if (id == static_cast<std::int32_t>(m.read(0x4eeef0))) {
                if (len != 5) unhosted(0x197380,"an invalid cNetMeleeAttackMsg payload size");
                RemoteMeleeAttack melee;
                melee.origin=static_cast<std::uint16_t>(origin);
                melee.timestamp=m.read(data)>>2;
                melee.owner_key=m.read(data+4);
                melee.target_key=m.read(data+0xc);
                melee.takedown=m.read(data+0x10,1)!=0;
                const auto entry=net_map_field_001bb080(m,melee.owner_key);
                melee.owner_object=entry?m.read(entry):0;
                melee.owner_token=shock_target_token(melee.owner_key);
                if(melee.owner_token&&melee.owner_object){
                    melee.remote_human=remote_human_token(melee.owner_key)!=0;
                    melee.owner_actor_incarnation=!melee.remote_human&&shock_actor_binding_
                        ?shock_actor_binding_(melee.owner_key):0;
                    if(melee.target_key!=0xffffffffU){
                        melee.target_human_token=shock_target_token(melee.target_key);
                        melee.target_remote_human=remote_human_token(melee.target_key)!=0;
                        if(melee.target_remote_human)melee.target_object=lookup_gobj(melee.target_key,false);
                        if(melee.target_human_token){
                            if(!melee.target_remote_human)
                                melee.target_actor_incarnation=shock_actor_binding_?shock_actor_binding_(melee.target_key):0;
                        }
                        else if(melee_gobj_generation_)
                            melee.target_gobj_generation=melee_gobj_generation_(melee.target_key);
                    }
                    melee_attacks_.push_back(melee);
                    RemoteHumanLifecycle event;event.kind=RemoteHumanLifecycle::Kind::melee;
                    event.melee=melee;append_human_lifecycle(std::move(event));
                }
            } else if (id == static_cast<std::int32_t>(m.read(0x4eee88))) {
                if (len != 1) unhosted(0x199500, "an invalid cEquipGogglesMsg payload size");
                const auto key=m.read(data+4),entry=net_map_field_001bb080(m,key);
                const auto target=entry?m.read(entry):0;
                if(target){
                    RemoteGoggles goggles{static_cast<std::uint16_t>(origin),m.read(data)>>2,key,
                        static_cast<std::uint8_t>(m.read(data+0xc,1)!=0),target};
                    goggles_.push_back(goggles);
                    RemoteHumanLifecycle event;event.kind=RemoteHumanLifecycle::Kind::goggles;
                    event.goggles=goggles;append_human_lifecycle(std::move(event));
                }
                ++goggles_received_;
            } else if (id == static_cast<std::int32_t>(m.read(0x4f5418))) {
                // 0020ffd0 reads the word, narrows to signed char and calls
                // 00232b50 without looking up the header GOBJ.
                if (len != 4) unhosted(0x20ffd0, "an invalid cAtmosphericEffectMsg payload size");
                atmospheres_.push_back({static_cast<std::uint16_t>(origin), m.read(data) >> 2,
                    m.read(data + 4), static_cast<std::uint8_t>(m.read(data + 0xc))});
                ++atmospheres_received_;
            } else if (id == static_cast<std::int32_t>(m.read(0x4f2cf0))) {
                // 001c7500: empty body; the target in the generic header is unused.
                if (len != 0) unhosted(0x1c7500, "an invalid cStopAllQuipsMsg payload size");
                quip_effects_.push_back({true, static_cast<std::uint16_t>(origin),
                    m.read(data) >> 2, m.read(data + 4), -1, 0, next_world_message_order()});
            } else if (id == static_cast<std::int32_t>(m.read(0x4f2d08))) {
                // 001c7340: signed tag ID and argument, no target lookup.
                if (len != 8) unhosted(0x1c7340, "an invalid cPlayQuipMsg payload size");
                quip_effects_.push_back({false, static_cast<std::uint16_t>(origin),
                    m.read(data) >> 2, m.read(data + 4),
                    static_cast<std::int32_t>(m.read(data + 0xc)),
                    static_cast<std::int32_t>(m.read(data + 0x10)), next_world_message_order()});
            } else if (id == static_cast<std::int32_t>(m.read(0x4f7bf0)) ||
                       id == static_cast<std::int32_t>(m.read(0x4f7c08))) {
                const bool particle=id==static_cast<std::int32_t>(m.read(0x4f7bf0));
                if(len!=(particle?5U:12U))
                    unhosted(particle?0x230c80:0x230920,"an invalid cNetSpawnParticle/LightMsg payload size");
                RemoteSpecFx fx;
                fx.kind=particle?RemoteSpecFx::Kind::particle:RemoteSpecFx::Kind::light;
                fx.origin=static_cast<std::uint16_t>(origin);
                fx.timestamp=m.read(data)>>2;
                fx.envelope_key=m.read(data+4);
                fx.object_key=m.read(data+0xc); // 00282160, inner GOBJ, not the envelope target.
                if(particle)fx.particle=static_cast<std::int8_t>(m.read(data+0x10,1));
                else{
                    fx.outer=std::bit_cast<float>(m.read(data+0x10));
                    fx.end=std::bit_cast<float>(m.read(data+0x14));
                }
                // The original resolves the inner GOBJ and reads +e4 inside
                // the callback. Keep that pose across remove/recreate before
                // the play's effect service can drain this event.
                if(!spec_fx_target_capture_)unhosted(particle?0x230ce0:0x230980,"the SpecFx GOBJ lookup is not hosted");
                fx.remote_human_token=remote_human_token(fx.object_key);
                fx.remote_human=fx.remote_human_token!=0;
                fx.pose_after_moves=fx.remote_human&&std::ranges::any_of(remote_human_lifecycle_,
                    [&](const RemoteHumanLifecycle& e){return e.kind==RemoteHumanLifecycle::Kind::move&&
                        e.move.key==fx.object_key&&e.move.target_token==fx.remote_human_token;});
                const auto target=fx.pose_after_moves?std::optional<SpecFxTarget>{}
                    :spec_fx_target_capture_(fx.object_key);
                if(fx.pose_after_moves){
                    fx.object_generation=fx.remote_human_token;
                }else if(target&&target->generation){
                    fx.object_generation=target->generation;
                    fx.position=target->position;
                }else if(fx.remote_human){
                    // A new cNetPlayer may exist in the native NetMap before
                    // the play has replayed its ordered create. Its constructor
                    // matrix is the pose at that point.
                    const auto created=std::find_if(remote_human_lifecycle_.rbegin(),remote_human_lifecycle_.rend(),
                        [&](const RemoteHumanLifecycle& e){return e.kind==RemoteHumanLifecycle::Kind::created&&
                            e.created.key==fx.object_key&&e.created.token==fx.remote_human_token;});
                    if(created==remote_human_lifecycle_.rend())
                        unhosted(particle?0x230ce0:0x230980,
                            "remote SpecFx has no materialized pose or constructor event");
                    fx.object_generation=fx.remote_human_token;
                    fx.position={created->created.matrix[12],created->created.matrix[13],
                                 created->created.matrix[14],1.0F};
                }else unhosted(particle?0x230ce0:0x230980,"the SpecFx inner GOBJ has no live target");
                spec_fx_.push_back(fx);
                if(fx.remote_human){
                    RemoteHumanLifecycle event;
                    event.kind=RemoteHumanLifecycle::Kind::spec_fx;
                    event.spec_fx=fx;
                    append_human_lifecycle(std::move(event));
                }
            } else if (id == static_cast<std::int32_t>(m.read(0x4f7eb0)) ||
                       id == static_cast<std::int32_t>(m.read(0x4f7ef0))) {
                if(len!=12)unhosted(id==17?0x258b50:0x258770,"an invalid backpack script notice body");
                RemoteBackpackScriptNotice notice;
                notice.origin=static_cast<std::uint16_t>(origin);
                notice.timestamp=m.read(data)>>2;
                notice.target_key=m.read(data+4);
                notice.who_key=m.read(data+0xc);
                notice.a=std::bit_cast<std::int32_t>(m.read(data+0x10));
                notice.b=std::bit_cast<std::int32_t>(m.read(data+0x14));
                notice.inner_id=static_cast<std::uint8_t>(id);
                notice.queue_order=reserve_actor_message_order();
                // 002822f0 resolves the envelope target before invoking
                // 00258b50/00258770. A preceding type-0 create in this same
                // callback batch materializes before the notice natively.
                notice.target_present=backpack_bindings_.contains(notice.target_key)||
                                      pending_backpack_creates_.contains(notice.target_key);
                if(const auto found=backpack_bindings_.find(notice.target_key);found!=backpack_bindings_.end())
                    notice.target_object=found->second.second;
                if(notice.target_present)notice.target_token=backpack_target_tokens_.at(notice.target_key);
                if(notice.who_key!=0xffffffffU){
                    notice.who_token=shock_target_token(notice.who_key);
                    for(const auto& [key,human]:remote_keys_)
                        if(key==notice.who_key){notice.who_remote_object=human;break;}
                    if(!notice.who_token&&melee_gobj_generation_)
                        notice.who_gobj_generation=melee_gobj_generation_(notice.who_key);
                    if(!notice.who_token&&!notice.who_gobj_generation)
                        notice.who_unhosted=backpack_bindings_.contains(notice.who_key)||
                            pending_backpack_creates_.contains(notice.who_key)||
                            (backpack_notice_who_live_&&backpack_notice_who_live_(notice.who_key));
                }
                remote_backpack_events_.push_back({std::nullopt,notice});
            } else if (id == static_cast<std::int32_t>(m.read(0x5061b8))) {
                // 00281620 / 00281680: the header key names the actor (type 0)
                // or backpack (other types); the inner stream starts with type,
                // owner and the backpack's object ID.
                if (len < 6) unhosted(0x281620, "a short cNetBackpackMsg payload");
                const auto kind = static_cast<std::uint8_t>(m.read(data + 0xc, 1));
                const bool packed = kind == 0 || kind == 3;
                if (kind > 5 || (packed ? len == 6 : len != 6) || len > 6 + LanDme::kBackpackContentsMax)
                    unhosted(0x281620, "an invalid cNetBackpackMsg payload");
                RemoteBackpack backpack;
                backpack.origin = static_cast<std::uint16_t>(origin);
                backpack.type = kind;
                backpack.owner = static_cast<std::uint8_t>(m.read(data + 0xd, 1));
                backpack.backpack = m.read(data + 0xe);
                backpack.target = m.read(data + 4);
                backpack.contents.reserve(len - 6);
                for (std::uint32_t i = 6; i < len; ++i)
                    backpack.contents.push_back(static_cast<std::uint8_t>(m.read(data + 0xc + i, 1)));
                retail_backpacks_.push_back(std::move(backpack));
                remote_backpack_events_.push_back({retail_backpacks_.back(),std::nullopt});
                if(kind==0){
                    const auto key=retail_backpacks_.back().backpack;
                    pending_backpack_creates_.insert(key);
                    backpack_target_tokens_[key]=++next_backpack_target_token_;
                }
            } else if (id == static_cast<std::int32_t>(m.read(0x504058))) {
                if (len != 1 && len != 20) unhosted(0x27bb70, "an invalid cNetTaserMsg payload size");
                RemoteTaser taser;
                taser.origin = static_cast<std::uint16_t>(origin);
                taser.timestamp = m.read(data) >> 2;
                taser.owner_key = m.read(data + 4);
                taser.mode = static_cast<std::uint8_t>(m.read(data + 0xc, 1));
                if ((taser.mode == 2) != (len == 1))
                    unhosted(0x27bb70, "a cNetTaserMsg mode with the wrong body length");
                if (len == 20) {
                    taser.target_key = m.read(data + 0xd);
                    for (std::size_t i=0;i<3;++i) taser.point[i] = std::bit_cast<float>(
                        m.read(data + 0x11 + static_cast<std::uint32_t>(4*i)));
                    taser.a = static_cast<std::int8_t>(m.read(data + 0x1d, 1));
                    taser.aim_view = m.read(data + 0x1e, 1) != 0;
                    taser.c = static_cast<std::int8_t>(m.read(data + 0x1f, 1));
                }
                const auto entry=net_map_field_001bb080(m,taser.owner_key);
                taser.owner_object=entry?m.read(entry):0;
                taser.owner_token=shock_target_token(taser.owner_key);
                if(taser.owner_token&&taser.owner_object){
                    taser.remote_human=remote_human_token(taser.owner_key)!=0;
                    taser.owner_actor_incarnation=!taser.remote_human&&shock_actor_binding_
                        ?shock_actor_binding_(taser.owner_key):0;
                    if(taser.mode!=2&&taser.target_key!=0xffffffffU){
                        taser.target_human_token=shock_target_token(taser.target_key);
                        taser.target_remote_human=remote_human_token(taser.target_key)!=0;
                        if(taser.target_remote_human)taser.target_object=lookup_gobj(taser.target_key,false);
                        if(taser.target_human_token){
                            if(!taser.target_remote_human&&shock_actor_binding_)
                                taser.target_actor_incarnation=shock_actor_binding_(taser.target_key);
                        }else if(melee_gobj_generation_)
                            taser.target_gobj_generation=melee_gobj_generation_(taser.target_key);
                    }
                    tasers_.push_back(taser);
                    RemoteHumanLifecycle event;event.kind=RemoteHumanLifecycle::Kind::taser;
                    event.taser=taser;append_human_lifecycle(std::move(event));
                }
            } else if (id == static_cast<std::int32_t>(m.read(0x504070))) {
                if (len != 20) unhosted(0x27c070, "an invalid cNetGrenadeMsg payload size");
                RemoteGrenade grenade;
                grenade.origin = static_cast<std::uint16_t>(origin);
                grenade.timestamp = m.read(data) >> 2;
                grenade.owner_key = m.read(data + 4);
                grenade.target_key = m.read(data + 0xc);
                for (std::size_t i=0;i<3;++i) grenade.point[i] = std::bit_cast<float>(
                    m.read(data + 0x10 + static_cast<std::uint32_t>(4*i)));
                grenade.arc = std::bit_cast<float>(m.read(data + 0x1c));
                const auto entry=net_map_field_001bb080(m,grenade.owner_key);
                grenade.owner_object=entry?m.read(entry):0;
                grenade.owner_token=shock_target_token(grenade.owner_key);
                if(grenade.owner_token&&grenade.owner_object){
                    grenade.remote_human=remote_human_token(grenade.owner_key)!=0;
                    grenade.owner_actor_incarnation=!grenade.remote_human&&shock_actor_binding_
                        ?shock_actor_binding_(grenade.owner_key):0;
                    grenades_.push_back(grenade);
                    RemoteHumanLifecycle event;
                    event.kind=RemoteHumanLifecycle::Kind::grenade;
                    event.grenade=grenade;append_human_lifecycle(std::move(event));
                }
            } else if (id == static_cast<std::int32_t>(m.read(0x5329c8))) {
                // 134lt12: 00333d60: one word (cNetMsg_GetInt), then 00333b90(001314f0(G, -1), the key, 0).
                if (len != 4) unhosted(0x333d60, "an invalid cNetAddObjectiveMsg payload size");
                RemoteAddObjective add;
                add.origin = static_cast<std::uint16_t>(origin);
                add.timestamp = m.read(data) >> 2;
                add.key = m.read(data + 4);
                add.string_index = static_cast<std::int32_t>(m.read(data + 0xc));
                add_objectives_.push_back(add);
                ++add_objectives_received_;
            } else if (id == static_cast<std::int32_t>(m.read(0x52ace0))) {
                // 00323ad0: two words; the play resolves the header key's object (0040c540) and its client.
                if (len != 8) unhosted(0x323ad0, "an invalid cNetQuickChatMsg payload size");
                RemoteQuickChat chat;
                chat.origin = static_cast<std::uint16_t>(origin);
                chat.key = m.read(data + 4);
                chat.a = static_cast<std::int32_t>(m.read(data + 0xc));
                chat.b = static_cast<std::int32_t>(m.read(data + 0x10));
                quick_chats_.push_back(chat);
                ++quick_chats_received_;
            } else if (id == static_cast<std::int32_t>(m.read(0x586160))) {
                if (len != 8) unhosted(0x45ebc0, "an invalid cDisplayClientInteractMsg payload size");
                const RemoteClientInteract prompt{static_cast<std::uint16_t>(origin), m.read(data) >> 2,
                    false, static_cast<std::int32_t>(m.read(data + 0xc)), m.read(data + 0x10)};
                if(auto receiver=client_interact_receiver_)receiver(prompt);
                else client_interacts_.push_back(prompt);
            } else if (id == static_cast<std::int32_t>(m.read(0x586178))) {
                if (len != 0) unhosted(0x45eb70, "an invalid cClearClientInteractMsg payload size");
                const RemoteClientInteract prompt{static_cast<std::uint16_t>(origin), m.read(data) >> 2,
                    true, -1, 0};
                if(auto receiver=client_interact_receiver_)receiver(prompt);
                else client_interacts_.push_back(prompt);
            } else if (id == static_cast<std::int32_t>(m.read(0x587fc8))) {
                if (len != 4) unhosted(0x470b20, "an invalid cNetInventoryMsg payload size");
                // 002822f0 resolves cNetObj_GetNetSystem before 00470b20 applies
                // the list mutation. A missing target consumes the payload;
                // it must not reach a later actor created under the same ID.
                const auto entry=net_map_field_001bb080(m,m.read(data+4));
                const auto target=entry?m.read(entry):0;
                if(target){
                    const RemoteItemInventory item{static_cast<std::uint16_t>(origin), m.read(data) >> 2,
                        m.read(data + 4), static_cast<std::int16_t>(m.read(data + 0xc, 2)),
                        static_cast<std::int8_t>(m.read(data + 0xe, 1)), m.read(data + 0xf, 1) != 0,target};
                    if(item_inventory_receiver_)item_inventory_receiver_(item);
                    else {
                        item_inventory_.push_back(item);
                        RemoteHumanLifecycle event;event.kind=RemoteHumanLifecycle::Kind::item_inventory;
                        event.item_inventory=item;append_human_lifecycle(std::move(event));
                    }
                }
            } else if (id == static_cast<std::int32_t>(m.read(0x588040))) {
                if (len != 1) unhosted(0x4768e0, "an invalid cActivateBodyTossMsg payload size");
                const auto entry=net_map_field_001bb080(m,m.read(data+4));
                const auto target=entry?m.read(entry):0;
                if(target){
                    RemoteBodyToss toss{static_cast<std::uint16_t>(origin),m.read(data)>>2,
                        m.read(data+4),m.read(data+0xc,1)!=0,target};
                    body_tosses_.push_back(toss);
                    RemoteHumanLifecycle event;event.kind=RemoteHumanLifecycle::Kind::body_toss;
                    event.body_toss=toss;append_human_lifecycle(std::move(event));
                }
            } else {
                unhosted(0x2822f0, "an unsupported generic cNetMsg inner ID");
            }
        }
    } catch (...) {
        m.write(dme::kBusy, 1, 0);
        throw;
    }
    m.write(dme::kBusy, 1, 0);
    return consumed;
}

void LanNetCore::set_agent_update_receiver(std::function<void(const RemoteAgentUpdate&)> receiver) {
    if(pump_.joinable())throw std::logic_error("Cannot bind AgentData gameplay during background load pump");
    agent_update_receiver_=std::move(receiver);
}

std::vector<LanNetCore::RemoteAgentUpdate> LanNetCore::take_agent_updates() {
    if (pump_.joinable())
        throw std::runtime_error("LAN agent update access during background load pump; defer until stop_load_pump");
    std::vector<RemoteAgentUpdate> out;
    out.swap(agent_updates_);
    return out;
}

void LanNetCore::send_end_level(std::uint8_t kind, bool quit) {
    if (pump_.joinable())
        throw std::runtime_error("LAN ENDLEVEL send during background load pump; defer until stop_load_pump");
    auto& m = memory_;
    // 0012fa60 gives clients flags 1 (local delivery only) and hosts the
    // constructor's flags 5 (local delivery plus broadcast). The gameplay
    // owner has already applied the local delivery before this transport call.
    if (!m.read(dme::kNetworkGame, 1) || !m.read(dme::kInLevel, 1) || !transport_.is_host()) return;
    const auto type = m.read(0x4f53a0);  // 002e9e50's category-2 registration
    if (!type) unhosted(0x12fa60, "the ENDLEVEL DME registration is unavailable");
    const auto caller = sp_;
    sp_ -= 0x100;
    const auto msg = sp_ + 0x20, type_out = sp_ + 0x60, packet = sp_ + 0x70;
    try {
        call(m, 0x3c9e30, {msg, 0x4f5398});
        m.write(msg, 4, 0x4dadb0);
        m.write(msg + 0x24, 1, kind);
        m.write(msg + 0x28, 4, quit ? 1U : 0U);
        // The native +9..+11 stack bytes are unspecified and ignored by
        // 0020e350. Give synthetic packets deterministic zero padding.
        m.write(packet + 9, 1, 0);
        m.write(packet + 0xa, 2, 0);
        if (call(m, 0x20e4c0, {msg, 0, type_out, 0, 0, 16, packet}) != 16 || m.read(type_out) != type)
            unhosted(0x20e4c0, "ENDLEVEL packet packing or registration failed");
        if (call(m, 0x3fad50, {type, 16, packet, 0xffffffffU, m.read(msg + 0x1c)})) ++end_levels_sent_;
        m.write(msg, 4, 0x4dadb0);
        call(m, 0x3c9d60, {msg, 0});
    } catch (...) {
        sp_ = caller;
        throw;
    }
    sp_ = caller;
}

void LanNetCore::send_blast(const RemoteBlast& b) {
    // 0021a200 sends before its local flash and delayed-damage scheduling.
    // The direct cNetObj_SendMessage target is zero, message byte +20 is 4,
    // and +1c is explicitly 0x40 (the sender's copy/dispatch flag).
    if (send_world_packet(0x51ee60, 0x2c65e0, 0x24,
                          {{8, 4, b.source_key}, {0xc, 4, static_cast<std::uint32_t>(b.damage)},
                           {0x10, 4, std::bit_cast<std::uint32_t>(b.strength)},
                           {0x14, 4, std::bit_cast<std::uint32_t>(b.inner)},
                           {0x18, 4, std::bit_cast<std::uint32_t>(b.outer)},
                           {0x1c, 4, b.skip_humans ? 1U : 0U}, {0x20, 4, b.kind ? 1U : 0U}},
                          0, 0xffffffffU, 0x40)) ++blasts_sent_;
}

std::vector<LanNetCore::RemoteBlast> LanNetCore::take_remote_blasts() {
    if (pump_.joinable()) throw std::runtime_error("LAN blast access during background load pump; defer until stop_load_pump");
    std::vector<RemoteBlast> out;
    out.swap(remote_blasts_);
    return out;
}

std::uint32_t LanNetCore::receive_blast_002c6370(std::uint32_t data) {
    auto& m = memory_;
    const auto available = dme_->incoming_message_remaining();
    if (available != 0xffffffffU && available < 0x24) unhosted(0x2c6370, "a truncated cNetCreateBlastMsg");
    m.write(dme::kBusy, 1, 1);  // 005723c8, cleared by the callback's tail
    try {
        if (m.read(dme::kInLevel, 1)) {
            const RemoteBlast blast{m.read(data + 8), static_cast<std::int32_t>(m.read(data + 0xc)),
                std::bit_cast<float>(m.read(data + 0x10)), std::bit_cast<float>(m.read(data + 0x14)),
                std::bit_cast<float>(m.read(data + 0x18)), m.read(data + 0x1c) != 0, m.read(data + 0x20) != 0};
            if (blast_receiver_) blast_receiver_(blast); // 002c6370 resolves and applies during the DME callback
            else remote_blasts_.push_back(blast);
            ++blasts_received_;
        }
    } catch (...) {
        m.write(dme::kBusy, 1, 0);
        throw;
    }
    m.write(dme::kBusy, 1, 0);
    return 0x24;
}

// 133lt4: 002ebba0(world, &out): the session host's client index (003fb020's kind-2 recipient).
std::uint16_t LanNetCore::session_host_client() {
    auto& m = memory_;
    const auto out = kScratch + 0x88;
    constexpr std::uint32_t sentinel = 0x5eed5eedU;
    m.write(out, 4, sentinel);
    call(m, 0x2ebba0, {m.read(dme::kWorld), out});
    const auto v = m.read(out);
    if (v == sentinel || v >= 4) unhosted(0x2ebba0, "the session host's client index is unavailable");
    return static_cast<std::uint16_t>(v);
}

bool LanNetCore::send_world_packet(std::uint32_t type_address, std::uint32_t pack, std::uint32_t size,
                                   const std::vector<std::array<std::uint32_t, 3>>& fields, std::uint32_t target_key,
                                   std::uint32_t recipient, std::uint32_t flags, std::optional<std::string_view> text) {
    if (pump_.joinable())
        throw std::runtime_error("LAN world message send during background load pump; defer until stop_load_pump");
    auto& m = memory_;
    // 003fb020 serializes and returns before 003fad50 while 005721d0 is clear.
    if (!m.read(dme::kNetworkGame, 1) || !m.read(dme::kInLevel, 1)) return false;
    const auto type = m.read(type_address);
    // 134lt15: cNetPathMsg (0x0051f0c8) is the first message the boot registration gives an ID (002d78c0 runs before
    // every other NetRegisterMessage 002e9e50 caller): its ID is 0.
    if ((!type && type_address != 0x51f0c8) || type >= 0x100) unhosted(pack, "the message's DME registration is unavailable");
    const auto caller = sp_;
    sp_ -= 0x100;
    const auto packet = sp_ + 0x20;
    bool sent = false;
    try {
        // The original's stack padding is undefined and ignored by the receives: zero for synthetic packets.
        for (std::uint32_t k = 0; k < size; ++k) m.write(packet + k, 1, 0);
        m.write(packet, 4, call(m, 0x42b1a0, {0}) << 2);  // Event_PackHeader 003c9ca0: transport +18 = 0
        m.write(packet + 4, 4, target_key);
        for (const auto& f : fields) m.write(packet + f[0], f[1], f[2]);
        if (text) {
            if (text->size() >= 0x40)
                unhosted(pack, "a label of 0x40 bytes or more (strncpy leaves it unterminated for the receive's strlen)");
            for (std::size_t i = 0; i < text->size(); ++i)
                m.write(packet + 0xc + static_cast<std::uint32_t>(i), 1, static_cast<std::uint8_t>((*text)[i]));
        }
        sent = call(m, 0x3fad50, {type, size, packet, recipient, flags}) != 0;
    } catch (...) {
        sp_ = caller;
        throw;
    }
    sp_ = caller;
    return sent;
}

void LanNetCore::send_hotbox_message(std::uint32_t target_key, std::uint8_t action, std::uint32_t code,
                                     std::uint32_t value, std::uint32_t who_key, std::optional<std::uint16_t> recipient,
                                     std::uint32_t flags) {
    const auto to = recipient ? (*recipient == kLanAll ? 0xffffffffU : *recipient) : session_host_client();
    if (send_world_packet(0x4ee6a0, 0x170160, 0x18, {{8, 4, action}, {0xc, 4, code}, {0x10, 4, value}, {0x14, 4, who_key}},
                          target_key, to, flags))
        ++hotbox_sent_;
}

std::vector<LanNetCore::RemoteHotbox> LanNetCore::take_remote_hotboxes() {
    if (pump_.joinable())
        throw std::runtime_error("LAN hotbox message access during background load pump; defer until stop_load_pump");
    std::vector<RemoteHotbox> out;
    out.swap(remote_hotboxes_);
    return out;
}

void LanNetCore::send_checkpoint(std::uint32_t target_key, std::uint32_t node_key, std::string_view label) {
    // 0022ded0 / 0022e080: the constructor's event byte 5 and +1c 0; 003fb020's flags & 0x15 send to a3 = -1.
    if (send_world_packet(0x4f7948, 0x22e680, 0x4c, {{8, 4, node_key}}, target_key, 0xffffffffU, 0, label))
        ++checkpoints_sent_;
}

std::vector<LanNetCore::RemoteCheckpoint> LanNetCore::take_remote_checkpoints() {
    if (pump_.joinable())
        throw std::runtime_error("LAN checkpoint message access during background load pump; defer until stop_load_pump");
    std::vector<RemoteCheckpoint> out;
    out.swap(remote_checkpoints_);
    return out;
}

void LanNetCore::send_lift_lock(std::uint32_t lift_key, std::int32_t floor, bool locked) {
    // 002155f0 / 00215530: event byte 4, +1c 0, cNetObj_SendMessage(+10, msg, -1, -1).
    if (send_world_packet(0x4f54c0, 0x211680, 0x10, {{8, 4, static_cast<std::uint32_t>(floor)}, {0xc, 1, locked ? 1U : 0U}},
                          lift_key, 0xffffffffU, 0))
        ++lift_locks_sent_;
}

std::vector<LanNetCore::RemoteLiftLock> LanNetCore::take_remote_lift_locks() {
    if (pump_.joinable())
        throw std::runtime_error("LAN lift lock access during background load pump; defer until stop_load_pump");
    std::vector<RemoteLiftLock> out;
    out.swap(remote_lift_locks_);
    return out;
}

void LanNetCore::send_trigger(std::uint32_t target_key, std::uint16_t action, std::uint32_t word_28, std::uint32_t other_2c,
                              std::uint32_t source_30, std::optional<std::uint16_t> recipient) {
    const auto to = recipient ? (*recipient == kLanAll ? 0xffffffffU : *recipient) : session_host_client();
    if (send_world_packet(0x4f5470, 0x2118d0, 0x18, {{8, 2, action}, {0xc, 4, word_28}, {0x10, 4, source_30}, {0x14, 4, other_2c}},
                          target_key, to, 0x40))
        ++triggers_sent_;
}

void LanNetCore::send_notify_checkpoint(std::uint32_t target_key) {
    // 001898f0: 003c9e30 (event byte 5, +1c 0), queued to the controller: 003fb020's flags & 0x15 send to a3 = -1.
    if (send_world_packet(0x4f7950, 0x22e490, 8, {}, target_key, 0xffffffffU, 0)) ++player_messages_sent_;
}

void LanNetCore::send_respawn(std::uint32_t target_key, std::uint32_t value) {
    // 0022e1d0: +1c = 0x40, event byte 5.
    if (send_world_packet(0x4f7958, 0x22e2c0, 12, {{8, 4, value}}, target_key, 0xffffffffU, 0x40)) ++player_messages_sent_;
}

void LanNetCore::send_net_path(std::uint32_t target_key, std::int32_t last, std::int32_t first, bool point_flag,
                               const std::array<float, 3>& point) {
    if(pump_.joinable())
        throw std::runtime_error("LAN net path send during background load pump; defer until stop_load_pump");
    auto& m=memory_;
    if(!m.read(dme::kNetworkGame,1))return;
    Frame frame(sp_);
    const auto msg=sp_+0x20;
    call(m,0x3c9e30,{msg,0x51f0c0});
    m.write(msg,4,0x4de510);
    m.write(msg+0x2c,4,static_cast<std::uint32_t>(last));
    m.write(msg+0x30,4,static_cast<std::uint32_t>(first));
    m.write(msg+0x34,1,point_flag?1:0);
    for(std::uint32_t k=0;k<3;++k)m.write(msg+0x38+4*k,4,std::bit_cast<std::uint32_t>(point[k]));
    const auto sent=dme_->messages_sent();
    try {
        call(m,0x3fb020,{target_key,msg,0xffffffffU,0xffffffffU});
    }catch(...){
        call(m,0x1606c0,{msg,0});
        throw;
    }
    call(m,0x1606c0,{msg,0});
    if(dme_->messages_sent()>sent)++net_paths_sent_;
}

void LanNetCore::pump_net_paths(const std::function<void(const RemoteNetPath&)>& deliver) {
    pump_actor_messages(deliver, true, false);
}

void LanNetCore::clear_net_paths() {
    while(!remote_net_paths_.empty()){
        const auto clone=remote_net_paths_.front().clone;
        remote_net_paths_.pop_front();
        release_queued_message(clone, 0x1c2);
    }
}

bool LanNetCore::net_path_target_still_current(const RemoteNetPath& path,std::uint64_t actor_incarnation) const {
    const auto found=npc_blocks_.find(path.object_key);
    return found!=npc_blocks_.end()&&found->second==path.target_object&&
        human_target_still_current(path.object_key,path.target_token,path.actor_incarnation,actor_incarnation);
}

void LanNetCore::send_switch_bodies(std::uint32_t target_key, std::uint32_t actor_id,
                                     std::uint32_t costume_id, bool target_networked) {
    // 00175630 queues a local event (+20 = 0x15) separately. Its bit 4
    // broadcasts only when the target's IsNetworked virtual call succeeds.
    if (!target_networked) return;
    send_world_packet(0x4f80b0, 0x25e3e0, 16, {{8, 4, actor_id}, {0xc, 4, costume_id}},
                      target_key, 0xffffffffU, 0x40);
}

void LanNetCore::send_restore_body(std::uint32_t target_key, std::uint32_t actor_id,
                                    bool target_networked) {
    // 001754f0 queues its second, default-kind-5 message (+1c = 0).
    if (!target_networked) return;
    send_world_packet(0x4f80a0, 0x25e080, 12, {{8, 4, actor_id}},
                      target_key, 0xffffffffU, 0);
}

std::vector<LanNetCore::RemoteBodyChange> LanNetCore::take_remote_body_changes() {
    if (pump_.joinable())
        throw std::runtime_error("LAN body change access during background load pump; defer until stop_load_pump");
    std::vector<RemoteBodyChange> out;
    out.swap(remote_body_changes_);
    return out;
}

std::vector<LanNetCore::RemotePlayerMessage> LanNetCore::take_remote_player_messages() {
    if (pump_.joinable())
        throw std::runtime_error("LAN checkpoint message access during background load pump; defer until stop_load_pump");
    std::vector<RemotePlayerMessage> out;
    out.swap(remote_player_messages_);
    std::erase_if(remote_human_lifecycle_, [](const RemoteHumanLifecycle& e) {
        return e.kind == RemoteHumanLifecycle::Kind::respawn;
    });
    return out;
}

std::vector<LanNetCore::RemoteTrigger> LanNetCore::take_remote_triggers() {
    if (pump_.joinable())
        throw std::runtime_error("LAN trigger message access during background load pump; defer until stop_load_pump");
    std::vector<RemoteTrigger> out;
    out.swap(remote_triggers_);
    return out;
}

// 00170200 / 0022e710 / 002115e0 / 00211700: each runs under the receive guard (005723c8), acts only while 005721d0
// is set and returns its packet size; the object lookups (0040c540, the NetMap 0055c7a0, 003fb4b0) are the play's.
std::uint32_t LanNetCore::receive_world_message(std::uint32_t callback, std::uint32_t origin, std::uint32_t data) {
    auto& m = memory_;
    const std::uint32_t size = callback == 0x22e710 ? 0x4cU : callback == 0x25e220 ? 16U
                               : callback == 0x25def0 ? 12U : callback == 0x2115e0 ? 0x10U : callback == 0x22e4f0 ? 8U
                               : callback == 0x22e320 ? 0xcU : 0x18U;
    const auto available = dme_->incoming_message_remaining();
    if (available != 0xffffffffU && available < size) unhosted(callback, "a truncated world message");
    m.write(dme::kBusy, 1, 1);
    try {
        if (m.read(dme::kInLevel, 1)) {
            const auto o = static_cast<std::uint16_t>(origin);
            const auto key = m.read(data + 4);
            if (callback == 0x170200) {
                remote_hotboxes_.push_back({o, key, m.read(data + 0x14), m.read(data + 0xc), m.read(data + 0x10),
                                            static_cast<std::uint8_t>(m.read(data + 8))});
                ++hotbox_received_;
            } else if (callback == 0x22e710) {
                RemoteCheckpoint c{o, key, m.read(data + 8), {}};
                std::uint32_t i = 0;
                for (; i < 0x40; ++i) {
                    const auto byte = static_cast<char>(m.read(data + 0xc + i, 1));
                    if (!byte) break;
                    c.label.push_back(byte);
                }
                if (i == 0x40) unhosted(0x22e800, "an unterminated cAddCheckpointMsg label (strlen past the packet)");
                remote_checkpoints_.push_back(std::move(c));
                ++checkpoints_received_;
            } else if (callback == 0x22e4f0 || callback == 0x22e320) {
                const bool respawn = callback == 0x22e320;
                // Both retail callbacks construct a NEW message (003c9e30),
                // not a received message: +c is the receiver clock, not packet +0.
                Frame frame(sp_);
                const auto msg = sp_ + 0x20;
                call(m, 0x3c9e30, {msg, respawn ? 0x4f7940U : 0x4f7950U});
                const auto entry = net_map_field_001bb080(m, key);
                if (entry) {
                    RemotePlayerMessage message{o, respawn, key, respawn ? m.read(data + 8) : 0U, m.read(msg + 0xc)};
                    if (respawn) {
                        message.recipient=capture_queued_actor(key,m.read(entry));
                        message.target_key=message.recipient.key;message.target_token=message.recipient.target_token;
                        if(message.recipient.target_object){
                            RemoteHumanLifecycle event;event.kind=RemoteHumanLifecycle::Kind::respawn;
                            event.respawn=message;append_human_lifecycle(std::move(event));
                        }
                    }
                    remote_player_messages_.push_back(message);
                    ++player_messages_received_;
                }
                call(m, 0x3c9d60, {msg, 0});
            } else if (callback == 0x25e220 || callback == 0x25def0) {
                // Retail callback looks up packet +4 in the NetSystem tree;
                // an absent target is consumed without queueing its event.
                const auto entry = call(m, 0x3fbb10, {key});
                if (entry && m.read(entry))
                    remote_body_changes_.push_back({o, m.read(data) >> 2, key, m.read(data + 8),
                                                    callback == 0x25e220 ? m.read(data + 0xc) : 0U,
                                                    callback == 0x25def0});
            } else {
                // research/LIFT_NETWORK_ADOPTION_20261203.md: 002115e0 / 00211700 resolve packet +4 with 003fbb10 and
                // drop a miss. An adopted lift's net ID reaches that lift (its block's +0xc); the net ID of an
                // announced NetElevatorInfo no lift registered is dropped. Other keys keep the port's population-ID
                // routing (LAN, and objects the port does not register in the NetMap).
                auto target = key;
                const auto entry = call(m, 0x3fbb10, {key});
                const auto object = entry ? m.read(entry) : 0U;
                const bool lift = object >= kElevatorBlocks && object < kElevatorBlocksEnd;
                if (lift) target = m.read(object + 0xc);
                if (!entry && announced_elevator_ids_.contains(key)) {
                    ++lift_messages_dropped_;
                } else if (callback == 0x2115e0) {
                    remote_lift_locks_.push_back({o, target, static_cast<std::int32_t>(m.read(data + 8)), m.read(data + 0xc, 1) != 0});
                    ++lift_locks_received_;
                } else {
                    remote_triggers_.push_back({o, target, m.read(data + 0xc), m.read(data + 0x10), m.read(data + 0x14),
                                                static_cast<std::uint16_t>(m.read(data + 8, 2))});
                    ++triggers_received_;
                }
            }
        }
    } catch (...) {
        m.write(dme::kBusy, 1, 0);
        throw;
    }
    m.write(dme::kBusy, 1, 0);
    return size;
}

std::uint32_t LanNetCore::receive_end_level(std::uint32_t origin, std::uint32_t data) {
    auto& m = memory_;
    const auto available = dme_->incoming_message_remaining();
    if (available != 0xffffffffU && available < 16)
        unhosted(0x20e350, "a truncated ENDLEVEL packet");
    m.write(dme::kBusy, 1, 1);
    try {
        // The bound gameplay receiver checks GameState and restarts now,
        // while the original NetRecvGuard is active, not at a later drain.
        if (m.read(dme::kInLevel, 1)) {
            const RemoteEndLevel event{static_cast<std::uint16_t>(origin),
                static_cast<std::int8_t>(m.read(data + 8, 1)),
                m.read(data + 0xc), m.read(data) >> 2, m.read(data + 4)};
            if (auto receiver = end_level_receiver_) receiver(event);
            else end_levels_.push_back(event);
            ++end_levels_received_;
        }
    } catch (...) {
        m.write(dme::kBusy, 1, 0);
        throw;
    }
    m.write(dme::kBusy, 1, 0);
    return 16;
}

void LanNetCore::set_end_level_receiver(std::function<void(const RemoteEndLevel&)> receiver) {
    if (pump_.joinable())
        throw std::logic_error("Cannot bind ENDLEVEL gameplay during background load pump");
    end_level_receiver_ = std::move(receiver);
}

std::vector<LanNetCore::RemoteEndLevel> LanNetCore::take_end_levels() {
    if (pump_.joinable())
        throw std::runtime_error("LAN ENDLEVEL access during background load pump; defer until stop_load_pump");
    std::vector<RemoteEndLevel> out;
    out.swap(end_levels_);
    return out;
}

// 132ln5h11 (the header).
void LanNetCore::register_generator(std::uint32_t id, const std::array<float, 3>& position) {
    auto& m = memory_;
    if (generator_blocks_.contains(id)) unhosted(0x3fb650, "a generator registered twice (" + std::to_string(id) + ")");
    const auto block = next_generator_;
    if (block + kGeneratorStride > kLocalPlayer) unhosted(0x3fb650, "more generators than the port's blocks hold");
    next_generator_ += kGeneratorStride;
    for (std::uint32_t k = 0; k < kGeneratorStride; k += 4) m.write(block + k, 4, 0);
    m.write(block, 4, kGeneratorVtable);
    m.write(block + 4, 4, 0xbebaafdeU);
    m.write(block + 0xc, 4, id);
    m.write(block + 0x10, 4, id);
    m.write(block + 0x14, 1, 1);  // 003cb090: cSystemContainer's enabled byte, before NetMap insertion.
    for (std::uint32_t c = 0; c < 3; ++c) m.write(block + 0x30 + c * 4, 4, std::bit_cast<std::uint32_t>(position[c]));
    m.write(block + 0x3c, 4, std::bit_cast<std::uint32_t>(1.0F));
    generator_blocks_.emplace(id, block);
}

std::uint32_t LanNetCore::generator_block(std::uint32_t id) const {
    const auto found = generator_blocks_.find(id);
    if (found == generator_blocks_.end()) unhosted(0x3fb650, "a generator the port did not register (" + std::to_string(id) + ")");
    return found->second;
}

void LanNetCore::clear_generators() {
    for (const auto& [key, block] : generator_blocks_) {
        (void)key;
        if (memory_.read(block + 4) == 0xbebaafdeU) object_base_destroy_003cb330(memory_, *this, block, 0);
    }
    generator_blocks_.clear();
    next_generator_ = kGenerators;
}

// PORT-ONLY stand-in for 003fb8d0(client) (the client map 0x0055c770's player of a client; 003fb9c0 inserts them,
// not ported): the local player for the local client once set, a remote human whose key's top byte is client + 1.
std::uint32_t LanNetCore::client_player_003fb8d0(std::int32_t client) {
    if (client < 0) return 0;
    if (local_set_ && client == static_cast<std::int32_t>(dme_->local_index())) return kLocalPlayer;
    for (const auto& [key, human] : remote_keys_)
        if (static_cast<std::int32_t>((memory_.read(human + 0xc) & 0x7f000000U) >> 24) - 1 == client) return human;
    return 0;
}

// The cEnableMsg / cDisableMsg the generator's +64 / +68 builds on its stack (00221260.. / 00220de0..): 003c9e30
// (msg, 0055d4b8 / 0055d498), the vtable 004e0880 / 004e0860, +24 = a1, +1c = 0x40, byte +20 = 4; 003ff930(msg, +10)
// / 003ff650(msg, +10, -1); the vtable again and 003c9d60(msg, 0).
void LanNetCore::send_generator_message(std::uint32_t id, std::int32_t a1, bool enable) {
    auto& m = memory_;
    generator_block(id);
    const auto caller = sp_;
    sp_ -= 0x100;
    const auto msg = sp_ + 0x40;
    const auto vtable = enable ? 0x4e0880U : 0x4e0860U;
    call(m, 0x3c9e30, {msg, enable ? 0x55d4b8U : 0x55d498U});
    m.write(msg, 4, vtable);
    m.write(msg + 0x24, 4, static_cast<std::uint32_t>(a1));
    m.write(msg + 0x1c, 4, 0x40);
    m.write(msg + 0x20, 1, 4);
    if (enable) call(m, 0x3ff930, {msg, id});
    else call(m, 0x3ff650, {msg, id, 0xffffffffU});
    m.write(msg, 4, vtable);
    call(m, 0x3c9d60, {msg, 0});
    sp_ = caller;
    ++generator_sent_;
}

// 134lt6 (the header): 001c59d0's network tail for a PLR: placement.
void LanNetCore::register_particle(std::uint32_t key) {
    auto& m = memory_;
    if (particle_blocks_.contains(key)) unhosted(0x3fb650, "a particle placement registered twice (" + std::to_string(key) + ")");
    const auto block = next_particle_;
    if (block + 0x30 > kParticlesEnd) unhosted(0x3fb650, "more particle placements than the port's blocks hold");
    next_particle_ += 0x30;
    for (std::uint32_t k = 0; k < 0x30; k += 4) m.write(block + k, 4, 0);
    m.write(block, 4, kParticleVtable);
    m.write(block + 0xc, 4, key);
    m.write(block + 0x10, 4, key);
    m.write(block + 0x2c, 1, 1);  // 003cf0e0: +2c = 1
    const bool host = m.read(dme::kHostRole, 1) != 0;
    // 001c5b6c..: a joiner's +0x14 = 0 (cSystemContainer's constructor left it 1).
    m.write(block + 0x14, 1, host ? 1U : 0U);
    std::uint32_t owner = 0;
    if (host) {
        // the inlined LocalId: 0x00494178, filled by NetGetMyClientIndex 002ebaf8 when still -1.
        if (m.read(0x494178) == 0xffffffffU) call(m, 0x2ebaf8, {0x494178, m.read(dme::kWorld)});
        owner = m.read(0x494178);
    } else {
        // NetGetPeerToPeerHostClientIndex 002ebba0(0x005721a8, &tmp).
        const auto out = kScratch + 0x84;
        call(m, 0x2ebba0, {m.read(dme::kWorld), out});
        owner = m.read(out);
    }
    call(m, 0x3fb650, {key, owner, block});
    particle_blocks_.emplace(key, block);
}

// 134lt6 (the header): 001c5710 / 001c5680's message.
void LanNetCore::send_particle_toggle(std::uint32_t key, bool on) {
    auto& m = memory_;
    if (pump_.joinable()) throw std::runtime_error("LAN particle message during the background load pump");
    const auto caller = sp_;
    sp_ -= 0x100;
    const auto msg = sp_ + 0x40;
    const auto vtable = on ? 0x4e0880U : 0x4e0860U;
    call(m, 0x3c9e30, {msg, on ? 0x55d4b8U : 0x55d498U});
    m.write(msg, 4, vtable);
    m.write(msg + 0x24, 4, 0xffffffffU);
    m.write(msg + 0x1c, 4, 0x40);
    if (on) call(m, 0x3ff930, {msg, key});
    else call(m, 0x3ff650, {msg, key, 0xffffffffU});
    m.write(msg, 4, vtable);
    call(m, 0x3c9d60, {msg, 0});
    sp_ = caller;
    ++particle_sent_;
}
// 134lt5 (the header): 00212220's network branch for a PathedGOBJ on the host.
void LanNetCore::register_pathed(std::uint32_t id) {
    auto& m = memory_;
    if (pump_.joinable()) throw std::runtime_error("LAN PathedGOBJ info object during the background load pump");
    if (pathed_data_.contains(id)) unhosted(0x212220, "a PathedGOBJ's info object created twice (" + std::to_string(id) + ")");
    // 00212220: g_IsMultiplayer ? 005721c0 : 1, and 005721d0; otherwise the local 0x20 block (00219820's) stays.
    if (!m.read(dme::kHostRole, 1) || !m.read(0x5721d0, 1)) return;
    const auto binding=pathed_lookup_?pathed_lookup_(id):std::nullopt;
    if(!binding||!binding->current||!binding->attach||!binding->host_attached)
        unhosted(0x212220,"host registration has no published path attachment");
    const auto old=binding->current();
    const auto caller = sp_;
    sp_ -= 0x200;
    const auto sp = sp_;
    try {
        // PORT-ONLY: the local block 00219820 allocated (+0 index, +4 direction, +8 target, +0xc 0) from the play's state.
        const auto block = sp + 0x100;
        for (std::uint32_t k = 0; k < 0x20; k += 4) m.write(block + k, 4, 0);
        if(old)for(const auto offset:{0U,4U,8U})m.write(block+offset,4,old->read_word(offset));
        const auto cls = m.read(0x4f5480);
        m.write(sp, 4, 0x4a4590);  // "PathedGobjInfoObject"
        m.write(sp + 4, 4, 0);
        m.write(sp + 8, 4, cls);
        m.write(sp + 0xc, 4, (cls & 0x80000000U) ? 0xffffffffU : 0U);
        if (call_framed(m, 0x2eaf28, {sp + 0x40, 1, 3, 0, 0, 0, 0, old?block:0U}, sp)) {
            sp_ = caller;
            return;
        }
        const auto handle = m.read(sp + 0x40);
        if(old)release_pathed_attachment(*binding,*old);
        if (call(m, 0x2eb650, {sp + 0x48, handle})) {
            sp_ = caller;
            return;
        }
        const auto data = m.read(m.read(sp + 0x48) + 0x1c);
        binding->attach(pathed_storage(data,handle));
        m.write(data + 0xc, 1, 1);
        m.write(data + 0xe, 2, (id & 0xff0000U) >> 16);
        m.write(data + 0x10, 2, id & 0xffffU);
        m.write(data + 0x1c, 4, handle);
        binding->host_attached();
        // NetLocalId: 0x00494178, filled by NetGetMyClientIndex 002ebaf8 when still -1.
        if (m.read(0x494178) == 0xffffffffU) call(m, 0x2ebaf8, {0x494178, m.read(dme::kWorld)});
        m.write(data + 0x14, 4, m.read(0x494178));
        m.write(data + 0x18, 4, call(m, 0x3fbba0, {}));
        pathed_data_.emplace(id, data);
    } catch (...) {
        sp_ = caller;
        throw;
    }
    sp_ = caller;
}

PathedStorage LanNetCore::pathed_storage(std::uint32_t data, std::uint32_t handle) {
    return {[this,data](std::uint32_t offset) {
                if(offset!=0&&offset!=4&&offset!=8) throw std::invalid_argument("Pathed shared read offset");
                return memory_.read(data+offset);
            },[this,data](std::uint32_t offset,std::uint32_t value) {
                if(offset!=0&&offset!=4&&offset!=8) throw std::invalid_argument("Pathed shared write offset");
                memory_.write(data+offset,4,value);
            },handle};
}

std::uint32_t LanNetCore::pathed_object_data(std::uint32_t handle) {
    const auto caller=sp_;sp_-=0x80;
    try {
        const auto out=sp_+0x58;
        if(call(memory_,0x2eb650,{out,handle})){sp_=caller;return 0;}
        const auto data=memory_.read(memory_.read(out)+0x1c);
        if(!data)unhosted(0x212700,"NetGetObject succeeded without PathedGOBJ data (original dereferences it)");
        sp_=caller;return data;
    }catch(...){sp_=caller;throw;}
}

void LanNetCore::release_pathed_attachment(const PathedBinding& binding,const PathedStorage& old) {
    if(old.network_handle) {
        // 00212700/00212220 literally pass func_00211da0() (the registered
        // class global), not old +1c. Native NetFreeObject's return is ignored.
        // Its removal callback may clear this same object's current attachment.
        call(memory_,0x2ec2a8,{memory_.read(0x4f5480)});
    }else {
        if(!binding.release_local) unhosted(0x212700,"local path attachment has no release service");
        binding.release_local();
    }
    if(!binding.attach) unhosted(0x212700,"path object has no attachment service");
    binding.attach(std::nullopt);
}

void LanNetCore::pathed_created_00212700(std::uint32_t handle) {
    auto& m=memory_;
    m.write(0x5723c8,1,1);
    try {
        if(const auto data=pathed_object_data(handle)) {
            const auto id=m.read(data+0x10,2)|(m.read(data+0xe,2)<<16);
            const auto binding=pathed_lookup_?pathed_lookup_(id):std::nullopt;
            if(binding) {
                if(!binding->current||!binding->attach||!binding->set_remote)
                    unhosted(0x212700,"incomplete published path attachment binding");
                if(const auto old=binding->current()) {
                    m.write(data+4,4,old->read_word(4));
                    m.write(data,4,old->read_word(0));
                    release_pathed_attachment(*binding,*old);
                }
                binding->attach(pathed_storage(data,handle));
                m.write(data+4,4,1);
                m.write(data+0x1c,4,handle);
                binding->set_remote();
                m.write(data+0xc,1,1);
                remote_pathed_[handle]=id;
                ++pathed_announced_;
            }
        }
    }catch(...){m.write(0x5723c8,1,0);throw;}
    m.write(0x5723c8,1,0);
}

void LanNetCore::pathed_update_00212540(std::uint32_t handle,std::uint32_t field) {
    auto& m=memory_;m.write(0x5723c8,1,1);
    try {
        if(field==m.read(0x4f5488)) {
            if(const auto data=pathed_object_data(handle)) {
                const auto target=static_cast<std::int32_t>(m.read(data+8));
                if(target>=0) {
                    const auto id=m.read(data+0x10,2)|(m.read(data+0xe,2)<<16);
                    if(const auto binding=pathed_lookup_?pathed_lookup_(id):std::nullopt) {
                        if(!binding->seek) unhosted(0x212540,"published path object has no update service");
                        ++pathed_received_;
                        binding->seek(target); // Live logic reads the CURRENT +d0, not this handle's block.
                    }
                }
            }
        }
    }catch(...){m.write(0x5723c8,1,0);throw;}
    m.write(0x5723c8,1,0);
}

void LanNetCore::pathed_removed_002128a0(std::uint32_t handle) {
    auto& m=memory_;m.write(0x5723c8,1,1);
    try {
        if(const auto data=pathed_object_data(handle)) {
            const auto id=m.read(data+0x10,2)|(m.read(data+0xe,2)<<16);
            if(const auto binding=pathed_lookup_?pathed_lookup_(id):std::nullopt) {
                if(!binding->attach) unhosted(0x2128a0,"published path object has no attachment service");
                binding->attach(std::nullopt); // No current-handle equality test in the original.
            }
        }
        remote_pathed_.erase(handle);
        std::erase_if(pathed_data_,[&](const auto& e){return m.read(e.second+0x1c)==handle;});
    }catch(...){m.write(0x5723c8,1,0);throw;}
    m.write(0x5723c8,1,0);
}

// The lift and generator object callbacks (research/NET_OBJECT_CALLBACKS_20261203.md). Each sets the busy byte
// 005723c8 (only when clear, so 1 either way) and clears it on every exit; NetGetObject 002eb650 failing ends it.
std::uint32_t LanNetCore::object_callback_record(std::uint32_t handle) {
    const auto caller=sp_;sp_-=0x80;
    try {
        const auto out=sp_+0x58;
        const auto record=call(memory_,0x2eb650,{out,handle})?0:memory_.read(out);
        sp_=caller;return record;
    }catch(...){sp_=caller;throw;}
}

std::uint32_t LanNetCore::object_callback_data(std::uint32_t record, std::uint32_t callback) {
    const auto data=memory_.read(record+0x1c);
    if(!data)unhosted(callback,"NetGetObject succeeded without object data (the original dereferences it)");
    return data;
}

std::optional<LanNetCore::ElevatorBinding> LanNetCore::elevator_binding(std::uint32_t key) {
    auto binding=elevator_lookup_?elevator_lookup_(key):std::nullopt;
    if(binding&&(!binding->set_menu||!binding->clear_info))unhosted(0x40c540,"incomplete published lift binding");
    return binding;
}

void LanNetCore::set_elevator_lookup(ElevatorLookup lookup) {
    elevator_lookup_=std::move(lookup);
    if(!elevator_lookup_)return;
    // PORT-ONLY (research/LIFT_NETWORK_ADOPTION_20261203.md): the infos announced before this publication, in
    // announce order, through the same callback. A freed object's handle is a NetGetObject failure (no-op).
    auto pending=std::move(pending_elevator_infos_);
    pending_elevator_infos_.clear();
    for(const auto handle:pending)elevator_info_created_00211de0(handle);
}

// 00211de0 cElevatorGOBJ_ElevatorCreationCallback (research/LIFT_NETWORK_ADOPTION_20261203.md section 1): a missing
// lift (0040c540 = 0) is the original's no-op; a found lift adopts the info.
void LanNetCore::elevator_info_created_00211de0(std::uint32_t handle) {
    auto& m=memory_;m.write(0x5723c8,1,1);
    try {
        if(const auto record=object_callback_record(handle)) {
            const auto data=object_callback_data(record,0x211de0);
            const auto key=(m.read(data+0xe,2)<<16)|m.read(data+0x10,2);
            announced_elevator_ids_.insert(m.read(data+0x18));
            if(!elevator_lookup_) {
                // PORT-ONLY: no lift set published yet (the load pump); replayed by set_elevator_lookup.
                if(std::find(pending_elevator_infos_.begin(),pending_elevator_infos_.end(),handle)==pending_elevator_infos_.end())
                    pending_elevator_infos_.push_back(handle);
            }else if(const auto lift=elevator_binding(key))adopt_elevator_info_00211de0(*lift,key,data,handle);
        }
    }catch(...){m.write(0x5723c8,1,0);throw;}
    m.write(0x5723c8,1,0);
}

// 0x211e5c..0x212014 for a found lift g, info = data. The port's lift has ONE own block standing for both the
// client's A (+128) and B (+d0) of the original (research/LIFT_NETWORK_ADOPTION_20261203.md C0.3): A is freed
// unread (step 2), B's +4 then +0 are copied into the info and B released (step 3), so one release covers both.
void LanNetCore::adopt_elevator_info_00211de0(const ElevatorBinding& lift,std::uint32_t key,std::uint32_t data,
                                              std::uint32_t handle) {
    auto& m=memory_;
    if(!lift.current||!lift.release_local||!lift.attach||!lift.teleport||!lift.set_remote)
        unhosted(0x211de0,"incomplete published lift adoption binding");
    const auto old=lift.current();
    // Step 2 on an already adopted lift (a second info for its key) would free the previous DME data through
    // cMemMan_Deallocate 0036b130 (0x211ec4) and step 3 then NetFreeObject(*0x4f5480): not hosted.
    if(old&&old->network_handle)
        unhosted(0x36b130,"a second NetElevatorInfo for an adopted lift (00211de0 frees the previous info's DME data)");
    if(old) {
        m.write(data+4,4,old->read_word(4));   // 0x211f00: +4 first
        m.write(data,4,old->read_word(0));     // 0x211f10: then +0
        lift.release_local();                  // 0x211f4c..: 0036b130(0, B, "GameGOBJ.cc", 0xb83)
    }
    // 0x211ee8 / 0x211fc8: +128 = +d0 = info, the shared words of the DME data.
    lift.attach(PathedStorage{[this,data](std::uint32_t offset) {
        if(offset!=0&&offset!=4&&offset!=0x20&&offset!=0x28)throw std::invalid_argument("Lift shared read offset");
        return memory_.read(data+offset);
    },[this,data](std::uint32_t offset,std::uint32_t value) {
        if(offset!=0&&offset!=4&&offset!=0x20&&offset!=0x28)throw std::invalid_argument("Lift shared write offset");
        memory_.write(data+offset,4,value);
    },handle});
    // 0x211fcc: info +0x20 != *(+d0) (= info +0) -> 002189e0(g, info +0x20).
    if(m.read(data+0x20)!=m.read(data))lift.teleport(static_cast<std::int32_t>(m.read(data+0x20)));
    m.write(data+0x1c,4,handle);               // 0x211fe8
    m.write(data+0xc,1,1);                     // 0x211ff0
    const auto net_id=m.read(data+0x18);
    lift.set_remote(net_id);                   // 0x211ff8: (u8)+14 = 0; 0x212000: +10 = info +0x18
    auto found=elevator_blocks_.find(key);
    if(found==elevator_blocks_.end()) {
        const auto block=kElevatorBlocks+static_cast<std::uint32_t>(elevator_blocks_.size())*kElevatorBlockSize;
        if(block+kElevatorBlockSize>kElevatorBlocksEnd)unhosted(0x3fb650,"more adopted lifts than the port's blocks hold");
        for(std::uint32_t k=0;k<kElevatorBlockSize;k+=4)m.write(block+k,4,0);
        m.write(block,4,kElevatorVtable);
        m.write(block+0xc,4,key);
        m.write(block+0x2c,1,1);
        found=elevator_blocks_.emplace(key,block).first;
    }
    m.write(found->second+0x10,4,net_id);
    m.write(found->second+0x14,1,0);
    call(m,0x3fb650,{net_id,m.read(data+0x14),found->second});   // 0x212008: cNetObj_AddSystem(+18, +14, g)
}

// 00212040: the lift keyed by info +0xe/+0x10 gets +0xd0 = 0 and +0x128 = 0; nothing is freed.
void LanNetCore::elevator_info_removed_00212040(std::uint32_t handle) {
    auto& m=memory_;m.write(0x5723c8,1,1);
    try {
        if(const auto record=object_callback_record(handle)) {
            const auto data=object_callback_data(record,0x212040);
            if(const auto lift=elevator_binding((m.read(data+0xe,2)<<16)|m.read(data+0x10,2)))lift->clear_info();
        }
        // PORT-ONLY: an info removed before the lifts were published is not replayed.
        std::erase(pending_elevator_infos_,handle);
    }catch(...){m.write(0x5723c8,1,0);throw;}
    m.write(0x5723c8,1,0);
}

// 002106f0: the lift keyed by data[0] gets +0x790 = data, then data[1] = the handle. A miss writes nothing.
void LanNetCore::elevator_menu_created_002106f0(std::uint32_t handle) {
    auto& m=memory_;m.write(0x5723c8,1,1);
    try {
        if(const auto record=object_callback_record(handle)) {
            const auto data=object_callback_data(record,0x2106f0);
            if(const auto lift=elevator_binding(m.read(data))) {
                lift->set_menu(data);
                m.write(data+4,4,handle);
            }
        }
    }catch(...){m.write(0x5723c8,1,0);throw;}
    m.write(0x5723c8,1,0);
}

// 00210620: me = g_IsMultiplayer (005721c8) ? NetLocalId (00494178, filled by 002ebaf8 while -1) : 0. Only when the
// record's owner (+4) is me is the lift looked up; the new owner then runs SeekFloor 00214c90(lift, -1, 1, 1).
void LanNetCore::elevator_menu_owner_00210620(std::uint32_t handle) {
    auto& m=memory_;m.write(0x5723c8,1,1);
    try {
        if(const auto record=object_callback_record(handle)) {
            std::uint32_t me=0;
            if(m.read(0x5721c8,1)) {
                if(m.read(0x494178)==0xffffffffU)call(m,0x2ebaf8,{0x494178,m.read(dme::kWorld)});
                me=m.read(0x494178);
            }
            if(m.read(record+4)==me&&elevator_binding(m.read(object_callback_data(record,0x210620))))
                unhosted(0x214c90,"SeekFloor(lift, -1, 1, 1) for the new tGimmeTheElevatorMenu owner (floor chooser)");
        }
    }catch(...){m.write(0x5723c8,1,0);throw;}
    m.write(0x5723c8,1,0);
}

// 00210780: the lift keyed by data[0] gets +0x790 = 0.
void LanNetCore::elevator_menu_removed_00210780(std::uint32_t handle) {
    auto& m=memory_;m.write(0x5723c8,1,1);
    try {
        if(const auto record=object_callback_record(handle)) {
            const auto data=object_callback_data(record,0x210780);
            if(const auto lift=elevator_binding(m.read(data)))lift->set_menu(0);
        }
    }catch(...){m.write(0x5723c8,1,0);throw;}
    m.write(0x5723c8,1,0);
}

// 002c7ba0 (create) / 002c7b30 (owner): 0051ee88 = the object's data; the owner callback only while 0051ee88 is 0
// (tested before NetGetObject). No retail code creates a class-4 NetGenerator object.
void LanNetCore::generator_object_002c7ba0(std::uint32_t handle, bool owner_change) {
    auto& m=memory_;m.write(0x5723c8,1,1);
    try {
        if(!owner_change||!m.read(0x51ee88))
            if(const auto record=object_callback_record(handle))m.write(0x51ee88,4,m.read(record+0x1c));
    }catch(...){m.write(0x5723c8,1,0);throw;}
    m.write(0x5723c8,1,0);
}

// 134lt6 (the header): 002d4460 (NetNPC_13.c) lse if (self->IsLocal()): cNPCInfoObject_ctor(&t),
// cNPCInfoObject_GetOwner(&t, actor + 0xc), cNetObjectMgr_RemoveFromTerrainActivation(actor) when +141 bit 7, the dtor.
void LanNetCore::npc_remote_release_002d4460(std::uint32_t c, bool terrain) {
    auto& m = memory_;
    if (pump_.joinable()) throw std::runtime_error("LAN NPC release during the background load pump");
    const auto block = npc_block(c);
    if (terrain && m.read(block + 0xc) != c) unhosted(0x42d910, "an NPC block whose +c is not its key");
    call(m, 0x436c00, {kGeneratorNpcInfo});
    m.write(kGeneratorKey, 4, c);
    call(m, 0x434440, {kGeneratorNpcInfo, kGeneratorKey});
    // 134lt7: 0042d910 (NetObjectMgr_3.c) natively: a hit frees the reference and erases the node.
    const bool hit = terrain && remove_from_terrain_activation_0042d910(m, *this, block);
    call(m, 0x436ba0, {kGeneratorNpcInfo, 0xffffffffU});
    ++npc_remote_releases_;
    log_.push_back("002d4460: NPC +c 0x" + hex8(c) + " released without +150 (00434440" +
                   (terrain ? (hit ? ", 0042d910 hit)" : ", 0042d910 miss)") : ")"));
}

// 134lt7 (the header): 00157510's network part.
void LanNetCore::npc_deactivate_global_00157510(std::uint32_t c, bool generator_created) {
    auto& m = memory_;
    if (pump_.joinable()) throw std::runtime_error("LAN DeactivateGlobal during the background load pump");
    const auto block = npc_block(c);
    const bool hit = remove_from_terrain_activation_0042d910(m, *this, block);   // 0015758c
    std::string sent;
    if (!generator_created && m.read(dme::kInLevel, 1)) {   // !body->IsLocal() (+7c: cHuman's +3598)
        const auto local = generator_net_host().local_slot();
        for (std::uint32_t i = 0; i < 4; ++i) {
            if (m.read(0x55c780 + i, 1) != 2 || static_cast<std::int32_t>(i) == local) continue;
            const auto caller = sp_;
            sp_ -= 0x100;
            const auto m1 = sp_ + 0x40, m2 = sp_ + 0x80;
            try {
                // cDeactivateMsg: 003c9e30(m1, 0x00572198), vtable 004e0e80, 00429200(m1, +c, i) = 003fb020(+c, m1, -1, i).
                call(m, 0x3c9e30, {m1, 0x572198});
                m.write(m1, 4, 0x4e0e80);
                call(m, 0x3fb020, {m.read(block + 0xc), m1, 0xffffffffU, i});
                m.write(m1, 4, 0x4e0e80);
                call(m, 0x3c9d60, {m1, 0});
                // cNetTerrainActivation: 003c9e30(m2, 0x00582760), vtable 004e0f00, +24 = -1, +28 = 1 (the receiver's
                // 0042d910), 003fb020(+c, m2, -1, i).
                call(m, 0x3c9e30, {m2, 0x582760});
                m.write(m2, 4, 0x4e0f00);
                m.write(m2 + 0x24, 4, 0xffffffffU);
                m.write(m2 + 0x28, 1, 1);
                call(m, 0x3fb020, {m.read(block + 0xc), m2, 0xffffffffU, i});
                m.write(m2, 4, 0x4e0f00);
                call(m, 0x3c9d60, {m2, 0});
            } catch (...) {
                sp_ = caller;
                throw;
            }
            sp_ = caller;
            ++npc_deactivate_globals_sent_;
            sent += " " + std::to_string(i);
        }
    }
    log_.push_back("00157510: NPC +c 0x" + hex8(c) + (hit ? " (0042d910 hit)" : " (0042d910 miss)") +
                   (generator_created ? ": generator-spawned (+7c answers), no peer messages"
                                      : ": cDeactivateMsg + cNetTerrainActivation(1) to peers" + (sent.empty() ? std::string(" none") : sent)));
}

// 134lt8 (the header): 00157df0's peer loop.
void LanNetCore::npc_activate_peers_00157df0(std::uint32_t c, bool generator_created) {
    auto& m = memory_;
    if (pump_.joinable()) throw std::runtime_error("LAN 00157df0 peer loop during the background load pump");
    if (generator_created) return;   // a3->s29(): the body's +7c answers (cHuman's +3598)
    const auto block = npc_block(c);
    std::string sent;
    for (std::uint32_t j = 0; j < 4; ++j) {
        if (m.read(0x55c780 + j, 1) != 2) continue;
        const auto local = static_cast<std::uint32_t>(generator_net_host().local_slot());
        if (j == local) continue;
        const auto caller = sp_;
        sp_ -= 0x100;
        const auto msg = sp_ + 0x40;
        try {
            call(m, 0x3c9e30, {msg, 0x582760});
            m.write(msg, 4, 0x4e0f00);
            m.write(msg + 0x24, 4, static_cast<std::uint32_t>(generator_net_host().local_slot()));
            m.write(msg + 0x28, 1, 0);
            call(m, 0x3fb020, {m.read(block + 0xc), msg, 0xffffffffU, j});
            m.write(msg, 4, 0x4e0f00);
            call(m, 0x3c9d60, {msg, 0});
        } catch (...) {
            sp_ = caller;
            throw;
        }
        sp_ = caller;
        ++npc_activate_peers_sent_;
        sent += " " + std::to_string(j);
    }
    log_.push_back("00157df0: NPC +c 0x" + hex8(c) + ": cNetTerrainActivation(0) to peers" + (sent.empty() ? std::string(" none") : sent));
}

// 134lt7 (the header): cHuman_NetActivate 001b4f40 on an NPC block.
void LanNetCore::npc_net_activate_001b4f40(std::uint32_t block) {
    auto& m = memory_;
    const auto key = m.read(block + 0xc);
    if (!npc_blocks_.contains(key) || npc_blocks_.at(key) != block)
        unhosted(0x1b4f40, "the virtual +0x20 of an object that is not an NPC block");
    if (m.read(block + 0x2d, 1) && m.read(block + 0x2c, 1) && !m.read(block + 0x2e, 1)) return;   // Ready
    if (!npc_terrain_hosts_.net_activate) unhosted(0x1b4f40, "an NPC's NetActivate without the play's actor");
    // 001b4fa0..001b50a8: a controller neither the player's (+54) nor already remote (+88 == 2) gets a cNetNPC.
    const bool built = npc_remote_controller_001b4f40(key);
    // PORT-ONLY boundary: 001b5560 (InitializationToDoUponActivation), 00392900 (cSKM_GOBJ_NetActivate), 001af460 /
    // 001af190 and 0022c650 are the play's actor activation (with set_remote when `built`). +2d mirrors 00392900's.
    npc_terrain_hosts_.net_activate(key, built);
    m.write(block + 0x2d, 1, 1);
    const auto idx = npc_net_activate_tail_index(key);
    ++npc_net_activations_;
    log_.push_back("001b4f40: NPC +c 0x" + hex8(key) + " NetActivate (" + (built ? "cNetNPC built, " : "") + "owner " +
                   std::to_string(static_cast<std::int32_t>(idx)) + ")");
}

std::uint32_t LanNetCore::npc_net_activate_tail_index(std::uint32_t key) {
    auto& m = memory_;
    const auto block = npc_block(key);
    const auto caller = sp_;
    sp_ -= 0x40;
    const auto loc = sp_ + 0x38;
    // 001b50d0..: idx = 003fb340(+c) (-1: the local index), 003fb650(+10, idx, the block); +3268 = 1; the NPC info
    // object's SetActive 004341f0(&loc, &+c).
    auto idx = call(m, 0x3fb340, {key});
    if (idx == 0xffffffffU) idx = static_cast<std::uint32_t>(generator_net_host().local_slot());
    call(m, 0x3fb650, {m.read(block + 0x10), idx, block});
    m.write(block + 0x3268, 1, 1);
    call(m, 0x436c00, {loc});
    call(m, 0x4341f0, {loc, block + 0xc});
    call(m, 0x436ba0, {loc, 0xffffffffU});
    sp_ = caller;
    return idx;
}

void LanNetCore::npc_net_activate_tail_001b50d0(std::uint32_t c) {
    // The gameplay activation already performed 00392900; publish its +2d before the tail.
    memory_.write(npc_block(c)+0x2d,1,1);
    (void)npc_net_activate_tail_index(c);
}

// 134lt7 (the header): cHuman_NetDeactivate 001b4970's block part, from cDeactivateMsg's receive.
void LanNetCore::npc_net_deactivate_001b4970(std::uint32_t block) {
    const auto key = memory_.read(block + 0xc);
    if (!npc_blocks_.contains(key) || npc_blocks_.at(key) != block)
        unhosted(0x1b4970, "the virtual +0x24 of an object that is not an NPC block");
    npc_deactivate_001b4970(key);
    remote_npc_deactivates_.push_back(key);
    ++npc_deactivates_received_;
    log_.push_back("00429190 -> 001b4970: NPC +c 0x" + hex8(key) + " NetDeactivate");
}

std::vector<std::uint32_t> LanNetCore::take_remote_npc_deactivates() {
    if (pump_.joinable()) throw std::runtime_error("LAN NetDeactivate access during the background load pump");
    std::vector<std::uint32_t> out;
    out.swap(remote_npc_deactivates_);
    return out;
}

// 134lt7: cNetTerrainActivation_NetTerrainActivationCallback 00431d60 (NetSetGobjMsg.c): with 0x005721d0,
// 0040c540(&packet +4); an object gets 0042d790 when the short +a is 0, else 0042d910. Returns 0xc.
std::uint32_t LanNetCore::receive_terrain_activation_00431d60(std::uint32_t buf) {
    auto& m = memory_;
    const bool busy = m.read(dme::kBusy, 1) != 0;
    if (!busy) m.write(dme::kBusy, 1, 1);
    try {
        if (m.read(dme::kInLevel, 1)) {
            const auto key = m.read(buf + 4);
            m.write(kGeneratorKey, 4, key);
            const auto object = npc_blocks_.contains(key) ? npc_blocks_.at(key) : call(m, 0x40c540, {kGeneratorKey});
            const bool remove = m.read(buf + 0xa, 2) != 0;
            if (object) {
                if (!npc_blocks_.contains(key) || npc_blocks_.at(key) != object)
                    unhosted(0x431d60, "a terrain activation for an object that is not an NPC block");
                if (remove) {
                    const bool hit = remove_from_terrain_activation_0042d910(m, *this, object);
                    log_.push_back("00431d60: cNetTerrainActivation(1) for +c 0x" + hex8(key) + (hit ? ": 0042d910 hit" : ": 0042d910 miss"));
                } else {
                    npc_terrain_activation_0042d790(key, npc_generators_.contains(key) && npc_generators_.at(key) != 0, false);
                }
                ++terrain_activations_received_;
            }
        }
    } catch (...) {
        m.write(dme::kBusy, 1, 0);
        throw;
    }
    m.write(dme::kBusy, 1, 0);
    return 0xc;
}
void LanNetCore::set_local_logic_gate_3269(std::uint8_t gate) { memory_.write(kLocalPlayer + 0x3269, 1, gate); }
void LanNetCore::npc_netmap_insert(std::uint32_t c, std::int32_t owner) {
    call(memory_, 0x3fb650, {c, static_cast<std::uint32_t>(owner), npc_block(c)});
}

// 134lt6 (the header): 0042d790 for an NPC.
void LanNetCore::npc_terrain_activation_0042d790(std::uint32_t c, bool generator_created, bool lost_contact) {
    npc_block(c);
    if (generator_created) {
        log_.push_back("0042d790: NPC +c 0x" + hex8(c) + " is generator-spawned (+7c answers): nothing");
        return;
    }
    auto& m = memory_;
    if (pump_.joinable()) throw std::runtime_error("LAN terrain activation during the background load pump");
    const auto block = npc_block(c);
    if (lost_contact) m.write(block + 0x2d, 1, 0);  // PORT-ONLY: the actor's +60(1) just before (002d5160)
    const bool inserted = terrain_activation_insert_0042d790(m, *this, block);
    const auto controller = m.read(block + 0x58);
    const bool handled = controller && call(m, m.read(m.read(controller) + 0x5c), {controller}) != 0;
    if (!handled) {
        // 134lt9: 0042d790's notice: 003c9e30(&notice, 0x00582730), vtable 004d9300, +20 1, +24 2 (action 2),
        // 003c9420(&notice, the object, 1) (delivered at once: 001b3b60), the vtable again, 003c9d60(&notice, 0).
        const auto caller = sp_;
        sp_ -= 0x100;
        const auto notice = sp_ + 0x40;
        try {
            call(m, 0x3c9e30, {notice, 0x582730});
            m.write(notice, 4, 0x4d9300);
            m.write(notice + 0x20, 1, 1);
            m.write(notice + 0x24, 1, 2);
            call(m, 0x3c9420, {notice, block, 1});
            m.write(notice, 4, 0x4d9300);
            call(m, 0x3c9d60, {notice, 0});
        } catch (...) {
            sp_ = caller;
            throw;
        }
        sp_ = caller;
    }
    log_.push_back("0042d790: NPC +c 0x" + hex8(c) + (inserted ? " in 0x00582700" : " already in 0x00582700") +
                   (handled ? " (the controller manages the transfer: no notice)" : " (notice 0x00582730 action 2 sent)"));
}

std::uint32_t LanNetCore::npc_terrain_references() const { return memory_.read(0x582700); }

// 134lt9 (the header): the joiner's authored NPC blocks from the level start.
bool LanNetCore::initialize_authored_npc(std::uint32_t c, bool initially_active) {
    if (pump_.joinable()) throw std::runtime_error("LAN authored NPC construction during background load pump");
    if (memory_.read(dme::kInLevel, 1)) throw std::logic_error("Early authored NPC construction after SetNetReady");
    if (early_authored_npcs_.contains(c)) return false;
    if (npc_blocks_.contains(c)) throw std::logic_error("Early authored NPC already constructed by another path");
    register_npc(c, 0);
    // Initial population ctor 001b6ab0 passes id=-1 through SKM/GOBJ
    // (003cf0e0 copies desc to +10), then writes the population ID only to +c.
    // ResetNpc's 001b8130 passes the real ID instead: this API is NOT that path.
    // +fc (001856d0) publishes the initial authored network ID later.
    memory_.write(npc_block(c) + 0x10, 4, 0xffffffffU);
    // 001b5fe0 installs role-2 cNPC: 00158bc0 sets owner +14 even while
    // inactive. This is NOT NPCInfo SetActive or the body's +2d eligibility.
    const auto controller = memory_.read(npc_block(c) + 0x58);
    memory_.write(npc_block(c) + 0x14, 1, 1);
    memory_.write(controller + 0x14, 1, 1);
    memory_.write(controller + 0x159, 1, 1);
    npc_info_add_001b5fe0(c);
    // 001b53d0: SetOwner / NPCInfo SetActive / +14 run before SetNetReady too.
    // The existing leaf itself gates only CreateNetHuman, exactly as retail.
    if (initially_active) npc_activate_001b53d0(c);
    early_authored_npcs_.insert(c);
    early_authored_order_.push_back(c);
    return true;
}

void LanNetCore::reset_authored_npc(std::uint32_t c,
    const std::function<void(const std::function<void()>&)>& teardown,
    const std::function<void()>& rebuild) {
    if (!teardown || !rebuild) throw std::invalid_argument("Authored NPC reset requires lifecycle callbacks");
    with_load_pump_paused([&] {
        const auto found = npc_generators_.find(c);
        if (found == npc_generators_.end() || found->second != 0)
            throw std::invalid_argument("Authored NPC reset requires a non-generated registered NPC");
        auto& m = memory_;
        const auto old = npc_block(c), old_id = m.read(old + 0x10);
        const auto old_controller = m.read(old + 0x58);
        const auto old_role = old_controller ? m.read(old_controller) : 0U;
        if (old_role != 0x4d9380U && old_role != 0x4de2a0U)
            unhosted(0x3ccf30, "ResetNpc controller is neither AI nor NetNPC");
        unsigned cleanups = 0;
        bool erased = false, released = false;
        const auto network_cleanup = [&] {
            if (++cleanups != 1) throw std::logic_error("ResetNpc network destructor repeated");
            // The callback already destroyed the actual controller at 003ccf30.
            // Its shadow is embedded storage, not a separately allocated EE object.
            m.write(old + 0x58, 4, 0);
            const auto caller = sp_;
            sp_ -= 0x80;
            try {
                if (m.read(dme::kNetworkGame, 1)) {
                    if (const auto link = m.read(old + 0x3584)) {
                        if (net_human_owned_002d2210(m, *this, link, sp_)) {
                            call(m, 0x2ec2a8, {m.read(link + 0x24)});
                            released = true;
                        }
                        m.write(old + 0x3584, 4, 0);
                    }
                    erased = net_map_erase_system_001be870(m, *this, old_id);
                    const auto info = sp_ + 0x7c;
                    call(m, 0x436c00, {info});
                    call(m, 0x433ce0, {info, old + 0xc});
                    call(m, 0x436ba0, {info, 0xffffffffU});
                }
            } catch (...) { sp_ = caller; throw; }
            sp_ = caller;
        };
        teardown(network_cleanup);
        if (cleanups != 1) throw std::logic_error("ResetNpc omitted network destructor phase");
        rebuild();
        // All original network destruction above has completed. Only now recycle
        // the PORT-ONLY embedded shadow storage at the same address. Do not purge
        // delayed character messages/copy queues: native iterator erase does not.
        npc_blocks_.erase(c);
        npc_generators_.erase(c);
        free_npc_blocks_.push_back(old);
        register_npc(c, 0);
        if (npc_block(c) != old) throw std::logic_error("ResetNpc changed shadow storage");
        const auto fresh = m.read(old + 0x58);
        m.write(old + 0x2c, 1, 1); // cGOBJ constructor; role 2 remains absent (+2d=0)
        m.write(old + 0x14, 1, 1); // 00158bc0 sets owner+14 when installing an AI
        m.write(fresh + 0x14, 1, 1);
        m.write(fresh + 0x141, 1, 0x34); // existing zeroed-allocation host convention
        m.write(fresh + 0x159, 1, 1);
        npc_info_add_001b5fe0(c);
        // Suppress legacy implicit reconstruction/activation on the next mirror.
        // A pre-ready reset still participates in the future +fc traversal.
        if (early_authored_npcs_.insert(c).second) early_authored_order_.push_back(c);
        if (!m.read(dme::kInLevel, 1)) authored_netmap_registered_.erase(c);
        named_npc_registered_.erase(c);
        named_npc_active_[c] = false;
        npc_owner_logged_.erase(c);
        const auto info = npc_info_bytes(c); // lookup only, no owner-update side effects
        log_.push_back("ResetNpc network lifecycle key 0x" + hex8(c) + " controller 0x" + hex8(old_role) +
            " -> 004d9380, +10 0x" + hex8(old_id) + " -> " + hex8(m.read(old + 0x10)) +
            ", old map " + (erased ? "erased" : "absent") + ", new map absent, DME " +
            (released ? "released" : "not released") + ", NPCInfo owner " +
            (info ? std::to_string(info->owner) : "absent"));
    });
}

bool LanNetCore::register_authored_npc(std::uint32_t c) {
    auto& m = memory_;
    if (pump_.joinable()) throw std::runtime_error("LAN authored NPC registration during the background load pump");
    // Early constructors publish only through the original SetNetReady +fc pass.
    if (early_authored_npcs_.contains(c)) return false;
    if (authored_netmap_registered_.contains(c)) return false;
    if (!npc_blocks_.contains(c)) {
        register_npc(c, 0);
        npc_info_add_001b5fe0(c);
    } else if (!early_authored_npcs_.contains(c)) return false;
    const auto block = npc_block(c);
    call(m, 0x185940, {block, c});
    call(m, 0x3fb650, {m.read(block + 0x10), dme_->local_index(), block});
    authored_netmap_registered_.insert(c);
    log_.push_back("001856d0 (134lt9): authored NPC +c 0x" + hex8(c) + " registered (00185940, 003fb650 owner " +
                   std::to_string(dme_->local_index()) + "), AI controller 0x004d9380");
    return true;
}

bool LanNetCore::authored_npc_control(const NpcControl& control) {
    const auto g = npc_generators_.find(control.c);
    if (g == npc_generators_.end() || g->second != 0) return false;
    if (!authored_npc_control_handler_) unhosted(0x1b3b60, "a controller swap of an authored NPC without the play's figures");
    authored_npc_control_handler_(control);
    return true;
}

void LanNetCore::release_queued_message(std::uint32_t clone, std::uint32_t line) {
    omega::queued_message_release(memory_, *this, clone, line);
}

void LanNetCore::pump_npc_notices() {
    pump_actor_messages({}, false, true);
}

void LanNetCore::pump_actor_messages(const std::function<void(const RemoteNetPath&)>& deliver_path,
                                     const std::function<bool(std::uint32_t)>& script_filter) {
    WorldMessageFilter filter;
    if(script_filter)filter=[&](auto target,auto){return script_filter(memory_.read(target+0xc));};
    pump_actor_messages(deliver_path, true, true, filter);
}

void LanNetCore::pump_world_messages(const std::function<void(const RemoteNetPath&)>& deliver_path,
    const WorldMessageFilter& script_filter,
    const std::function<void(const GeneratorNotice&)>& deliver_generator) {
    pump_world_messages(deliver_path,script_filter,deliver_generator,{});
}
void LanNetCore::pump_world_messages(const std::function<void(const RemoteNetPath&)>& deliver_path,
    const WorldMessageFilter& script_filter,
    const std::function<void(const GeneratorNotice&)>& deliver_generator,
    const WorldMessageDispatch& dispatch) {
    if(!deliver_generator)throw std::runtime_error("World message pump without generator receiver");
    pump_actor_messages(deliver_path,true,true,script_filter,deliver_generator,dispatch);
}

std::uint64_t LanNetCore::reserve_actor_message_order(){
    const auto order=next_world_message_order();
    next_actor_message_order_=order+1;
    return order;
}

void LanNetCore::queue_world_message(const void* owner,std::function<void()> deliver,
    std::optional<std::uint64_t> reserved_order) {
    if(!deliver)throw std::invalid_argument("Empty queued world message");
    if(reserved_order&&*reserved_order>=next_actor_message_order_)
        throw std::invalid_argument("Unreserved world message order");
    const auto order=reserved_order?*reserved_order:reserve_actor_message_order();
    pending_world_messages_.push_back({owner,order,std::move(deliver)});
}

void LanNetCore::clear_world_messages(const void* owner) {
    std::erase_if(pending_world_messages_,[&](const auto& message){return message.owner==owner;});
}

void LanNetCore::clear_actor_messages() {
    // Some queued player records have not reached the scene adapter yet.
    // Cancel those too, while retaining immediate create/leave/controller effects.
    std::erase_if(remote_human_lifecycle_,[](const auto& e){return queued_lifecycle_message(e);});
    remote_moves_.clear();player_max_active_npc_counts_.clear();timer_expired_.clear();
    std::erase_if(remote_backpack_events_,[](const auto& e){return e.notice.has_value();});
    std::erase_if(remote_player_messages_,[](const auto& e){return e.respawn&&e.recipient.target_object;});
    std::erase_if(typed_actions_,[](const auto& e){return e.target_token||e.recipient.target_object;});
    std::erase_if(basic_actions_,[](const auto& e){return e.target_token||e.recipient.target_object;});
    std::erase_if(remote_deaths_,[](const auto& e){return e.recipient.target_object!=0;});
    std::erase_if(weapon_messages_,[](const auto& e){return e.target_object!=0;});
    std::erase_if(remote_actions_,[](const auto& e){return e.target_token&&e.transport!=1;});
    // 003c8c70 empties the pending list regardless of message family. These
    // value adapters have already released their raw clones; discard only
    // pending notices, leaving take_generator_notices() snapshots untouched.
    generator_notices_.clear();
    pending_world_messages_.clear();
    while (!remote_net_paths_.empty() || !pending_npc_notices_.empty()) {
        std::uint32_t clone;
        if (!remote_net_paths_.empty() && (pending_npc_notices_.empty() ||
            remote_net_paths_.front().order < pending_npc_notices_.front().order)) {
            clone = remote_net_paths_.front().clone;
            remote_net_paths_.pop_front();
        } else {
            clone = pending_npc_notices_.front().clone;
            pending_npc_notices_.pop_front();
        }
        release_queued_message(clone, 0x1c2);
    }
}

void LanNetCore::pump_actor_messages(const std::function<void(const RemoteNetPath&)>& deliver_path,
                                      bool paths, bool notices,
                                      const WorldMessageFilter& script_filter,
                                      const std::function<void(const GeneratorNotice&)>& deliver_generator,
                                      const WorldMessageDispatch& dispatch) {
    if (pump_.joinable())
        throw std::runtime_error("LAN message access during background load pump; defer until stop_load_pump");
    if (actor_message_pump_running_) throw std::runtime_error("Recursive LAN actor message pump");
    if (paths && !remote_net_paths_.empty() && !deliver_path)
        throw std::runtime_error("LAN actor message pump without its path receiver");
    struct Active {
        std::uint32_t clone, target;
        std::optional<RemoteNetPath> path;
        std::uint32_t key;
        std::uint64_t target_token;
        std::optional<GeneratorNotice> generator;
        std::function<void()> scene;
        std::uint64_t order;
    };
    std::deque<Active> active;
    actor_message_pump_running_ = true;
    struct PumpGuard {
        bool& running;
        ~PumpGuard() { running = false; }
    } guard{actor_message_pump_running_};
    try {
        auto path_count = paths ? remote_net_paths_.size() : 0;
        auto notice_count = notices ? pending_npc_notices_.size() : 0;
        const auto generators=deliver_generator?take_generator_notices():std::vector<GeneratorNotice>{};
        std::vector<QueuedWorldMessage> scenes;
        if(deliver_generator)scenes.swap(pending_world_messages_);
        std::stable_sort(scenes.begin(),scenes.end(),[](const auto& a,const auto& b){return a.order<b.order;});
        std::size_t scene_index=0;
        std::size_t generator_index=0;
        while (path_count || notice_count || generator_index<generators.size() || scene_index<scenes.size()) {
            if(scene_index<scenes.size() &&
                (!path_count || scenes[scene_index].order<remote_net_paths_.front().order) &&
                (!notice_count || scenes[scene_index].order<pending_npc_notices_.front().order) &&
                (generator_index==generators.size() || scenes[scene_index].order<generators[generator_index].order)) {
                auto& scene=scenes[scene_index++];
                active.push_back({0,0,{},0,0,{},std::move(scene.deliver),scene.order});
                continue;
            }
            if(generator_index<generators.size() &&
                (!path_count || generators[generator_index].order<remote_net_paths_.front().order) &&
                (!notice_count || generators[generator_index].order<pending_npc_notices_.front().order)) {
                const auto& generator=generators[generator_index++];
                active.push_back({0,0,{},0,0,generator,{},generator.order});
                continue;
            }
            const bool path = path_count && (!notice_count ||
                remote_net_paths_.front().order < pending_npc_notices_.front().order);
            const auto old = path ? remote_net_paths_.front().clone : pending_npc_notices_.front().clone;
            const auto clone = call(memory_, memory_.read(memory_.read(old) + 0xc), {old});
            if (!clone) throw std::runtime_error("LAN actor message clone allocation failed");
            try {
                if (path)
                    active.push_back({clone, remote_net_paths_.front().path.target_object,
                                      remote_net_paths_.front().path, 0, 0, {}, {}, remote_net_paths_.front().order});
                else
                    active.push_back({clone, pending_npc_notices_.front().target, {},
                                      pending_npc_notices_.front().key, pending_npc_notices_.front().target_token,
                                      {}, {}, pending_npc_notices_.front().order});
            } catch (...) {
                release_queued_message(clone, 0x1ae);
                throw;
            }
            if (path) { remote_net_paths_.pop_front(); --path_count; }
            else { pending_npc_notices_.pop_front(); --notice_count; }
            release_queued_message(old, 0x183);
        }
        bool delivering=false;
        const auto deliver_through=[&](std::uint64_t limit){
          if(delivering)throw std::runtime_error("Recursive LAN message snapshot delivery");
          delivering=true;
          struct DeliveryEnd{bool& active;~DeliveryEnd(){active=false;}} delivery_end{delivering};
          while (!active.empty()&&active.front().order<=limit) {
            // Keep the entry owned until the receiver returns, including exceptions.
            const auto& message = active.front();
            if(message.scene){
                message.scene();
                active.pop_front();
                continue;
            }
            if(message.generator){
                deliver_generator(*message.generator);
                active.pop_front();
                continue;
            }
            // 003c8de0 retains a raw target for every message family. A live
            // object at that address is not rejected using a receipt epoch.
            const bool current = message.target && memory_.read(message.target+4)==0xbebaafdeU;
            const bool network = memory_.read(dme::kNetworkGame, 1) != 0;
            const bool valid_message = !network || memory_.read(message.clone + 8) == 0xbebaafdeU;
            if (current && valid_message) {
                const bool filtered = script_filter && (!network || memory_.read(dme::kHostRole, 1)) && script_filter(message.target,message.clone);
                // 003c8de0 validates before Filter only. An unhandled filter
                // proceeds to Handle even when it changes the target's marker
                // or registration; the virtual handler is read after Filter.
                if (!filtered) {
                    const auto handler=memory_.read(memory_.read(message.target)+0xc);
                    if (message.path && handler==0x1b3b60) {
                        auto path=*message.path;
                        // cHuman reads its current controller after the filter. The
                        // play projection therefore uses the target's current ID.
                        path.object_key=memory_.read(message.target+0xc);
                        deliver_path(path);
                    } else
                        call(memory_, handler, {message.target, message.clone});
                }
            }
            const auto clone = message.clone;
            active.pop_front();
            release_queued_message(clone, 0x1ae);
          }
        };
        if(dispatch){
            const WorldMessagePump pump{
                [&]()->std::optional<std::uint64_t>{if(active.empty())return std::nullopt;return active.front().order;},
                deliver_through};
            dispatch(pump);
            if(!active.empty())throw std::runtime_error("LAN message dispatch returned with an undelivered snapshot");
        }else deliver_through(std::numeric_limits<std::uint64_t>::max());
    } catch (...) {
        while (!active.empty()) {
            const auto clone = active.front().clone;
            active.pop_front();
            if(clone)release_queued_message(clone, 0x1ae);
        }
        throw;
    }
}

void LanNetCore::clear_npc_notices() {
    while (!pending_npc_notices_.empty()) {
        const auto clone = pending_npc_notices_.front().clone;
        pending_npc_notices_.pop_front();
        release_queued_message(clone, 0x1c2);
    }
}

// 134lt9 (the header): cHuman_HandleMessage 001b3b60's transfer notices on an NPC block.
std::uint32_t LanNetCore::npc_notice_001b3b60(std::uint32_t b, std::uint32_t msg) {
    auto& m = memory_;
    const auto key = m.read(b + 0xc);
    if (!npc_blocks_.contains(key) || npc_blocks_.at(key) != b)
        unhosted(0x1b3b60, "a transfer notice to an object that is not an NPC block");
    const auto state = [&]() -> std::uint32_t {   // the controller's State() (+88)
        const auto controller = m.read(b + 0x58);
        return controller ? call(m, m.read(m.read(controller) + 0x88), {controller}) & 0xffU : 0xffffffffU;
    };
    // cHuman_CreateGobjController(self, 2, ..) on the block (as the control message 1 of 0021eaa0): the AI controller
    // 0x004d9380 (00158800 keeps the word +0x150; a generator NPC's 0x31f0 / +150 argument is the play's), the remote's
    // link words cleared; the play's fresh AI (+48 when active: NpcAiController::make_fresh_ai).
    const auto fresh_ai = [&] {
        m.write(b + kNpcController, 4, 0x4d9380U);
        m.write(b + kNpcController + 0x1e0, 4, 0);
        m.write(b + kNpcController + 0x1e4, 4, 0);
        m.write(b + 0x58, 4, b + kNpcController);
        npc_control({key, 1});
    };
    ++npc_notices_handled_;
    if (m.read(msg) == 0x4e0ea0) {   // 0x00582680
        const bool swapped = state() == 2;
        if (swapped) fresh_ai();
        if (!npc_terrain_hosts_.activate_5c0) unhosted(0x1b3b60, "the activate notice's Activate(0) without the play's actor");
        npc_terrain_hosts_.activate_5c0(key);
        npc_activate_001b53d0(key);
        log_.push_back("001b3b60: notice 0x00582680 for +c 0x" + hex8(key) + (swapped ? ": the AI controller again, " : ": ") +
                       "Activate(0)");
        return 1;
    }
    const auto action = m.read(msg + 0x24, 1);
    if (action == 2) {
        const auto controller = m.read(b + 0x58);
        const bool built = !controller || state() != 2;
        if (built) {
            install_remote_npc_controller(b);
            m.write(b + 0x58, 4, b + kNpcController);
            npc_control({key, 2});   // cHuman_CreateGobjController(self, 4, 0, p); +48 when active: the play's set_remote
        }
        const auto data = m.read(b + 0x3584);
        if (data) call(m, 0x2d2110, {data});   // cNetHuman_Deactivate
        log_.push_back("001b3b60: notice 0x00582730 action 2 for +c 0x" + hex8(key) + (built ? ": cNetNPC built" : ": already remote") +
                       (data ? ", cNetHuman_Deactivate" : ""));
        return 0;
    }
    if (action == 1) {
        const auto controller = m.read(b + 0x58);
        const bool swapped = controller && state() != 1;
        if (swapped) fresh_ai();
        log_.push_back("001b3b60: notice 0x00582730 action 1 for +c 0x" + hex8(key) + (swapped ? ": the AI controller again" : ": nothing"));
        return 0;
    }
    return 0;   // other actions: the switch has no case
}

// 134lt11 (the header): cNPC::GetCopyMsg 00158350 (npc_49.c).
std::uint32_t LanNetCore::npc_get_copy_msg_00158350(std::uint32_t self) {
    auto& m = memory_;
    const auto actor = m.read(self + 0x30);
    const auto ctl = m.read(actor + 0x58);
    if (ctl) call(m, m.read(m.read(ctl) + 0x50), {ctl});
    if (!m.read(dme::kNetworkGame, 1)) return 0;
    const auto p = call(m, 0x36b180, {0, 0x310, 0x49b670, 0x80c});
    if (!p) return 0;
    call(m, 0x3c9e30, {p, 0x51ee58});
    m.write(p, 4, 0x4de110);
    call(m, 0x1584b0, {p + 0x30});
    const auto key = m.read(actor + 0xc);
    m.write(p + 0x24, 4, key);   // cObjectId_GetEncodedValue(cSystem_GetObjectID(actor))
    if (!npc_transfer_hosts_.pack) unhosted(0x148b50, "the NPC copy message's payload without the play's NPC");
    NpcCopyPayload payload{};
    for (std::uint32_t k = 0; k < payload.size(); ++k) payload[k] = static_cast<std::uint8_t>(m.read(p + 0x30 + k, 1));
    npc_transfer_hosts_.pack(key, payload);
    for (std::uint32_t k = 0; k < payload.size(); ++k) m.write(p + 0x30 + k, 1, payload[k]);
    m.write(p + 0x1c, 4, 0x40);   // 00158490
    ++npc_copy_messages_built_;
    log_.push_back("00158350: cNetCopyMsg 0x" + hex8(p) + " for +c 0x" + hex8(key) + " (00148b50 by the play)");
    return p;
}

// 134lt11 (the header): cNetNPC_ConvertToNpc 002d5ee0 (NetNPC_18.c) / 002d29c0 (NetLabelMsg.c).
void LanNetCore::npc_convert_to_npc_002d5ee0(std::uint32_t self, std::uint32_t payload_address) {
    auto& m = memory_;
    const auto b = m.read(self + 0x30);
    const auto key = m.read(b + 0xc);
    if (!npc_blocks_.contains(key) || npc_blocks_.at(key) != b) unhosted(0x2d5ee0, "a controller whose actor is not an NPC block");
    if (!npc_transfer_hosts_.convert) unhosted(0x2d5ee0, "the copy message's conversion without the play's NPC");
    NpcCopyPayload payload{};
    for (std::uint32_t k = 0; k < payload.size(); ++k) payload[k] = static_cast<std::uint8_t>(m.read(payload_address + k, 1));
    // cHuman_CreateGobjController(a, 2, ..): the AI controller 0x004d9380 on the block (00158800 keeps +0x150), the
    // remote's link words cleared, +5c / +5d 0 (00158bc0's).
    m.write(b + kNpcController, 4, 0x4d9380U);
    m.write(b + kNpcController + 0x1e0, 4, 0);
    m.write(b + kNpcController + 0x1e4, 4, 0);
    m.write(b + kNpcController + 0x5c, 1, 0);
    m.write(b + kNpcController + 0x5d, 1, 0);
    m.write(b + 0x58, 4, b + kNpcController);
    m.write(b + 0x14, 1, 1);   // m->x30->b14 = 1
    npc_transfer_hosts_.convert(key, payload);   // 0015ad70, the AI, 00148cd0 on the play's controller
    ++npc_conversions_;
    log_.push_back("002d5ee0: +c 0x" + hex8(key) + " is this console's AI again (00148cd0 by the play)");
}

// 134lt17 (the header): cNPC::Restore 00148cd0 on the block's controller (the play's AI controller).
void LanNetCore::npc_restore_00148cd0(std::uint32_t self, std::uint32_t payload_address) {
    auto& m = memory_;
    const auto b = m.read(self + 0x30);
    const auto key = m.read(b + 0xc);
    if (!npc_blocks_.contains(key) || npc_blocks_.at(key) != b) unhosted(0x148cd0, "a controller whose actor is not an NPC block");
    if (m.read(self) != 0x4d9380U) unhosted(0x148cd0, "Restore on a controller other than the AI controller");
    if (!npc_transfer_hosts_.restore) unhosted(0x148cd0, "the transfer's restore without the play's NPC");
    NpcCopyPayload payload{};
    for (std::uint32_t k = 0; k < payload.size(); ++k) payload[k] = static_cast<std::uint8_t>(m.read(payload_address + k, 1));
    npc_transfer_hosts_.restore(key, payload);
    log_.push_back("00148cd0: +c 0x" + hex8(key) + " restored from its transfer (by the play)");
}

// 134lt6 (the header): 002d7290.
void LanNetCore::send_npc_message(std::uint32_t c, std::uint8_t type, std::uint8_t len, std::uint32_t a, std::uint32_t b,
                                  std::uint32_t cc) {
    auto& m = memory_;
    if (pump_.joinable()) throw std::runtime_error("LAN cNetNPCMsgs send during the background load pump");
    const auto block = npc_block(c);
    const auto caller = sp_;
    sp_ -= 0x100;
    const auto msg = sp_ + 0x40;
    call(m, 0x3c9e30, {msg, 0x51f0a8});
    m.write(msg, 4, 0x4de4d0);
    m.write(msg + 0x2c, 1, type);
    m.write(msg + 0x1c, 4, 0x40);
    m.write(msg + 0x30, 4, a);
    m.write(msg + 0x34, 4, b);
    m.write(msg + 0x38, 4, cc);
    m.write(msg + 0x20, 1, len);
    const auto queued = call(m, 0x3c9420, {msg, block, 0});
    m.write(msg, 4, 0x4de4d0);
    call(m, 0x3c9d60, {msg, 0});
    sp_ = caller;
    ++npc_messages_sent_;
    log_.push_back("002d7290: cNetNPCMsgs type 0x" + hex8(type) + " for +c 0x" + hex8(c) + " (003c9420 " + std::to_string(queued) + ", owner " +
                   std::to_string(static_cast<std::int32_t>(call(m, 0x3fb340, {c}))) + ")");
}

// 002d7190 (NetNPCMsgs_3.c): with 0x005721d0 and g_GameState (004ffba0) not 0x14,
// 003fbb10(packet +4); a live object gets 002d63e0(object, s8 +8, +c, +10, +14), run by the play. Returns 0x18.
std::uint32_t LanNetCore::receive_npc_message_002d7190(std::uint32_t buf) {
    auto& m = memory_;
    const bool busy = m.read(dme::kBusy, 1) != 0;
    if (!busy) m.write(dme::kBusy, 1, 1);
    if (m.read(dme::kInLevel, 1) && m.read(0x4ffba0, 1) != 0x14) {
        const auto key = m.read(buf + 4);
        const auto entry = call(m, 0x3fbb10, {key});
        log_.push_back("002d7190: cNetNPCMsgs type 0x" + hex8(m.read(buf + 8, 1)) + " for +c 0x" + hex8(key) + (entry && m.read(entry) ? "" : " (no object here)"));
        if (entry && m.read(entry)) {
            const RemoteNpcMessage message{key, static_cast<std::uint8_t>(m.read(buf + 8, 1)), m.read(buf + 0xc),
                                           m.read(buf + 0x10), m.read(buf + 0x14), m.read(entry)};
            // Gameplay binding runs before another packet can replace controller/target state.
            // Copy the function so a nested callback may safely unbind it.
            const bool pending=std::any_of(remote_npc_messages_.begin(),remote_npc_messages_.end(),
                [&](const RemoteNpcMessage& old){return old.key==key;});
            bool delivered=false;
            if(const auto receiver=npc_method_receiver_;receiver&&!pending){
                try{delivered=receiver(message);}catch(...){m.write(dme::kBusy,1,0);throw;}
            }
            if(!delivered)remote_npc_messages_.push_back(message); // load/new-actor projection still pending

            ++npc_messages_received_;
        }
    }
    m.write(dme::kBusy, 1, 0); // original NetRecvGuard destructor clears even an outer busy flag
    return 0x18;
}

// 134lt18 (the header): 00230de0's cNetShatterMsg send.
void LanNetCore::send_shatter(std::uint32_t glass, std::uint32_t destroyer) {
    if (pump_.joinable()) throw std::runtime_error("LAN cNetShatterMsg send during the background load pump");
    auto& m = memory_;
    // g_IsMultiplayer (005721c8); 003fad50 sends nothing outside the level (005721d0).
    if (!m.read(dme::kNetworkGame, 1) || !m.read(dme::kInLevel, 1)) return;
    const auto type = m.read(0x52acb8);
    if (!type || type >= 0x100) unhosted(0x316900, "the cNetShatterMsg registration (*0052acb8) is unavailable");
    const auto caller = sp_;
    sp_ -= 0x200;
    const auto msg = sp_ + 0x20, type_out = sp_ + 0x60, packet = sp_ + 0x80;
    try {
        call(m, 0x3c9e30, {msg, 0x52acc0});
        m.write(msg, 4, 0x4de5f0);
        m.write(msg + 0x24, 4, glass);
        m.write(msg + 0x28, 4, destroyer);
        const auto size = call(m, 0x316900, {msg, 0, type_out, 0, 0, 0x80, packet});
        if (size != 16 || m.read(type_out) != type) unhosted(0x316900, "cNetShatterMsg packing or registration failed");
        if (call(m, 0x3fad50, {m.read(type_out), size, packet, 0xffffffffU, 0})) ++shatters_sent_;
        log_.push_back("00230de0: cNetShatterMsg glass " + std::to_string(glass) + " destroyer 0x" + hex8(destroyer));
        m.write(msg, 4, 0x4de5f0);
        call(m, 0x3c9d60, {msg, 0});
    } catch (...) {
        sp_ = caller;
        throw;
    }
    sp_ = caller;
}

// 003167c0 (NetShatterMsg.c): 005723c8 = 1 when clear; with 005721d0 the two IDs +8 / +c; 005723c8 = 0. Returns 0x10.
std::uint32_t LanNetCore::receive_shatter_003167c0(std::uint32_t buf) {
    auto& m = memory_;
    if (!m.read(dme::kBusy, 1)) m.write(dme::kBusy, 1, 1);
    if (m.read(dme::kInLevel, 1)) {
        remote_shatters_.push_back({m.read(buf + 8), m.read(buf + 0xc)});
        ++shatters_received_;
        log_.push_back("003167c0: cNetShatterMsg glass " + std::to_string(m.read(buf + 8)) + " destroyer 0x" + hex8(m.read(buf + 0xc)));
    }
    m.write(dme::kBusy, 1, 0);
    return 0x10;
}

std::vector<LanNetCore::RemoteShatter> LanNetCore::take_remote_shatters() {
    if (pump_.joinable()) throw std::runtime_error("LAN cNetShatterMsg access during the background load pump");
    std::vector<RemoteShatter> out;
    out.swap(remote_shatters_);
    return out;
}

// 134x3d (the header): the AI script notices. Each class: the script key (cMessage_ctor's name), the receive registered
// for it, its serialiser and the registration word NetRegisterMessage filled (the category-2 ID), the record size and
// what follows the header.
namespace {
enum class AiNoticeLayout { gobj, gobj_flag, receiver_only, node };
struct AiNoticeClass {
    std::uint32_t key, receive, pack, type, size;
    AiNoticeLayout layout;
    std::uint32_t flags;   // +1c at the send: the serialiser's 0x40 (cAIDeactivatedMsg_Pack leaves the constructor's 0)
};
constexpr std::array<AiNoticeClass, 9> kAiNoticeClasses{{
    {0x4ff278, 0x270030, 0x270180, 0x4ff0f0, 0x10, AiNoticeLayout::gobj, 0x40},     // cAIDeadMsg (+c unwritten)
    {0x4ff270, 0x270210, 0x270330, 0x4ff0e8, 0x08, AiNoticeLayout::receiver_only, 0},  // cAIDeactivatedMsg
    {0x4ff268, 0x270390, 0x270500, 0x4ff0e0, 0x0c, AiNoticeLayout::gobj, 0x40},     // cAIActivatedMsg
    {0x4ff288, 0x26fd50, 0x26ff60, 0x4ff0f8, 0x10, AiNoticeLayout::node, 0x40},     // cAIWaypointReachedMsg
    {0x4ff290, 0x26fa90, 0x26fc80, 0x4ff100, 0x10, AiNoticeLayout::node, 0x40},     // cAIDestinationReachedMsg
    {0x4ff298, 0x26f850, 0x26f9e0, 0x4ff108, 0x10, AiNoticeLayout::gobj_flag, 0x40},  // cAINewAwarenessMsg
    {0x4ff2b0, 0x26f610, 0x26f7a0, 0x4ff110, 0x10, AiNoticeLayout::gobj_flag, 0x40},  // cAIBodyMovedMsg
    {0x4ff2c0, 0x26f1d0, 0x26f360, 0x4ff120, 0x0c, AiNoticeLayout::gobj, 0x40},     // cAIUnconsciousMsg
    {0x4ff2b8, 0x26f400, 0x26f570, 0x4ff118, 0x0c, AiNoticeLayout::gobj, 0x40},     // cAIDisguiseTakenMsg
}};
const AiNoticeClass* ai_notice_class_of_receive(std::uint32_t receive) {
    for (const auto& c : kAiNoticeClasses)
        if (c.receive == receive) return &c;
    return nullptr;
}
const AiNoticeClass* ai_notice_class_of_key(std::uint32_t key) {
    for (const auto& c : kAiNoticeClasses)
        if (c.key == key) return &c;
    return nullptr;
}
}  // namespace

std::uint32_t LanNetCore::ai_notice_key(std::uint32_t receive) {
    const auto* c = ai_notice_class_of_receive(receive);
    return c ? c->key : 0;
}

bool LanNetCore::host_or_solo() const {
    return !memory_.read(dme::kNetworkGame, 1) || memory_.read(dme::kHostRole, 1);
}

bool LanNetCore::send_ai_notice(const AiNotice& notice) {
    const auto* c = ai_notice_class_of_key(notice.key);
    if (!c) unhosted(0x3c9420, "an AI notice of a script key that is not one of the networked cAI*Msg classes");
    // 003c9420 with event byte 2: the session host (or solo) queues it, any other console sends it to the session host.
    if (host_or_solo()) return false;
    std::vector<std::array<std::uint32_t, 3>> fields;
    switch (c->layout) {
    case AiNoticeLayout::receiver_only: break;
    case AiNoticeLayout::gobj: fields.push_back({8, 4, notice.who}); break;
    case AiNoticeLayout::gobj_flag:
        fields.push_back({8, 4, notice.who});
        fields.push_back({0xc, 1, notice.flag});
        break;
    case AiNoticeLayout::node:
        fields.push_back({8, 4, static_cast<std::uint32_t>(notice.node)});
        fields.push_back({0xc, 4, static_cast<std::uint32_t>(notice.node2)});
        break;
    }
    // 003fb020(actor +10, clone, -1, -1): kind 2 off the session host goes to 002ebba0's client, send mode +1c.
    if (!send_world_packet(c->type, c->pack, c->size, fields, notice.receiver, session_host_client(), c->flags)) return false;
    ++ai_notices_sent_;
    log_.push_back("003c9420: AI notice 0x" + hex8(notice.key) + " for 0x" + hex8(notice.receiver) + " sent to the session host");
    return true;
}

// The receives 0026f1d0 / 0026f400 / 0026f610 / 0026f850 / 0026fa90 / 0026fd50 / 00270030 / 00270210 / 00270390.
std::uint32_t LanNetCore::receive_ai_notice(std::uint32_t callback, std::uint32_t origin, std::uint32_t buf) {
    auto& m = memory_;
    const auto* c = ai_notice_class_of_receive(callback);
    if (!c) unhosted(callback, "not an AI notice receive");
    const auto available = dme_->incoming_message_remaining();
    if (available != 0xffffffffU && available < c->size) unhosted(callback, "a truncated AI notice");
    if (!m.read(dme::kBusy, 1)) m.write(dme::kBusy, 1, 1);
    if (m.read(dme::kInLevel, 1)) {
        AiNotice n;
        n.origin = static_cast<std::uint16_t>(origin);
        n.key = c->key;
        n.receiver = m.read(buf + 4);
        switch (c->layout) {
        case AiNoticeLayout::receiver_only: break;
        case AiNoticeLayout::gobj: n.who = m.read(buf + 8); break;
        case AiNoticeLayout::gobj_flag:
            n.who = m.read(buf + 8);
            n.flag = static_cast<std::uint8_t>(m.read(buf + 0xc, 1));
            break;
        case AiNoticeLayout::node:
            n.node = static_cast<std::int32_t>(m.read(buf + 8));
            n.node2 = static_cast<std::int32_t>(m.read(buf + 0xc));
            if (n.node < 0) n.node = -1;    // GetNode only for an id >= 0: none otherwise
            if (n.node2 < 0) n.node2 = -1;
            break;
        }
        // AIMsgs callbacks resolve Who first, then the receiving GOBJ, before
        // QueueMessage. Missing pointers cannot be filled by a later spawn.
        if(c->layout==AiNoticeLayout::gobj||c->layout==AiNoticeLayout::gobj_flag){
            n.who_object=lookup_gobj(n.who,false);
            if(n.who_object)n.who_token=shock_target_token(n.who);
        }
        n.receiver_object=lookup_gobj(n.receiver,false);
        if(n.receiver_object){
            n.receiver_token=shock_target_token(n.receiver);
            n.queue_order=reserve_actor_message_order();
            ai_notices_.push_back(n);
        }
        ++ai_notices_received_;
        log_.push_back("0x" + hex8(callback) + ": AI notice 0x" + hex8(n.key) + " for 0x" + hex8(n.receiver) + " from client " +
                       std::to_string(origin));
    }
    m.write(dme::kBusy, 1, 0);
    return c->size;
}

std::vector<LanNetCore::AiNotice> LanNetCore::take_ai_notices() {
    if (pump_.joinable()) throw std::runtime_error("LAN AI notice access during the background load pump");
    std::vector<AiNotice> out;
    out.swap(ai_notices_);
    return out;
}

// NetWeaponMsg.c 00316d10/00316c80: event byte 4 broadcasts a player's inventory change.
void LanNetCore::send_weapon_message(std::uint32_t key, std::uint8_t op, std::uint8_t slot, std::int32_t value) {
    if (send_world_packet(0x52acd0, 0x316c80, 0x18,
                          {{8, 1, op}, {0x10, 1, slot}, {0x14, 4, static_cast<std::uint32_t>(value)}},
                          key, 0xffffffffU, 0x40)) ++weapon_messages_sent_;
}

std::uint32_t LanNetCore::receive_weapon_message_00316d10(std::uint32_t origin, std::uint32_t buf) {
    auto& m = memory_;
    const auto available = dme_->incoming_message_remaining();
    if (available != 0xffffffffU && available < 0x18) unhosted(0x316d10, "a truncated cNetWeaponMsg");
    if (!m.read(dme::kBusy, 1)) m.write(dme::kBusy, 1, 1);
    if (m.read(dme::kInLevel, 1)) {
        const auto entry = call(m, 0x3fbb10, {m.read(buf + 4)});
        if (entry) {
            RemoteWeaponMessage w;
            w.origin = static_cast<std::uint16_t>(origin);
            static_cast<QueuedActorTarget&>(w)=capture_queued_actor(m.read(buf+4),m.read(entry));
            w.op = static_cast<std::int8_t>(m.read(buf + 8, 1));
            w.word_30 = m.read(buf + 0xc);
            w.slot = static_cast<std::uint8_t>(m.read(buf + 0x10, 1));
            w.value = static_cast<std::int32_t>(m.read(buf + 0x14));
            if(w.target_object){
                RemoteHumanLifecycle event;event.kind=RemoteHumanLifecycle::Kind::inventory_message;
                event.inventory_message=w;append_human_lifecycle(std::move(event));
            }
            weapon_messages_.push_back(w);
        }
        ++weapon_messages_received_;
    }
    m.write(dme::kBusy, 1, 0);
    return 0x18;
}

LanNetCore::QueuedActorTarget LanNetCore::capture_queued_actor(std::uint32_t packet_key,std::uint32_t object){
    QueuedActorTarget target;target.packet_key=packet_key;target.target_object=object;
    target.key=object?lan_id(memory_,object):packet_key;
    target.target_token=remote_human_token(target.key);target.target_generation=shock_target_token(target.key);
    target.actor_incarnation=!target.target_token&&queued_actor_binding_?queued_actor_binding_(target.key):0;
    return target;
}

bool LanNetCore::queued_actor_target_current(const QueuedActorTarget& w,std::uint64_t actor_incarnation){
    if(!w.target_object)return false;
    // The queue retains the resolved object, not the possibly rebound wire key.
    if(const auto npc=npc_blocks_.find(w.key);npc!=npc_blocks_.end()&&npc->second!=w.target_object)return false;
    if(w.target_generation&&shock_target_token(w.key)!=w.target_generation)return false;
    if(w.actor_incarnation&&w.actor_incarnation!=actor_incarnation)return false;
    if(w.target_token)return remote_human_script_component(w.key,w.target_token).has_value();
    // Local-player proxy lifetime is tracked by its token; NPCs have the
    // original object's live marker in addition to their registration token.
    return w.target_object==kLocalPlayer?local_set_:memory_.read(w.target_object+4)==0xbebaafdeU;
}

bool LanNetCore::queued_actor_admitted(const QueuedActorTarget& w) const{
    if(!w.target_object)return false;
    return w.target_object==kLocalPlayer?local_set_:memory_.read(w.target_object+4)==0xbebaafdeU;
}
std::optional<bool> LanNetCore::queued_actor_script_component(const QueuedActorTarget& w){
    if(!queued_actor_admitted(w))return std::nullopt;
    return queued_actor_script_projection(w).second;
}
std::pair<std::uint32_t,bool> LanNetCore::queued_actor_script_projection(const QueuedActorTarget& target){
    // Called after queue admission, at each script receiver resolution. Retail
    // uses the retained pointer's current projection virtual and current +0xc.
    const auto object=target.target_object;
    const bool component=call(memory_,memory_.read(memory_.read(object)+0x14),{object})!=object;
    return {memory_.read(object+0xc),component};
}
std::optional<std::uint32_t> LanNetCore::queued_actor_native_key(const QueuedActorTarget& target) const{
    // Admission already checked the marker before script filtering. Like
    // 003c8de0, reload the current virtual without a second lifetime check.
    if(!target.target_object)return std::nullopt;
    const auto handler=memory_.read(memory_.read(target.target_object)+0xc);
    if(handler==0x3cb210)return std::nullopt;
    if(handler!=0x1b3b60)unhosted(handler,"queued actor native virtual outside its hosted receiver");
    return memory_.read(target.target_object+0xc);
}
bool LanNetCore::set_queued_respawn_state(const QueuedActorTarget& target,std::uint32_t stamp,float health,bool killed,std::uint8_t gate){
    if(!queued_actor_native_key(target))return false;
    const auto human=target.target_object;
    memory_.write(human+0x3594,4,stamp);memory_.write(human+0x40,4,std::bit_cast<std::uint32_t>(health));
    memory_.write(human+0x33a5,1,killed?1:0);memory_.write(human+0x3269,1,gate);return true;
}
bool LanNetCore::set_inventory_delivery_snapshot(const RemoteWeaponMessage& w,const WeaponInventory& inventory){
    if(!queued_actor_native_key(w))return false;
    write_inventory_snapshot(w.target_object,inventory);return true;
}

// Compatibility drain applies its raw replica at consumption. Ordered gameplay
// publishes the actual inventory after its shared message pump instead.
void LanNetCore::apply_inventory_replica(const RemoteWeaponMessage& w){
    if(!queued_actor_target_current(w,queued_actor_binding_?queued_actor_binding_(w.key):0))return;
    auto& m=memory_;
    const auto human=w.target_object;
    bool hosted=human==kLocalPlayer;
    for(const auto& [key,address]:remote_keys_)if(address==human)hosted=true;
    for(const auto& [key,address]:npc_blocks_)if(address==human)hosted=true;
    if(hosted)if(const auto inventory=m.read(human+0x3524)){
        if(w.op==5)call(m,0x143df0,{inventory,w.slot,static_cast<std::uint32_t>(w.value&1),0,static_cast<std::uint32_t>((w.value>>1)&1)});
        else if(w.op==0&&w.slot<8&&!(m.read(human+0x3210)&(1U<<27))){
            m.write(inventory+w.slot*16+8,4,0xffffffffU);
            m.write(inventory+w.slot*16+12,4,0);
            m.write(inventory+w.slot*16+16,4,0);
            if(m.read(inventory+0x84,1)==w.slot)m.write(inventory+0x84,1,6);
        }else if((w.op==1||w.op==3||w.op==4)&&w.slot<8){
            const auto spare=inventory+w.slot*16+16;
            if(w.op==3)m.write(inventory+w.slot*16+12,4,static_cast<std::uint32_t>(w.value)); // 00142760
            else if(w.op==1){ // 00142620: remote RemoveAmmo, signed min and signed /2
                const bool dual=w.slot==0&&m.read(inventory+24)!=0xffffffffU;
                const auto most=std::bit_cast<std::int32_t>(m.read(spare)*(dual?2U:1U));
                const auto amount=std::min(w.value,most);
                m.write(spare,4,m.read(spare)-static_cast<std::uint32_t>(dual?amount/2:amount));
            }else{ // 001429d0 with no_limit, followed by 00143d60 dual sharing
                m.write(spare,4,m.read(spare)+static_cast<std::uint32_t>(w.value));
                if(m.read(inventory+8)!=0xffffffffU&&m.read(inventory+24)!=0xffffffffU)
                    for(const auto offset:{12U,16U}){
                        const auto half=std::bit_cast<std::int32_t>(m.read(inventory+offset)+m.read(inventory+offset+16)+1U)/2;
                        m.write(inventory+offset,4,static_cast<std::uint32_t>(half));
                        m.write(inventory+offset+16,4,static_cast<std::uint32_t>(half));
                    }
            }
        }
    }
}

std::vector<LanNetCore::RemoteWeaponMessage> LanNetCore::take_weapon_messages() {
    if (pump_.joinable()) throw std::runtime_error("LAN cNetWeaponMsg access during the background load pump");
    std::vector<RemoteWeaponMessage> out;
    out.swap(weapon_messages_);
    for(const auto& message:out)apply_inventory_replica(message);
    std::erase_if(remote_human_lifecycle_,[](const RemoteHumanLifecycle& e){return e.kind==RemoteHumanLifecycle::Kind::inventory_message;});
    return out;
}

// NetScoreMsg.c 00316480: on a remote human, 001b3b60 forwards to 002d83b0 (empty).
std::uint32_t LanNetCore::receive_score_00316480(std::uint32_t origin, std::uint32_t buf) {
    auto& m = memory_;
    const auto available = dme_->incoming_message_remaining();
    if (available != 0xffffffffU && available < 0x14) unhosted(0x316480, "a truncated cNetScoreMsg");
    if (!m.read(dme::kBusy, 1)) m.write(dme::kBusy, 1, 1);
    if (m.read(dme::kInLevel, 1)) {
        const auto entry = call(m, 0x3fbb10, {m.read(buf + 8)});
        if (entry) {
            const auto target = m.read(entry);
            bool human = target == kLocalPlayer;
            for (const auto& [k, h] : remote_keys_) if (h == target) human = true;
            for (const auto& [k, block] : npc_blocks_) if (block == target) human = true;
            if (!human) unhosted(0x316480, "a cNetScoreMsg to an unhosted target type");
        }
        ++scores_received_;
        log_.push_back("00316480: cNetScoreMsg for 0x" + hex8(m.read(buf + 8)) + " from client " +
                       std::to_string(origin) + ": State 4 forwards to the empty remote-player handler; other human states ignore it");
    }
    m.write(dme::kBusy, 1, 0);
    return 0x14;
}

void LanNetCore::set_npc_method_receiver(std::function<bool(const RemoteNpcMessage&)> receiver) {
    if(pump_.joinable())throw std::logic_error("NPC gameplay receiver cannot bind during background loading");
    npc_method_receiver_=std::move(receiver);
}

std::vector<LanNetCore::RemoteNpcMessage> LanNetCore::take_remote_npc_messages() {
    if (pump_.joinable()) throw std::runtime_error("LAN cNetNPCMsgs access during the background load pump");
    std::vector<RemoteNpcMessage> out;
    out.swap(remote_npc_messages_);
    return out;
}
GeneratorNetHost LanNetCore::generator_net_host() {
    auto& m = memory_;
    GeneratorNetHost net;
    net.network = m.read(dme::kNetworkGame, 1) != 0;
    net.host_role = m.read(dme::kHostRole, 1) != 0;
    const auto keyp = [this, &m](std::uint32_t key) {
        m.write(kGeneratorKey, 4, key);
        return kGeneratorKey;
    };
    net.local_slot = [this, &m] {
        if (m.read(0x494178) == 0xffffffffU) call(m, 0x2ebaf8, {0x494178, m.read(dme::kWorld)});
        return static_cast<std::int32_t>(m.read(0x494178));
    };
    net.geninfo_43b190 = [this, &m] { call(m, 0x43b190, {0}); };
    net.owned_43aa40 = [this, &m, keyp](std::uint32_t key) { return call(m, 0x43aa40, {0, keyp(key)}) != 0; };
    net.owner_439c70 = [this, &m, keyp](std::uint32_t key) {
        return static_cast<std::int32_t>(call(m, 0x439c70, {0, keyp(key)}));
    };
    net.claimed_43ab20 = [this, &m, keyp](std::uint32_t key) { return call(m, 0x43ab20, {0, keyp(key)}) != 0; };
    net.interest_43aba0 = [this, &m, keyp](std::uint32_t key, std::int32_t client) {
        return call(m, 0x43aba0, {0, keyp(key), static_cast<std::uint32_t>(client)}) != 0;
    };
    net.add_4398e0 = [this, &m, keyp](std::uint32_t key, std::int32_t owner) {
        call(m, 0x4398e0, {0, keyp(key), static_cast<std::uint32_t>(owner)});
    };
    net.set_owner_439d00 = [this, &m, keyp](std::uint32_t key, std::int32_t owner) {
        call(m, 0x439d00, {0, keyp(key), static_cast<std::uint32_t>(owner)});
    };
    net.clear_interest_43a030 = [this, &m, keyp](std::uint32_t key) { call(m, 0x43a030, {0, keyp(key), 1}); };
    net.set_interest_43a420 = [this, &m, keyp](std::uint32_t key) { call(m, 0x43a420, {0, keyp(key), 1}); };
    net.session_host_2ebba0 = [this, &m]() -> std::optional<std::int32_t> {
        const auto out = kScratch + 0x84;
        constexpr std::uint32_t sentinel = 0x5eed5eedU;
        m.write(out, 4, sentinel);
        call(m, 0x2ebba0, {m.read(dme::kWorld), out});
        const auto v = m.read(out);
        if (v == sentinel) return std::nullopt;
        return static_cast<std::int32_t>(v);
    };
    net.netmap_insert_3fb650 = [this, &m](std::uint32_t key, std::int32_t client) {
        call(m, 0x3fb650, {key, static_cast<std::uint32_t>(client), generator_block(key)});
    };
    net.clock_42b1a0 = [this, &m] { return static_cast<std::int32_t>(call(m, 0x42b1a0, {1})); };
    net.nearest_player_3ce850 = [this, &m](std::uint32_t key) -> std::optional<std::uint32_t> {
        const auto player = call(m, 0x3ce850, {generator_block(key), 0});
        if (!player) return std::nullopt;
        if (player == kLocalPlayer) return local_player_key();  // PORT-ONLY: the port's local player's +c is its id
        return m.read(player + 0xc);
    };
    net.client_player_3fb8d0 = [this](std::int32_t client) { return client_player_003fb8d0(client) != 0; };
    net.send_enable_3ff930 = [this](std::uint32_t key, std::int32_t a1) { send_generator_message(key, a1, true); };
    net.send_disable_3ff650 = [this](std::uint32_t key, std::int32_t a1) { send_generator_message(key, a1, false); };
    net.send_data_4a4a78 = [this](std::uint32_t key, std::uint8_t kind, std::int32_t value) {
        send_generator_data(key, kind, value);
    };
    return net;
}

GeneratorNetPrelogicHost LanNetCore::generator_prelogic_host(ActorKey key) {
    auto& m = memory_;
    GeneratorNetPrelogicHost mp;
    mp.npc_info_begin_436c00 = [this, &m] { call(m, 0x436c00, {kGeneratorNpcInfo}); };
    mp.npc_info_end_436ba0 = [this, &m] { call(m, 0x436ba0, {kGeneratorNpcInfo, 0xffffffffU}); };
    // 132ln5h12: a generator's spawned NPCs: their keys' NPC info entries on the pass's stack object and their
    // PORT-ONLY blocks (register_npc). The play answers the actor's own virtual calls it hosts (+20, +5c(0)).
    const auto keyp = [&m](std::uint32_t c) {
        m.write(kGeneratorKey, 4, c);
        return kGeneratorKey;
    };
    const auto block = [this, key](std::uint32_t actor) {
        if (!key) unhosted(0x21f0a0, "a generator's NPC without the play's actor keys");
        return npc_block(key(actor));
    };
    const auto none = [](std::uint32_t address, const char* what) {
        return [address, what](auto&&...) -> void { unhosted(address, std::string("a generator's NPC: ") + what); };
    };
    mp.npc_owner_434440 = [this, &m, keyp](std::uint32_t c) {
        return static_cast<std::int32_t>(call(m, 0x434440, {kGeneratorNpcInfo, keyp(c)}));
    };
    mp.npc_apply_4341f0 = [this, &m, keyp](std::uint32_t c) { call(m, 0x4341f0, {kGeneratorNpcInfo, keyp(c)}); };
    mp.npc_known_4340c0 = [this, &m, keyp](std::uint32_t c) { return call(m, 0x4340c0, {kGeneratorNpcInfo, keyp(c)}) != 0; };
    const auto component = [this, &m, block](std::uint32_t actor, std::uint32_t slot) -> std::optional<bool> {
        const auto controller = m.read(block(actor) + 0x58);
        if (!controller) return std::nullopt;
        return call(m, m.read(m.read(controller) + slot), {controller}) != 0;
    };
    mp.component_58 = [component](std::uint32_t actor) { return component(actor, 0x58); };
    mp.component_5c = [component](std::uint32_t actor) { return component(actor, 0x5c); };
    mp.actor_20 = none(0x1b4f40, "its virtual +20 (the play's)");
    mp.actor_24 = none(0x1b4970, "its virtual +24 (the play's)");
    mp.activate_5c0 = none(0x1b53d0, "its virtual +5c(0) (the play's)");
    mp.deactivate_600 = none(0x1b5190, "its virtual +60(0) (the play's)");
    mp.actor_3584 = [&m, block](std::uint32_t actor) { return m.read(block(actor) + 0x3584); };
    mp.actor_key_10 = [&m, block](std::uint32_t actor) { return m.read(block(actor) + 0x10); };
    mp.netmap_object_3fbb10 = [this, &m](std::uint32_t k) { return call(m, 0x3fbb10, {k}); };
    mp.attach_185970 = [this, &m, block](std::uint32_t actor, std::uint32_t object) {
        call(m, 0x185970, {block(actor), object});
    };
    mp.send_despawn_msg = [this, key](std::uint32_t actor) {
        if (!key) unhosted(0x21f6c8, "a generator's NPC despawn without the play's actor keys");
        send_npc_despawn(key(actor));
    };
    // 0021eaa0's message 0x00582730 (vtable 004d9300, byte +24 the kind) to the actor (003c9420(msg, actor, 1):
    // delivered at once); its receiver 001b3d98..001b4008 (in the human's handler 001a92a0) is ported here on the
    // block (132ln5h13): kind 2 keeps a controller whose +0x88 answers 2, else swaps in the remote NPC controller
    // 002d6030 (+0x14 = 0); kind 1 keeps a null controller or one whose +0x88 answers 1, else swaps the AI controller
    // back (001ae450(actor, 2, ..)). Kind 2 then releases the cNetHuman's ownership (002d2110(+0x3584)). PORT-ONLY:
    // the message object is not built, the controller objects are the block's vtable word, and the swap's AI hold /
    // resume and the new controller's activation +0x48 are the play's (take_npc_controls).
    mp.send_control_msg = [this, &m, block, key](std::uint32_t actor, std::uint8_t kind) {
        const auto b = block(actor);
        if (kind != 1 && kind != 2) unhosted(0x582730, "a control message of kind " + std::to_string(kind));
        const auto type = call(m, m.read(m.read(b + kNpcController) + 0x88), {b + kNpcController});
        if (kind == 2) {
            if (type != 2) {
                install_remote_npc_controller(b);
                npc_control({key(actor), 2});
            }
            if (const auto data = m.read(b + 0x3584)) call(m, 0x2d2110, {data});
            return;
        }
        if (type == 1) return;
        // 001ae450(actor, 2, ..): a fresh AI controller (00158800 keeps the word +0x150); the remote's link words go.
        m.write(b + kNpcController, 4, 0x4d9380U);
        m.write(b + kNpcController + 0x1e0, 4, 0);
        m.write(b + kNpcController + 0x1e4, 4, 0);
        npc_control({key(actor), 1});
    };
    mp.message_destroyed = [] {};  // 003c9d60 of the stack message: the port builds none (above)
    mp.set_actor_14 = [&m, block](std::uint32_t actor, std::uint8_t value) { m.write(block(actor) + 0x14, 1, value); };
    mp.netmap_client_3fb340 = [this, &m](std::uint32_t c) { return static_cast<std::int32_t>(call(m, 0x3fb340, {c})); };
    mp.netmap_set_client_3fb4b0 = [this, &m](std::uint32_t c, std::int32_t client) {
        call(m, 0x3fb4b0, {c, static_cast<std::uint32_t>(client)});
    };
    return mp;
}

std::uint32_t LanNetCore::npc_block(std::uint32_t c) const {
    const auto found = npc_blocks_.find(c);
    if (found == npc_blocks_.end()) unhosted(0x40c540, "an NPC the port did not register (0x" + hex8(c) + ")");
    return found->second;
}

// 002d6030's writes on the block (PORT-ONLY: the controller object is the block's controller word, the play's
// NpcAiController::set_remote builds the rest): the vtable 0x004de2a0, +1e0 = +1e4 = 0, then with +0x3584 its
// +1e0 = the cNetHuman and +1e4 = its +0x1c (the counters); the actor's +0x14 = 0.
void LanNetCore::install_remote_npc_controller(std::uint32_t b) {
    auto& m = memory_;
    const auto controller = b + kNpcController;
    m.write(controller, 4, 0x4de2a0U);
    m.write(controller + 0x1e0, 4, 0);
    m.write(controller + 0x1e4, 4, 0);
    if (const auto data = m.read(b + 0x3584)) {
        m.write(controller + 0x1e0, 4, data);
        m.write(controller + 0x1e4, 4, data + 0x1c);
    }
    m.write(b + 0x14, 1, 0);
}

// 132ln5h12 (the header).
void LanNetCore::register_npc(std::uint32_t c, std::uint32_t generator) {
    auto& m = memory_;
    if (npc_blocks_.contains(c)) unhosted(0x40b790, "an NPC registered twice (0x" + hex8(c) + ")");
    std::uint32_t block = 0;
    if (!free_npc_blocks_.empty()) {
        block = free_npc_blocks_.back();
        free_npc_blocks_.pop_back();
    } else {
        // PORT-ONLY (134lt5): past the first region (BELARUS2 registers more than 0x60), the second one above the
        // EE's 32 MB (this memory is sparse); the original allocates each from its heap.
        if (next_npc_block_ == kNpcBlocks + kNpcBlockCount * kNpcBlockSize) next_npc_block_ = kNpcBlocks2;
        if (next_npc_block_ >= kNpcBlocks2 + kNpcBlockCount2 * kNpcBlockSize) unhosted(0x21e620, "more NPCs than the port's blocks hold");
        block = next_npc_block_;
        next_npc_block_ += kNpcBlockSize;
    }
    for (std::uint32_t k = 0; k < kNpcBlockSize; k += 4) m.write(block + k, 4, 0);
    m.write(block, 4, 0x4da690);
    m.write(block + 4, 4, 0xbebaafdeU);
    m.write(block + 0xc, 4, c);
    m.write(block + 0x10, 4, c);
    // 003cb090 -> 00139070: the inherited empty child-list sentinel.
    m.write(block + 0x24, 4, block + 0x24);
    m.write(block + 0x28, 4, block + 0x24);
    m.write(block + 0x49, 1, 2);
    // 0021e620 passes a non-null generator key to 001b7b00: cHuman +7c reads this byte.
    m.write(block + 0x3598, 1, generator != 0);
    const auto controller = block + kNpcController;
    m.write(controller, 4, 0x4d9380);
    m.write(controller + 0x30, 4, block);
    m.write(block + 0x58, 4, controller);
    // 132ln5h14b: PORT-ONLY, the inventory +0x3524 001b1710's 001b2d20 reads (the six slots empty, +0x84 = 6).
    for (std::uint32_t k = 0; k < 6; ++k) m.write(block + kNpcInventory + k * 16 + 8, 4, 0xffffffffU);
    m.write(block + kNpcInventory + 0x84, 1, 6);
    m.write(block + 0x3524, 4, block + kNpcInventory);
    npc_blocks_.emplace(c, block);
    npc_generators_[c] = generator;
    shock_target_tokens_[c]=++next_shock_target_token_;
}

void LanNetCore::mirror_named_npc(const NamedNpcSnapshot& npc) {
    if (pump_.joinable())
        throw std::runtime_error("LAN named NPC access during background load pump; defer until stop_load_pump");
    if (!npc.key) throw std::runtime_error("LAN named NPC: zero object ID");
    if (npc.name.size() > 31) throw std::runtime_error("LAN named NPC: name exceeds the retail 32-byte field");
    auto& m = memory_;
    if (!npc_blocks_.contains(npc.key)) {
        register_npc(npc.key, 0);
        npc_info_add_001b5fe0(npc.key);
    }
    const auto block = npc_block(npc.key);
    constexpr std::uint32_t kTransform = 0x3a40;
    const auto component = block + kTransform;
    m.write(block + 0x2c, 1, npc.enabled ? 1U : 0U);
    m.write(block + 0x2d, 1, npc.active ? 1U : 0U);
    m.write(block + 0x2e, 1, npc.removed ? 1U : 0U);
    m.write(block + 0x50, 4, component);
    m.write(component + 0x50, 1, 0);
    for (std::uint32_t r = 0; r < 4; ++r)
        for (std::uint32_t c = 0; c < 4; ++c)
            m.write(component + 0x10 + r * 16 + c * 4, 4, std::bit_cast<std::uint32_t>(npc.matrix[r][c]));
    for (std::uint32_t k = 0; k < 0x20; ++k) m.write(block + 0x3318 + k, 1, 0);
    for (std::uint32_t k = 0; k < npc.name.size(); ++k)
        m.write(block + 0x3318 + k, 1, static_cast<std::uint8_t>(npc.name[k]));
    m.write(block + 0x40, 4, std::bit_cast<std::uint32_t>(static_cast<float>(npc.health)));
    m.write(block + 0x3590, 1, npc.state);
    for (std::uint32_t k = 0; k < 6; ++k)
        m.write(block + kNpcInventory + k * 16 + 8, 4, static_cast<std::uint32_t>(static_cast<std::int32_t>(npc.weapons[k])));
    m.write(block + kNpcInventory + 0x84, 1, npc.weapons[0] < 0 ? 6U : 0U);
    if (!m.read(dme::kInLevel, 1)) return;
    if (!early_authored_npcs_.contains(npc.key) && named_npc_registered_.insert(npc.key).second)
        npc_network_register(npc.key);
    // 134lt17: 001b53d0 (cHuman::Activate, the human's +5c) claims the NPC for this console (003fb4b0 -> the NPC info
    // SetOwner(local), +14 = 1). The original reaches it only on an AI-driven human: 001b3b60's notice 0x00582680 swaps the
    // AI controller in first when the controller is the cNetNPC (State() +88 == 2). So the mirror refreshes it only while
    // the host's controller is not the cNetNPC; after 0015a440's handover (0042da30 SetOwner(next), 0042d360 +60(0) and the
    // cNetNPC) the host must not take the NPC back every frame.
    const auto mirror_controller = m.read(block + 0x58);
    const bool remote_copy = mirror_controller && (call(m, m.read(m.read(mirror_controller) + 0x88), {mirror_controller}) & 0xffU) == 2;
    if (!early_authored_npcs_.contains(npc.key) && !m.read(block + 0x14, 1) && !remote_copy) npc_activate_001b53d0(npc.key);
    const bool was_active = named_npc_active_[npc.key];
    named_npc_active_[npc.key] = npc.active;
    // 003fa940 selects only locally authoritative (+14) objects before
    // calling SendCreated. A remote copy becoming visible is not a new
    // authoritative creation: sending it back replaces its owner's AI.
    if (npc.active && !was_active && m.read(block + 0x14, 1)) {
        const auto local = dme_->local_index();
        for (std::uint32_t client = 0; client < 4; ++client)
            if (client != local && m.read(0x55c780 + client, 1) == 2)
                call(m, 0x185a30, {block, client});
    }
}

// 002c68a8..002c69b4: these three self messages precede the immediate stop.
void LanNetCore::queue_named_npc_death_setup(std::uint32_t key,std::uint8_t code){
    const auto target=capture_queued_actor(key,npc_block(key));
    for(const auto action:{0x3aU,0x3fU}){
        RemoteHumanLifecycle event;event.kind=RemoteHumanLifecycle::Kind::basic_action;
        event.basic_action.key=target.key;event.basic_action.action=static_cast<std::uint8_t>(action);
        event.basic_action.target_token=target.target_token;event.basic_action.recipient=target;
        basic_actions_.push_back(event.basic_action);append_human_lifecycle(std::move(event));
    }
    RemoteHumanLifecycle event;event.kind=RemoteHumanLifecycle::Kind::death;
    event.death.key=target.key;event.death.code=code;event.death.target_token=target.target_token;event.death.recipient=target;
    remote_deaths_.push_back(event.death);append_human_lifecycle(std::move(event));
}

void LanNetCore::bind_remote_named_npc(std::uint32_t key, std::uint16_t client, bool found) {
    auto& m = memory_;
    if (!found) {
        call(m, 0x3fb650, {key, client, 0});
        return;
    }
    if (!npc_blocks_.contains(key)) register_npc(key, 0);
    const auto block = npc_block(key);
    call(m, 0x185940, {block, key});
    install_remote_npc_controller(block);
    call(m, 0x3fb650, {key, client, block});
    if (const auto object = call(m, 0x3fbb10, {key})) call(m, 0x185970, {block, object});
}

// 132ln5h13 (the header): 001b53d0's network tail on the NPC's block. Frame 0x40.
void LanNetCore::npc_activate_001b53d0(std::uint32_t c) {
    auto& m = memory_;
    const auto p = npc_block(c);
    const auto caller = sp_;
    sp_ -= 0x40;
    const auto sp = sp_;
    const auto slot = [&] {
        if (!m.read(dme::kNetworkGame, 1)) return 0U;
        if (m.read(0x494178) == 0xffffffffU) call(m, 0x2ebaf8, {0x494178, m.read(0x5721a8)});
        return m.read(0x494178);
    };
    try {
    if (m.read(dme::kNetworkGame, 1)) {
        if (!m.read(p + 0x3584) && m.read(0x5721d0, 1)) {
            call(m, 0x2d1ff0, {p + 0xc, m.read(p + 0x10)});
            call(m, 0x3fb650, {m.read(p + 0x10), slot(), p});
        }
        call(m, 0x3fb4b0, {m.read(p + 0x10), slot()});
        call(m, 0x436c00, {sp + 0x3c});
        call(m, 0x4341f0, {sp + 0x3c, p + 0xc});
        m.write(p + 0x14, 1, 1);
        if (const auto block = m.read(p + 0x3584)) call(m, 0x2d1d80, {block});
        call(m, 0x436ba0, {sp + 0x3c, 0xffffffffU});
    }
    m.write(p + 0x3268, 1, 1);
    } catch (...) { sp_ = caller; throw; }
    sp_ = caller;
}

// 132ln5h14 (the header).
void LanNetCore::npc_deactivate_001b5190(std::uint32_t c, std::uint8_t life_108, float health_40) {
    auto& m = memory_;
    if (!m.read(dme::kNetworkGame, 1)) return;
    const auto p = npc_block(c);
    const auto caller = sp_;
    sp_ -= 0x50;
    const auto obj = sp_ + 0x4c;
    call(m, 0x436c00, {obj});
    call(m, 0x433ce0, {obj, p + 0xc});
    if (const auto data = m.read(p + 0x3584)) {
        // 001b5238..001b5258: cvt.w.s truncates, so +40 > 0 as a word is +40 >= 1.0.
        if (life_108 != 3 || health_40 >= 1.0F) call(m, 0x2d2110, {data});
    }
    call(m, 0x436ba0, {obj, 0xffffffffU});
    sp_ = caller;
}

void LanNetCore::npc_deactivate_001b4970(std::uint32_t c) {
    auto& m = memory_;
    const auto p = npc_block(c);
    const auto caller = sp_;
    sp_ -= 0x40;
    const auto obj = sp_ + 0x3c;
    call(m, 0x436c00, {obj});
    call(m, 0x433ce0, {obj, p + 0xc});
    call(m, 0x436ba0, {obj, 0xffffffffU});
    sp_ = caller;
}

// 132ln5h13: 0014c510..0014c5f8 on the NPC's block (frame 0x640 of 0014bff0: the NPC info object at +0x63c).
void LanNetCore::npc_contact_0014c510(std::uint32_t c, std::uint8_t contact_158, const std::array<float, 3>& position) {
    auto& m = memory_;
    if (!m.read(dme::kNetworkGame, 1)) return;
    const auto p = npc_block(c);
    const auto caller = sp_;
    sp_ -= 0x640;
    const auto obj = sp_ + 0x63c;
    call(m, 0x436c00, {obj});
    std::uint32_t slot = 0;
    if (m.read(dme::kNetworkGame, 1)) {
        if (m.read(0x494178) == 0xffffffffU) call(m, 0x2ebaf8, {0x494178, m.read(0x5721a8)});
        slot = m.read(0x494178);
    }
    if ((call(m, 0x433ec0, {obj, p + 0xc, slot}) & 0xffU) != contact_158) call(m, 0x433f20, {obj, p + 0xc, contact_158});
    if (m.read(p + 0x14, 1))
        if (const auto data = m.read(p + 0x3584))
            for (std::uint32_t k = 0; k < 3; ++k) m.write(data + 0x44 + k * 4, 4, std::bit_cast<std::uint32_t>(position[k]));
    call(m, 0x436ba0, {obj, 0xffffffffU});
    sp_ = caller;
}

void LanNetCore::npc_speed_0014c6e0(std::uint32_t c, float speed) {
    auto& m = memory_;
    if (!m.read(dme::kNetworkGame, 1)) return;
    const auto p = npc_block(c);
    if (m.read(p + 0x14, 1))
        if (const auto data = m.read(p + 0x3584)) m.write(data + 0x3c, 4, std::bit_cast<std::uint32_t>(speed));
}

void LanNetCore::npc_heading_001a99a4(std::uint32_t c, float yaw) {
    auto& m = memory_;
    if (!m.read(dme::kNetworkGame, 1)) return;
    const auto p = npc_block(c);
    if (m.read(p + 0x14, 1))
        if (const auto data = m.read(p + 0x3584)) m.write(data + 0x40, 4, std::bit_cast<std::uint32_t>(yaw));
}

std::optional<LanNetCore::NpcNetLink> LanNetCore::npc_net_link(std::uint32_t c) const {
    const auto& m = memory_;
    const auto controller = npc_block(c) + kNpcController;
    const auto data = m.read(controller + 0x1e0);
    if (!data || !m.read(controller + 0x1e4)) return std::nullopt;
    NpcNetLink l;
    l.point_valid_0 = m.read(data, 1) != 0;
    l.aiming_20 = m.read(data + 0x20, 1) != 0;
    l.firing_21 = m.read(data + 0x21, 1) != 0;
    l.target_8 = m.read(data + 8);
    l.subtarget_c = static_cast<std::int8_t>(m.read(data + 0xc, 1));
    for (std::uint32_t k = 0; k < 3; ++k) l.point_10[k] = std::bit_cast<float>(m.read(data + 0x10 + k * 4));
    return l;
}
bool LanNetCore::npc_fire_gate_002c4f20(std::uint32_t c) {
    auto& m=memory_;
    const auto counter=m.read(npc_block(c)+kNpcController+0x1e4);
    if(!counter)unhosted(0x2c4f20,"the remote NPC fire gate without +1e4");
    std::uint16_t current=static_cast<std::uint16_t>(m.read(counter+2,2));
    if(npc_fire_gate_reset_){current=0;npc_fire_gate_reset_=false;}
    const auto maximum=static_cast<std::uint16_t>(m.read(counter,2));
    if(current>=maximum)return false;
    m.write(counter+2,2,static_cast<std::uint16_t>(current+1));
    return true;
}
std::int32_t LanNetCore::npc_net_team_002d5ea0(std::uint32_t c) const {
    const auto data=memory_.read(npc_block(c)+0x3584);
    return data?std::bit_cast<std::int16_t>(static_cast<std::uint16_t>(memory_.read(data+0x30,2))):4;
}
std::optional<LanNetCore::NpcNetMotion> LanNetCore::npc_net_motion(std::uint32_t c) const {
    const auto& m = memory_;
    const auto data = m.read(npc_block(c) + 0x3584);
    if (!data) return std::nullopt;
    NpcNetMotion n;
    n.speed_3c = std::bit_cast<float>(m.read(data + 0x3c));
    n.heading_40 = std::bit_cast<float>(m.read(data + 0x40));
    for (std::uint32_t k = 0; k < 3; ++k) n.position_44[k] = std::bit_cast<float>(m.read(data + 0x44 + k * 4));
    return n;
}

void LanNetCore::npc_net_write_position(std::uint32_t c, const std::array<float, 3>& position) {
    auto& m = memory_;
    const auto data = m.read(npc_block(c) + 0x3584);
    if (!data) unhosted(0x2d5160, "the node teleport's write of +0x44 without the NPC's cNetHuman");
    for (std::uint32_t k = 0; k < 3; ++k) m.write(data + 0x44 + k * 4, 4, std::bit_cast<std::uint32_t>(position[k]));
}

std::uint32_t LanNetCore::npc_controller_150(std::uint32_t c) const {
    return memory_.read(npc_block(c) + kNpcController + 0x150);
}

void LanNetCore::recreate_named_npc_controller_002d6030(std::uint32_t c) {
    const auto b=npc_block(c),controller=memory_.read(b+0x58);
    // 00158794 initializes +150 to zero. 002d6178 copies the old field only
    // in the old-controller IsNPC (+88 == 1) branch.
    const bool copy_ai=controller&&
        (call(memory_,memory_.read(memory_.read(controller)+0x88),{controller})&0xffU)==1;
    const auto generator=copy_ai?memory_.read(controller+0x150):0U;
    install_remote_npc_controller(b);
    memory_.write(b+kNpcController+0x150,4,generator);
}

bool LanNetCore::npc_object_live(std::uint32_t word) {
    const auto object = lookup_gobj(word, false);
    return object != 0 && memory_.read(object + 4) == 0xbebaafdeU;
}

bool LanNetCore::npc_remote_controller_001b4f40(std::uint32_t c) {
    auto& m = memory_;
    const auto b = npc_block(c);
    const auto controller = m.read(b + 0x58);
    if (controller) {
        if (call(m, m.read(m.read(controller) + 0x54), {controller}) != 0) return false;   // 001b4f98: the player's
        if ((call(m, m.read(m.read(controller) + 0x88), {controller}) & 0xffU) == 2) return false;   // 001b4fd4
    }
    install_remote_npc_controller(b);   // 001b5010..001b50a8
    return true;
}

void LanNetCore::install_generated_npc_control_handler(std::function<void(const NpcControl&)> handler) {
    if (pump_.joinable()) throw std::logic_error("Generated NPC handler installed during load pump");
    if (!handler || !npc_controls_.empty())
        throw std::logic_error("Generated NPC handler requires an empty initial control queue");
    npc_control_handler_ = std::move(handler);
}

void LanNetCore::cleanup_generated_npc_controller(std::uint32_t key, std::uint64_t token) {
    // Called inline at 00158550 by the live old controller, even while native
    // notice dispatch is on the stack. Never wake the interpreter or pause/join
    // its receive thread here. The level installs this service after pump stop.
    const auto current = capture_spawned_npc_deletion(key);
    if (!token || token != current.token)
        throw std::logic_error("Stale generated NPC controller incarnation");
    auto& m = memory_;
    const auto owned = m.read(0x5826a0), refs = m.read(0x582700);
    call(m, 0x42df20, {current.block + 0xc});
    log_.push_back("Generator controller swap cleanup key 0x" + hex8(key) +
        " token " + std::to_string(token) + " owned " + std::to_string(owned) + "->" +
        std::to_string(m.read(0x5826a0)) + " refs " + std::to_string(refs) + "->" +
        std::to_string(m.read(0x582700)));
}

LanNetCore::SpawnedNpcDeletion LanNetCore::capture_spawned_npc_deletion(std::uint32_t c) const {
    if (pump_.joinable()) throw std::logic_error("Spawned deletion capture during load pump");
    const auto found=npc_generators_.find(c);
    if(found==npc_generators_.end()||!found->second||!npc_blocks_.contains(c))
        throw std::invalid_argument("Spawned deletion requires a registered generator NPC");
    return {c,npc_blocks_.at(c),shock_target_token(c)};
}

bool LanNetCore::spawned_npc_deletion_live(const SpawnedNpcDeletion& dying) const {
    const auto current=capture_spawned_npc_deletion(dying.key);
    if(!dying.token||current.block!=dying.block||current.token!=dying.token)
        throw std::logic_error("Stale spawned NPC deletion incarnation");
    return memory_.read(dying.block+4)==0xbebaafdeU;
}

bool LanNetCore::delete_spawned_npc(const SpawnedNpcDeletion& dying,
    const std::function<void(const std::function<void()>&,const std::function<void()>&)>& teardown) {
    if(!teardown) throw std::invalid_argument("Spawned deletion requires live teardown");
    bool deleted=false;
    with_load_pump_paused([&] {
        // Check the captured allocation before any native keyed cleanup. Do not
        // resolve the current key and accidentally destroy its replacement.
        if(!spawned_npc_deletion_live(dying)) return;
        auto& m=memory_;
        const auto old=dying.block, old_id=m.read(old+0x10);
        const auto controller=m.read(old+0x58);
        const auto role=controller?m.read(controller):0U;
        if(role!=0x4d9380U&&role!=0x4de2a0U)
            unhosted(0x3ccf30,"Spawned deletion controller is neither AI nor NetNPC");
        unsigned generator_calls=0, network_calls=0;
        bool erased=false,released=false;
        const auto generator_cleanup=[&] {
            if(++generator_calls!=1||network_calls)
                throw std::logic_error("Spawned controller cleanup repeated or out of order");
            call(m,0x42df20,{old+0xc});
        };
        const auto network_cleanup=[&] {
            if(++network_calls!=1||generator_calls!=1)
                throw std::logic_error("Spawned network cleanup repeated or before controller");
            m.write(old+0x58,4,0);
            const auto caller=sp_;sp_-=0x80;
            try {
                if(m.read(dme::kNetworkGame,1)) {
                    if(const auto link=m.read(old+0x3584)) {
                        if(net_human_owned_002d2210(m,*this,link,sp_)) {
                            call(m,0x2ec2a8,{m.read(link+0x24)});released=true;
                        }
                        m.write(old+0x3584,4,0);
                    }
                    erased=net_map_erase_system_001be870(m,*this,old_id);
                    const auto info=sp_+0x7c;
                    call(m,0x436c00,{info});
                    call(m,0x433ce0,{info,old+0xc});
                    call(m,0x436ba0,{info,0xffffffffU});
                }
            }catch(...){sp_=caller;throw;}
            sp_=caller;
        };
        teardown(generator_cleanup,network_cleanup);
        if(generator_calls!=1||network_calls!=1)
            throw std::logic_error("Spawned deletion omitted native destructor phase");
        // Native destruction is complete. Recycle only this port shadow, leaving
        // original delayed queues to their own native lookup/expiry behavior.
        forget_npc(dying.key);
        log_.push_back("Spawned network deletion key 0x"+hex8(dying.key)+" block 0x"+hex8(old)+
            " controller 0x"+hex8(role)+", +10 0x"+hex8(old_id)+", map "+
            (erased?"erased":"absent")+", DME "+(released?"released":"not released"));
        deleted=true;
    });
    return deleted;
}

void LanNetCore::forget_npc(std::uint32_t c) {
    const auto found = npc_blocks_.find(c);
    if (found == npc_blocks_.end()) return;
    if (memory_.read(found->second + 4) == 0xbebaafdeU)
        object_base_destroy_003cb330(memory_, *this, found->second, 0);
    shock_target_tokens_.erase(c);
    free_npc_blocks_.push_back(found->second);
    npc_blocks_.erase(found);
    npc_generators_.erase(c);
}

void LanNetCore::npc_network_register(std::uint32_t c) {
    auto& m = memory_;
    const auto block = npc_block(c);
    call(m, 0x1856d0, {block});
    const auto local = generator_net_host().local_slot();
    m.write(kGeneratorKey, 4, m.read(block + 0xc));
    call(m, 0x436c00, {kGeneratorNpcInfo});
    call(m, 0x435f30, {kGeneratorNpcInfo, kGeneratorKey, static_cast<std::uint32_t>(local)});
    call(m, 0x436ba0, {kGeneratorNpcInfo, 0xffffffffU});
}

void LanNetCore::send_npc_spawn(const NpcSpawn& spawn) { send_npc_spawn_impl(spawn, -1); }

void LanNetCore::send_npc_spawn_to(const NpcSpawn& spawn, std::int32_t peer) { send_npc_spawn_impl(spawn, peer); }

void LanNetCore::send_npc_spawn_impl(const NpcSpawn& spawn, std::int32_t peer) {
    auto& m = memory_;
    const auto gen = generator_block(spawn.generator), block = npc_block(spawn.c);
    const auto caller = sp_;
    sp_ -= 0x600;
    const auto msg = sp_ + 0x40, rows = sp_ + 0xc0;
    const auto f32 = [&m](std::uint32_t at, float v) { m.write(at, 4, std::bit_cast<std::uint32_t>(v)); };
    try {
    call(m, 0x3c9e30, {msg, 0x51f058});
    m.write(msg, 4, 0x4de240);
    m.write(msg + 0x50, 4, m.read(block + 0xc));
    m.write(msg + 0x54, 4, m.read(block + 0x10));
    m.write(msg + 0x58, 4, spawn.health);
    for (std::uint32_t r = 0; r < 3; ++r)
        for (std::uint32_t k = 0; k < 4; ++k) f32(rows + r * 16 + k * 4, spawn.rows[r][k]);
    call(m, 0x1bd590, {msg + 0x40, rows});
    for (std::uint32_t k = 0; k < 3; ++k) f32(msg + 0x30 + k * 4, spawn.position[k]);
    f32(msg + 0x3c, 1.0F);
    m.write(msg + 0x5c, 4, spawn.random);
    m.write(msg + 0x60, 4, static_cast<std::uint32_t>(spawn.node));
    m.write(msg + 0x1c, 4, 0x40);
    m.write(msg + 0x20, 1, 4);
    if (peer < 0) call(m, 0x3c9420, {msg, gen, 0});
    else {
        const auto type = sp_ + 0x110, buf = sp_ + 0x180;
        const auto length = call(m, 0x2d1100, {msg, spawn.generator, type, 0, 0, 0x400, buf});
        if (static_cast<std::int32_t>(length) >= 0)
            call(m, 0x3fad50, {m.read(type), length, buf, static_cast<std::uint32_t>(peer), 0});
    }
    m.write(msg, 4, 0x4de240);
    call(m, 0x3c9d60, {msg, 0});
    } catch (...) { sp_ = caller; throw; }
    sp_ = caller;
    ++spawns_sent_;
}

std::vector<LanNetCore::RemoteSpawn> LanNetCore::take_remote_spawns() {
    std::vector<RemoteSpawn> out;
    out.swap(remote_spawns_);
    return out;
}

// 0021f6c8..0021f7e0 (the header): the message is built on the prelogic's stack at sp+0x40 (PORT-ONLY: destroyed
// here at once, before the despawn's 0040b720 / 003d9f40 / 003cb230 rather than after them; they do not read it).
void LanNetCore::send_npc_despawn(std::uint32_t c) {
    auto& m = memory_;
    const auto generator = npc_generators_.find(c);
    if (generator == npc_generators_.end()) unhosted(0x21f6c8, "the despawn message of an NPC without a generator");
    const auto gen = generator_block(generator->second), block = npc_block(c);
    const auto caller = sp_;
    sp_ -= 0x100;
    const auto msg = sp_ + 0x40;
    call(m, 0x3c9e30, {msg, 0x51f068});
    m.write(msg, 4, 0x4de260);
    m.write(msg + 0x2c, 4, m.read(block + 0xc));
    m.write(msg + 0x30, 4, m.read(block + 0x10));
    m.write(msg + 0x1c, 4, 0x40);
    m.write(msg + 0x20, 1, 4);
    call(m, 0x3c9420, {msg, gen, 0});
    m.write(msg, 4, 0x4de260);
    call(m, 0x3c9d60, {msg, 0});
    sp_ = caller;
    ++despawns_sent_;
}

std::vector<LanNetCore::RemoteDespawn> LanNetCore::take_remote_despawns() {
    std::vector<RemoteDespawn> out;
    out.swap(remote_despawns_);
    return out;
}

// 132ln5h14c (the header).
void LanNetCore::set_health_003cc990(std::uint32_t c, std::int32_t hp) {
    const auto human = npc_block(c);
    const auto caller = sp_;
    sp_ -= 0x200;
    try {
        health_set_003cc990(memory_, *this, human, static_cast<std::uint32_t>(hp), 0, caller);
    } catch (...) {
        sp_ = caller;
        throw;
    }
    sp_ = caller;
    if (memory_.read(dme::kNetworkGame, 1)) ++healths_sent_;
}

std::vector<LanNetCore::RemoteHealth> LanNetCore::take_remote_healths() {
    std::vector<RemoteHealth> out;
    out.swap(remote_healths_);
    return out;
}

// 132ln5h14c (the header): 003ccb00's / 00187b58's 003c9420(msg, actor, 0) of a DamageMsg.
bool LanNetCore::send_damage_message(const DamageSend& d) {
    auto& m = memory_;
    std::uint32_t victim = 0;
    if (d.victim_key == local_player_key()) victim = kLocalPlayer;
    for (const auto& [key, human] : remote_keys_)
        if (key == d.victim_key) victim = human;
    if (!victim) {
        const auto npc = npc_blocks_.find(d.victim_key);
        if (npc != npc_blocks_.end()) victim = npc->second;
    }
    if (!victim && floor_lookup_) {  // 134lt5: a placed GOB (003ccb00's network branch): its mirror (+0xc / +0x10 the id)
        if (const auto x = floor_lookup_(d.victim_key)) {
            victim = floor_gob(d.victim_key, *x);
        }
    }
    if (!victim) unhosted(0x3ccb00, "a DamageMsg to an object of no LAN key (0x" + hex8(d.victim_key) + ")");
    // PORT-ONLY: the message's +0x28 is the source object; the serialiser sends its +0xc (the LAN key here).
    m.write(kDamageSource + 0xc, 4, d.source_key);
    const auto caller = sp_;
    sp_ -= 0x200;
    const auto msg = sp_ + 0x40;
    damage_queued_ = false;
    sending_damage_ = true;
    try {
        call(m, 0x3c9e30, {msg, 0x5716f0});
        m.write(msg, 4, 0x4e08a0);
        m.write(msg + 0x1c, 4, d.word_1c);
        m.write(msg + 0x20, 1, d.flags_20);
        m.write(msg + 0x24, 4, static_cast<std::uint32_t>(d.value));
        m.write(msg + 0x28, 4, kDamageSource);  // PORT-ONLY: always an object (004083d0 reads its +c)
        m.write(msg + 0x2c, 1, d.type_2c);
        m.write(msg + 0x2d, 1, d.category_2d);
        m.write(msg + 0x2e, 1, d.byte_2e);
        call(m, 0x3c9420, {msg, victim, 0});
        m.write(msg, 4, 0x4e08a0);
        call(m, 0x3c9d60, {msg, 0});
    } catch (...) {
        sending_damage_ = false;
        sp_ = caller;
        throw;
    }
    sending_damage_ = false;
    sp_ = caller;
    if (!damage_queued_) ++damages_sent_;
    return damage_queued_;
}

// 132ln5h14c (the header): 00186e04..00186e58's death action, 003c9420(msg, actor, 1).
void LanNetCore::send_death_action(std::uint32_t key, std::int32_t code) {
    auto& m = memory_;
    std::uint32_t actor = 0;
    if (key == local_player_key()) actor = kLocalPlayer;
    for (const auto& [k, human] : remote_keys_)
        if (k == key) actor = human;
    if (!actor) {
        const auto npc = npc_blocks_.find(key);
        if (npc == npc_blocks_.end()) unhosted(0x186e58, "the death action of an object of no LAN key (0x" + hex8(key) + ")");
        actor = npc->second;
    }
    const auto caller = sp_;
    sp_ -= 0x100;
    const auto msg = sp_ + 0x40;
    try {
        call(m, 0x3c9e30, {msg, 0x55d480});
        m.write(msg, 4, 0x4e01e0);
        m.write(msg + 0x24, 4, 0x42);
        m.write(msg + 0x28, 1, 2);
        m.write(msg + 0x2c, 4, static_cast<std::uint32_t>(code));
        m.write(msg + 0x1c, 4, 0x40);
        m.write(msg + 0x20, 1, 4);  // PORT-ONLY: the constructor's 5 less bit 1 (delivered here by the play)
        call(m, 0x3c9420, {msg, actor, 1});
        m.write(msg, 4, 0x4e0840);
        call(m, 0x3c9d60, {msg, 0});
    } catch (...) {
        sp_ = caller;
        throw;
    }
    sp_ = caller;
    ++deaths_sent_;
}

std::vector<LanNetCore::RemoteDeath> LanNetCore::take_remote_deaths() {
    std::vector<RemoteDeath> out;
    out.swap(remote_deaths_);
    std::erase_if(remote_human_lifecycle_,[](const RemoteHumanLifecycle& e){return e.kind==RemoteHumanLifecycle::Kind::death;});
    return out;
}

std::vector<LanNetCore::RemoteDamage> LanNetCore::take_remote_damages() {
    std::vector<RemoteDamage> out;
    out.swap(remote_damages_);
    return out;
}

bool LanNetCore::damage_source_still_current(const RemoteDamage& d,std::uint64_t actor_incarnation) const {
    if(d.source_human_token)
        return human_target_still_current(d.source_key,d.source_human_token,
                                          d.source_actor_incarnation,actor_incarnation);
    return d.source_gobj_generation&&melee_gobj_generation_&&
           melee_gobj_generation_(d.source_key)==d.source_gobj_generation;
}

// 132ln5h13 (the header): 00157c44..00157c9c / 002d4554..
void LanNetCore::send_generator_release(std::uint32_t c, std::uint32_t word_150) {
    auto& m = memory_;
    if (!generator_blocks_.contains(word_150)) {
        std::ostringstream o;
        o << "the Generator Message to the live object of +150 0x" << std::hex << word_150 << ", not a generator";
        unhosted(0x157c3c, o.str());
    }
    const auto gen = generator_block(word_150), block = npc_block(c);
    const auto caller = sp_;
    sp_ -= 0x100;
    const auto msg = sp_ + 0x40;
    call(m, 0x3c9e30, {msg, 0x4a4a68});
    m.write(msg, 4, 0x4db600);
    m.write(msg + 0x28, 1, 1);
    m.write(msg + 0x24, 4, block);
    call(m, 0x3c9420, {msg, gen, 0});
    m.write(msg, 4, 0x4db660);
    call(m, 0x3c9d60, {msg, 0});
    sp_ = caller;
    ++generator_releases_sent_;
}

void LanNetCore::send_generator_spawn_notice(std::uint32_t generator, std::uint32_t subject) {
    send_generator_script_notice(generator,subject,true);
}
void LanNetCore::send_generator_despawn_notice(std::uint32_t generator, std::uint32_t subject) {
    send_generator_script_notice(generator,subject,false);
}
void LanNetCore::send_generator_script_notice(std::uint32_t generator, std::uint32_t subject, bool spawned) {
    if (pump_.joinable()) throw std::runtime_error("Generator script notice during background load pump");
    const auto target=generator_block(generator), actor=npc_block(subject);
    auto& m=memory_;Frame frame(sp_,0x100);const auto msg=sp_+0x40;
    call(m,0x3c9e30,{msg,spawned?0x4a4a80U:0x4a4a88U});
    m.write(msg,4,spawned?0x4db640:0x4db620);m.write(msg+0x24,4,actor);m.write(msg+0x20,1,spawned?1:2);
    call(m,0x3c9420,{msg,target,0});
    m.write(msg,4,0x4db660);call(m,0x3c9d60,{msg,0});
}

std::vector<LanNetCore::GeneratorNotice> LanNetCore::take_generator_notices() {
    std::vector<GeneratorNotice> out;out.swap(generator_notices_);return out;
}

std::optional<std::uint32_t> LanNetCore::generator_notice_subject(const GeneratorNotice& notice) {
    Frame frame(sp_,0x100);const auto args=sp_+0x20,msg=sp_+0x40;
    memory_.write(args,4,msg);memory_.write(msg+0x24,4,notice.subject_pointer);
    const auto component=generator_message_get_npc(memory_,args,[&](auto& m,auto fn,auto object)->std::uint64_t{
        return call(m,fn,{object});
    });
    if(!component)return std::nullopt;
    const auto actor=memory_.read(component+0x30);
    if(!actor)unhosted(0x14a670,"NPC script component without its hosted actor projection");
    return memory_.read(actor+0xc);
}

std::optional<std::uint32_t> LanNetCore::generator_notice_target(const GeneratorNotice& notice) const {
    if(!notice.target || memory_.read(notice.target+4)!=0xbebaafdeU)return std::nullopt;
    return memory_.read(notice.target+0xc);
}

std::optional<std::uint32_t> LanNetCore::generator_native_target(const GeneratorNotice& notice) const {
    const auto handler=memory_.read(memory_.read(notice.target)+0xc);
    if(handler==0x3cb210)return std::nullopt; // cSystem::HandleMessage after base destruction
    if(handler!=0x221610)unhosted(handler,"generator notice native virtual outside its hosted receiver");
    return memory_.read(notice.target+0xc);
}

// 134x3c (the header): the natives' cGeneratorDataMessage (0021c9a0 / 0021ca30 / 0021caf0 / 0021cb90 with 005721c8).
void LanNetCore::send_generator_data(std::uint32_t id, std::uint8_t kind, std::int32_t value) {
    if (pump_.joinable())
        throw std::runtime_error("LAN GeneratorData send during background load pump; defer until stop_load_pump");
    auto& m = memory_;
    const auto gen = generator_block(id);
    const auto caller = sp_;
    sp_ -= 0x100;
    const auto msg = sp_ + 0x30;
    try {
        call(m, 0x3c9e30, {msg, 0x4a4a78});
        m.write(msg, 4, 0x4db5e0);
        // ResetPulse (0021c9a0) leaves +0x24 unwritten (its stack word); 00221610 ignores it for kind 2. PORT-ONLY: 0.
        m.write(msg + 0x24, 4, static_cast<std::uint32_t>(value));
        m.write(msg + 0x28, 1, kind);
        m.write(msg + 0x20, 1, 4);
        call(m, 0x3c9420, {msg, gen, 0});
        m.write(msg, 4, 0x4db5e0);
        call(m, 0x3c9d60, {msg, 0});
    } catch (...) {
        sp_ = caller;
        throw;
    }
    sp_ = caller;
    ++generator_data_sent_;
}

void LanNetCore::send_generator_data_to(std::uint32_t id, std::uint8_t kind, std::int32_t value,
                                        std::int32_t peer) {
    auto& m = memory_;
    const auto caller = sp_;
    sp_ -= 0x100;
    const auto msg = sp_ + 0x30;
    try {
        call(m, 0x3c9e30, {msg, 0x4a4a78});
        m.write(msg, 4, 0x4db5e0);
        m.write(msg + 0x24, 4, static_cast<std::uint32_t>(value));
        m.write(msg + 0x28, 1, kind);
        m.write(msg + 0x20, 1, 4);
        // 0021da70 uses 003fb020(id, msg, 0, peer), not 003c9420's broadcast.
        call(m, 0x3fb020, {id, msg, 0, static_cast<std::uint32_t>(peer)});
        m.write(msg, 4, 0x4db5e0);
        call(m, 0x3c9d60, {msg, 0});
    } catch (...) { sp_ = caller; throw; }
    sp_ = caller;
    ++generator_data_sent_;
}

void LanNetCore::send_generator_created(std::uint32_t id, std::int32_t peer) {
    const auto net = generator_net_host();
    // 003fb340 reads the generator's NetMap client. GenInfo ownership is for
    // generator spawn authority and need not match this SendCreated gate.
    if (net.local_slot() != static_cast<std::int32_t>(call(memory_, 0x3fb340, {id}))) return;
    if (!generator_created_reader_) unhosted(0x21da70, "a generator's SendCreated without live play state");
    const auto snapshot = generator_created_reader_(id);
    auto& m = memory_;
    if (snapshot.ready) {
        const auto caller = sp_;
        sp_ -= 0x600;
        const auto msg = sp_ + 0x40, type = sp_ + 0x80, buf = sp_ + 0x100;
        try {
            call(m, 0x3c9e30, {msg, 0x55d4b8});
            m.write(msg, 4, 0x4e0880);
            m.write(msg + 0x24, 4, static_cast<std::uint32_t>(net.local_slot()));
            m.write(msg + 0x1c, 4, 0x40);
            m.write(msg + 0x20, 1, 4);
            const auto length = call(m, 0x3ff850, {msg, id, type, 0, 0, 0x400, buf});
            if (static_cast<std::int32_t>(length) >= 0)
                call(m, 0x3fad50, {m.read(type), length, buf, static_cast<std::uint32_t>(peer), 0});
            m.write(msg, 4, 0x4e0880);
            call(m, 0x3c9d60, {msg, 0});
        } catch (...) { sp_ = caller; throw; }
        sp_ = caller;
        ++generator_sent_;
    }
    send_generator_data_to(id, 0, snapshot.paused, peer);
    if (std::isnan(snapshot.min_distance_sq)) unhosted(0x21da70, "generator rate NaN conversion");
    const auto rate = snapshot.min_distance_sq;
    const auto converted = rate >= 2147483648.0F ? 0x7fffffff
        : rate <= -2147483648.0F ? static_cast<std::int32_t>(0x80000000U)
        : static_cast<std::int32_t>(rate);
    send_generator_data_to(id, 1, converted, peer);
    for (const auto& spawn : snapshot.spawns) {
        if (spawn.generator != id) unhosted(0x21da70, "a spawned actor belongs to another generator");
        send_npc_spawn_to(spawn, peer);
    }
}

bool LanNetCore::apply_generator_data(GeneratorState& state, std::uint8_t kind, std::int32_t value,
                                     std::uint32_t frame) {
    auto stamp=memory_.read(0x4f56c0);
    const bool result=generator_receive_data(state,kind,value,stamp,frame);
    if(stamp!=memory_.read(0x4f56c0))memory_.write(0x4f56c0,4,stamp);
    return result;
}

std::vector<LanNetCore::GeneratorData> LanNetCore::take_generator_data() {
    if (pump_.joinable()) throw std::runtime_error("LAN GeneratorData access during the background load pump");
    std::vector<GeneratorData> out;
    std::erase_if(generator_notices_,[&](const GeneratorNotice& n){
        if(!n.data)return false;
        out.push_back({n.generator,n.kind,n.value});return true;
    });
    return out;
}

std::vector<LanNetCore::NpcControl> LanNetCore::take_npc_controls() {
    std::vector<NpcControl> out;
    out.swap(npc_controls_);
    return out;
}

GeneratorSpawnReceiveHost LanNetCore::generator_spawn_receive_host(ActorKey key) {
    auto& m = memory_;
    GeneratorSpawnReceiveHost host;
    const auto block = [this, key](std::uint32_t actor) { return npc_block(key(actor)); };
    host.set_key_185940 = [this, &m, block](std::uint32_t actor, std::uint32_t k) { call(m, 0x185940, {block(actor), k}); };
    // 0021e380..0021e408: new 0x220, 002d6030(it, 0, actor) (the remote NPC controller, vtable 0x004de2a0; it writes
    // the actor's +14 = 0 and copies the AI controller's +98 / +141 / +150 and its node), 001ae450(actor, 4, ..., it).
    // PORT-ONLY: the controller object is not built; the block's controller becomes 0x004de2a0 (its +54 / +58 / +5c
    // / +88 entries answer the generator paths, as after the control message 2), +14 = 0, and the play holds the
    // NPC's AI (take_npc_controls: kind 2, puppet).
    host.remote_controller = [this, block, key](std::uint32_t actor) {
        install_remote_npc_controller(block(actor));
        npc_control({key(actor), 2, true});
    };
    host.netmap_insert_3fb650 = [this, &m, block](std::uint32_t actor, std::int32_t client) {
        const auto b = block(actor);
        call(m, 0x3fb650, {m.read(b + 0x10), static_cast<std::uint32_t>(client), b});
    };
    host.npc_info_merge_434600 = [this, &m, block](std::uint32_t actor, std::int32_t owner) {
        const auto b = block(actor);
        m.write(kGeneratorKey, 4, m.read(b + 0xc));
        call(m, 0x436c00, {kGeneratorNpcInfo});
        call(m, 0x434600, {kGeneratorNpcInfo, kGeneratorKey, static_cast<std::uint32_t>(owner)});
        call(m, 0x436ba0, {kGeneratorNpcInfo, 0xffffffffU});
    };
    host.attach_185970 = [this, &m, block](std::uint32_t actor) {
        const auto b = block(actor);
        const auto object = call(m, 0x3fbb10, {m.read(b + 0x10)});
        if (object) call(m, 0x185970, {b, object});
    };
    // 0021e530..0021e548: +3598 = 1 and the controller's +0x150 = the generator's +c (register_npc's generator).
    host.mark_remote = [this, &m, key, block](std::uint32_t actor) {
        const auto b = block(actor);
        m.write(b + 0x3598, 4, 1);
        m.write(m.read(b + 0x58) + 0x150, 4, npc_generators_.at(key(actor)));
    };
    return host;
}

void LanNetCore::set_local_player(const std::array<float, 3>& position, const std::array<std::array<float, 3>, 3>& rows,
                                  float health, const std::optional<std::array<float, 4>>& floor_plane) {
    auto& m = memory_;
    const auto p = kLocalPlayer;
    const auto bits = [](float v) { return std::bit_cast<std::uint32_t>(v); };
    m.write(p, 4, 0x4da690);
    if(!local_set_){
        m.write(p+4,4,0xbebaafdeU); // 003cb4b0: local mirror must participate in native queue lifetime checks
        pointer_list_construct_00139070(m,p+0x20);
    }
    // 134lt16: +c is the full id (the client + 1 in the top byte), as the original player's (the joiner's 0x2000001):
    // 0015a440 / 00157800 / 003c9420 derive the client from it.
    m.write(p + 0xc, 4, local_player_key());
    m.write(p + 0x10, 4, local_player_key());
    m.write(p + 0x2c, 1, 1);
    m.write(p + 0x2d, 1, 1);
    m.write(p + 0x2e, 1, 0);
    m.write(p + 0x40, 4, bits(health));
    m.write(p + 0x50, 4, kPlayerComponent);
    m.write(p + 0x58, 4, kPlayerController);
    m.write(p + 0x3524, 4, local_inventory_ ? kLocalInventory : 0U);  // none yet: the default weapon list
    m.write(kPlayerController, 4, kPlayerControllerVtable);
    m.write(kPlayerComponent, 4, kComponentVtable);
    m.write(kPlayerComponent + 0x50, 1, 0);
    for (std::uint32_t r = 0; r < 3; ++r) {
        for (std::uint32_t c = 0; c < 3; ++c) m.write(kPlayerComponent + 0x10 + r * 16 + c * 4, 4, bits(rows[r][c]));
        m.write(kPlayerComponent + 0x10 + r * 16 + 12, 4, 0);
    }
    for (std::uint32_t c = 0; c < 3; ++c) m.write(kPlayerComponent + 0x40 + c * 4, 4, bits(position[c]));
    m.write(kPlayerComponent + 0x4c, 4, bits(1.0F));
    omega::local_player_set_0040bed0(m, p);
    m.write(kPlayerController + 0x30, 4, p);  // the controller's human (001770f0 reads it)
    local_floor_plane_ = floor_plane;
    if(!local_set_)shock_target_tokens_[local_player_key()]=++next_shock_target_token_;
    local_set_ = true;
}

// PORT-ONLY (134lt5): the floor GOB mirrors 001770f0 / 003e57b0 / 003e4430 read: the GOB's +0xc id, +0x50 its
// transform node (+0x10 the matrix, byte +0x50 clear: the play writes the matrix whole), +0x54 nonzero (003e57b0's
// test), the proxy's vtable and +0x2c..+0x2e as 0040c540's other objects.
void LanNetCore::write_floor_gob(std::uint32_t gob, std::uint32_t id, const std::array<float, 16>& matrix) {
    auto& m = memory_;
    const auto node = gob + 0x80;
    if (!m.read(kGobVtable + 0x18)) {  // the proxy's entries (written by the constructor), then the GOB's +0x18
        for (std::uint32_t k = 0; k < 0x200; k += 4) m.write(kGobVtable + k, 4, m.read(kProxyVtable + k));
        m.write(kGobVtable + 0x18, 4, 0x21be50);
    }
    m.write(gob, 4, kGobVtable);
    m.write(gob + 0xc, 4, id);
    m.write(gob + 0x10, 4, id);  // 003c9420's network key (+0x10)
    m.write(gob + 0x2c, 1, 1);
    m.write(gob + 0x2d, 1, 1);
    m.write(gob + 0x2e, 1, 0);
    m.write(gob + 0x50, 4, node);
    m.write(gob + 0x54, 4, 1);
    m.write(node, 4, kProxyVtable);
    for (std::uint32_t k = 0; k < 16; ++k) m.write(node + 0x10 + k * 4, 4, std::bit_cast<std::uint32_t>(matrix[k]));
    m.write(node + 0x50, 1, 0);
}

std::uint32_t LanNetCore::floor_gob(std::uint32_t id,const std::array<float,16>& matrix) {
    auto found=floor_gobs_.find(id);
    if(found==floor_gobs_.end()) {
        const auto block=call(memory_,0x36b180,{0,0x100,0,0});
        if(!block)throw std::runtime_error("Unable to allocate a stable floor object mirror");
        for(std::uint32_t offset=0;offset<0x100;offset+=4)memory_.write(block+offset,4,0);
        try { found=floor_gobs_.emplace(id,block).first; }
        catch(...) { call(memory_,0x36b130,{0,block,0,0});throw; }
    }
    write_floor_gob(found->second,id,matrix);
    return found->second;
}

void LanNetCore::set_local_floor_object(const std::optional<FloorObject>& floor) {
    auto& m = memory_;
    m.write(kFloorRecord + 0x64, 4, kFloorSource);
    if (floor) {
        m.write(kFloorSource, 4, floor_gob(floor->id, floor->matrix));
    } else {
        m.write(kFloorSource, 4, 0);
    }
}

void LanNetCore::set_local_packing(const AgentPacking& packing) {
    for (std::uint32_t k = 0; k < packing.size(); ++k) memory_.write(kLocalPlayer + 0xa0 + k, 1, packing[k]);
}

void LanNetCore::set_local_inventory(const std::array<std::int32_t, 6>& items, std::uint8_t held_slot) {
    auto& m = memory_;
    for (std::uint32_t k = 0; k < 6; ++k) m.write(kLocalInventory + k * 16 + 8, 4, static_cast<std::uint32_t>(items[k]));
    m.write(kLocalInventory + 0x84, 1, held_slot);
    m.write(kLocalPlayer + 0x3524, 4, kLocalInventory);
    // PORT-ONLY: the first inventory also writes the held item +6 (002493c0): the remote controller 002d83c0 makes
    // the other console's human hold +6, and the level start's equip that would record it is not hosted (the block's
    // initial value in the original is not decoded).
    if (!local_inventory_) net_record_weapon_002493c0(m, kLocalInput, kLocalPlayer);
    local_inventory_ = true;
}

void LanNetCore::capture_weapon_comparison(LevelLoadMemory& m,std::uint32_t inventory,std::uint32_t wanted){
    RemoteWeapon request;
    for(const auto& [key,human]:remote_keys_)if(m.read(human+0x3524)==inventory){request.key=key;request.human=human;break;}
    request.item=std::bit_cast<std::int32_t>(wanted);request.target_token=remote_human_token(request.key);
    request.compare_at_delivery=true;
    if(request.target_token){
        RemoteHumanLifecycle event;event.kind=RemoteHumanLifecycle::Kind::weapon_selection;
        event.weapon_selection=request;append_human_lifecycle(std::move(event));remote_weapons_.push_back(request);
    }
    const auto slot=m.read(inventory+0x84,1);
    const auto held=slot==6?0xffffffffU:m.read(inventory+slot*16+8);
    if(held!=wanted)select_inventory_item(m,inventory,wanted,request.target_token!=0);
}
std::uint32_t LanNetCore::select_inventory_item(LevelLoadMemory& m,std::uint32_t inventory,std::uint32_t item,bool projection_only){
    constexpr std::uint32_t address=0x1439b0;
    // Preserve the invocation, including a replica-side rejection: earlier queued
    // gameplay actions may change its gates before delivery. Return/raw projection
    // below still follow the native selection result seen by this controller pass.
    RemoteWeapon w;
    for (const auto& [key, human] : remote_keys_)
        if (m.read(human + 0x3524) == inventory) {
            w.key = key;
            w.human = human;
        }
    w.item = static_cast<std::int32_t>(item);
    w.target_token=remote_human_token(w.key);
    if(!projection_only&&w.target_token){
        RemoteHumanLifecycle event;event.kind=RemoteHumanLifecycle::Kind::weapon_selection;
        event.weapon_selection=w;append_human_lifecycle(std::move(event));
    }
    if(!projection_only&&w.target_token)remote_weapons_.push_back(w);
    // 001439b0 only selects existing inventory, never grants a missing item.
    if(m.read(inventory+0xef,1)||m.read(inventory+0xa0,1)||
       m.read(inventory+0xbc)||m.read(inventory+0xc0))return 0;
    if(const auto object=m.read(inventory);object&&m.read(object+8))return 0;
    std::uint32_t slot = 6;
    if(item!=0xffffffffU){
        if(weapon_slot_resolver_){
            slot=weapon_slot_resolver_(static_cast<std::int32_t>(item));
            if(slot>=8)unhosted(address,"weapon class maps outside inventory slots");
            if(m.read(inventory+slot*16+8)!=item)return 0;
        }else{
            for(std::uint32_t k=0;k<8&&slot==6;++k)if(m.read(inventory+k*16+8)==item)slot=k;
            if(slot==6)return 0;
        }
    }
    const auto current=m.read(inventory+0x84,1);
    if(current>=8)unhosted(address,"held slot outside inventory");
    if(item==0xffffffffU){
        // 00143b60 -> 00142bb0; an already empty inventory only resets +85.
        m.write(inventory+0x85,1,current);
        if(current!=6)m.write(inventory+0xa4,4,0xffffffffU);
        m.write(inventory+0x84,1,6);
    }else if(current!=slot){
        // 00142c50: holster current, then optionally draw dual slot1 first.
        // That nested draw holsters an empty inventory and leaves previous6.
        const bool dual=slot==0&&m.read(inventory+24)!=0xffffffffU;
        m.write(inventory+0x85,1,dual?6:current);
        m.write(inventory+0x84,1,slot);m.write(inventory+0xa4,4,0xffffffffU);
    }
    // 132ln5h14b: an NPC's (its section's 001b2d20): the item for the play's NPC.
    if (section_npc_ && m.read(section_human_ + 0x3524) == inventory) {
        pending_npc_weapon_ = static_cast<std::int32_t>(item);
        return 1;
    }
    if(!projection_only&&!w.target_token)remote_weapons_.push_back(w);
    return 1;
}

bool LanNetCore::inventory_snapshot_pending() const{
    return !remote_human_lifecycle_.empty()||!weapon_messages_.empty();
}
void LanNetCore::write_inventory_snapshot(std::uint32_t human,const WeaponInventory& inventory){
    if(inventory.current_84>=8||inventory.previous_85>=8)
        throw std::runtime_error("Inventory snapshot has invalid held/previous slot");
    auto& m=memory_;const auto address=m.read(human+0x3524);
    if(!address)throw std::runtime_error("Inventory snapshot has no replica");
    for(std::uint32_t k=0;k<8;++k){
        const auto& slot=inventory.slots[k];const auto base=address+4+k*16;
        m.write(base,1,slot.byte_0);m.write(base+4,4,static_cast<std::uint32_t>(slot.item));
        m.write(base+8,4,static_cast<std::uint32_t>(slot.clip));m.write(base+12,4,static_cast<std::uint32_t>(slot.spare));
    }
    m.write(address+0x84,1,inventory.current_84);m.write(address+0x85,1,inventory.previous_85);
    m.write(address+0x98,1,inventory.aim_view_98);m.write(address+0x99,1,inventory.infinite_reserve_99);
    m.write(address+0xa4,4,static_cast<std::uint32_t>(inventory.selection_a4));
    m.write(address+0xa8,1,inventory.byte_a8);m.write(address+0xa9,1,inventory.hand_a9);
    for(std::uint32_t k=0;k<2;++k){
        m.write(address+0xac+k*4,4,std::bit_cast<std::uint32_t>(inventory.cooldown_ac[k]));
        m.write(address+0xb4+k*4,4,std::bit_cast<std::uint32_t>(inventory.value_b4[k]));
        m.write(address+0xcc+k*4,4,std::bit_cast<std::uint32_t>(inventory.spinup_cc[k]));
    }
    write_inventory_switch_state(human,{inventory.busy_ef,inventory.reloading_a0,
        inventory.object_0&&inventory.object_0->state_8!=0,inventory.burst_bc});
    if(inventory.object_0)if(const auto object=m.read(address))m.write(object+8,4,inventory.object_0->state_8);
}
bool LanNetCore::set_local_inventory_snapshot(const WeaponInventory& inventory){
    if(pump_.joinable())throw std::runtime_error("Inventory snapshot during background load pump");
    if(inventory_snapshot_pending())return false;
    memory_.write(kLocalPlayer+0x3524,4,kLocalInventory);
    write_inventory_snapshot(kLocalPlayer,inventory);
    if(!local_inventory_)net_record_weapon_002493c0(memory_,kLocalInput,kLocalPlayer);
    local_inventory_=true;return true;
}
bool LanNetCore::set_remote_inventory_snapshot(std::uint32_t key,std::uint64_t token,const WeaponInventory& inventory){
    if(pump_.joinable())throw std::runtime_error("Inventory snapshot during background load pump");
    if(inventory_snapshot_pending()||!token||token!=remote_human_token(key))return false;
    const auto i=std::find_if(remote_keys_.begin(),remote_keys_.end(),[&](const auto& pair){return pair.first==key;});
    if(i==remote_keys_.end())return false;
    write_inventory_snapshot(i->second,inventory);return true;
}

void LanNetCore::write_inventory_switch_state(std::uint32_t human,const InventorySwitchState& state){
    if(pump_.joinable())throw std::runtime_error("Inventory state refresh during background load pump");
    auto& m=memory_;
    const auto inventory=m.read(human+0x3524);
    if(!inventory)return;
    m.write(inventory+0xef,1,state.busy);
    m.write(inventory+0xa0,1,state.reloading?1:0);
    m.write(inventory+0xbc,4,static_cast<std::uint32_t>(state.burst[0]));
    m.write(inventory+0xc0,4,static_cast<std::uint32_t>(state.burst[1]));
    auto object=m.read(inventory);
    if(!object&&state.taser_active){
        // Gate-only proxy for the native taser object. Never a gameplay model or an outbound ID.
        object=call(m,0x36b180,{0,0x10,0,0});m.write(inventory,4,object);
    }
    if(object)m.write(object+8,4,state.taser_active?1:0);
}
void LanNetCore::set_local_inventory_switch_state(const InventorySwitchState& state){
    write_inventory_switch_state(kLocalPlayer,state);
}
bool LanNetCore::set_remote_inventory_switch_state(std::uint32_t key,std::uint64_t token,const InventorySwitchState& state){
    if(!token||token!=remote_human_token(key))return false;
    const auto i=std::find_if(remote_keys_.begin(),remote_keys_.end(),[&](const auto& pair){return pair.first==key;});
    if(i==remote_keys_.end())return false;
    write_inventory_switch_state(i->second,state);return true;
}

void LanNetCore::record_lock(std::uint32_t target, std::int32_t subtarget) {
    auto& m = memory_;
    m.write(kScratch, 4, target);
    // PORT-ONLY: the locked object's +0x10 (block +4, which no reader is known to use) is its LAN id too.
    net_record_lock_002494e0(m, kLocalInput, kLocalPlayer, target, kScratch, static_cast<std::uint32_t>(subtarget));
    net_record_aim_mode_00249420(m, kLocalInput, kLocalPlayer, 1);
}

void LanNetCore::record_lower() { net_record_aim_mode_00249420(memory_, kLocalInput, kLocalPlayer, 0); }

void LanNetCore::record_clear_point() { net_record_clear_point_00249460(memory_, kLocalInput, kLocalPlayer); }

std::uint32_t LanNetCore::human_by_key(std::uint32_t key) const {
    if (!key) return 0;
    if (key == local_player_key()) return kLocalPlayer;  // its block +0x3584 is 0 until 001b53d0 links it
    for (const auto& [k, human] : remote_keys_)
        if (k == key) return human;
    return 0;
}

std::uint8_t LanNetCore::human_status(std::uint32_t key) const {  // 00184c80
    const auto human = human_by_key(key);
    if (!human) unhosted(0x184c80, "the status of a human the network game does not have");
    const auto block = memory_.read(human + 0x3584);
    return block ? static_cast<std::uint8_t>(memory_.read(block + 0x32, 1)) : 0;
}

void LanNetCore::set_human_status(std::uint32_t key, std::uint8_t status) {  // 00184c60
    const auto human = human_by_key(key);
    if (!human) unhosted(0x184c60, "the status of a human the network game does not have");
    if (const auto block = memory_.read(human + 0x3584)) memory_.write(block + 0x32, 1, status);
}

std::uint8_t LanNetCore::human_headset(std::uint32_t key) const {  // 00184ca0
    const auto human = human_by_key(key);
    if (!human) unhosted(0x184ca0, "the headset of a human the network game does not have");
    const auto block = memory_.read(human + 0x3584);
    return block ? static_cast<std::uint8_t>(memory_.read(block + 0x33, 1)) : 0;
}

void LanNetCore::write_human_headset(std::uint32_t key) {  // 002a2f00: s->b33 = byte 00582b88
    const auto human = human_by_key(key);
    if (!human) unhosted(0x2a3314, "the headset of a human the network game does not have");
    if (const auto block = memory_.read(human + 0x3584))
        memory_.write(block + 0x33, 1, memory_.read(0x582b88, 1));
}

void LanNetCore::mirror_actor_team_0016f490(std::uint32_t key, std::int32_t value) {
    if (!memory_.read(dme::kNetworkGame, 1)) return;
    auto actor = human_by_key(key);
    if (!actor) actor = npc_block(key); // unknown identity remains an explicit boundary
    // Unlike invulnerability/speed, 0016f490 does NOT test actor +14.
    if (const auto link = memory_.read(actor + 0x3584))
        memory_.write(link + 0x30, 2, std::bit_cast<std::uint32_t>(value));
}

void LanNetCore::mirror_actor_invulnerability(std::uint32_t key, bool value, std::uint8_t actual_byte_14) {
    // The human lookup covers player records; NPCs live in the separate
    // 0040c540 / npc_blocks_ map. Unknown keys cannot silently write a
    // different actor's cNetHuman record.
    std::uint32_t actor = human_by_key(key);
    if (!actor) {
        const auto found = npc_blocks_.find(key);
        if (found == npc_blocks_.end())
            unhosted(0x1b8740, "invulnerability mirror for an unregistered actor key (0x" + hex8(key) + ")");
        actor = found->second;
    }
    memory_.write(actor + 0x33a4, 1, value ? 1U : 0U);
    if (!memory_.read(dme::kNetworkGame, 1) || !actual_byte_14) return;
    if (const auto link = memory_.read(actor + 0x3584))
        memory_.write(link + 0x34, 1, value ? 1U : 0U);
}

void LanNetCore::mirror_actor_ladder_slide(std::uint32_t key, bool value, std::uint8_t actual_byte_14) {
    std::uint32_t actor = human_by_key(key);
    if (!actor) {
        const auto found = npc_blocks_.find(key);
        if (found == npc_blocks_.end())
            unhosted(0x1ab8f8, "ladder-slide mirror for an unregistered actor key (0x" + hex8(key) + ")");
        actor = found->second;
    }
    memory_.write(actor + 0x31b5, 1, value ? 1U : 0U);
    if (!memory_.read(dme::kNetworkGame, 1) || !actual_byte_14) return;
    if (const auto link = memory_.read(actor + 0x3584)) {
        const auto bits = memory_.read(link + 0x50, 1);
        memory_.write(link + 0x50, 1, value ? bits | 0x20U : bits & ~0x20U);
    }
}

std::int32_t LanNetCore::valid_client_count() const {
    return static_cast<std::int32_t>(transport_.clients().size()) + 1;  // the connected peers and the local client
}

std::int32_t LanNetCore::player_map_count() {
    std::int32_t n = 0;
    for (std::int32_t c = 0; c < 4; ++c)
        if (client_player_003fb8d0(c)) ++n;
    return n;
}

bool LanNetCore::level_info_pending() { return level_info_pending_0042b4e0(memory_); }

bool LanNetCore::join_admission() {
    const auto clients = valid_client_count();
    const bool admitted = join_admission_0042b5d0(memory_, clients);
    log_.push_back(std::string("004451b0 Callback_ServerJoinGame -> 0042b5d0: the join is ") +
                   (admitted ? "admitted" : "refused") + " (00572400 = " + std::to_string(memory_.read(0x572400, 1)) +
                   ", 005723f8 = " + std::to_string(memory_.read(0x5723f8, 1)) + ", " + std::to_string(clients) +
                   " valid clients of 00494180 = " + std::to_string(memory_.read(0x494180, 4)) + ")");
    return admitted;
}

void LanNetCore::send_play_game() {
    if (pump_.joinable())
        throw std::runtime_error("LAN NetPlayGameMsg send during background load pump; defer until stop_load_pump");
    const auto caller = sp_;
    sp_ -= 0x100;
    try {
        play_game_send_00429b30(memory_, *this, caller);
    } catch (...) {
        sp_ = caller;
        throw;
    }
    sp_ = caller;
}

std::optional<std::uint8_t> LanNetCore::record_point_flag(std::uint32_t key) const {
    std::uint32_t block = 0;
    if (key == 0 || key == local_player_key()) {
        block = memory_.read(kLocalInput + 0x140, 4);
        if (!block) block = memory_.read(kLocalPlayer + 0x3584, 4);
    } else {
        for (const auto& [k, human] : remote_keys_)
            if (k == key) block = memory_.read(human + 0x3584, 4);
    }
    if (!block) return std::nullopt;
    return static_cast<std::uint8_t>(memory_.read(block, 1));
}

void LanNetCore::record_point(const std::array<float, 3>& point) {
    auto& m = memory_;
    for (std::uint32_t c = 0; c < 3; ++c) m.write(kScratch + c * 4, 4, std::bit_cast<std::uint32_t>(point[c]));
    m.write(kScratch + 12, 4, std::bit_cast<std::uint32_t>(1.0F));
    net_record_point_00249490(m, kLocalInput, kLocalPlayer, kScratch);
}

void LanNetCore::record_shot() { net_record_shot_00249530(memory_, kLocalInput, kLocalPlayer); }

void LanNetCore::record_weapon(std::int32_t item) {
    auto& m = memory_;
    if (!local_inventory_) set_local_inventory({-1, -1, -1, -1, -1, -1}, 6);
    // The switch has changed the play's inventory already: the held slot follows the item.
    std::uint32_t slot = 6;
    for (std::uint32_t k = 0; k < 6 && item != -1; ++k)
        if (static_cast<std::int32_t>(m.read(kLocalInventory + k * 16 + 8)) == item) slot = k;
    if (slot == 6 && item != -1) {
        for (std::uint32_t k = 0; k < 6 && slot == 6; ++k)
            if (m.read(kLocalInventory + k * 16 + 8) == 0xffffffffU) slot = k;
        if (slot == 6) slot = 0;
        m.write(kLocalInventory + slot * 16 + 8, 4, static_cast<std::uint32_t>(item));
    }
    m.write(kLocalInventory + 0x84, 1, slot);
    net_record_weapon_002493c0(m, kLocalInput, kLocalPlayer);
}

void LanNetCore::set_remote_delete_host(std::function<void(std::uint32_t,std::uint64_t)> host){
    if(pump_.joinable())throw std::runtime_error("Remote delete binding during load pump");
    if(!scheduled_remote_deletes_.empty())throw std::runtime_error("Remote delete binding with outstanding callbacks");
    remote_delete_host_=std::move(host);
}

void LanNetCore::detach_remote_delete_host(){
    if(pump_.joinable())throw std::runtime_error("Remote delete detach during load pump");
    if(memory_.read(0x55a2f0))throw std::runtime_error("Remote delete detach during callback dispatch");
    while(!scheduled_remote_deletes_.empty())
        call(memory_,0x3ea0e0,{scheduled_remote_deletes_.begin()->first});
    remote_delete_host_={};
}

std::optional<bool> LanNetCore::remote_human_script_component(std::uint32_t key,std::uint64_t token) const {
    if(!token||remote_human_token(key)!=token)return std::nullopt;
    for(const auto& [id,human]:remote_keys_)if(id==key){
        if(memory_.read(human+4)!=0xbebaafdeU)return std::nullopt;
        return human_script_projection_0015c060(memory_,human)!=human;
    }
    return std::nullopt;
}

std::uint32_t LanNetCore::human_key(std::uint32_t human) const {
    for (const auto& [key, h] : remote_keys_)
        if (h == human) return key;
    return 0;
}

std::uint32_t LanNetCore::lan_id(LevelLoadMemory& m, std::uint32_t object) const {
    if (object == kLocalPlayer) return local_player_key();
    if (const auto key = human_key(object)) return key;
    return m.read(object + 0xc);
}

// Matched charActionMsg.c 003ff140. The native message base also records
// latency. PORT-ONLY boundary: queue the action for the play's actor pump,
// which replaces QueueMessage(msg, *GetNetSystem(key), 0, 0).
std::uint32_t LanNetCore::receive_basic_action(std::uint32_t origin, std::uint32_t data) {
    auto& m = memory_;
    const auto available = dme_->incoming_message_remaining();
    if (available != 0xffffffffU && available < 0xc)
        unhosted(0x3ff140, "a truncated cCharActionMsg");
    const auto msg = sp_ + 0x20;
    if (!m.read(dme::kBusy, 1)) m.write(dme::kBusy, 1, 1);
    if (m.read(dme::kInLevel, 1)) {
        message_construct_received_003c9db0(m, *this, msg, 0x55d480, data);
        m.write(msg, 4, 0x4e0840);
        m.write(msg + 0x24, 4, m.read(data + 8, 1));
        m.write(msg + 0x28, 1, m.read(data + 9, 1));
        const auto key = m.read(data + 4);
        if (const auto entry = call(m, 0x3fbb10, {key}); entry && m.read(entry)) {
            RemoteBasicAction action{key, static_cast<std::uint16_t>(origin),
                static_cast<std::uint8_t>(m.read(msg + 0x24)), static_cast<std::uint8_t>(m.read(msg + 0x28, 1))};
            if(action.kind==0) {
                action.recipient=capture_queued_actor(key,m.read(entry));
                action.target_token=action.recipient.target_token;
                {
                    RemoteHumanLifecycle event;
                    event.kind=RemoteHumanLifecycle::Kind::basic_action;
                    event.basic_action=action;
                    append_human_lifecycle(std::move(event));
                }
            }
            basic_actions_.push_back(action);
        }
        call(m, 0x3c9d60, {msg, 0});
    }
    m.write(dme::kBusy, 1, 0);
    return 0xc;
}

std::vector<LanNetCore::RemoteBasicAction> LanNetCore::take_basic_actions() {
    if (pump_.joinable())
        throw std::runtime_error("LAN character-action access during background load pump; defer until stop_load_pump");
    std::vector<RemoteBasicAction> out;
    out.swap(basic_actions_);
    std::erase_if(remote_human_lifecycle_,[](const RemoteHumanLifecycle& e){
        return e.kind==RemoteHumanLifecycle::Kind::basic_action;
    });
    return out;
}

std::vector<LanNetCore::RemoteAction> LanNetCore::take_remote_actions() {
    std::vector<RemoteAction> out;
    out.swap(remote_actions_);
    std::erase_if(remote_human_lifecycle_,[](const RemoteHumanLifecycle& e){return e.kind==RemoteHumanLifecycle::Kind::combat_action;});
    return out;
}

// Matched character_3/4/5/6/8.c: category-2 IDs 42, 44..48, 50.
// ID 43 (Int/death) and 49 (DestinationParams) have dedicated receivers.
std::uint32_t LanNetCore::receive_typed_action(std::uint32_t callback, std::uint32_t origin, std::uint32_t data) {
    struct Type { std::uint32_t callback, vtable, size; };
    static constexpr std::array<Type, 7> types{{
        {0x3e4e90, 0x4e01c0, 0x10},
        {0x3e4da0, 0x4e0140, 0x1c},
        {0x3e4cc0, 0x4e01a0, 0x10},
        {0x3e4be0, 0x4e0180, 0x14},
        {0x3e4af0, 0x4e0160, 0x1c},
        {0x3e49b0, 0x4e0120, 0x28},
        {0x3e4240, 0x4e00e0, 0x30},
    }};
    const auto it = std::find_if(types.begin(), types.end(),
                                 [callback](const Type& t) { return t.callback == callback; });
    if (it == types.end()) unhosted(callback, "unknown typed cCharActionMsg callback");
    const auto available = dme_->incoming_message_remaining();
    if (available != 0xffffffffU && available < it->size)
        unhosted(callback, "a truncated typed cCharActionMsg");
    auto& m = memory_;
    if (!m.read(dme::kBusy, 1)) m.write(dme::kBusy, 1, 1);
    if (m.read(dme::kInLevel, 1)) {
        const auto msg = sp_ + 0x20;
        for (std::uint32_t off = 0x24; off < 0x60; off += 4) m.write(msg + off, 4, 0);
        message_construct_received_003c9db0(m, *this, msg, 0x55d480, data);
        m.write(msg, 4, 0x4e0840);
        m.write(msg + 0x24, 4, m.read(data + 8, 1));
        m.write(msg + 0x28, 1, m.read(data + 9, 1));
        const auto copy = [&](std::uint32_t to, std::uint32_t from, unsigned count) {
            for (unsigned k = 0; k < count; ++k)
                m.write(msg + to + k * 4, 4, m.read(data + from + k * 4));
        };
        switch (callback) {
        case 0x3e4e90: case 0x3e4cc0: copy(0x2c, 0x0c, 1); break;
        case 0x3e4da0: copy(0x30, 0x0c, 4); break;
        case 0x3e4be0: copy(0x2c, 0x0c, 2); break;
        case 0x3e4af0:
            copy(0x2c, 0x0c, 3);
            m.write(msg + 0x38, 1, m.read(data + 0x18, 1));
            break;
        case 0x3e49b0:
            copy(0x30, 0x0c, 4);
            copy(0x40, 0x1c, 2);
            m.write(msg + 0x48, 1, m.read(data + 0x24, 1) != 0);
            break;
        case 0x3e4240:
            // cInteractParams_ctor 003e4370 adds the final position w=1.
            copy(0x30, 0x0c, 2);
            copy(0x40, 0x14, 4);
            copy(0x50, 0x24, 3);
            m.write(msg + 0x5c, 4, 0x3f800000U);
            break;
        default: break;
        }
        m.write(msg, 4, it->vtable);
        const auto key = m.read(data + 4);
        if (const auto entry = call(m, 0x3fbb10, {key}); entry && m.read(entry)) {
            RemoteTypedAction action;
            action.key = key;
            action.stamp = m.read(msg + 0xc);
            action.origin = static_cast<std::uint16_t>(origin);
            action.vtable = it->vtable;
            action.action = static_cast<std::uint8_t>(m.read(msg + 0x24));
            action.kind = static_cast<std::uint8_t>(m.read(msg + 0x28, 1));
            for (unsigned k = 0; k < action.words.size(); ++k)
                action.words[k] = m.read(msg + 0x2c + k * 4);
            if((action.vtable==0x4e0120&&action.kind==12&&action.action==0)||
               (action.vtable==0x4e00e0&&action.kind==14&&(action.action==0x14||action.action==0x2a||(action.action>=0x1e&&action.action<=0x23)))||
               (action.vtable==0x4e01c0&&action.kind==3&&(action.action==0x45||action.action==0x46))||
               (action.vtable==0x4e01c0&&action.kind==1&&(action.action==3||action.action==4||action.action==0x43||action.action==0x39||action.action==0x3d))||
               (action.vtable==0x4e0180&&(action.action==0x17||action.action==0x44)&&action.kind==6)||
               (action.vtable==0x4e01e0&&action.action==0x28&&action.kind==2)||
               (action.vtable==0x4e0160&&action.kind==7)||
               (action.vtable==0x4e0140&&action.kind==4&&(action.action==0x15||action.action==0x16||action.action==0x39||action.action==0x3d))||
               (action.vtable==0x4e01a0&&action.kind==5&&(action.action==0x2b||action.action==0x39||action.action==0x3d||action.action==0x3e))) {
                action.recipient=capture_queued_actor(key,m.read(entry));
                action.target_token=action.recipient.target_token;
                {
                    RemoteHumanLifecycle event;
                    event.kind=RemoteHumanLifecycle::Kind::typed_action;
                    event.typed_action=action;
                    append_human_lifecycle(std::move(event));
                }
            }
            typed_actions_.push_back(action);
        }
        m.write(msg, 4, 0x4e0840);
        call(m, 0x3c9d60, {msg, 0});
    }
    m.write(dme::kBusy, 1, 0);
    return it->size;
}

std::vector<LanNetCore::RemoteTypedAction> LanNetCore::take_typed_actions() {
    if (pump_.joinable())
        throw std::runtime_error("LAN typed character-action access during background load pump; defer until stop_load_pump");
    std::vector<RemoteTypedAction> out;
    out.swap(typed_actions_);
    std::erase_if(remote_human_lifecycle_,[](const RemoteHumanLifecycle& e){
        return e.kind==RemoteHumanLifecycle::Kind::typed_action;
    });
    return out;
}

void LanNetCore::send_ignition(std::uint32_t target_key, std::uint32_t source_key, std::uint32_t burning) {
    // 00186360 -> 003e60f0: category 2 ID46, action 0x44, ObjectId_Int kind6.
    send_world_packet(0x55a1f8, 0x3e60f0, 20,
                      {{8, 1, 0x44}, {9, 1, 6}, {0xc, 4, source_key}, {0x10, 4, burning}},
                      target_key, 0xffffffffU, 0x40);
}

void LanNetCore::send_object_action(std::uint32_t target_key, std::uint32_t action, std::uint32_t object_id,
                                    std::int32_t anchor, float scalar, bool flag) {
    if (action > 0xff) unhosted(0x3e67c0, "an object action outside the packed action byte");
    // 003e6060: category 2 ID 47, cCharActionMsg_ObjectId_Int_Scalar_Bool.
    send_world_packet(0x55a200, 0x3e6060, 0x1c,
                      {{8, 1, action}, {9, 1, 7}, {0xc, 4, object_id},
                       {0x10, 4, static_cast<std::uint32_t>(anchor)},
                       {0x14, 4, std::bit_cast<std::uint32_t>(scalar)}, {0x18, 1, flag ? 1U : 0U}},
                      target_key, 0xffffffffU, 0x40);
}

bool LanNetCore::send_cancel_action(std::uint32_t target_key, std::int32_t count) {
    if (count < 0 || count > 0xff)
        unhosted(0x3e6690, "a cancel count outside the original unsigned byte");
    auto& m = memory_;
    if (!m.read(dme::kNetworkGame, 1) || !m.read(dme::kInLevel, 1)) return false;
    // 003e6690 sets +20 = 8. 003c9420 sends to the object's owner only;
    // when that owner is local it queues locally, which the caller handles.
    const auto owner = call(m, 0x3fb340, {target_key});
    if (owner == m.read(dme::kLocalSlot, 1)) return false;
    // A missing NetMap owner is not locally delivered by 003c9420's kind-8
    // branch. The synthetic send drops it rather than broadcasting to -1.
    if (owner >= 4) return true;
    send_world_packet(0x55a220, 0x3e6270, 0x10,
                      {{8, 1, 0x28}, {9, 1, 2},
                       {0xc, 4, std::bit_cast<std::uint32_t>(static_cast<float>(count))}},
                      target_key, owner, 0x40);
    return true;  // 003c9420 does not fall back to local delivery on send failure.
}

std::vector<LanNetCore::RemoteAim> LanNetCore::take_remote_aims() {
    std::vector<RemoteAim> out;
    out.swap(remote_aims_);
    std::erase_if(remote_human_lifecycle_,[](const RemoteHumanLifecycle& e){return e.kind==RemoteHumanLifecycle::Kind::controller_aim;});
    return out;
}

std::vector<LanNetCore::RemoteWeapon> LanNetCore::take_remote_weapons() {
    std::vector<RemoteWeapon> out;
    out.swap(remote_weapons_);
    std::erase_if(remote_human_lifecycle_,[](const RemoteHumanLifecycle& e){return e.kind==RemoteHumanLifecycle::Kind::weapon_selection;});
    return out;
}

std::vector<LanNetCore::RemoteHuman> LanNetCore::take_remote_humans() {
    std::vector<RemoteHuman> out;
    out.swap(remote_events_);
    std::erase_if(remote_human_lifecycle_,[](const RemoteHumanLifecycle& e){
        return e.kind==RemoteHumanLifecycle::Kind::created;});
    return out;
}

void LanNetCore::append_human_lifecycle(RemoteHumanLifecycle event) {
    event.queue_order=reserve_actor_message_order();
    remote_human_lifecycle_.push_back(std::move(event));
}

std::vector<LanNetCore::RemoteHumanLifecycle> LanNetCore::take_remote_human_lifecycle() {
    if(pump_.joinable())throw std::runtime_error("LAN remote human lifecycle access during background load pump");
    std::vector<RemoteHumanLifecycle> out;
    out.swap(remote_human_lifecycle_);
    goggles_.clear();super_jumps_.clear();
    player_max_active_npc_counts_.clear();timer_expired_.clear();
    remote_events_.clear();remote_left_.clear();shocks_.clear();item_inventory_.clear();body_tosses_.clear();human_flags_.clear();
    std::erase_if(remote_player_messages_, [](const RemotePlayerMessage& m) { return m.respawn && m.recipient.target_object != 0; });
    std::erase_if(typed_actions_,[](const RemoteTypedAction& a){return a.target_token||a.recipient.target_object;});
    std::erase_if(basic_actions_,[](const RemoteBasicAction& a){return a.target_token!=0||a.recipient.target_object!=0;});
    std::erase_if(remote_deaths_,[](const RemoteDeath& d){return d.recipient.target_object!=0;});
    std::erase_if(weapon_messages_,[](const RemoteWeaponMessage& w){return w.target_object!=0;});
    std::erase_if(remote_weapons_,[](const RemoteWeapon& w){return w.target_token!=0;});
    std::erase_if(remote_aims_,[](const RemoteAim& a){return a.target_token!=0;});
    std::erase_if(remote_actions_,[](const RemoteAction& a){return a.target_token!=0;});
    std::erase_if(remote_moves_,[](const RemoteMove& m){return m.target_token!=0;});
    star_throws_.clear();
    melee_attacks_.clear();
    tasers_.clear();
    grenades_.clear();
    force_holsters_.clear();
    std::erase_if(spec_fx_,[](const RemoteSpecFx& m){return m.remote_human;});
    return out;
}

// PORT-ONLY: 001b8130(human, matrix, -1, 0, health, sp+0x600, 3, loader; $sp+0 the key's address) from 002c6b70.
std::uint32_t LanNetCore::human_constructor_001b8130(LevelLoadMemory& m, const std::vector<std::uint32_t>& a,
                                                      std::uint32_t sp) {
    if (a.size() != 8) unhosted(0x1b8130, "a human constructor without its eight register arguments");
    const auto human = a[0], matrix = a[1];
    const auto key = m.read(m.read(sp));
    const auto controller = call(m, 0x36b180, {0, 0x200, 0, 0});
    m.write(human, 4, kHumanVtable);
    pointer_list_construct_00139070(m,human+0x20);
    m.write(human + 4, 4, 0xbebaafdeU); // original base construction: live target for 003c8de0
    m.write(human + 0xc, 4, key);  // the base constructors' +0xc: the key (001b2e90 takes the client from it)
    m.write(human + 0x10, 4, key);  // 132ln5h14c: +0x10 too (003c9420's 003fb020 / 003fb340 key, as the NPC blocks')
    m.write(human + 0x50, 4, kRemoteComponent);
    m.write(human + 0x58, 4, controller);
    m.write(controller, 4, kRemoteControllerVtable);
    // 132ln5h: the inventory (0x84 = 6: nothing held; the six slots empty). The network block +0x3584 is the remote
    // human's cNetHuman data, linked by 00185970 below (002c6b70) or by 002d1f00 when the object arrives later.
    const auto inventory = call(m, 0x36b180, {0, 0x100, 0, 0});
    // 00144dc0: all eight slots and both selection bytes are initialized.
    // This raw projection can receive messages before the first native snapshot.
    for(std::uint32_t k=0;k<8;++k){
        m.write(inventory+4+k*16,1,weapon_holster_point(static_cast<std::uint8_t>(k))<8?1:0);
        m.write(inventory+8+k*16,4,0xffffffffU);
        m.write(inventory+12+k*16,4,0);m.write(inventory+16+k*16,4,0);
    }
    m.write(inventory+0x84,1,6);m.write(inventory+0x85,1,6);
    m.write(inventory+0x88,4,human);m.write(inventory+0x8c,4,0);
    m.write(inventory+0x90,4,0);m.write(inventory+0x94,4,0xffffffffU);
    for(const auto offset:{0x98U,0x99U,0xa0U,0xa8U,0xa9U,0xecU,0xedU,0xeeU,0xefU,0xf0U})m.write(inventory+offset,1,0);
    for(const auto offset:{0xa4U,0xacU,0xb0U,0xbcU,0xc0U,0xc4U,0xc8U,0xccU,0xd0U,0xd4U,0xd8U})m.write(inventory+offset,4,0);
    m.write(inventory+0xb4,4,std::bit_cast<std::uint32_t>(10000.0F));
    m.write(inventory+0xb8,4,std::bit_cast<std::uint32_t>(10000.0F));
    m.write(inventory+0xe8,4,std::bit_cast<std::uint32_t>(180.0F));
    // Role3 has a held-object switch gate and default item 0x67 in slot7.
    // Only the gate/owner prefix is projected here; native play owns the taser.
    const auto held=call(m,0x36b180,{0,0x10,0,0});
    m.write(held,4,0);m.write(held+4,4,human);m.write(held+8,4,0);
    m.write(inventory,4,held);m.write(inventory+7*16+8,4,weapon_default_item);
    m.write(human + 0x3524, 4, inventory);
    m.write(human + 0x3584, 4, 0);
    m.write(human + 0x2c, 1, 1);  // the root bytes 002d83c0 checks of a target: active, eligible, not dead
    m.write(human + 0x2d, 1, 1);
    m.write(human + 0x2e, 1, 0);
    remote_keys_.emplace_back(key, human);
    shock_target_tokens_[key]=++next_shock_target_token_;
    remote_human_tokens_by_address_[human]=shock_target_tokens_.at(key);
    RemoteHuman event;
    event.client = remote_client_;
    event.key = key;
    event.human = human;
    event.token = shock_target_tokens_.at(key);
    for (std::uint32_t k = 0; k < 16; ++k) event.matrix[k] = std::bit_cast<float>(m.read(matrix + 4 * k));
    remote_positions_[human] = {event.matrix[12], event.matrix[13], event.matrix[14]};  // 132ln5h11, PORT-ONLY
    event.health = static_cast<std::int32_t>(a[4]);
    // 132ln5h6: the descriptor (+0x18 of the stack arguments: 002c6b70's sp + 0x160, which 00406ec0 filled).
    if (const auto descriptor = m.read(sp + 0x18); descriptor && part_cache_) {
        AgentPacking packing{};
        for (std::uint32_t k = 0; k < packing.size(); ++k) packing[k] = static_cast<std::uint8_t>(m.read(descriptor + k, 1));
        event.packing = packing;
    }
    remote_events_.push_back(event);
    RemoteHumanLifecycle lifecycle;
    lifecycle.kind=RemoteHumanLifecycle::Kind::created;
    lifecycle.created=event;
    append_human_lifecycle(std::move(lifecycle));
    ++remote_created_;
    char text[160];
    std::snprintf(text, sizeof text, "002c6b70: remote human key %08x from client %u at (%.2f %.2f %.2f) health %d", key,
                  static_cast<unsigned>(remote_client_), event.matrix[12], event.matrix[13], event.matrix[14], event.health);
    log_.push_back(text);
    return human;
}

void LanNetCore::run_thread() {
    if (!thread_ || thread_->exited()) unhosted(0x10e010, "the DME thread is not running");
    if (running_) unhosted(0x10e010, "the DME thread woken from itself");
    running_ = true;
    sleeping_ = false;
    ++thread_runs_;
    const auto main_sp = sp_;
    sp_ = kThreadStack;
    const bool sleeps = thread_->resume(memory_, *this);
    // ExitDeleteThread removes the kernel object. A later 0042a770 (World_Teardown) may create another one.
    if (!sleeps && thread_->exited()) thread_.reset();
    sp_ = main_sp;
    running_ = false;
    sleeping_ = sleeps;
}

std::uint32_t LanNetCore::kernel(std::uint32_t address, const std::vector<std::uint32_t>& a) {
    const auto arg = [&](std::size_t i) { return i < a.size() ? a[i] : 0U; };
    switch (address) {
    case 0x10cff0:  // ChangeThreadPriority (thread 0: the calling thread, the main one here)
        if (arg(0) == 0) main_priority_ = arg(1);
        else if (arg(0) == kDmeThreadId) dme_priority_ = arg(1);
        else unhosted(address, "ChangeThreadPriority of an unknown thread");
        return 0;
    case 0x10cf60:  // CreateThread
        if (thread_) unhosted(address, "a second DME thread");
        if (memory_.read(arg(0) + 4) != dme::kThreadEntry) unhosted(address, "a thread entry other than 004295e0");
        thread_ = std::make_unique<DmeThreadBody>();
        dme_priority_ = memory_.read(arg(0) + 0x14);
        return kDmeThreadId;
    case 0x10cf80:  // StartThread: the new thread outranks the main thread and runs at once
        if (arg(0) != kDmeThreadId || !thread_) unhosted(address, "StartThread of an unknown thread");
        if (dme_priority_ >= main_priority_) unhosted(address, "a DME thread that does not outrank the main thread");
        run_thread();
        return 0;
    case 0x10d060: {  // ReferThreadStatus: the code reads the current priority (+0x18)
        std::uint32_t priority = 0;
        if (arg(0) == 0) priority = main_priority_;
        else if (arg(0) == kDmeThreadId && thread_) priority = dme_priority_;
        else unhosted(address, "ReferThreadStatus of an unknown thread");
        memory_.write(arg(1) + 0x18, 4, priority);
        return 0;
    }
    case 0x10e010:  // iWakeupThread
        if (arg(0) != kDmeThreadId) unhosted(address, "iWakeupThread of an unknown thread");
        if (sleeping_) run_thread();
        return kDmeThreadId;
    case 0x10e1c0:  // DelayThread: the woken DME thread has run already
        return 0;
    case 0x10d080:  // SleepThread: the body yields after this call (DmeThreadBody)
    case 0x1161f8:  // EI
    case 0x1161a0:  // DI
        return 0;
    case 0x10cfa0:  // ExitDeleteThread
        return 0;
    case 0x10ce40:  // AddIntcHandler(9, 004292b0, 0)
        if (arg(0) != 9 || arg(1) != dme::kTimerInterrupt) unhosted(address, "an interrupt handler other than TIM0's");
        return 1;
    case 0x10dca8:  // EnableIntc(9)
    case 0x10dc40:  // DisableIntc(9) (0016a0a0's heap guard; the timer events come only from advance_timer)
        return 0;
    default:
        unhosted(address, "an EE kernel call");
    }
}

std::uint32_t LanNetCore::game_alloc(std::uint32_t size) {
    const std::uint32_t need = std::max<std::uint32_t>(16, (size + 15) & ~15U);
    for (auto it = game_free_.begin(); it != game_free_.end(); ++it) {
        if (it->second < need) continue;
        const auto block = it->first, left = it->second - need;
        game_free_.erase(it);
        if (left) game_free_.emplace(block + need, left);
        game_live_.emplace(block, need);
        return block;
    }
    const auto block = game_heap_;
    if (block + need > kGameHeapEnd) unhosted(0x36b180, "the port's game heap arena is full");
    game_heap_ = block + need;
    game_live_.emplace(block, need);
    return block;
}

void LanNetCore::game_free(std::uint32_t block) {
    if (block == 0) return;
    const auto live = game_live_.find(block);
    if (live == game_live_.end()) unhosted(0x36b130, "a free of a block the game heap did not hand out (" + hex8(block) + ")");
    auto at = block;
    auto size = live->second;
    game_live_.erase(live);
    // Merge with the free neighbours, then give a block at the top back to the unused end.
    auto next = game_free_.find(at + size);
    if (next != game_free_.end()) {
        size += next->second;
        game_free_.erase(next);
    }
    auto prev = game_free_.lower_bound(at);
    if (prev != game_free_.begin()) {
        --prev;
        if (prev->first + prev->second == at) {
            at = prev->first;
            size += prev->second;
            game_free_.erase(prev);
        }
    }
    if (at + size == game_heap_) game_heap_ = at;
    else game_free_.emplace(at, size);
}

std::uint32_t LanNetCore::call(LevelLoadMemory& m, std::uint32_t address, std::initializer_list<std::uint32_t> list) {
    const std::vector<std::uint32_t> a(list);
    const auto arg = [&](std::size_t i) { return i < a.size() ? a[i] : 0U; };
    switch (address) {
    case 0x165bc0: { Frame f(sp_); net_start_00165bc0(m, *this); return 0; }
    case 0x3fb250: { Frame f(sp_); net_register_all_003fb250(m, *this); return 0; }
    case 0x42af00: { Frame f(sp_); dme_init_0042af00(m, *this, f.caller); return 0; }
    // PORT-ONLY stand-ins for what the DME init reaches below the library (research/NET_INLEVEL.md section 4.3):
    case 0x3a6710: return 0;  // the IRX module loader (00165bc0's 003a6710(1)): a LAN game loads no IOP modules
    case 0x2caa70: {          // the game's allocator 002ea4f0 hands the DME: a bump arena, 16-byte aligned
        const auto p = heap_;
        heap_ = (p + arg(0) + 15) & ~15U;
        if (heap_ > kHeapEnd) unhosted(address, "the port's DME allocation arena is full");
        return p;
    }
    case 0x2ca9b0: return 0;  // its free (002dd328 from the object deletes 002dea68): the bump arena keeps the block
    case 0x3021d0: case 0x302260: case 0x3023d8: case 0x302218:  // the library lock (EE semaphores): one thread at a time here
    case 0x302088:  // the IOP-side RPC bind of the network stack
    case 0x2fb788:  // the network stack's start (the DME key, none in LAN)
    case 0x2fc088:  // the local address text (0x0058808c stays empty: LanTransport has the addresses)
        return 0;
    case 0x3060c0:  // the network stack's clock into *a0 (0: LanDme keeps the clocks)
        m.write(arg(0), 4, 0);
        return 0;
    case 0x429d30: { Frame f(sp_); return dme_update_00429d30(m, *this, f.caller); }
    case 0x42a770: { Frame f(sp_); return dme_thread_start_0042a770(m, *this, f.caller); }
    case 0x42a1b0: { Frame f(sp_); dme_stop_thread_and_sync_0042a1b0(m, *this, f.caller); return 0; }
    case 0x42a680: {  // 0042a680 stops the update thread without 0042a1b0's session barrier.
        Frame f(sp_);
        const auto status = f.caller - 0xe0;
        call(m, 0x10d060, {m.read(dme::kThreadId), status + 0x60});
        call(m, 0x10d060, {m.read(dme::kMainThread), status + 0x30});
        if (static_cast<std::int32_t>(m.read(status + 0x78)) <=
            static_cast<std::int32_t>(m.read(status + 0x48)))
            call(m, 0x10cff0, {m.read(dme::kThreadId), 0});
        m.write(dme::kThreadStop, 1, 1);
        const auto woken = call(m, 0x10e010, {m.read(dme::kThreadId)});
        call(m, 0x10e1c0, {10});
        if (woken == m.read(dme::kThreadId)) {
            while (!m.read(dme::kThreadDone, 1)) call(m, 0x10e1c0, {10});
        }
        m.write(dme::kThreadStop, 1, 0);
        m.write(dme::kThreadStarted, 1, 0);
        m.write(dme::kThreadWake, 4, 0);
        m.write(dme::kThreadDone, 1, 0);
        m.write(dme::kIntcInstalled, 1, 0);
        return 0;
    }
    case 0x42df20: net_object_delete_0042df20(m, *this, arg(0)); return 0;
    case 0x42e6d0: net_objects_reset_0042e6d0(m, *this); return 0;
    case 0x3e56f0: {  // cCharActionMsg_DestinationParams_ClearPrevMsg
        const auto last = m.read(0x55a228);
        if (!last) return 0;
        if (m.read(last) != 0x4e0100 || !game_live_.contains(last))
            unhosted(address, "a previous locomotion message outside the game heap or of another class");
        call(m, m.read(m.read(last) + 8), {last, 0xffffffffU});
        call(m, 0x36b130, {0, last, 0x4bdd08, 0x37b});
        m.write(0x55a228, 4, 0);
        return 0;
    }
    case 0x42b2d0: {  // cDME_Restart: the library object's release is a separate, guarded service below.
        m.write(0x5721d0, 1, 0);
        m.write(0x5723f8, 1, 0);
        m.write(0x572408, 1, 1);
        m.write(0x572400, 1, 0);
        m.write(0x497540, 1, 0);
        const auto result = call(m, 0x2ec340, {});
        m.write(0x5721b8, 1, 1);
        return result;
    }
    case 0x2ec340: {  // NetFreeAllObjects / NetIFreeAllObjects (002df8e8).
        if (m.read(0x48c4d7, 1) != 1) return 0x11;
        if (m.read(0x48c4dc, 1) != 1) return 0x2b;
        // Preflight all live handles: 002dea68 invokes the registered remove callback before deleting an
        // object's buffers. Any other remove callback is unhosted, so none of the earlier handles may be freed when
        // one is present (002128a0 hosted since 134lt5; the lift classes' 00210780 / 00212040 since 2026-12-03).

        for (std::uint32_t i = 0; i < 0x1000; ++i) {
            if (m.read(0x58c178 + i, 1) != 2) continue;
            const auto obj = m.read(0x5880b0 + 4 * i);
            if (!obj || m.read(0x48c450) >= 4)
                unhosted(address, "a live handle without an object in the current DME world");
            const auto cls = m.read(obj, 1);
            if (cls >= 16) unhosted(address, "a live object with an unregistered class");
            const auto cb = m.read(0x58c138 + 4 * cls);
            if (cb && cb != 0x2d1d50 && cb != 0x16a450 && cb != 0x438c20 && cb != 0x4321d0 &&
                cb != 0x4375d0 && cb != 0x2c7b20 && cb != 0x2128a0 &&  // 134lt5: NetPathedGobj's 002128a0 is hosted
                cb != 0x210780 && cb != 0x212040)

                unhosted(address, "a live object's unhosted remove callback 0x" + hex8(cb));
        }
        if (call(m, 0x302260, {0x5253f0, 0})) return 0x2b;  // rt_mutex_lock
        for (std::uint32_t i = 0; i < 0x1000; ++i)
            if (m.read(0x58c178 + i, 1) == 2) call(m, 0x2dea68, {i});
        for (std::uint32_t i = 0; i < 0x1000; ++i) m.write(0x58c178 + i, 1, 0);
        if (call(m, 0x3023d8, {0x5253f0, 0})) return 0x2b;  // rt_mutex_unlock
        return 0;
    }
    case 0x44e340:
        if (arg(0) != kLobbySession) unhosted(address, "a lobby other than LanSession's");
        if (!lobby_exit_) unhosted(address, "SFOLobby_ExitGame has no caller lobby-exit service");
        lobby_exit_();
        return 0;
    case 0x2c7b20: return 0;  // tNetGenerator_NetGeneratorDeleteCallback is empty in the original.
    case 0x437bf0: dme_voice_end_00437bf0(m, *this); return 0;
    case 0x42b230: dme_session_reset_0042b230(m); return 0;
    case 0x42b1f0: dme_session_end_0042b1f0(m, *this); return 0;
    case 0x3fbcd0: { Frame f(sp_); net_objects_clear_003fbcd0(m, *this, f.caller); return 0; }
    case 0x42b0c0: {
        Frame f(sp_);
        dme_level_net_start_0042b0c0(m, *this);
        // The hosted object list is empty. Supply its authored humans in their
        // construction order: retail invokes virtual +fc only AFTER setting D0.
        // NPCInfo Add already ran in 001b5fe0; do not repeat it here.
        for (const auto key : early_authored_order_) {
            if (authored_netmap_registered_.contains(key)) continue;
            call(m, 0x1856d0, {npc_block(key)});
            authored_netmap_registered_.insert(key);
            named_npc_registered_.insert(key);
        }
        return 0;
    }
    case 0x42b1a0: { Frame f(sp_); return dme_clock_0042b1a0(m, *this, arg(0), f.caller); }
    case 0x3fac40: { Frame f(sp_); dme_send_network_data_003fac40(m, *this, arg(0)); return 0; }
    case 0x43a810: { Frame f(sp_); dme_geninfo_update_0043a810(m, *this, f.caller); return 0; }
    case 0x436c00: { Frame f(sp_); return npc_info_update_00436c00(m, *this, arg(0)); }
    case 0x436380: { Frame f(sp_); npc_info_clear_00436380(m, *this, arg(0)); return 0; }
    case 0x4355d0: { Frame f(sp_); npc_info_objects_004355d0(m, *this, arg(0)); return 0; }
    case 0x433a60: { Frame f(sp_); npc_info_objects_create_00433a60(m, *this, f.caller); return 0; }
    case 0x434740: { Frame f(sp_); npc_info_send_timers_00434740(m, *this); return 0; }
    case 0x4352c0: { Frame f(sp_); npc_info_send_changed_004352c0(m, *this, f.caller); return 0; }
    case 0x436ba0: { Frame f(sp_); return npc_info_release_00436ba0(m, *this, arg(0), arg(1)); }
    case 0x128f58: { // strcat: append through the terminating byte, return destination.
        auto end=arg(0);while(m.read(end,1))++end;
        for(std::uint32_t i=0;;++i){const auto byte=m.read(arg(1)+i,1);m.write(end+i,1,byte);if(!byte)break;}
        return arg(0);
    }
    case 0x129a70: {  // strncpy
        bool ended = false;
        for (std::uint32_t k = 0; k < arg(2); ++k) {
            const auto b = ended ? 0U : m.read(arg(1) + k, 1);
            if (b == 0) ended = true;
            m.write(arg(0) + k, 1, b);
        }
        return arg(0);
    }
    case 0x127358:
    case 0x10f388: {
        std::string line = "printf " + hex8(arg(0));
        for (std::size_t k = 1; k < a.size(); ++k) line += " " + hex8(a[k]);
        log_.push_back(line);
        return 0;
    }
    case 0x16a970: { Frame f(sp_); run_team_setup(m, *this); return 0; }
    case 0x16aa80: { Frame f(sp_); run_team_teardown(m, *this); return 0; }
    case 0x16a0a0: { Frame f(sp_); team_data_object_0016a0a0(m, *this, f.caller); return 0; }
    case 0x36b180:  // PORT-ONLY: the game heap (0036b180(0, size, file, line)), 16-byte aligned blocks
        return game_alloc(arg(1));
    case 0x36b130:  // PORT-ONLY: the game heap's free (0036b130(0, block, file, line))
        ++game_frees_;
        game_free(arg(1));
        return 0;
    case 0x100740:
        ++game_frees_;
        game_free(arg(0));
        return 0;
    case 0x3caca0:
        return dispatch_system_children(m,arg(0),arg(1),[&](auto handler,auto child,auto message){
            return call(m,handler,{child,message});
        });
    case 0x3cb210: return 0; // cSystem::HandleMessage, including a destroyed human
    case 0x3cb4b0: return object_base_construct_003cb4b0(m, arg(0), arg(1));
    case 0x3cb090: return system_container_construct_003cb090(m, arg(0), arg(1));
    case 0x3caa50: { Frame f(sp_, 0x50); return system_container_find_003caa50(m, *this, arg(0), arg(1), f.caller); }
    case 0x3cab50: { Frame f(sp_, 0x60); return system_container_remove_003cab50(m, *this, arg(0), arg(1), f.caller); }
    case 0x3cac40: { Frame f(sp_, 0x20); return system_container_add_003cac40(m, *this, arg(0), arg(1), f.caller); }
    case 0x3cf0e0: return gobj_base_construct_003cf0e0(m, arg(0), arg(1), arg(2), arg(3));
    case 0x36fcf0: { Frame f(sp_, 0x30); return xform_node_construct_0036fcf0(m, *this, arg(0), arg(1)); }
    case 0x36fda0: { Frame f(sp_, 0x30); return xform_node_construct_0036fda0(m, *this, arg(0)); }
    case 0x36fcd0: return object_vector_construct_001c29f0(m, arg(0));
    case 0x3cdff0: { Frame f(sp_, 0x60); gobj_create_xform_003cdff0(m, *this, arg(0), arg(1), arg(2)); return 0; }
    case 0x131c10: xform_basic_set_matrix_00131c10(m, arg(0), arg(1)); return 0;
    case 0x36fc80: { Frame f(sp_, 0x20); return xform_base_destroy_0036fc80(m, *this, arg(0), arg(1)); }
    case 0x36f190: return 0;
    case 0x36ecd0: return arg(0);
    case 0x36f920: { Frame f(sp_, 0xa0); xform_node_set_matrix_0036f920(m, *this, arg(0), arg(1)); return 0; }
    case 0x36ecf0: { Frame f(sp_, 0x20); xform_node_refresh_0036ecf0(m, arg(0)); return 0; }
    case 0x3cb330: { Frame f(sp_, 0x60); return object_base_destroy_003cb330(m, *this, arg(0), arg(1)); }
    case 0x3ea630: { Frame f(sp_, 0x30); return aim_base_construct_003ea630(m, arg(0)); }
    case 0x3ea5b0: { Frame f(sp_, 0x30); return aim_base_destroy_003ea5b0(m, *this, arg(0), arg(1)); }
    case 0x3ccf20: m.write(arg(0) + 0x30, 4, arg(1)); return 0;
    case 0x2301e0: { Frame f(sp_, 0x30); return aim_component_destroy_002301e0(m, *this, arg(0), arg(1)); }
    case 0x16f550: { Frame f(sp_, 0x30); return ai_base_destroy_0016f550(m, *this, arg(0), arg(1)); }
    case 0x16f5b0: { Frame f(sp_, 0x40); return construct_ai_base(m, *this, arg(0), arg(1)); }
    case 0x16f490: ai_set_team_0016f490(m, arg(0), arg(1)); return 0;
    case 0x15b800: return m.read(arg(0) + 0x54);
    case 0x2d5ea0: return remote_npc_team_002d5ea0(m, arg(0));
    case 0x163c50: { Frame f(sp_, 0x90); npc_route_requests_clear_00163c50(m, *this, arg(0), arg(1), f.caller); return 0; }
    case 0x164620: { Frame f(sp_, 0x20); return path_system_construct_00164620(m, *this, arg(0), f.caller); }
    case 0x1644b0: { Frame f(sp_, 0x70); path_system_init_001644b0(m, *this, arg(0), f.caller); return 0; }
    case 0x164330: { Frame f(sp_, 0x50); path_system_clear_00164330(m, *this, arg(0), f.caller); return 0; }
    case 0x16f4d0: { Frame f(sp_, 0x10); ai_system_clear_0016f4d0(m, *this, f.caller); return 0; }
    case 0x16f510: { Frame f(sp_, 0x10); ai_system_init_0016f510(m, *this, f.caller); return 0; }
    case 0x1651f0: path_box_vector_clear_001651f0(m, arg(0)); return 0;
    case 0x164850: { Frame f(sp_, 0x50); return path_box_vector_destroy_00164850(m, *this, arg(0), arg(1), f.caller); }
    case 0x1642b0: { Frame f(sp_, 0x20); npc_route_request_recycle_001642b0(m, *this, arg(0), arg(1), f.caller); return 0; }
    case 0x16dc60: { Frame f(sp_, 0x60); npc_awareness_clear_0016dc60(m, *this, arg(0), f.caller); return 0; }
    case 0x16dfd0: { Frame f(sp_, 0x30); return npc_awareness_destroy_0016dfd0(m, *this, arg(0), arg(1)); }
    case 0x14ab80: case 0x15f750: case 0x13b160: case 0x16bb80: m.write(arg(0), 4, arg(1) + 4); return 0;
    case 0x14abc0: case 0x14ab70: case 0x15af40: case 0x15af30:
    case 0x15f760: case 0x3cab20: case 0x3cab40: case 0x16bb90: m.write(arg(0), 4, m.read(arg(1))); return arg(0);
    case 0x15f770: case 0x3cab30: case 0x16bba0: m.write(arg(0), 4, m.read(arg(1) + 8)); return 0;
    case 0x161840: return npc_path_construct_00161840(m, arg(0), arg(1), arg(2), arg(3));
    case 0x15ad70: { Frame f(sp_, 0x60); npc_active_list_remove_0015ad70(m, *this, arg(0), f.caller); return 0; }
    case 0x160e60: { Frame f(sp_, 0x40); npc_path_deactivate_00160e60(m, *this, arg(0)); return 0; }
    case 0x161720: { Frame f(sp_, 0x50); return npc_route_destroy_00161720(m, *this, arg(0), arg(1)); }
    case 0x161680: { Frame f(sp_, 0x50); return npc_path_destroy_00161680(m, *this, arg(0), arg(1), f.caller); }
    case 0x3cc950: { Frame f(sp_, 0x10); return gobj_team_003cc950(m, *this, arg(0)); }
    case 0x2d7c80: { Frame f(sp_, 0x30); return remote_controller_team_002d7c80(m, *this, arg(0)); }
    case 0x2d8570: { Frame f(sp_, 0x30); return remote_controller_destroy_002d8570(m, *this, arg(0), arg(1)); }
    case 0x2300d0: { Frame f(sp_, 0x50); bind_game_controller(m, *this, arg(0), arg(1)); return 0; }
    case 0x3cb4f0: { Frame f(sp_, 0x10); object_delete_callback_003cb4f0(m, *this, arg(0)); return 0; }
    case 0x15bb80:
    case 0x139060: return pointer_list_temporary_node_00139060(arg(0));
    case 0x15bb90:
    case 0x139070: return pointer_list_construct_00139070(m, arg(0));
    case 0x135b90: case 0x15d200:
    case 0x135c90: { Frame f(sp_, 0x40); return pointer_list_destroy_00135c90(m, *this, arg(0), arg(1), f.caller); }
    case 0x15d170: { Frame f(sp_, 0x30); return path_system_destroy_0015d170(m, *this, arg(0), arg(1), f.caller); }
    case 0x135ad0: { Frame f(sp_, 0x30); return los_manager_destroy_00135ad0(m, *this, arg(0), arg(1), f.caller); }
    case 0x135e70: { Frame f(sp_, 0x120); return los_manager_construct_00135e70(m, *this, arg(0), arg(1), f.caller); }
    case 0x136020: { Frame f(sp_, 0x20); return los_request_vector_construct_00136020(m, *this, arg(0), arg(1), arg(2), f.caller); }
    case 0x136060: return los_result_construct_00136060(m, arg(0));
    case 0x136080: return los_zero_vector_00136080(m);
    case 0x139bd0: { Frame f(sp_, 0x80); los_request_vector_init_00139bd0(m, *this, arg(0), arg(1), arg(2), f.caller); return 0; }
    case 0x139bc0: return arg(1);
    case 0x139d30: { Frame f(sp_, 0x40); return los_request_construct_00139d30(m, *this, arg(0), arg(1), f.caller); }
    case 0x139b00: { Frame f(sp_, 0x30); return los_collision_face_construct_00139b00(m, *this, arg(0), arg(1), f.caller); }
    // Static collision resources (00136200 / 001360d0 / 00135020) and the LOS provider's vtable +8 (00134e00).
    case 0x136200: { Frame f(sp_, 0x40); los_request_init_statics_00136200(m, *this, arg(0), f.caller); return 0; }
    case 0x136540: { Frame f(sp_, 0x40); return los_provider_base_construct_00136540(m, *this, arg(0), arg(1), f.caller); }
    case 0x1365c0: case 0x1361e0:
    case 0x1365e0: case 0x1366f0:  // the same three-word zero leaf (ASM; migration_stage1_20261203 controls)
        return object_vector_construct_001c29f0(m, arg(0));
    case 0x1365b0: return call(m, 0x1396d0, {arg(0), arg(1)});  // tail jump
    case 0x1364b0: { Frame f(sp_, 0x10); return los_region_tracker_construct_001364b0(m, arg(0), f.caller); }
    case 0x1360d0: { Frame f(sp_, 0x40); collision_box_init_statics_001360d0(m, *this, arg(0), f.caller); return 0; }
    case 0x1361c0: return call(m, 0x139920, {arg(0), arg(1)});  // tail jump
    case 0x139920: { Frame f(sp_, 0x70); collision_face_vector_reserve_00139920(m, *this, arg(0), arg(1), f.caller); return 0; }
    case 0x139ac0: collision_face_vector_swap_00139ac0(m, arg(0), arg(1)); return 0;
    case 0x139df0: { Frame f(sp_, 0x50); return collision_face_vector_destroy_00139df0(m, *this, arg(0), arg(1), f.caller); }
    case 0x13b260: m.write(arg(0) + 4, 4, 0); return 0;
    case 0x135020: { Frame f(sp_, 0x30); collision_box_uninit_statics_00135020(m, *this, f.caller); return 0; }
    case 0x134e00: { Frame f(sp_, 0x30); return los_provider_destroy_00134e00(m, *this, arg(0), arg(1), f.caller); }
    case 0x134fd0: { Frame f(sp_, 0x20); return los_provider_flag_destroy_00134fd0(m, *this, arg(0), arg(1), f.caller); }
    case 0x1384e0: { Frame f(sp_, 0x30); return los_system_destroy_001384e0(m, *this, arg(0), arg(1), f.caller); }
    case 0x135f50: { Frame f(sp_, 0x30); return los_list_destroy_00135f50(m, *this, arg(0), arg(1), f.caller); }
    case 0x135fb0: { Frame f(sp_, 0x30); return los_vector_destroy_00135fb0(m, *this, arg(0), arg(1), f.caller); }
    case 0x13a130: { Frame f(sp_, 0x30); return los_request_vector_destroy_0013a130(m, *this, arg(0), arg(1), f.caller); }
    case 0x13a1b0: { Frame f(sp_, 0x70); los_request_release_0013a1b0(m, *this, arg(0), arg(1), arg(2), arg(3), arg(4), f.caller); return 0; }
    case 0x13b430: los_request_vector_clear_0013b430(m, arg(0)); return 0;
    case 0x158b10: { Frame f(sp_, 0x20); return npc_active_slot_construct_00158b10(m, *this, arg(0), f.caller); }
    case 0x158980: { Frame f(sp_, 0x30); npc_active_slot_init_00158980(m, *this, arg(0), f.caller); return 0; }
    case 0x158b40: { Frame f(sp_, 0x40); return look_list_destroy_00158b40(m, *this, arg(0), arg(1), f.caller); }
    case 0x15bd60: { Frame f(sp_, 0x30); return npc_active_slot_destroy_0015bd60(m, *this, arg(0), arg(1), f.caller); }
    case 0x100440: { Frame f(sp_, 0x50); destroy_array_00100440(m, *this, arg(0), arg(1), arg(2), arg(3), f.caller); return 0; }
    case 0x15bd40: npc_active_slot_array_destroy_0015bd40(m, *this, sp_); return 0;
    case 0x1589d0: { Frame f(sp_, 0x40); npc_system_clear_001589d0(m, *this, f.caller); return 0; }
    case 0x158a80: { Frame f(sp_, 0x10); npc_system_init_00158a80(m, *this, f.caller); return 0; }
    case 0x16e040:
    case 0x3ea2e0: { Frame f(sp_, 0x30); return callback_list_destroy_003ea2e0(m, *this, arg(0), arg(1), f.caller); }
    case 0x4d6880: { Frame f(sp_, 0x10); callback_static_init_004d6880(m, *this, f.caller); return 0; }
    case 0x3cb230: {
        if(remote_delete_host_){
            const auto remote=remote_human_tokens_by_address_.find(arg(0));
            if(remote!=remote_human_tokens_by_address_.end()){
                const auto count=m.read(0x55a2e0);
                Frame f(sp_,0x50);
                object_schedule_delete_003cb230(m,*this,arg(0),std::bit_cast<float>(arg(1)),f.caller);
                if(m.read(0x55a2e0)>count){
                    const auto event=m.read(m.read(0x55a2e4)+8);
                    scheduled_remote_deletes_[event]={arg(0),remote->second};
                }
                return 0;
            }
        }
        // Synthetic figures are retired by play. Constructed original worlds
        // admit raw timers, requiring explicit two-clock pumping and flush.
        if (original_object_scopes_.contains(m.read(0x571740))) {
            Frame f(sp_, 0x50);
            object_schedule_delete_003cb230(m, *this, arg(0), std::bit_cast<float>(arg(1)), f.caller);
        }
        return 0;
    }
    case 0x3cb530: {
        scheduled_remote_deletes_.erase(arg(0));
        Frame f(sp_, 0x20); return object_delete_timer_destroy_003cb530(m, *this, arg(0), arg(1));
    }
    case 0x3cb590: return object_delete_timer_references_003cb590(m, arg(0), arg(1));
    case 0x13b180: callback_list_begin_0013b180(m, arg(0), arg(1)); return 0;
    case 0x3e9e10: callback_list_begin_003e9e10(m, arg(0), arg(1)); return 0;
    case 0x3e9df0: callback_list_end_003e9df0(m, arg(0), arg(1)); return 0;
    case 0x3e9e00: return callback_iterator_copy_003e9e00(m, arg(0), arg(1));
    case 0x3e9e20: return callback_iterator_copy_003e9e20(m, arg(0), arg(1));
    case 0x138ea0: { Frame f(sp_, 0x90); callback_list_insert_00138ea0(m, *this, arg(0), arg(1), arg(2), arg(3), f.caller); return 0; }
    case 0x138c60: { Frame f(sp_, 0x70); callback_list_erase_00138c60(m, *this, arg(0), arg(1), arg(2), arg(3)); return 0; }
    case 0x15b860: { Frame f(sp_, 0x70); look_list_erase_0015b860(m, *this, arg(0), arg(1), arg(2), arg(3)); return 0; }
    case 0x138da0: { Frame f(sp_, 0x60); pointer_list_erase_one_00138da0(m, *this, arg(0), arg(1), arg(2)); return 0; }
    case 0x138ab0: { Frame f(sp_, 0x60); callback_list_remove_00138ab0(m, *this, arg(0), arg(1), f.caller); return 0; }
    case 0x164150:
    case 0x3cac70: case 0x3ea2b0: { Frame f(sp_, 0x20); callback_list_push_back_003ea2b0(m, *this, arg(0), arg(1), f.caller); return 0; }
    case 0x3ea1d0: { Frame f(sp_, 0x30); callback_enqueue_003ea1d0(m, *this, arg(0), f.caller); return 0; }
    case 0x3ea0e0: { Frame f(sp_, 0x40); callback_remove_003ea0e0(m, *this, arg(0), f.caller); return 0; }
    case 0x3e9e30: { Frame f(sp_, 0x80); callback_process_003e9e30(m, *this, arg(0), arg(1), f.caller); return 0; }
    case 0x3e9c20: { Frame f(sp_, 0x60); callback_flush_003e9c20(m, *this, f.caller); return 0; }
    case 0x40bf50: {
        if(const auto pending=scheduled_remote_deletes_.find(m.read(0x55a2f0));
           pending!=scheduled_remote_deletes_.end()&&pending->second.first==arg(0)){
            const auto token=pending->second.second;
            if(!remote_delete_host_)unhosted(address,"synthetic remote delete without native lifetime host");
            remote_delete_host_(arg(0),token);
            return 0;
        }
        if (!original_object_scopes_.contains(m.read(0x571740)))
            unhosted(address, "DeleteNow requires a constructed raw root, not the synthetic character registry");
        Frame f(sp_, 0x50); object_delete_now_0040bf50(m, *this, arg(0), f.caller); return 0;
    }
    case 0x40bed0: { Frame f(sp_, 0x10); local_player_set_0040bed0(m, arg(0)); return 0; }
    case 0x12f2b0: return object_id_address_0012f2b0(arg(0));
    case 0x40c1e0: return object_id_vector_data_0040c1e0(arg(0));
    case 0x40c0e0: return object_id_iterator_ne_0040c0e0(m, arg(0), arg(1));
    case 0x40c100: object_id_vector_end_0040c100(m, arg(0), arg(1)); return 0;
    case 0x40c120: object_id_vector_find_0040c120(m, *this, arg(0), arg(1), arg(2)); return 0;
    case 0x40c080:
        if (original_object_scopes_.contains(arg(0))) {
            Frame f(sp_, 0x20); return object_scope_lookup_0040c080(m, *this, arg(0), arg(1));
        }
        return object_scope_lookup_0040c080(m, *this, arg(0), arg(1));
    case 0x40ca40: object_registry_find_0040ca40(m, arg(0), arg(1), arg(2)); return 0;
    case 0x40c990: object_set_scope_0040c990(m, arg(0), arg(1)); return 0;
    case 0x40ca20: return object_root_scope_0040ca20(m);
    case 0x40ca30: return object_world_scope_0040ca30(m);
    case 0x40c2d0: { Frame f(sp_, 0x30); object_manager_initialize_0040c2d0(m, *this, f.caller); return 0; }
    case 0x40c240:
    case 0x40c480:
    case 0x40c940:
    case 0x40c9d0:
    case 0x40c9a0: {
        const auto global = address == 0x40c9d0 || address == 0x40c9a0 ? 0x571748U : 0x571740U;
        if (address == 0x40c9a0 && !arg(0)) return 0;
        if (!original_object_scopes_.contains(m.read(global)))
            unhosted(address, "the raw object manager has not constructed this published scope");
        if (address == 0x40c240) {
            Frame f(sp_, 0x40); object_manager_next_id_0040c240(m, *this, arg(0), arg(1)); return 0;
        }
        if (address == 0x40c480) {
            Frame f(sp_, 0x50); return object_manager_lookup_0040c480(m, *this, arg(0), arg(1), f.caller);
        }
        if (address == 0x40c940) {
            Frame f(sp_, 0x30); object_manager_add_node_0040c940(m, *this, arg(0)); return 0;
        }
        if (address == 0x40c9d0) {
            Frame f(sp_, 0x30); return object_manager_add_world_0040c9d0(m, *this, arg(0));
        }
        Frame f(sp_, 0x10); object_manager_remove_world_0040c9a0(m, *this, arg(0)); return 0;
    }
    case 0x40c500: return object_id_construct_0040c500(m, arg(0), arg(1), arg(2), arg(3));
    case 0x40c520: return object_id_valid_index_0040c520(arg(0));
    case 0x40c530: return object_id_valid_category_0040c530(arg(0));
    case 0x40c460: return object_scope_parent_0040c460(m, arg(0));
    case 0x40c470: return object_owning_scope_0040c470(m, arg(0));
    case 0x40c5c0: object_manager_purge_0040c5c0(m, *this); return 0;
    case 0x40c5d0: {
        if (!original_object_scopes_.contains(m.read(0x571740)) ||
            (m.read(0x571748) && !original_object_scopes_.contains(m.read(0x571748))))
            unhosted(address, "RemoveAll requires constructed raw root/world scopes, not synthetic character lists");
        Frame f(sp_, 0x60); object_manager_remove_all_0040c5d0(m, *this, f.caller); return 0;
    }
    case 0x1339a0: return object_scope_vector_001339a0(arg(0));
    case 0x133960: object_pointer_vector_end_00133960(m, arg(0), arg(1)); return 0;
    case 0x133990: object_pointer_vector_begin_00133990(m, arg(0), arg(1)); return 0;
    case 0x136da0: { Frame f(sp_, 0x20); return object_heap_guard_construct_00136da0(m, *this, arg(0)); }
    case 0x12f530: { Frame f(sp_, 0x30); return object_heap_guard_destroy_0012f530(m, *this, arg(0), arg(1)); }
    case 0x134e80: { Frame f(sp_, 0x30); return object_pool_destroy_00134e80(m, *this, arg(0), arg(1), f.caller); }
    case 0x40c8e0: { Frame f(sp_, 0x30); return object_scope_deleting_destroy_0040c8e0(m, *this, arg(0), arg(1), f.caller); }
    case 0x40b6c0: return object_id_vector_begin_0040b6c0(m, arg(0));
    case 0x174000: object_id_iterator_copy_00174000(m, arg(0), arg(1), arg(2)); return 0;
    case 0x174010: return object_id_vector_end_value_00174010(m, arg(0));
    case 0x175230: object_id_vector_clear_00175230(m, arg(0)); return 0;
    case 0x139200: object_pointer_vector_insert_00139200(m, *this, arg(0), arg(1), arg(2), arg(3)); return 0;
    case 0x1396d0: object_pointer_vector_reserve_001396d0(m, *this, arg(0), arg(1)); return 0;
    case 0x1bac40: { Frame f(sp_, 0x10); object_pointer_vector_resize_001bac40(m, *this, arg(0), arg(1), arg(2)); return 0; }
    case 0x15c9a0: { Frame f(sp_, 0x10); node_link_vector_resize_0015c9a0(m, *this, arg(0), arg(1), arg(2)); return 0; }
    case 0x15cc70: { Frame f(sp_, 0xb0); node_link_vector_insert_0015cc70(m, *this, arg(0), arg(1), arg(2), arg(3), f.caller); return 0; }
    case 0x15cb10: return node_link_vector_erase_0015cb10(m, arg(0), arg(1), arg(2));
    case 0x15ca20: { Frame f(sp_, 0x50); return node_link_vector_destroy_0015ca20(m, *this, arg(0), arg(1)); }
    case 0x15ca10: m.write(arg(0) + 4, 4, 0); return 0;
    case 0x15d130: object_id_vector_swap_00174ff0(m, arg(0), arg(1)); return 0;
    case 0x15c860: return object_vector_construct_001c29f0(m, arg(0));
    case 0x15c390: { Frame f(sp_, 0x140); return node_population_construct_0015c390(m, *this, arg(0), arg(1), arg(2), f.caller); }
    case 0x15c2f0: { Frame f(sp_, 0x30); return node_destroy_0015c2f0(m, *this, arg(0), arg(1)); }
    case 0x3cef20: { Frame f(sp_, 0x50); return gobj_destroy_003cef20(m, *this, arg(0), arg(1)); }
    case 0x3cad70: { Frame f(sp_, 0x70); return system_container_destroy_003cad70(m, *this, arg(0), arg(1), f.caller); }
    case 0x3cb010: { Frame f(sp_, 0x40); return pointer_list_destroy_00135c90(m, *this, arg(0), arg(1), f.caller); }
    case 0x36e600: { Frame f(sp_, 0x30); return xform_node_destroy_0036e600(m, *this, arg(0), arg(1)); }
    case 0x36f110: { Frame f(sp_, 0x30); xform_node_remove_child_0036f110(m, *this, arg(0), arg(1), arg(2)); return 0; }
    case 0x36f210: { Frame f(sp_, 0x90); xform_node_remove_parent_0036f210(m, *this, arg(0), arg(1), f.caller); return 0; }
    case 0x1bd860: return object_pointer_vector_erase_001bd860(m, arg(0), arg(1), arg(2));
    case 0x174b60: { Frame f(sp_); object_id_vector_insert_00174b60(m, *this, arg(0), arg(1), arg(2), arg(3), f.caller); return 0; }
    case 0x174ff0: object_id_vector_swap_00174ff0(m, arg(0), arg(1)); return 0;
    case 0x175030: { Frame f(sp_); object_id_vector_reserve_00175030(m, *this, arg(0), arg(1), f.caller); return 0; }
    case 0x100b30: return register_global_object_00100b30(m, arg(0), arg(1), arg(2));
    case 0x1361d0: return object_array_capacity_001361d0(m, arg(0));
    case 0x1c29f0:
    case 0x40bca0:
    case 0x40beb0: return object_vector_construct_001c29f0(m, arg(0));
    case 0x40bc90:
    case 0x40bea0: object_pointer_vector_reserve_0040bc90(m, *this, arg(0), arg(1)); return 0;
    case 0x40bc50: object_scope_list_resize_0040bc50(m, *this, arg(0), arg(1), arg(2)); return 0;
    case 0x40bc60: return object_scope_list_size_0040bc60(m, arg(0));
    case 0x40bc70: return object_pointer_vector_append_0040b810(m, *this, arg(0), arg(1));
    case 0x40bb70: return object_scope_list_front_0040bb70(m, arg(0));
    case 0x40bb80: return object_scope_reverse_dereference_0040bb80(m, arg(0));
    case 0x40bb90: return object_scope_reverse_increment_0040bb90(m, arg(0));
    case 0x40bbb0: return object_scope_reverse_ne_0040bbb0(m, arg(0), arg(1));
    case 0x40bbd0: { Frame f(sp_, 0x10); object_scope_reverse_end_0040bbd0(m, arg(0), arg(1)); return 0; }
    case 0x40bc00: return object_scope_reverse_copy_0040bc00(m, arg(0), arg(1));
    case 0x40bc10: { Frame f(sp_, 0x10); object_scope_reverse_begin_0040bc10(m, arg(0), arg(1)); return 0; }
    case 0x36e6e0:
    case 0x134ee0:
    case 0x40b920:
    case 0x40bdb0: { Frame f(sp_, 0x50); return object_pointer_vector_destroy_0040b920(m, *this, arg(0), arg(1)); }
    case 0x175240: { Frame f(sp_, 0x50); return object_id_vector_destroy_00175240(m, *this, arg(0), arg(1)); }
    case 0x40bd50: { Frame f(sp_, 0x30); return object_scope_list_destroy_0040bd50(m, *this, arg(0), arg(1), f.caller); }
    case 0x40bcc0: { Frame f(sp_, 0x30); return object_scopes_purge_list_0040bcc0(m, *this, f.caller); }
    case 0x40ba10: {
        Frame f(sp_, 0x50);
        const auto scope = object_scope_construct_0040ba10(m, *this, arg(0), arg(1), arg(2), f.caller);
        if (scope) original_object_scopes_.insert(scope);
        return scope;
    }
    case 0x40b830: {
        Frame f(sp_, 0x40);
        const auto scope = object_scope_destroy_0040b830(m, *this, arg(0), arg(1), f.caller);
        original_object_scopes_.erase(scope);
        return scope;
    }
    case 0x40b790:
        if (original_object_scopes_.contains(arg(0))) {
            Frame f(sp_, 0x40); return object_scope_add_0040b790(m, *this, arg(0), arg(1), f.caller);
        }
        return 0;  // PORT-ONLY: character constructors already publish their typed entries.
    case 0x40b810: return object_pointer_vector_append_0040b810(m, *this, arg(0), arg(1));
    case 0x40b4b0: { Frame f(sp_, 0x30); object_scopes_purge_removals_0040b4b0(m, *this, f.caller); return 0; }
    case 0x40b510: { Frame f(sp_, 0x60); object_scope_purge_0040b510(m, *this, arg(0), f.caller); return 0; }
    case 0x13a2a0: red_black_iterator_next_0013a2a0(m, arg(0)); return 0;
    case 0x13cf60: red_black_rotate_left_0013cf60(m, arg(0), arg(1)); return 0;
    case 0x13cff0: red_black_rotate_right_0013cff0(m, arg(0), arg(1)); return 0;
    case 0x13cd40: { Frame f(sp_, 0x30); red_black_balance_insert_0013cd40(m, *this, arg(0), arg(1), f.caller); return 0; }
    case 0x13c800: { Frame f(sp_, 0x50); red_black_balance_erase_0013c800(m, *this, arg(0), arg(1), f.caller); return 0; }
    case 0x40cff0: { Frame f(sp_, 0x80); return object_registry_insert_node_0040cff0(m, *this, arg(0), arg(1), arg(2), arg(3), arg(4), f.caller); }
    case 0x40cb00: { Frame f(sp_, 0x40); object_registry_erase_0040cb00(m, *this, arg(0), arg(1), f.caller); return 0; }
    case 0x40cc40: { Frame f(sp_, 0x20); object_registry_insert_unique_0040cc40(m, *this, arg(0), arg(1), arg(2)); return 0; }
    case 0x40cac0: { Frame f(sp_, 0x20); object_registry_clear_0040cac0(m, *this, arg(0), f.caller); return 0; }
    case 0x40cd10: { Frame f(sp_, 0x60); object_registry_destroy_subtree_0040cd10(m, *this, arg(0), arg(1), f.caller); return 0; }
    case 0x40d160: { Frame f(sp_, 0x60); object_registry_guarded_delete_0040d160(m, *this, arg(0), arg(1), arg(2), arg(3), arg(4)); return 0; }
    case 0x40d210: { Frame f(sp_, 0x30); object_registry_deallocate_node_0040d210(m, *this, arg(0), arg(1), arg(2)); return 0; }
    case 0x40d2b0: return object_registry_node_allocator_0040d2b0(arg(0));
    case 0x40d2c0: object_registry_destroy_pair_0040d2c0(arg(0), arg(1)); return 0;
    case 0x40d2d0: return object_registry_value_allocator_0040d2d0(arg(0));
    case 0x3fa780: return net_map_take_003fa780(m, arg(0), arg(1), arg(2));
    case 0x3fa8c0: { Frame f(sp_); net_map_set_003fa8c0(m, *this, arg(0), arg(1), arg(2), arg(3)); return 0; }
    case 0x3fb650: { Frame f(sp_); return net_map_set_object_003fb650(m, *this, arg(0), arg(1), arg(2)); }
    case 0x3fa940: { Frame f(sp_); net_client_loaded_003fa940(m, *this, arg(0)); return 0; }
    case 0x3fbec0: { Frame f(sp_); net_frame_003fbec0(m, *this, f.caller); return 0; }
    case 0x169390: { Frame f(sp_); net_update_00169390(m, *this); return 0; }
    case 0x472080: { Frame f(sp_); net_throttle_send_00472080(m, *this); return 0; }
    case 0x2ca580: { Frame f(sp_); lobby_keepalive_002ca580(m, *this, arg(0)); return 0; }
    case 0x4294c0:  // 004294c0: *0x00572480 while byte 0x00572488 is set (the sentinel session, see set_lobby)
        return m.read(0x572480) && m.read(0x572488, 1) ? m.read(0x572480) : 0;
    case 0x4536b0:  // PORT-ONLY: SFOLobby's update of the session: LanSession's discovery
        if (arg(0) != kLobbySession) unhosted(address, "a lobby session that is not LanSession's");
        if (lobby_) lobby_();
        return 0;
    case 0x3fbeb0: return 0;  // an empty function (jr $ra) that 00429d30 calls in the level (0x005724d0 set)
    case 0x452fd0: {  // PORT-ONLY: the session's disconnect check (+0x2564 == 5): a LAN lobby has no server to lose
        // 133lt3: the online lobby's lost server connection answers its session state for 002ca580 (+0x255c).
        if (arg(0) != kLobbySession) unhosted(address, "a lobby session that is not the port's");
        const auto state = lobby_fatal_ ? lobby_fatal_() : std::nullopt;
        if (!state) return 0;
        m.write(kLobbySession + 0x255c, 4, *state);
        return 1;
    }
    case 0x43b190: { Frame f(sp_); return geninfo_create_0043b190(m, *this, arg(0)); }
    case 0x439670: { Frame f(sp_); geninfo_objects_00439670(m, *this, f.caller); return 0; }
    case 0x43aa30:  // j 0043a8b0
    case 0x43a8b0: { Frame f(sp_); geninfo_send_timer_0043a8b0(m, *this, f.caller); return 0; }
    case 0x42eb20: { Frame f(sp_); net_objects_update_0042eb20(m, *this); return 0; }
    case 0x42cf30: { Frame f(sp_); net_objects_send_0042cf30(m, *this, f.caller); return 0; }
    // 134lt8: the transfer-object path (NetObjectMgr): AddDeactivate 0042da30 (0042cf30's expired timers), AddActivate
    // 0042e180 and the transfer timer 0042d1b0; TransferRequest 0042d360 is dispatched below.
    case 0x42da30: { Frame f(sp_); net_object_add_deactivate_0042da30(m, *this, arg(0), arg(1), arg(2), f.caller); return 0; }
    case 0x42e180: { Frame f(sp_); net_object_add_activate_0042e180(m, *this, arg(0), arg(1), f.caller); return 0; }
    case 0x42d1b0: { Frame f(sp_); net_transfer_timer_add_0042d1b0(m, *this, arg(0), f.caller); return 0; }
    case 0x42d910: { Frame f(sp_); return remove_from_terrain_activation_0042d910(m, *this, arg(0)) ? 1U : 0U; }
    // cDeactivateMsg_SendDeactivated 00429200(msg, id, peer) = 003fb020(id, msg, -1, peer) (134lt7).
    case 0x429200: return call(m, 0x3fb020, {arg(1), arg(0), 0xffffffffU, arg(2)});
    case 0x438770: { Frame f(sp_); voice_frame_00438770(m, *this); return 0; }
    case 0x438340: { Frame f(sp_); return voice_headset_00438340(m, *this, f.caller); }
    case 0x3241c8:  // PORT-ONLY: lgaud.c's init; LGAUD.IRX is not loaded (003a6710), the voice chat is out of scope
        return 0xffffffffU;
    case 0x40bf10: return local_player_0040bf10(m);  // the play's player once set_local_player ran (132ln5f)
    case 0x185840: { Frame f(sp_); net_create_characters_00185840(m, *this, f.caller); return 0; }
    case 0x3fa5d0: { Frame f(sp_); net_load_network_data_003fa5d0(m, *this, f.caller); return 0; }
    case 0x1350e0:  // the level load
        if (!level_) unhosted(address, "the level load of a network game (005721c8 set) is not hosted by the port's play");
        return level_->call(m, address, list);
    // 132ln5f: the characters (the header).
    case 0x185a30: { Frame f(sp_, 0x1000); return player_send_00185a30(m, *this, arg(0), arg(1), f.caller); }
    case 0x2c72a0: {
        Frame f(sp_, 0x1000);
        return send_character_002c72a0(m, *this, arg(0), arg(1), arg(2), arg(3), arg(4), arg(5), arg(6), f.caller);
    }
    case 0x3fad50: { Frame f(sp_); return net_send_003fad50(m, *this, arg(0), arg(1), arg(2), arg(3), arg(4)); }
    case 0x2c7630: { Frame f(sp_); return recv_named_character_002c7630(m, *this, arg(2), arg(3)); }
    case 0x2c7810: { Frame f(sp_); return recv_character_002c7810(m, *this, arg(2), arg(3)); }
    case 0x2c6b70: {  // NetCreateCharacterMsg.cc: a remote human (from 002c7810 in the level, 00185840 at the load)
        Frame f(sp_, 0x1000);
        const auto prior = remote_client_;
        remote_client_ = static_cast<std::uint16_t>(arg(1));
        std::array<std::int16_t,6> items;
        for(std::uint32_t k=0;k<6;++k)items[k]=std::bit_cast<std::int16_t>(static_cast<std::uint16_t>(m.read(arg(0)+0x24+2*k,2)));
        const auto created_before=remote_events_.size();
        create_remote_human_002c6b70(m, *this, arg(0), arg(1), f.caller);
        if(remote_events_.size()!=created_before+1)unhosted(0x2c6b70,"creation did not produce exactly one human");
        auto& created=remote_events_.back();created.items=items;
        for(auto& event:remote_human_lifecycle_)if(event.kind==RemoteHumanLifecycle::Kind::created&&event.created.token==created.token)
            event.created.items=items;

        remote_client_ = prior;
        return 0;
    }
    case 0x2c6690: {
        const auto msg = arg(0);
        RemoteNamedNpc npc;
        npc.origin = static_cast<std::uint16_t>(arg(1));
        npc.key = m.read(msg + 4);
        for (std::uint32_t k = 0; k < 3; ++k) {
            npc.angles[k] = std::bit_cast<float>(m.read(msg + 8 + k * 4));
            npc.position[k] = std::bit_cast<float>(m.read(msg + 0x14 + k * 4));
        }
        for (std::uint32_t k = 0; k < 6; ++k)
            npc.weapons[k] = static_cast<std::int16_t>(m.read(msg + 0x20 + k * 2, 2));
        bool terminated = false;
        for (std::uint32_t k = 0; k < 0x20; ++k) {
            const auto ch = static_cast<char>(m.read(msg + 0x2c + k, 1));
            if (!ch) {
                terminated = true;
                break;
            }
            npc.name.push_back(ch);
        }
        if (!terminated) unhosted(address, "a NetCreateNamedCharacterMsg with an unterminated 32-byte name");
        npc.active = m.read(msg + 0x4c, 1) != 0;
        npc.state = static_cast<std::uint8_t>(m.read(msg + 0x4d, 1));
        npc.health = static_cast<std::int16_t>(m.read(msg + 0x4e, 2));
        // The play installs its remote controller while resolving the authored
        // actor. Give that controller its level-local block before the callback
        // can run; discard it again when no authored actor exists here.
        const bool temporary_block = !npc_blocks_.contains(npc.key);
        if (temporary_block) register_npc(npc.key, 0);
        const bool found = named_npc_receiver_ && named_npc_receiver_(npc);
        bind_remote_named_npc(npc.key, npc.origin, found);
        if (!found && temporary_block) forget_npc(npc.key);
        ++named_npcs_received_;
        return 0;
    }
    case 0x185940: human_set_key_00185940(m, arg(0), arg(1)); return 0;
    case 0x185970: { Frame f(sp_); human_set_net_entry_00185970(m, *this, arg(0), arg(1)); return 0; }
    case 0x2de398:  // the DME send under 002de880 (the native library's game messages)
        return dme_->send_message(m, arg(0), arg(1), arg(2), arg(3), arg(4), arg(5), arg(6));
    case 0x1bd590: {  // the rotation rows' Euler angles (camera_matrix_euler_1bd590) into a0
        std::array<RootVector, 3> rows{};
        for (std::uint32_t r = 0; r < 3; ++r)
            for (std::uint32_t c = 0; c < 4; ++c) rows[r][c] = std::bit_cast<float>(m.read(arg(1) + r * 16 + c * 4));
        const auto e = camera_matrix_euler_1bd590(rows);
        for (std::uint32_t c = 0; c < 3; ++c) m.write(arg(0) + c * 4, 4, std::bit_cast<std::uint32_t>(e[c]));
        return arg(0);
    }
    case 0x4073c0: {  // 132ln5h6: the compact appearance into the scratchpad (n at a1)
        if (!part_cache_) {  // PORT-ONLY: no level part cache: none
            m.write(arg(1), 4, 0);
            return arg(0);
        }
        AgentPacking packing{};
        for (std::uint32_t k = 0; k < packing.size(); ++k) packing[k] = static_cast<std::uint8_t>(m.read(arg(0) + k, 1));
        const auto compact = agent_packing_compact(*part_cache_, packing);
        constexpr std::uint32_t scratchpad = 0x70000000;
        for (std::uint32_t k = 0; k < compact.size(); ++k) m.write(scratchpad + k, 1, compact[k]);
        m.write(arg(1), 4, static_cast<std::uint32_t>(compact.size()));
        return scratchpad;
    }
    case 0x1260f0:  // memset
        for (std::uint32_t k = 0; k < arg(2); ++k) m.write(arg(0) + k, 1, arg(1) & 0xffU);
        return arg(0);
    case 0x1294f8: {  // strlen
        std::uint32_t n = 0;
        while (m.read(arg(0) + n, 1)) ++n;
        return n;
    }
    case 0x40b6d0: {  // PORT-ONLY: the character list's lookup by key: the remote humans made here
        if (original_object_scopes_.contains(arg(0))) {
            Frame f(sp_, 0x20); return object_registry_lookup_0040b6d0(m, *this, arg(0), arg(1), f.caller);
        }
        if (arg(0) != kCharacters) unhosted(address, "a character list other than the port's");
        const auto key = m.read(arg(1));
        for (const auto& [k, human] : remote_keys_)
            if (k == key) return human;
        return 0;
    }
    // 132ln5h: the remote human's controller (the header).
    case 0x2d85d0: { Frame f(sp_, 0x40); return remote_controller_construct_002d85d0(m, *this, arg(0), arg(1), arg(2)); }
    case 0x230240: { Frame f(sp_, 0x20); return aim_component_construct_00230240(m, *this, arg(0)); }
    case 0x2d83c0: {
        Frame f(sp_);const auto controller=arg(0);const auto saved_projection=controller_projection_;
        try {
            remote_controller_update_002d83c0(m,*this,controller,f.caller,
                [&](auto inventory,auto wanted){capture_weapon_comparison(m,inventory,wanted);},[&]{
                    RemoteControllerUpdate update;
                    update.key=human_key(m.read(controller+0x4c));
                    update.target_token=remote_human_token(update.key);
                    if(!update.target_token)return;
                    const auto block=m.read(controller+0x44),counters=m.read(controller+0x48);
                    update.has_block=block!=0;update.has_counters=counters!=0;
                    update.lower_invalid=static_cast<std::uint8_t>(m.read(0x48c430,1));
                    update.lower_unlocked=static_cast<std::uint8_t>(m.read(0x48c428,1));
                    if(block){
                        update.point_mode=m.read(block,1)!=0;update.target=m.read(block+8);
                        update.subtarget=static_cast<std::int8_t>(m.read(block+0xc,1));
                        for(unsigned i=0;i<3;++i)update.point[i]=std::bit_cast<float>(m.read(block+0x10+4*i));
                        update.point[3]=1.0F;
                    }
                    if(counters){
                        update.lock=m.read(counters+5,1)!=0;
                        const auto taken=m.read(0x48c0c0,1)?0:m.read(counters+2,2);
                        update.fire=block&&taken<m.read(counters,2);
                    }
                    RemoteHumanLifecycle event;event.kind=RemoteHumanLifecycle::Kind::controller_update;
                    event.controller_update=update;append_human_lifecycle(std::move(event));
                    controller_projection_=true;
                });
        } catch(...) {controller_projection_=saved_projection;throw;}
        controller_projection_=saved_projection;return 0;
    }
    case 0x2d7c70: return 1;
    case 0x2d7c60: return 4;
    case 0x1ae450:  // PORT-ONLY: the human's controller hand-over (mode 3 from 002c6b70): +0x58 = the controller
        if (arg(1) != 3) unhosted(address, "a controller hand-over of a mode other than 3");
        m.write(arg(0) + 0x58, 4, arg(3));
        return 0;
    case 0x22f5b0: {  // PORT-ONLY: the aim accumulator (the play's aim update runs it): a RemoteAim
        RemoteAim aim;
        aim.human = m.read(arg(0) + 0x4c);
        aim.key = human_key(aim.human);
        aim.target = lan_id(m, arg(1));
        aim.item = static_cast<std::int32_t>(arg(2));
        aim.subtarget = static_cast<std::int32_t>(arg(3));
        aim.target_token=remote_human_token(aim.key);
        if(aim.target_token&&!controller_projection_){
            RemoteHumanLifecycle event;event.kind=RemoteHumanLifecycle::Kind::controller_aim;
            event.controller_aim=aim;append_human_lifecycle(std::move(event));
        }
        remote_aims_.push_back(aim);
        return 0;
    }
    case 0x40c540:
        if (original_object_scopes_.contains(m.read(0x571740))) {
            Frame f(sp_, 0x30); return object_manager_lookup_id_0040c540(m, *this, arg(0), f.caller);
        }
        return lookup_gobj(m.read(arg(0)), true);
    // 132ln5h3: the actor messages and the locomotion replication (research/NET_INLEVEL.md 4.14).
    case 0x2699f0: return personal_timer_clone_002699f0(m,*this,arg(0));
    case 0x267980: return personal_timer_destroy_00267980(m,*this,arg(0),arg(1));
    case 0x269880: personal_timer_write_00269880(m,arg(0)); return 0;
    case 0x2699e0: return m.read(0x4f8588);
    case 0x2823e0: return generic_message_pack_002823e0(m,*this,arg(0),arg(1),arg(2),arg(5),arg(6));
    case 0x3c9e30: { Frame f(sp_); return message_construct_003c9e30(m, *this, arg(0), arg(1)); }
    case 0x3c9d60: { Frame f(sp_); return message_destroy_003c9d60(m, *this, arg(0), arg(1)); }
    case 0x2708c0: case 0x2709d0: case 0x270ae0: case 0x270c00: case 0x270d20:
    case 0x270e40: case 0x270f60: case 0x271070: case 0x271170: {
        Frame f(sp_,0x40);return ai_notice_clone(m,*this,address,arg(0));
    }
    case 0x188070: case 0x252610: case 0x1a0780: case 0x16dab0: case 0x152b10: case 0x152b80:
    case 0x14f910: case 0x16f160: case 0x16f260: case 0x152bf0: case 0x16ce80: {
        Frame f(sp_,0x30);return ai_notice_destroy(m,*this,address,arg(0),arg(1));
    }
    case 0x26ed40: case 0x26ed80: case 0x26ee00: case 0x26ef20: case 0x26ef60: case 0x26efa0:
    case 0x26f090: case 0x26f0c0: case 0x26f100: case 0x26efd0: case 0x26f010:
        return ai_notice_class_id(m,address);
    case 0x1606c0: return net_path_message_destroy_001606c0(m,*this,arg(0),arg(1));
    case 0x3c8c60: return message_base_value_003c8c60(m);
    case 0x15c060: return human_script_projection_0015c060(m, arg(0));
    case 0x2d7780: return net_path_message_clone_002d7780(m,*this,arg(0));
    case 0x2d79a0: net_path_message_destination_002d79a0(m,arg(0),arg(1)); return 0;
    case 0x2d79d0: return net_path_message_serialise_002d79d0(m,*this,arg(0),arg(1),arg(2),arg(5),arg(6));
    case 0x2d7be0: net_path_message_send_002d7be0(m,*this,arg(0),arg(1),arg(2)); return 0;
    case 0x3c9ca0: {
        Frame f(sp_);
        return message_header_003c9ca0(m, *this, arg(0), arg(1), arg(5), arg(6));
    }
    case 0x14d270: { Frame f(sp_); return move_message_destroy_0014d270(m, *this, arg(0), arg(1)); }
    case 0x3e5d70: { Frame f(sp_); return move_message_clone_003e5d70(m, *this, arg(0)); }
    case 0x3e57b0: {
        Frame f(sp_);
        const auto r = move_message_serialise_003e57b0(m, *this, arg(0), arg(1), arg(2), arg(3), arg(4), arg(5), arg(6));
        if (r == 0x28) ++moves_sent_;
        return r;
    }
    case 0x428cd0: {  // cActivateMsg_Pack (00428cd0), 0x10-byte packet
        if (arg(5) < 8 || !arg(6)) return 0xffffffffU;
        const auto transport = static_cast<std::int32_t>(m.read(arg(0) + 0x18));
        m.write(arg(6), 4, call(m, 0x42b1a0, {0}) << 2 |
                                 (transport < 4 ? static_cast<std::uint32_t>(transport) & 3U : 3U));
        m.write(arg(6) + 4, 4, arg(1));
        if (arg(5) <= 0x10) return 0xffffffffU;
        m.write(arg(6) + 8, 4, m.read(arg(0) + 0x24));
        m.write(arg(6) + 0xc, 1, m.read(arg(0) + 0x28, 1));
        if (arg(2)) m.write(arg(2), 4, m.read(0x572190));
        return arg(2) ? 0x10U : 0xffffffffU;
    }
    case 0x429150: {  // cDeactivateMsg_Pack (00429150), only the header
        if (arg(5) < 8 || !arg(6) || !arg(2)) return 0xffffffffU;
        const auto transport = static_cast<std::int32_t>(m.read(arg(0) + 0x18));
        m.write(arg(6), 4, call(m, 0x42b1a0, {0}) << 2 |
                                 (transport < 4 ? static_cast<std::uint32_t>(transport) & 3U : 3U));
        m.write(arg(6) + 4, 4, arg(1));
        m.write(arg(2), 4, m.read(0x5721a0));
        return 8;
    }
    case 0x20e4c0: {  // cEndLevelMsg_Pack: direct 16-byte category-2 packet
        if (arg(5) < 16 || !arg(6)) return 0xffffffffU;
        const auto transport = static_cast<std::int32_t>(m.read(arg(0) + 0x18));
        m.write(arg(6), 4, call(m, 0x42b1a0, {0}) << 2 |
                                 (transport < 4 ? static_cast<std::uint32_t>(transport) & 3U : 3U));
        m.write(arg(6) + 4, 4, arg(1));
        m.write(arg(6) + 8, 1, m.read(arg(0) + 0x24, 1));
        m.write(arg(6) + 0xc, 4, m.read(arg(0) + 0x28));
        if (arg(2)) m.write(arg(2), 4, m.read(0x4f53a0));
        return arg(2) ? 16U : 0xffffffffU;
    }
    case 0x316900: {  // 134lt18: cNetShatterMsg_Pack (NetShatterMsg_3.c): header, +8 / +c the two IDs (+24 / +28)
        if (arg(5) < 16 || !arg(6)) return 0xffffffffU;
        // Event_PackHeader (003c9ca0): clock/transport word and target NetObj key.
        const auto transport = static_cast<std::int32_t>(m.read(arg(0) + 0x18));
        m.write(arg(6), 4, call(m, 0x42b1a0, {0}) << 2 |
                                 (transport < 4 ? static_cast<std::uint32_t>(transport) & 3U : 3U));
        m.write(arg(6) + 4, 4, arg(1));
        m.write(arg(6) + 8, 4, m.read(arg(0) + 0x24));
        m.write(arg(6) + 0xc, 4, m.read(arg(0) + 0x28));
        if (arg(2)) m.write(arg(2), 4, m.read(0x52acb8));
        return arg(2) ? 16U : 0xffffffffU;
    }
    case 0x2d7580: {  // cNetObjectiveMsg_Pack: header, action, stage/value, and 16-byte name
        if (arg(5) < 0x24 || !arg(6)) return 0xffffffffU;
        // Event_PackHeader (003c9ca0): clock/transport word and target NetObj key.
        const auto transport = static_cast<std::int32_t>(m.read(arg(0) + 0x18));
        m.write(arg(6), 4, call(m, 0x42b1a0, {0}) << 2 |
                                 (transport < 4 ? static_cast<std::uint32_t>(transport) & 3U : 3U));
        m.write(arg(6) + 4, 4, arg(1));
        m.write(arg(6) + 8, 1, m.read(arg(0) + 0x2c, 1));
        m.write(arg(6) + 0xc, 4, m.read(arg(0) + 0x30));
        m.write(arg(6) + 0x10, 4, m.read(arg(0) + 0x34));
        bool ended = false;
        for (std::uint32_t i = 0; i < 16; ++i) {
            const auto byte = ended ? 0U : m.read(arg(0) + 0x38 + i, 1);
            m.write(arg(6) + 0x14 + i, 1, byte);
            if (byte == 0) ended = true;  // 002d7580 calls strncpy(..., 0x10)
        }
        if (arg(2)) m.write(arg(2), 4, m.read(0x51f0b8));
        return arg(2) ? 0x24U : 0xffffffffU;
    }
    case 0x3fb020: { Frame f(sp_, 0x600); return net_message_send_003fb020(m, *this, arg(0), arg(1), arg(2), arg(3), f.caller); }
    case 0x3c8c70: {  // PORT-ONLY: retained actor queues, not a populated raw message list.
        if (m.read(0x5435c0))
            unhosted(address, "a raw queued-message list outside the retained actor-message adapter");
        clear_actor_messages();
        return 0;
    }
    case 0x3c9350: { Frame f(sp_); return actor_message_deliver_003c9350(m, *this, arg(0), arg(1), arg(2), f.caller); }
    case 0x3e4430: {
        Frame f(sp_);
        ++moves_received_;
        return move_message_receive_003e4430(m, *this, arg(3), f.caller);
    }
    case 0x2d7620: return receive_objective_message(arg(3));
    case 0x2822f0: return receive_generic_message(arg(2), arg(3));
    case 0x20edd0: return receive_player_sound(arg(2), arg(3), false);
    // SoundPosRequest_NetReceive (0020f4a0) reconstructs the same 0x30-byte
    // type/name/priority/owner/flags payload through 0020f730. Despite the
    // positional sender, its wire record contains no XYZ (0020f620).
    case 0x20f4a0: return receive_player_sound(arg(2), arg(3), false);
    case 0x20e8b0: return receive_player_sound(arg(2), arg(3), true);
    case 0x23f9a0: {  // cNIShuttle::NIShuttleCallback: no host-only gate, no rebroadcast.
        const auto available = dme_->incoming_message_remaining();
        if (available != 0xffffffffU && available < 12)
            unhosted(address, "a truncated NI shuttle message");
        if (!m.read(dme::kBusy, 1)) m.write(dme::kBusy, 1, 1);
        try {
            if (m.read(dme::kInLevel, 1)) {
                const auto key=m.read(arg(3)+4);
                const auto mode=static_cast<std::int32_t>(m.read(arg(3)+8));
                if(ni_shuttle_receiver_)ni_shuttle_receiver_(key,mode);
                else ni_shuttles_.push_back({key,mode}); // headless diagnostic only
            }
        } catch (...) {
            m.write(dme::kBusy, 1, 0);
            throw;
        }
        m.write(dme::kBusy, 1, 0);
        return 12;
    }
    case 0x23f680: {  // cNICameraMsg_NICameraCallback: synchronous camera action.
        const auto available = dme_->incoming_message_remaining();
        if (available != 0xffffffffU && available < 12)
            unhosted(address, "a truncated NI camera message");
        if (!m.read(dme::kBusy, 1)) m.write(dme::kBusy, 1, 1);
        try {
            if (m.read(dme::kInLevel, 1)) {
                if (!ni_camera_receiver_)
                    unhosted(address, "the NI event camera receiver is not installed");
                ni_camera_receiver_(m.read(arg(3) + 4), m.read(arg(3) + 8, 1) != 0);
            }
        } catch (...) {
            m.write(dme::kBusy, 1, 0);
            throw;
        }
        m.write(dme::kBusy, 1, 0);
        return 12;
    }
    case 0x324000: {  // 00324000: resolve the body GOBJ in the play, remove with quiet=1.
        const auto available = dme_->incoming_message_remaining();
        if (available != 0xffffffffU && available < 12) unhosted(address, "a truncated HUD objective removal");
        if (!m.read(dme::kBusy, 1)) m.write(dme::kBusy, 1, 1);
        if (m.read(dme::kInLevel, 1))
            removed_hud_objectives_.push_back({m.read(arg(3) + 8), static_cast<std::uint16_t>(arg(2))});
        m.write(dme::kBusy, 1, 0);
        return 12;
    }
    case 0x2d2650: return receive_label(arg(2), arg(3));    // 134on3: cNetLabelMsg_NetLabelMsgCallback
    case 0x2c50e0: return receive_callout(arg(2), arg(3));  // 134on3: cNetCalloutMsg_NetCalloutMsgCallback
    case 0x20e350: return receive_end_level(arg(2), arg(3));
    case 0x2c6370: return receive_blast_002c6370(arg(3));
    case 0x170200: case 0x22e710: case 0x2115e0: case 0x211700:  // 133lt4: the world messages
    case 0x22e4f0: case 0x22e320:
    case 0x25e220: case 0x25def0:  // 00175630 / 001754f0 body change
        return receive_world_message(address, arg(2), arg(3));
    case 0x2d7a80: {
        const auto available=dme_->incoming_message_remaining();
        if(available!=0xffffffffU&&available<0x20)unhosted(address,"a truncated cNetPathMsg");
        Frame frame(sp_);
        const auto previous=net_path_origin_;
        net_path_origin_=static_cast<std::uint16_t>(arg(2));
        try {
            const auto result=net_path_message_receive_002d7a80(m,*this,arg(3),frame.caller);
            net_path_origin_=previous;
            return result;
        }catch(...){
            net_path_origin_=previous;
            throw;
        }
    }
    case 0x12ed00: return 1;  // matched cSystem_SendCreated: no state packet
    case 0x428ef0: return receive_system_active(arg(3), true);
    case 0x429190: return receive_system_active(arg(3), false);
    case 0x228ff0:
    case 0x228fe0: {
        const auto found = std::find_if(objective_bindings_.begin(), objective_bindings_.end(),
                                       [object = arg(0)](const auto& b) { return b.second.second == object; });
        if (found == objective_bindings_.end()) unhosted(address, "an objective virtual on an unregistered objective");
        const bool active = address == 0x228ff0;
        m.write(arg(0) + 0x25, 1, active ? 1 : 0);
        objective_actives_.push_back({found->first, active, found->second.first});
        ++objective_active_received_;
        return 0;
    }
    case 0x1770f0: { Frame f(sp_); player_net_update_001770f0(m, *this, arg(0), arg(1), f.caller); return 0; }
    case 0x184cc0: return 1;  // the actor's virtual +0x18: networked
    case 0x21be50: return 1;  // 134lt5: the GOB's virtual +0x18 (jr ra; v0 = 1): networked
    case 0x132280: {  // PORT-ONLY: the player's placement (virtual +0xf4) into a0: the component's +0x10 matrix
        if (arg(1) != kLocalPlayer) unhosted(address, "the placement of an actor other than the local player");
        for (std::uint32_t k = 0; k < 0x40; k += 4) m.write(arg(0) + k, 4, m.read(kPlayerComponent + 0x10 + k));
        return arg(0);
    }
    case 0x14d3d0: {  // PORT-ONLY: the player's floor plane (virtual +0xf8, physical +0xf0 while +0xe8): the play's
        if (arg(0) != kLocalPlayer) unhosted(address, "the floor plane of an actor other than the local player");
        if (!local_floor_plane_) return 0;
        for (std::uint32_t c = 0; c < 4; ++c) m.write(arg(1) + c * 4, 4, std::bit_cast<std::uint32_t>((*local_floor_plane_)[c]));
        return 1;
    }
    case 0x13e020: {  // cHuman_GetFloorPoly (0013e020, scene_6.c): the physical's floor record (+0x100) while +0xe8
        // PORT-ONLY (134lt5): the record is a mirror; its +0x64 source's first word is the floor GOB (001770f0 reads
        // **(+0x64)): the play's floor-contact owner when it is a placed GOB (set_local_floor_object), else 0.
        if (arg(0) != kLocalPlayer) unhosted(address, "the floor record of an actor other than the local player");
        return local_floor_plane_ ? kFloorRecord : 0U;
    }
    case 0x24b5d0: case 0x24aaf0: case 0x261540:  // PORT-ONLY: 001770f0's tail (the weapon / aim updates): the play's
        return 0;
    case 0x3c92d0: return queued_message_iterator_value_003c92d0(m, arg(0));
    case 0x3c92e0: queued_message_iterator_advance_003c92e0(m, arg(0), arg(1)); return 0;
    case 0x3c9340: queued_message_list_begin_003c9340(m, arg(0), arg(1)); return 0;
    case 0x3c9ea0: {
        Frame f(sp_, 0x70);
        queued_message_list_erase_003c9ea0(m, *this, arg(0), arg(1), arg(2), arg(3));
        return 0;
    }
    case 0x3c9fe0: {
        Frame f(sp_, 0x60);
        queued_message_list_erase_one_003c9fe0(m, *this, arg(0), arg(1), arg(2));
        return 0;
    }
    case 0x3ca0e0: {
        if (arg(1) == 0x5435c0) {
            // The live pending queue is typed; explicit raw insertion uses the raw body.
            if (m.read(arg(1)))
                unhosted(address, "a raw queued-message list outside the retained actor-message adapter");
            return queue_message_003ca0e0(m, arg(3));
        }
        Frame f(sp_, 0x90);
        return queued_message_list_insert_003ca0e0(m, *this, arg(0), arg(1), arg(2), arg(3), f.caller);
    }
    case 0x3ca2b0: return queued_message_list_temporary_node_003ca2b0(arg(0));
    case 0x3ca2c0: return queued_message_tree_construct_003ca2c0(m, arg(0), arg(1));
    case 0x3ca2e0: return queued_message_list_construct_003ca2e0(m, arg(0));
    case 0x3ca3e0: queued_message_list_end_003ca3e0(m, arg(0), arg(1)); return 0;
    case 0x3ca300: case 0x3ca360: case 0x3ca3f0: case 0x3ca4d0: {
        const auto self=arg(0);
        if ((self==0x5435c0 || self==0x5435e0) && (!m.read(self+4) || !m.read(self+8)))
            unhosted(address, "an unconstructed global raw queued-message list owner");
        Frame f(sp_, address==0x3ca360 || address==0x3ca3f0 ? 0x40 : 0x30);
        if (address==0x3ca300) return queued_message_list_destroy_003ca300(m,*this,self,arg(1),f.caller);
        if (address==0x3ca360) return queued_message_list_impl_destroy_003ca360(m,*this,self,arg(1),f.caller);
        if (address==0x3ca3f0) return queued_message_list_base_destroy_003ca3f0(m,*this,self,arg(1),f.caller);
        return queued_message_list_wrapper_destroy_003ca4d0(m,*this,self,arg(1),f.caller);
    }
    case 0x3ca460: { Frame f(sp_,0x30); return queued_message_tree_destroy_003ca460(m,*this,arg(0),arg(1),f.caller); }
    case 0x3ca530: {
        if (!arg(1)) unhosted(address,"a null queued-message tree node without constructed embedded list storage");
        Frame f(sp_,0x60); queued_message_tree_destroy_subtree_003ca530(m,*this,arg(0),arg(1),f.caller); return 0;
    }
    case 0x3ca860: { Frame f(sp_,0x70); queued_message_tree_guarded_delete_003ca860(m,*this,arg(0),arg(1),arg(2),arg(3),arg(4),f.caller); return 0; }
    case 0x3ca940: { Frame f(sp_,0x30); return queued_message_pair_destroy_003ca940(m,*this,arg(0),arg(1),f.caller); }
    case 0x3ca9a0: { Frame f(sp_,0x30); queued_message_tree_deallocate_node_003ca9a0(m,*this,arg(0),arg(1),arg(2),f.caller); return 0; }
    case 0x3caa00: return queued_message_tree_node_allocator_003caa00(arg(0));
    case 0x3caa10: { Frame f(sp_,0x10); queued_message_tree_destroy_pair_003caa10(m,*this,arg(0),arg(1),f.caller); return 0; }
    case 0x3caa40: return queued_message_tree_value_allocator_003caa40(arg(0));
    case 0x4d5890: {
        if (!raw_script_types_prepared(m))
            unhosted(address,"message globals require explicit raw script-registry preparation");
        if (m.read(0x5435c0) || m.read(0x5435e0) || m.read(0x543604))
            unhosted(address,"message global startup would discard populated raw containers");
        for (const auto link:{0x5435b0U,0x5435d0U,0x5435f0U})
            if (m.read(link+8)==link+0x10 && m.read(link+4)==(link==0x5435f0?0x3ca460U:0x3ca4d0U))
                unhosted(address,"message global startup has already registered its static owners");
        Frame f(sp_,0x20); message_globals_construct_004d5890(m,*this,f.caller); return 0;
    }
    case 0x3d9280:{Frame f(sp_,0x40);return script_name_with_prefix_003d9280(m,*this,arg(0),f.caller);}
    case 0x3d8740:{Frame f(sp_,0x200);return script_global_function_register_003d8740(m,*this,list,f.caller);}
    case 0x3d84f0:{Frame f(sp_,0x130);return script_member_function_register_003d84f0(m,*this,list,f.caller);}
    case 0x3d6030:{Frame f(sp_,0x80);
        return script_function_construct_003d6030(m,*this,arg(0),arg(1),arg(2),arg(3),f.caller);}
    case 0x3d76d0:{Frame f(sp_,0x90);
        script_game_function_register_003d76d0(m,*this,arg(0),arg(1),arg(2),arg(3),arg(4),arg(5),f.caller);return 0;}
    case 0x3d7910: // FuncDef and MemberFunc append wrappers have identical retail instructions.
    case 0x3d8720:script_type_append_003d8e10(m,*this,arg(0),arg(1),sp_);return 0;
    case 0x3d7e90: {
        if(m.read(0x554f10,1)){
            if(!raw_script_types_prepared(m))
                unhosted(address,"raw script registry has a published ready byte but no usable type table");
        }else{
            for(const auto global:{0x554f28U,0x554f30U,0x554f20U,0x554f18U})
                if(m.read(global))unhosted(address,"raw registry initialization would overwrite existing table ownership");
        }
        Frame f(sp_,0x40);script_registry_check_init_003d7e90(m,*this,f.caller);return 0;
    }
    case 0x3d84d0:return script_type_table_construct_003d84d0(m,arg(0));
    case 0x3d7960:case 0x3d7e30: {
        if(!raw_script_types_prepared(m))
            unhosted(address,"script symbol operations require four prepared raw registry tables");
        for(const auto pair:{std::pair{0x554f30U,0x554f50U},std::pair{0x554f20U,0x554f40U},
                             std::pair{0x554f18U,0x554f38U},std::pair{0x554f28U,0x554f48U}}){
            const auto table=m.read(pair.first);
            if(!table||m.read(table+4)>m.read(table)||(m.read(table)&&!m.read(table+8)))
                unhosted(address,"script symbol operations require four prepared raw registry tables");
            if(address==0x3d7960&&static_cast<std::int32_t>(m.read(pair.second))<0)
                unhosted(address,"a negative script-symbol cutoff would walk before the raw table");
        }
        if(address==0x3d7e30){script_registry_capture_game_counts_003d7e30(m);return 0;}
        Frame f(sp_,0x50);script_registry_clear_symbol_records_003d7960(m,*this,f.caller);return 0;
    }
    case 0x3d5dd0:{Frame f(sp_,0x50);return script_variable_record_destroy_003d5dd0(m,*this,arg(0),arg(1),f.caller);}
    case 0x3d6f40:{Frame f(sp_,0x70);return script_type_record_destroy_003d6f40(m,*this,arg(0),arg(1),f.caller);}
    case 0x3d7190:{Frame f(sp_,0x50);return script_field_vector_destroy_003d7190(m,*this,arg(0),arg(1),f.caller);}
    case 0x3d7370:return script_field_vector_slot_003d7370(m,arg(0),arg(1));
    case 0x3d6010:return script_argument_vector_construct_003d6010(m,arg(0));
    case 0x3d7380:{
        if(!arg(0)||static_cast<std::int32_t>(arg(4))<0||(arg(4)&&!arg(5)))
            unhosted(address,"raw member-function constructor requires a destination, nonnegative count and nonnull argument source");
        Frame f(sp_,0x90);
        return script_member_function_construct_003d7380(m,*this,arg(0),arg(1),arg(2),arg(3),arg(4),arg(5),f.caller);
    }
    case 0x397f80:{Frame f(sp_,0x50);return script_variable_member_vector_destroy_00397f80(m,*this,arg(0),arg(1),f.caller);}
    case 0x13a040:{Frame f(sp_,0x50);return script_type_auxiliary_vector_destroy_0013a040(m,*this,arg(0),arg(1),f.caller);}
    case 0x3d95d0:{Frame f(sp_,0x50);return script_enum_vector_destroy_003d95d0(m,*this,arg(0),arg(1),f.caller);}
    case 0x3d96c0:script_enum_vector_clear_003d96c0(m,arg(0));return 0;
    case 0x3d84a0:return script_function_table_construct_003d84a0(m,arg(0));
    case 0x3d8380:return script_variable_table_construct_003d8380(m,arg(0));
    case 0x3d8350:return script_constant_table_construct_003d8350(m,arg(0));
    case 0x3d84c0:script_type_table_reserve_003d84c0(m,*this,arg(0),arg(1),sp_);return 0;
    case 0x3d8490:script_function_table_reserve_003d8490(m,*this,arg(0),arg(1),sp_);return 0;
    case 0x3d8370:script_variable_table_reserve_003d8370(m,*this,arg(0),arg(1),sp_);return 0;
    case 0x3d8340:script_constant_table_reserve_003d8340(m,*this,arg(0),arg(1),sp_);return 0;
    case 0x3d7280:{Frame f(sp_,0x50);return script_type_table_destroy_003d7280(m,*this,arg(0),arg(1),f.caller);}
    case 0x3d8160:{Frame f(sp_,0x50);return script_variable_table_destroy_003d8160(m,*this,arg(0),arg(1),f.caller);}
    case 0x3d8250:{Frame f(sp_,0x50);return script_constant_table_destroy_003d8250(m,*this,arg(0),arg(1),f.caller);}
    case 0x3d83a0:{Frame f(sp_,0x50);return script_function_table_destroy_003d83a0(m,*this,arg(0),arg(1),f.caller);}
    case 0x3d88e0: {
        if(!raw_script_types_prepared(m)||!arg(1)||arg(0)-0x64U>=m.read(m.read(0x554f28)+4))
            unhosted(address,"raw field registration requires a prepared type and nonnull name");
        const auto type=m.read(m.read(m.read(0x554f28)+8)+4U*(arg(0)-0x64U));
        if(!type||m.read(type+8)>m.read(type+4)||(m.read(type+4)&&!m.read(type+12)))
            unhosted(address,"raw field registration requires a prepared field vector");
        if(m.read(arg(1),1)=='m'&&m.read(arg(1)+1,1)>=0x80)
            unhosted(address,"raw field registration has an unsupported signed character-class lookup");
        Frame f(sp_,0x70);
        script_field_register_003d88e0(m,*this,arg(0),arg(1),arg(2),arg(3),f.caller);return 0;
    }
    case 0x3d8a10:script_field_append_003d8a10(m,*this,arg(0),arg(1),sp_);return 0;
    case 0x3d8c50: {
        if (!raw_script_types_prepared(m))
            unhosted(address,"raw script-type registration requires a prepared registry");
        if (!arg(0)) unhosted(address,"raw script-type registration requires a nonnull name");
        const auto colon=script_type_name_last_character_00129c30(m,arg(0),0x3a);
        const auto name=colon?colon+1:arg(0);
        if (m.read(name,1)=='c' && m.read(name+1,1)>=0x80)
            unhosted(address,"a signed character-class lookup outside the hosted ASCII type-name table");
        Frame f(sp_,0x70);
        return script_type_register_003d8c50(m,*this,arg(0),arg(1),arg(2),arg(3),f.caller);
    }
    case 0x3d8e10: script_type_append_003d8e10(m,*this,arg(0),arg(1),sp_); return 0;
    case 0x3d8e30: {Frame f(sp_,0x20);return script_type_vector_construct_003d8e30(m,*this,arg(0),f.caller);}
    case 0x3d8e60: return script_type_vector_base_construct_003d8e60(m,arg(0));
    case 0x3d8ed0: return script_type_vector_base_construct_003d8ed0(m,arg(0));
    case 0x3d8f40: return script_type_vector_base_construct_003d8f40(m,arg(0));
    case 0x3d8e80: {Frame f(sp_,0x40);return script_type_vector_reserve_construct_003d8e80(m,*this,arg(0),arg(1),arg(2),f.caller);}
    case 0x3d8ef0: {Frame f(sp_,0x40);return script_type_vector_reserve_construct_003d8ef0(m,*this,arg(0),arg(1),arg(2),f.caller);}
    case 0x290bb0: return script_type_capacity_temporary_00290bb0(m,arg(0),arg(1));
    case 0x129c30: return script_type_name_last_character_00129c30(m,arg(0),arg(1));
    case 0x3c8c40: message_script_construct_003c8c40(); return 0;
    case 0x3c8c50: return message_type_address_003c8c50();
    case 0x3c9420: {  // an actor message: the locomotion message natively; PORT-ONLY: else an action as a RemoteAction
        if (m.read(arg(0)) == 0x4e0100 || m.read(arg(0)) == 0x4de240 || m.read(arg(0)) == 0x4db600 ||
            m.read(arg(0)) == 0x4de260 || m.read(arg(0)) == 0x4e0ee0 || m.read(arg(0)) == 0x4e08a0 ||
            m.read(arg(0)) == 0x4e01e0 || m.read(arg(0)) == 0x4de4d0 ||
            m.read(arg(0)) == 0x4db5e0 || m.read(arg(0)) == 0x4d9300 ||
            m.read(arg(0)) == 0x4db620 || m.read(arg(0)) == 0x4db640 || m.read(arg(0)) == 0x4db660 ||
            m.read(arg(0)) == 0x4e0ea0 || m.read(arg(0)) == 0x4dcb90) {
            if (m.read(arg(0)) == 0x4d9300 || m.read(arg(0)) == 0x4e0ea0) {
                const auto key = m.read(arg(1) + 0xc);
                if (!npc_blocks_.contains(key) || npc_blocks_.at(key) != arg(1))
                    unhosted(0x1b3b60, "a transfer notice to an object that is not an NPC block");
            }
            Frame f(sp_);
            return actor_message_send_003c9420(m, *this, arg(0), arg(1), arg(2), f.caller);
        }
        const auto msg = arg(0);
        // 132ln5h4: the network section's action 0x43 (kind 1, to the remote human at once; 001a92a0 -> 001ad5e0:
        // the physical's +0x12 / +0x13): the byte +0x2c for the play (RemoteAnimation::physical_12).
        if (m.read(msg + 0x24) == 0x43 && m.read(msg + 0x28, 1) == 1) {
            // 132ln5h14b: the section on an NPC's block (npc_section_001b1710): the byte for the play's NPC.
            if (section_npc_ && arg(1) == section_human_) {
                pending_physical_ = static_cast<std::uint8_t>(m.read(msg + 0x2c, 1));
                return 0;
            }
            // After 001b2e90 released the human (its client left: 003cb230 deletes it 0.1 s later) the section
            // still sends it the action; the play's figure is already removed, so it is dropped.
            if (arg(1) == section_human_ && !human_key(arg(1))) return 0;
            if (!human_key(arg(1))) unhosted(address, "the action 0x43 to an object other than a remote human");
            pending_physical_ = static_cast<std::uint8_t>(m.read(msg + 0x2c, 1));
            return 0;
        }
        RemoteAction act;
        act.human = arg(1);
        act.key = human_key(act.human);
        act.transport = static_cast<std::uint8_t>(arg(2));
        act.action = static_cast<std::int32_t>(m.read(msg + 0x24));
        act.kind = static_cast<std::uint8_t>(m.read(msg + 0x28, 1));
        act.word_2c = static_cast<std::int32_t>(m.read(msg + 0x2c));
        act.word_30 = static_cast<std::int32_t>(m.read(msg + 0x30));
        act.word_34 = static_cast<std::int32_t>(m.read(msg + 0x34));
        act.byte_38 = static_cast<std::uint8_t>(m.read(msg + 0x38, 1));
        const auto point = act.kind == 4 ? msg + 0x30 : msg + 0x40;
        for (std::uint32_t c = 0; c < 4; ++c) act.point[c] = std::bit_cast<float>(m.read(point + c * 4));
        act.power_50 = std::bit_cast<float>(m.read(msg + 0x50));
        act.target_token=remote_human_token(act.key);
        if(act.target_token&&!controller_projection_) {
            RemoteHumanLifecycle event;
            event.kind=RemoteHumanLifecycle::Kind::combat_action;
            event.combat_action=act;
            append_human_lifecycle(std::move(event));
        }
        remote_actions_.push_back(act);
        return 0;
    }
    case 0x143df0: {  // PORT-ONLY: an item into the inventory (002c6b70's weapon list): the first empty slot
        const auto inventory = arg(0), item = arg(1);
        if(weapon_slot_resolver_){
            auto slot=weapon_slot_resolver_(static_cast<std::int32_t>(item));
            if(slot>=8)unhosted(address,"weapon class maps outside inventory slots");
            if(slot==0&&m.read(inventory+8)==item&&m.read(inventory+24)==0xffffffffU)slot=1;
            m.write(inventory+slot*16+8,4,item);
            if(!arg(2)){
                m.write(inventory+slot*16+12,4,0);m.write(inventory+slot*16+16,4,0);
            }else if(weapon_ammo_resolver_){
                std::optional<std::uint8_t> client;
                if(m.read(kLocalPlayer+0x3524)==inventory)client=static_cast<std::uint8_t>(m.read(dme::kLocalSlot,1));
                for(const auto& [key,human]:remote_keys_)if(m.read(human+0x3524)==inventory){
                    const auto encoded=(key>>24)&0x7f;
                    if(encoded>=1&&encoded<=4)client=static_cast<std::uint8_t>(encoded-1);
                }
                const auto ammo=weapon_ammo_resolver_(static_cast<std::int32_t>(item),client);
                m.write(inventory+slot*16+12,4,static_cast<std::uint32_t>(ammo.clip));
                m.write(inventory+slot*16+16,4,static_cast<std::uint32_t>(ammo.spare));
            }
            return 0;
        }
        for (std::uint32_t k = 0; k < 6; ++k)
            if (m.read(inventory + k * 16 + 8) == item) return 0;
        for (std::uint32_t k = 0; k < 6; ++k)
            if (m.read(inventory + k * 16 + 8) == 0xffffffffU) {
                m.write(inventory + k * 16 + 8, 4, item);
                return 0;
            }
        return 0;
    }
    case 0x1439b0: return select_inventory_item(m,arg(0),arg(1),false);
    case 0x1b8740: return 0;       // PORT-ONLY: the world's team (team 0)
    // 132ln5g: the leave (see the header).
    case 0x429920: { Frame f(sp_); dme_client_left_00429920(m, *this, arg(0), f.caller); return 0; }
    case 0x43acb0: geninfo_client_left_0043acb0(m, arg(1)); return 0;
    case 0x439390: {
        // $s2 (00438e20 reads it): the caller's; 1 from the timer path (see geninfo_send_timer_0043a8b0).
        Frame f(sp_);
        geninfo_send_00439390(m, *this, arg(1), arg(2), f.caller, a.size() > 3 ? a[3] : 1U);
        return 0;
    }
    // 132ln5h9: GenInfoObject.cc's entry API and its queues' drains.
    case 0x438e20: { Frame f(sp_); geninfo_apply_adds_00438e20(m, *this, arg(0), a.size() > 1 ? a[1] : 1U, f.caller); return 0; }
    case 0x439030: { Frame f(sp_); geninfo_apply_interest_00439030(m, *this, arg(0)); return 0; }
    case 0x438c40: { Frame f(sp_); geninfo_apply_owners_00438c40(m, *this, arg(0)); return 0; }
    case 0x439c70: return geninfo_owner_00439c70(m, arg(1));
    case 0x43aa40: { Frame f(sp_); return geninfo_owned_0043aa40(m, *this, arg(1)); }
    case 0x43ab20: return geninfo_claimed_0043ab20(m, arg(1));
    case 0x43aba0: { Frame f(sp_); return geninfo_interest_0043aba0(m, *this, arg(1), arg(2)); }
    case 0x4398e0: { Frame f(sp_); geninfo_add_004398e0(m, *this, arg(1), arg(2), f.caller); return 0; }
    case 0x439d00: { Frame f(sp_); geninfo_set_owner_00439d00(m, *this, arg(1), arg(2), f.caller); return 0; }
    case 0x43a030: { Frame f(sp_); geninfo_clear_interest_0043a030(m, *this, arg(1), f.caller, a.size() > 2 ? a[2] : 1U); return 0; }
    case 0x43a420: { Frame f(sp_); geninfo_set_interest_0043a420(m, *this, arg(1), f.caller, a.size() > 2 ? a[2] : 1U); return 0; }
    case 0x43ace0: { Frame f(sp_); geninfo_reset_0043ace0(m, *this); return 0; }
    case 0x3fb750: { Frame f(sp_); return client_map_remove_003fb750(m, *this, arg(0)); }
    // 132ln5h stage 2: the class callbacks 002e9d88 registered (0x0058c0b8 / 0x0058c0f8 / remove), their helpers.
    case 0x2d1ff0: { Frame f(sp_); net_human_create_002d1ff0(m, *this, arg(0), arg(1), f.caller); return 0; }
    case 0x2d1dc0: { Frame f(sp_); net_human_owner_002d1dc0(m, *this, arg(0), arg(1), arg(2), f.caller); return 0; }
    case 0x2d1f00: { Frame f(sp_); net_human_created_002d1f00(m, *this, arg(0), arg(1), f.caller); return 0; }
    case 0x2d1d50: net_human_removed_002d1d50(m); return 0;
    case 0x2d1d80: { Frame f(sp_); net_human_send_002d1d80(m, *this, arg(0)); return 0; }
    case 0x2d2110: { Frame f(sp_); net_human_release_002d2110(m, *this, arg(0), f.caller); return 0; }
    case 0x316980: { Frame f(sp_); net_human_link_block_00316980(m, *this, arg(0), arg(1)); return 0; }
    case 0x2c4ea0: { Frame f(sp_); net_human_link_counters_002c4ea0(m, *this, arg(0), arg(1)); return 0; }
    case 0x316a00: net_record_init_00316a00(m, arg(0)); return 0;
    case 0x316a30: { Frame f(sp_); return net_record_release_00316a30(m, *this, arg(0), arg(1)); }
    case 0x3fbb10: return net_map_object_003fbb10(m, arg(0));
    case 0x3fbba0: { Frame f(sp_); return net_next_id_003fbba0(m, *this); }
    case 0x16a580: { Frame f(sp_); team_data_created_0016a580(m, *this, arg(1), f.caller); return 0; }
    case 0x16a550: team_data_owner_0016a550(m); return 0;
    case 0x16a450: { Frame f(sp_); team_data_removed_0016a450(m, *this); return 0; }
    case 0x439560: { Frame f(sp_); geninfo_created_00439560(m, *this, arg(1), f.caller); return 0; }
    case 0x438c20: geninfo_removed_00438c20(m); return 0;
    case 0x433160: { Frame f(sp_); npc_info_created_00433160(m, *this, arg(1), f.caller); return 0; }
    case 0x432230: { Frame f(sp_); npc_info_owner_00432230(m, *this, arg(1), arg(2), f.caller); return 0; }
    case 0x4321d0: npc_info_removed_004321d0(m); return 0;
    case 0x437830: { Frame f(sp_); headset_created_00437830(m, *this, arg(1), f.caller); return 0; }
    // 134lt5: NetPathedGobj's callbacks (00212920): create (master, handle), field update (owner, handle, index), remove.
    case 0x212700: pathed_created_00212700(arg(1)); return 0;
    case 0x212540: pathed_update_00212540(arg(1), arg(2)); return 0;
    case 0x2128a0: pathed_removed_002128a0(arg(1)); return 0;
    // The lift classes (00165d50 / 00165d68 registrations) and NetGenerator's create/owner (00165c20).
    case 0x211de0: elevator_info_created_00211de0(arg(1)); return 0;
    case 0x211db0: m.write(0x5723c8, 1, 1); m.write(0x5723c8, 1, 0); return 0;  // busy toggle only
    case 0x212040: elevator_info_removed_00212040(arg(1)); return 0;
    case 0x2106f0: elevator_menu_created_002106f0(arg(1)); return 0;
    case 0x210620: elevator_menu_owner_00210620(arg(1)); return 0;
    case 0x210780: elevator_menu_removed_00210780(arg(1)); return 0;
    case 0x2c7ba0: generator_object_002c7ba0(arg(1), false); return 0;
    case 0x2c7b30: generator_object_002c7ba0(arg(1), true); return 0;

    case 0x437640: { Frame f(sp_); headset_owner_00437640(m, *this, arg(1), arg(2), f.caller); return 0; }
    case 0x4375d0: headset_removed_004375d0(m); return 0;
    case 0x3fb4b0: {
        Frame f(sp_);
        net_map_set_client_003fb4b0(m, *this, arg(0), arg(1), f.caller);
        // 134lt16: an NPC block's NPC info owner after cNetObj_SetOwner (logged when it is one of the port's blocks).
        if (npc_blocks_.contains(arg(0)) && m.read(dme::kInLevel, 1)) {
            const auto b = npc_info_bytes(arg(0));
            const auto line = "003fb4b0: NPC +c 0x" + hex8(arg(0)) + " SetOwner(" + std::to_string(static_cast<std::int32_t>(arg(1))) +
                              "): " + (b ? "owner " + std::to_string(b->owner) : std::string("no entry"));
            if (npc_owner_logged_[arg(0)] != line) log_.push_back(npc_owner_logged_[arg(0)] = line);
        }
        return 0;
    }
    case 0x4361c0: return npc_info_find_004361c0(m, arg(0), arg(1));
    case 0x4341f0: { Frame f(sp_); npc_info_apply_004341f0(m, *this, arg(0), arg(1), f.caller); return 0; }
    // 132ln5h12: NPCInfoObject.cc's owner drains and queues, the entry queries, the owner change, the spawn message
    // (vtable 0x004de240) and an actor's NetMap registration (research/NET_INLEVEL.md 4.22).
    case 0x432b10: { Frame f(sp_); npc_info_drain_adds_00432b10(m, *this, arg(1), f.caller); return 0; }
    case 0x432f50: { Frame f(sp_); npc_info_drain_interest_set_00432f50(m, *this, arg(1), arg(2)); return 0; }
    case 0x432910: { Frame f(sp_); npc_info_drain_interest_clear_00432910(m, *this, arg(1), arg(2)); return 0; }
    case 0x432750: { Frame f(sp_); npc_info_drain_owners_00432750(m, *this, arg(1), arg(2)); return 0; }
    case 0x432d00: { Frame f(sp_); npc_info_drain_alive_00432d00(m, *this, arg(1), arg(2)); return 0; }
    case 0x432510: { Frame f(sp_); npc_info_drain_owner_changes_00432510(m, *this, arg(1), arg(2)); return 0; }
    case 0x434aa0: { Frame f(sp_); npc_info_queue_add_00434aa0(m, *this, arg(1)); return 0; }
    case 0x435070: { Frame f(sp_); npc_info_queue_interest_00435070(m, *this, arg(1)); return 0; }
    // 132ln5h14: an NPC's deactivation (001b5190) clears the local interest (00433ce0 / 00434e20).
    case 0x433ce0: { Frame f(sp_); npc_info_clear_interest_00433ce0(m, *this, arg(0), arg(1), f.caller); return 0; }
    case 0x434e20: { Frame f(sp_); npc_info_queue_uninterest_00434e20(m, *this, arg(1)); return 0; }
    case 0x434d10: { Frame f(sp_); npc_info_queue_owner_00434d10(m, *this, arg(1)); return 0; }
    case 0x434920: { Frame f(sp_); npc_info_flush_00434920(m, *this, arg(1), f.caller); return 0; }
    case 0x435f30: { Frame f(sp_); npc_info_add_00435f30(m, *this, arg(0), arg(1), arg(2), f.caller); return 0; }
    case 0x435d80: {   // 134lt17: cNPCInfoObject::DisconnectOwner (0015a440's dropped-owner branch)
        Frame f(sp_);
        const auto a0 = arg(0), idp = arg(1), v = arg(2);
        const auto key = m.read(idp);
        npc_info_disconnect_owner_00435d80(m, *this, a0, idp, v, f.caller);
        log_.push_back("00435d80: NPC +c 0x" + hex8(key) + " DisconnectOwner(" + std::to_string(static_cast<std::int32_t>(v)) + ")");
        return 0;
    }
    case 0x434600: {   // 134lt17: logged (the owner changes of the NPC transfer)
        const auto a0 = arg(0), idp = arg(1), v = arg(2);
        const auto key = m.read(idp);
        const auto owner_of = [&]() -> int {
            const auto found = call(m, 0x4361c0, {idp, 0});
            return found ? static_cast<int>(m.read(found + 4, 1)) : -2;
        };
        const auto before = owner_of();
        {
            Frame f(sp_);
            npc_info_set_owner_00434600(m, *this, a0, idp, v, f.caller);
        }
        const auto after = owner_of();
        if (before != after)
            log_.push_back("00434600: NPC +c 0x" + hex8(key) + " SetOwner(" + std::to_string(static_cast<std::int32_t>(v)) + "): owner " +
                           std::to_string(before) + " -> " + std::to_string(after));
        return 0;
    }
    case 0x4344a0: { Frame f(sp_); npc_info_set_owner_key_004344a0(m, *this, arg(0), arg(1), arg(2), f.caller); return 0; }
    case 0x434440: { Frame f(sp_); return npc_info_owner_of_00434440(m, *this, arg(0), arg(1)); }
    case 0x434380: { Frame f(sp_); return npc_info_next_owner_00434380(m, *this, arg(0), arg(1)); }
    case 0x4340c0: { Frame f(sp_); return npc_info_others_interested_004340c0(m, *this, arg(1)); }
    case 0x434190: { Frame f(sp_); return npc_info_interested_00434190(m, *this, arg(1), arg(2)); }
    // 132ln5h13: the owner's per-NPC contact byte (0014bff0 at 0014c510) and its alive-map queue.
    case 0x433ec0: { Frame f(sp_); return npc_info_contact_00433ec0(m, *this, arg(1), arg(2)); }
    case 0x433f20: { Frame f(sp_); npc_info_set_contact_00433f20(m, *this, arg(0), arg(1), arg(2), f.caller); return 0; }
    case 0x434be0: { Frame f(sp_); npc_info_queue_alive_00434be0(m, *this, arg(1), arg(2), f.caller); return 0; }
    case 0x4343e0: { Frame f(sp_); return npc_info_owner_004343e0(m, *this, arg(0), arg(1), f.caller); }
    case 0x3fbc40: { Frame f(sp_); return npc_owned_locally_003fbc40(m, *this, arg(0)); }
    case 0x3fb340: { Frame f(sp_); return net_map_client_003fb340(m, *this, arg(0)); }
    case 0x1856d0: { Frame f(sp_); actor_net_register_001856d0(m, *this, arg(0)); return 0; }
    case 0x21df80: { Frame f(sp_); return spawn_message_destroy_0021df80(m, *this, arg(0), arg(1)); }
    case 0x2d0ee0: { Frame f(sp_); return spawn_message_clone_002d0ee0(m, *this, arg(0)); }
    case 0x2d1100: { Frame f(sp_); return spawn_message_serialise_002d1100(m, *this, arg(0), arg(1), arg(2), arg(5), arg(6)); }
    case 0x2d1290: { Frame f(sp_); return spawn_message_build_002d1290(m, *this, arg(0), arg(1), f.caller); }
    case 0x2d11d0: { Frame f(sp_); ++spawns_received_; return spawn_message_receive_002d11d0(m, *this, arg(3), f.caller); }
    // 132ln5h14: the despawn message (vtable 0x004de260) and its receive (002d16e0 registers 002d1810 for 0x0051f070).
    case 0x220350: { Frame f(sp_); return despawn_message_destroy_00220350(m, *this, arg(0), arg(1)); }
    case 0x2d15c0: { Frame f(sp_); return despawn_message_clone_002d15c0(m, *this, arg(0)); }
    case 0x2d1790: { Frame f(sp_); return despawn_message_serialise_002d1790(m, *this, arg(0), arg(1), arg(2), arg(5), arg(6)); }
    case 0x2d1810: { Frame f(sp_); ++despawns_received_; return despawn_message_receive_002d1810(m, *this, arg(3), f.caller); }
    // 132ln5h14c: the health message (vtable 0x004e0ee0) and its receive (00431b10 registers 00431a70 for 0x00582748).
    case 0x3cc670: { Frame f(sp_); return health_message_destroy_003cc670(m, *this, arg(0), arg(1)); }
    case 0x431960: { Frame f(sp_); return health_message_clone_00431960(m, *this, arg(0)); }
    case 0x431bc0: { Frame f(sp_); return health_message_serialise_00431bc0(m, *this, arg(0), arg(1), arg(2), arg(5), arg(6)); }
    case 0x431a70: { Frame f(sp_); ++healths_received_; return health_message_receive_00431a70(m, *this, arg(3), f.caller); }
    // 134lt16: cNetActivateAndControlMsg (vtable 0x004e0ea0) and its receive (0042cbb0 registers 0042ccc0 for 0x00582688).
    case 0x42ca40: { Frame f(sp_); return activate_control_message_destroy_0042ca40(m, *this, arg(0), arg(1)); }
    case 0x42caa0: { Frame f(sp_); return activate_control_message_clone_0042caa0(m, *this, arg(0)); }
    case 0x42cc40: {
        Frame f(sp_);
        const auto r = activate_control_message_serialise_0042cc40(m, *this, arg(0), arg(1), arg(2), arg(5), arg(6));
        if (r == 0xc) ++activate_controls_sent_;
        return r;
    }
    case 0x42ccc0: {
        const auto available = dme_->incoming_message_remaining();
        if (available != 0xffffffffU && available < 12)
            unhosted(address, "a truncated cNetActivateAndControlMsg");
        Frame f(sp_);
        ++activate_controls_received_;
        log_.push_back("0042ccc0: cNetActivateAndControlMsg received for key 0x" + hex8(m.read(arg(3) + 4)));
        try {
            return activate_control_message_receive_0042ccc0(m, *this, arg(3), f.caller);
        } catch (...) {
            m.write(dme::kBusy, 1, 0);
            throw;
        }
    }
    // 134eq1: the network game's start NetPlayGameMsg (vtable 0x004e0ec0) and its receive (00431890 registers 00431850).
    case 0x429b30: { Frame f(sp_, 0x100); play_game_send_00429b30(m, *this, f.caller); return 0; }
    case 0x429ba0: { Frame f(sp_); return play_game_message_destroy_00429ba0(m, *this, arg(0), arg(1)); }
    case 0x431750: { Frame f(sp_); return play_game_message_clone_00431750(m, *this, arg(0)); }
    case 0x431900: { Frame f(sp_); return play_game_message_serialise_00431900(m, *this, arg(0), arg(1), arg(2), arg(5), arg(6)); }
    case 0x431850: { ++play_games_received_; log_.push_back("00431850: NetPlayGameMsg received (00572400 set while 005721d0)"); return play_game_receive_00431850(m); }
    // 132ln5h14c: the damage message (vtable 0x004e08a0) and its receive (net_registrations: 004081e0 for 0x005716f8).
    case 0x1880e0: { Frame f(sp_); return damage_message_destroy_001880e0(m, *this, arg(0), arg(1)); }
    case 0x407f40: { Frame f(sp_); return damage_message_clone_00407f40(m, *this, arg(0)); }
    case 0x4083d0: { Frame f(sp_); return damage_message_serialise_004083d0(m, *this, arg(0), arg(1), arg(2), arg(5), arg(6)); }
    case 0x4081e0: { Frame f(sp_); ++damages_received_; return damage_message_receive_004081e0(m, *this, arg(3), f.caller); }
    // 132ln5h14c: the death action (vtable 0x004e01e0) and its receive (net_registrations: 003e4f70 for 0x0055a220).
    case 0x184eb0: { Frame f(sp_); return death_action_destroy_00184eb0(m, *this, arg(0), arg(1)); }
    case 0x3e7370: { Frame f(sp_); return death_action_clone_003e7370(m, *this, arg(0)); }
    case 0x3e6270: { Frame f(sp_); return death_action_serialise_003e6270(m, *this, arg(0), arg(1), arg(2), arg(5), arg(6)); }
    case 0x3e4f70: {
        Frame f(sp_);
        if (const auto available = dme_->incoming_message_remaining();
            available != 0xffffffffU && available < 0x10)
            unhosted(0x3e4f70, "a truncated cCharActionMsg_Int");
        const auto action = m.read(arg(3) + 8, 1);
        const auto kind = m.read(arg(3) + 9, 1);
        const bool death = action == 0x42 && kind == 2;
        if (death) ++deaths_received_;
        // PORT-ONLY diagnostic (134lt15): a death action 003e4f70 consumed without a delivery (no NetMap object of
        // the key: 003fbb10 answered 0) is reported to the play (take_dropped_deaths).
        const auto key = m.read(arg(3) + 4);
        const auto queued = remote_deaths_.size();
        const bool in_level = m.read(dme::kInLevel, 1) != 0;
        const auto r = death_action_receive_003e4f70(m, *this, arg(3), f.caller);
        if (death && in_level && remote_deaths_.size() == queued) dropped_deaths_.push_back(key);
        return r;
    }
    // 132ln5h13: the "Generator Message" (vtable 0x004db600) and the "GeneratorBase Message" receive.
    case 0x157d20: { Frame f(sp_); return generator_release_message_destroy_00157d20(m, *this, arg(0), arg(1)); }
    case 0x222410: { Frame f(sp_); return generator_release_message_clone_00222410(m, *this, arg(0)); }
    case 0x21d370: { Frame f(sp_); return generator_release_message_serialise_0021d370(m, *this, arg(0), arg(1), arg(2), arg(5), arg(6)); }
    case 0x157d90: return generator_base_message_destroy_00157d90(m,*this,arg(0),arg(1));
    case 0x21d990: return despawned_npc_message_destroy_0021d990(m,*this,arg(0),arg(1));
    case 0x21da00: return spawned_npc_message_destroy_0021da00(m,*this,arg(0),arg(1));
    case 0x222530: return despawned_npc_message_clone_00222530(m,*this,arg(0));
    case 0x222640: return spawned_npc_message_clone_00222640(m,*this,arg(0));
    case 0x222750: return generator_base_message_clone_00222750(m,*this,arg(0));
    case 0x21d420: return despawned_npc_message_serialise_0021d420(m,*this,arg(0),arg(1),arg(2),arg(5),arg(6));
    case 0x21d4d0: return spawned_npc_message_serialise_0021d4d0(m,*this,arg(0),arg(1),arg(2),arg(5),arg(6));
    case 0x21d580: return generator_base_message_serialise_0021d580(m,*this,arg(0),arg(1),arg(2),arg(5),arg(6));
    case 0x21d6c0: {
        Frame f(sp_, 0x200);
        ++generator_releases_received_;
        struct ReceiveHost final : LevelLoadHost {
            LanNetCore& core;
            explicit ReceiveHost(LanNetCore& c):core(c){}
            std::uint32_t call(LevelLoadMemory& mem,std::uint32_t fn,
                               std::initializer_list<std::uint32_t> args) override {
                if(fn==0x40c540 && !core.original_object_scopes_.contains(mem.read(0x571740)))
                    return core.lookup_gobj(mem.read(*args.begin()),false);
                return core.call(mem,fn,args);
            }
        } receiver(*this);
        return generator_base_message_receive_0021d6c0(m, receiver, arg(3), f.caller);
    }
    // 134x3c: nMSGGAME::cGeneratorDataMessage (vtable 0x004db5e0) and its receive (0021d190 registers 0021d240 for
    // 0x004f56d0, category 2 ID 8).
    case 0x21c940: { Frame f(sp_); return generator_data_message_destroy_0021c940(m, *this, arg(0), arg(1)); }
    case 0x21c830: { Frame f(sp_); return generator_data_message_clone_0021c830(m, *this, arg(0)); }
    case 0x21d110: { Frame f(sp_); return generator_data_message_serialise_0021d110(m, *this, arg(0), arg(1), arg(2), arg(5), arg(6)); }
    case 0x21d240: {
        Frame f(sp_, 0x100);
        ++generator_data_received_;
        return generator_data_message_receive_0021d240(m, *this, arg(3), f.caller);
    }
    case 0x222870: return 1;  // the generator's virtual +0x18 (networked; jr ra, li v0 1)
    // The NPC controllers' virtual functions: the AI controller 0x004d9380 (+0x54 0012f370: 0, +0x58 0015b7e0: 1,
    // +0x5c 001535d0: 0, +0x88 001489c0: 1) and the remote NPC controller 0x004de2a0 (+0x54 002d2a90: 0, +0x58
    // 002d2aa0: 0, +0x5c 002d2b20: 1, +0x88 002d2a80: 2); +0x44 00157a40 (both).
    case 0x12f370: case 0x2d2a90: case 0x2d2aa0: return 0;
    case 0x15b7e0: case 0x1489c0: case 0x2d2b20: return 1;
    case 0x2d2a80: return 2;
    case 0x157a40: {
        const auto actor = m.read(arg(0) + 0x30), key = m.read(actor + 0xc);
        if (npc_block(key) != actor || m.read(actor + 0x58) != arg(0))
            unhosted(address, "readiness of an unregistered NPC controller");
        if (!npc_readiness_host_) unhosted(address, "NPC readiness without the live actor/controller");
        return npc_readiness_host_(key) ? 1U : 0U;
    }
    case 0x1b2e90: { Frame f(sp_, 0x400); return human_left_check_001b2e90(m, *this, arg(0), f.caller); }
    case 0x1b2d20: { Frame f(sp_); human_weapon_sync_001b2d20(m, *this, arg(0),
        [&](auto inventory,auto wanted){capture_weapon_comparison(m,inventory,wanted);}); return 0; }
    case 0x140e10: case 0x1535d0: return 0;  // the controllers' virtual +0x58 / +0x5c (jr ra; move v0, zero)
    case 0x3cc990: {  // 003cc990(human, hp, a2)
        // In 001b1710's section (a2 1: the owner's health on a non-owner) the play applies it (pending_health_).
        if (section_human_) {
            m.write(arg(0) + 0x40, 4, std::bit_cast<std::uint32_t>(static_cast<float>(static_cast<std::int32_t>(arg(1)))));
            if (arg(2) == 1) pending_health_ = static_cast<std::int32_t>(arg(1));
            return 0;
        }
        // 132ln5h14c: natively (a2 0 in a network game sends the health message); a2 1 outside a section is the
        // health message's receive 00431a70 (0040c540's object): kept for the play.
        Frame f(sp_);
        health_set_003cc990(m, *this, arg(0), arg(1), arg(2), f.caller);
        if (arg(2) == 1) {
            RemoteHealth h;
            h.local_player = arg(0) == kLocalPlayer;
            h.key = h.local_player ? local_player_key() : human_key(arg(0)) ? human_key(arg(0)) : m.read(arg(0) + 0xc);
            h.hp = static_cast<std::int32_t>(arg(1));
            remote_healths_.push_back(h);
        }
        return 0;
    }
    case 0x128aa8: {  // snprintf(a0, a1, a2): the texts it gets here have no conversions
        std::string text;
        for (std::uint32_t k = 0; auto b = m.read(arg(2) + k, 1); ++k) {
            if (b == '%') unhosted(address, "an snprintf format with a conversion");
            text.push_back(static_cast<char>(b));
        }
        if (arg(1)) {
            if (text.size() >= arg(1)) text.resize(arg(1) - 1);
            m.copy(arg(0), text.c_str());
        }
        log_.push_back("128aa8: " + text);
        return static_cast<std::uint32_t>(text.size());
    }
    case 0x3fdb50: return arg(0);  // PORT-ONLY: the localized text of a key: the key itself (no text tables here)
    case 0x12f5d0: return arg(0) + (arg(1) << 4) + 0xf0;  // a client's name slot (empty here: the names are not mirrored)
    case 0x128bd0: {  // sprintf(a0, a1, ...): %s only
        std::string text;
        std::size_t next = 2;
        for (std::uint32_t k = 0; auto b = m.read(arg(1) + k, 1); ++k) {
            if (b != '%') { text.push_back(static_cast<char>(b)); continue; }
            const auto c = m.read(arg(1) + ++k, 1);
            if (c != 's') unhosted(address, "a sprintf format other than %s");
            for (std::uint32_t j = 0; auto s = m.read(arg(next) + j, 1); ++j) text.push_back(static_cast<char>(s));
            ++next;
        }
        m.copy(arg(0), text.c_str());
        return static_cast<std::uint32_t>(text.size());
    }
    case 0x3fa3f0: {  // PORT-ONLY: the HUD's message line (a0 the HUD +0x100, a1 the text, a2 the colour): logged
        hud_line_.clear();
        for (std::uint32_t k = 0; auto b = m.read(arg(1) + k, 1); ++k) hud_line_.push_back(static_cast<char>(b));
        log_.push_back("003fa3f0: HUD message \"" + hud_line_ + "\"");
        return 0;
    }
    case 0x1314f0: return kPlayerBlocks;  // PORT-ONLY: the game's player block of a client (001b2e90 clears +0xb70)
    case 0x18c770:  // PORT-ONLY: the human's state 3 (the leaving character's engine state): not ported
        return 0;
    case 0x2ec2a8: {  // the DME object release (002dec60, native)
        Frame f(sp_);
        const auto r = dme_library_call(m, *this, address, list, f.caller);
        log_.push_back("002ec2a8: the DME object " + hex8(arg(0)) + " released (" + hex8(r) + ")");
        return r;
    }
    case 0x40b720: {  // PORT-ONLY: the character list's remove: the remote human's key is forgotten
        if (original_object_scopes_.contains(arg(0))) {
            Frame f(sp_, 0x30); object_scope_remove_0040b720(m, *this, arg(0), arg(1)); return 0;
        }
        if (arg(0) != kCharacters) unhosted(address, "a character list other than the port's");
        std::erase_if(remote_keys_, [&](const auto& e) {
            if(e.second!=arg(1))return false;
            shock_target_tokens_.erase(e.first);
            return true;});
        remote_positions_.erase(arg(1));
        return 0;
    }
    case 0x257040: {  // 134lt6: 001b2e90's last call, 00257040(client): the backpacks the client owned (the play's)
        if (remote_left_.empty() || remote_left_.back().client != static_cast<std::uint16_t>(arg(0)))
            unhosted(0x257040, "a backpack release for a client whose human 001b2e90 did not release");
        remote_left_.back().backpacks_00257040 = true;
        if(!remote_human_lifecycle_.empty()&&remote_human_lifecycle_.back().kind==RemoteHumanLifecycle::Kind::left)
            remote_human_lifecycle_.back().left.backpacks_00257040=true;
        return 0;
    }
    case kFnLeave: {  // PORT-ONLY: the remote human's release (virtual +0x60, a1 = 1)
        RemoteLeft left;
        left.key = m.read(arg(0) + 0x10);
        left.client = static_cast<std::uint16_t>(((m.read(arg(0) + 0xc) >> 24) & 0x7fU) - 1U);
        left.human = arg(0);
        if(const auto token=remote_human_tokens_by_address_.find(left.human);token!=remote_human_tokens_by_address_.end()){
            left.token=token->second;
            remote_human_tokens_by_address_.erase(token);
        }
        left.message = hud_line_;
        remote_left_.push_back(left);
        RemoteHumanLifecycle lifecycle;
        lifecycle.kind=RemoteHumanLifecycle::Kind::left;
        lifecycle.left=left;
        append_human_lifecycle(std::move(lifecycle));
        std::erase_if(remote_moves_, [&](const RemoteMove& u) { return u.human == left.human; });  // its stale data
        log_.push_back("001b2e90: remote human key " + hex8(left.key) + " of client " + std::to_string(left.client) +
                       " removed (its client left)");
        return 0;
    }
    case 0x406ec0: {  // 132ln5h6: the message's compact appearance into 002c6b70's descriptor
        if (!part_cache_) return 0;  // PORT-ONLY: no level part cache: the figure keeps its own parts
        // The message is 0x430 bytes; its compact (from +0x30) is at most 0x400 of them.
        std::vector<std::uint8_t> compact(0x400);
        for (std::uint32_t k = 0; k < compact.size(); ++k) compact[k] = static_cast<std::uint8_t>(m.read(arg(1) + k, 1));
        AgentPacking packing{};
        for (std::uint32_t k = 0; k < packing.size(); ++k) packing[k] = static_cast<std::uint8_t>(m.read(arg(0) + k, 1));
        agent_packing_expand(*part_cache_, compact, packing);
        for (std::uint32_t k = 0; k < packing.size(); ++k) m.write(arg(0) + k, 1, packing[k]);
        return 0;
    }
    // 132ln5h11: the generators' messages (research/NET_INLEVEL.md 4.21).
    case 0x16fc70: { Frame f(sp_); return disable_message_destroy_0016fc70(m, *this, arg(0), arg(1)); }
    case 0x16fd90: { Frame f(sp_); return enable_message_destroy_0016fd90(m, *this, arg(0), arg(1)); }
    case 0x3ff3b0: { Frame f(sp_); return disable_message_clone_003ff3b0(m, *this, arg(0)); }
    case 0x3ff690: { Frame f(sp_); return enable_message_clone_003ff690(m, *this, arg(0)); }
    // 003fb020's serialiser call (msg, key, typeptr, clock, t0, cap, buf).
    case 0x3ff570: { Frame f(sp_); return disable_message_serialise_003ff570(m, *this, arg(0), arg(1), arg(2), arg(5), arg(6)); }
    case 0x3ff850: { Frame f(sp_); return enable_message_serialise_003ff850(m, *this, arg(0), arg(1), arg(2), arg(5), arg(6)); }
    // 134lt6: cNetNPCMsgs.
    case 0x2d6380: { Frame f(sp_); return npc_message_destroy_002d6380(m, *this, arg(0), arg(1)); }
    case 0x2d6250: { Frame f(sp_); return npc_message_clone_002d6250(m, *this, arg(0)); }
    case 0x2d7100: { Frame f(sp_); return npc_message_serialise_002d7100(m, *this, arg(0), arg(1), arg(2), arg(5), arg(6)); }
    case 0x2d7190: { Frame f(sp_); return receive_npc_message_002d7190(arg(3)); }
    case 0x3167c0: { Frame f(sp_); return receive_shatter_003167c0(arg(3)); }   // 134lt18: cNetShatterMsg
    case 0x3ff140: { Frame f(sp_); return receive_basic_action(arg(2), arg(3)); }
    case 0x3e4e90: case 0x3e4da0: case 0x3e4cc0: case 0x3e4be0:
    case 0x3e4af0: case 0x3e49b0: case 0x3e4240: {
        Frame f(sp_);
        return receive_typed_action(address, arg(2), arg(3));
    }
    case 0x270030: case 0x270210: case 0x270390: case 0x26fd50: case 0x26fa90: case 0x26f850: case 0x26f610:
    case 0x26f1d0: case 0x26f400: { Frame f(sp_); return receive_ai_notice(address, arg(2), arg(3)); }
    case 0x316d10: { Frame f(sp_); return receive_weapon_message_00316d10(arg(2), arg(3)); }
    case 0x316480: { Frame f(sp_); return receive_score_00316480(arg(2), arg(3)); }
    case 0x316c80: {  // cNetWeaponMsg_Pack: 0x18 bytes, type word *0052acd0.
        if (arg(5) < 0x18 || !arg(6)) return 0xffffffffU;
        const auto transport = static_cast<std::int32_t>(m.read(arg(0) + 0x18));
        m.write(arg(6), 4, call(m, 0x42b1a0, {0}) << 2 | (transport < 4 ? static_cast<std::uint32_t>(transport) & 3U : 3U));
        m.write(arg(6) + 4, 4, arg(1));
        m.write(arg(6) + 8, 1, m.read(arg(0) + 0x2c, 1));
        m.write(arg(6) + 0xc, 4, m.read(arg(0) + 0x30));
        m.write(arg(6) + 0x10, 1, m.read(arg(0) + 0x34, 1));
        m.write(arg(6) + 0x14, 4, m.read(arg(0) + 0x38));
        if (!arg(2)) return 0xffffffffU;
        m.write(arg(2), 4, m.read(0x52acd0));
        return 0x18;
    }
    case 0x270180: case 0x270330: case 0x270500: case 0x26ff60: case 0x26fc80: case 0x26f9e0: case 0x26f7a0:
    case 0x26f360: case 0x26f570: {
        // (msg, key, &type, a3, t0, len, buf): -1 unless len reaches the record and buf is set; Event_PackHeader
        // 003c9ca0 {clock << 2 | transport, key}; +1c = 0x40 (not cAIDeactivatedMsg_Pack); the size with a type pointer.
        const AiNoticeClass* c = nullptr;
        for (const auto& k : kAiNoticeClasses)
            if (k.pack == address) c = &k;
        const auto msg = arg(0), len = arg(5), buf = arg(6);
        const auto minimum = c->layout == AiNoticeLayout::gobj && c->size == 0x10 ? 0x10U : c->size;
        if (len < minimum || !buf) return 0xffffffffU;
        const auto transport = static_cast<std::int32_t>(m.read(msg + 0x18));
        m.write(buf, 4, call(m, 0x42b1a0, {0}) << 2 | (transport < 4 ? static_cast<std::uint32_t>(transport) & 3U : 3U));
        m.write(buf + 4, 4, arg(1));
        switch (c->layout) {
        case AiNoticeLayout::receiver_only: break;
        case AiNoticeLayout::gobj:   // AIMsg_PackBase / cAIDeadMsg_Pack: the +24 object's +c
            m.write(msg + 0x1c, 4, 0x40);
            m.write(buf + 8, 4, m.read(m.read(msg + 0x24) + 0xc));
            break;
        case AiNoticeLayout::gobj_flag:
            m.write(msg + 0x1c, 4, 0x40);
            m.write(buf + 8, 4, m.read(m.read(msg + 0x24) + 0xc));
            m.write(buf + 0xc, 1, m.read(msg + 0x28, 1));
            break;
        case AiNoticeLayout::node:   // AINodeMsg_PackBase: each node's +78, -1 for none
            m.write(buf + 8, 4, m.read(msg + 0x24) ? m.read(m.read(msg + 0x24) + 0x78) : 0xffffffffU);
            m.write(buf + 0xc, 4, m.read(msg + 0x28) ? m.read(m.read(msg + 0x28) + 0x78) : 0xffffffffU);
            m.write(msg + 0x1c, 4, 0x40);
            break;
        }
        if (!arg(2)) return 0xffffffffU;
        m.write(arg(2), 4, m.read(c->type));
        return c->size;
    }
    case 0x3ff5d0: return receive_system_enabled(arg(3), false);
    case 0x3ff8b0: return receive_system_enabled(arg(3), true);
    case 0x3ff650: { Frame f(sp_); disable_message_send_003ff650(m, *this, arg(0), arg(1), arg(2)); return 0; }
    case 0x3ff930: { Frame f(sp_); enable_message_send_003ff930(m, *this, arg(0), arg(1)); return 0; }
    case 0x3ce850: { Frame f(sp_); return nearest_player_003ce850(m, *this, arg(0), arg(1), f.caller); }
    case 0x3fb8d0: return client_player_003fb8d0(static_cast<std::int32_t>(arg(0)));
    case kFnGenPosition: {  // PORT-ONLY: a generator block's position virtual +0xc0(out, generator, -1)
        for (std::uint32_t k = 0; k < 16; k += 4) m.write(arg(0) + k, 4, m.read(arg(1) + 0x30 + k));
        return arg(0);
    }
    case kFnHumanPosition: {  // PORT-ONLY: a player's position virtual +0xc0(out, human, -1) (the header)
        std::array<float, 3> p{};
        if (arg(1) == kLocalPlayer) {
            for (std::uint32_t c = 0; c < 3; ++c) p[c] = std::bit_cast<float>(m.read(kPlayerComponent + 0x40 + c * 4));
        } else {
            const auto found = remote_positions_.find(arg(1));
            if (found == remote_positions_.end()) unhosted(0x3ce850, "the position of a human that is not a player");
            // The queued movement's destination is not GetPos. Ask the
            // incarnation-checked live actor provider; before materialization
            // only the constructor's position is available.
            p = found->second;
            if (remote_target_position_) {
                const auto key = human_key(arg(1));
                if (key) if (const auto pose = remote_target_position_(key, remote_human_token(key)))
                    p = {(*pose)[0], (*pose)[1], (*pose)[2]};
            }
        }
        for (std::uint32_t c = 0; c < 3; ++c) m.write(arg(0) + c * 4, 4, std::bit_cast<std::uint32_t>(p[c]));
        m.write(arg(0) + 12, 4, std::bit_cast<std::uint32_t>(1.0F));
        return arg(0);
    }
    case kFnDamage: {  // PORT-ONLY: the damage virtual +0x100 (003ccb00) from 004081e0: the play's actor takes it
        if (arg(4) || arg(5) != 1 || arg(6))
            unhosted(0x3ccb00, "a damage virtual +0x100 other than 004081e0's (t0 0, quiet 1, t2 0)");
        RemoteDamage d;
        d.local_player = arg(0) == kLocalPlayer;
        d.victim_key = lan_id(m, arg(0));
        d.source_key = lan_id(m, arg(1));
        d.source_human_token=shock_target_token(d.source_key);
        d.source_remote_human=remote_human_token(d.source_key)!=0;
        if(d.source_human_token&&shock_actor_binding_&&!d.source_remote_human)
            d.source_actor_incarnation=shock_actor_binding_(d.source_key);
        if(!d.source_human_token&&melee_gobj_generation_)
            d.source_gobj_generation=melee_gobj_generation_(d.source_key);
        d.category = static_cast<std::uint8_t>(arg(2));
        d.type = static_cast<std::uint8_t>(arg(3));
        d.amount = std::bit_cast<float>(arg(7));
        remote_damages_.push_back(d);
        return 0;
    }
    case kFnGenEnable:
    case kFnGenDisable: {  // PORT-ONLY: the generator's virtual +0x28 (00220e60) / +0x2c (00220d00): the play's
        const bool enable = address == kFnGenEnable;
        const auto id = m.read(arg(0) + 0xc);
        if (!generator_receiver_)
            unhosted(enable ? 0x220e60 : 0x220d00, "a generator's remote " + std::string(enable ? "enable" : "disable") +
                                                       " without the play's generators");
        log_.push_back(std::string(enable ? "003ff8b0: cEnableMsg" : "003ff5d0: cDisableMsg") + " for generator " +
                       std::to_string(id) + " (client " + std::to_string(static_cast<std::int32_t>(arg(1))) + ")");
        generator_receiver_(id, static_cast<std::int32_t>(arg(1)), enable);
        return 0;
    }
    case 0x2212d0:
    case 0x221420: {
        const auto id = m.read(arg(0) + 0xc);
        if (generator_block(id) != arg(0)) unhosted(address, "a generator activation on an unregistered generator");
        if (!generator_activation_receiver_) unhosted(address, "a generator activation without the play's generators");
        const bool active = address == 0x2212d0;
        generator_activation_receiver_(id, active);
        m.write(arg(0) + 0x2d, 1, active ? 1 : 0);
        return 0;
    }
    case kFnGenSendCreated: {
        const auto id = m.read(arg(0) + 0xc);
        if (generator_block(id) != arg(0)) unhosted(0x21da70, "a non-generator SendCreated object");
        send_generator_created(id, static_cast<std::int32_t>(arg(1)));
        return 1;
    }
    case kFnNpcNodeActive: {  // PORT-ONLY: cNetNPC_IsNodeInActiveTerrain 002d2ab0 (controller +0x94): the play's answer
        const auto key = m.read(m.read(arg(0) + 0x30) + 0xc);
        if (!npc_terrain_hosts_.node_active) unhosted(0x2d2ab0, "the remote NPC's node terrain without the play's host");
        return npc_terrain_hosts_.node_active(key) ? 1U : 0U;
    }
    // 134lt11: the NPC ownership transfer's copy message (lan_net_core.hpp, NpcTransferHosts).
    case 0x15b820: case 0x15b850: return 0;   // jr ra; nop
    case 0x15b810: {                          // sb a1, 0x5d(a0)
        m.write(arg(0) + 0x5d, 1, arg(1) & 0xffU);
        if (!npc_transfer_hosts_.set_transferring) unhosted(0x15b810, "the controller's +5d without the play's NPC");
        npc_transfer_hosts_.set_transferring(m.read(m.read(arg(0) + 0x30) + 0xc), (arg(1) & 0xffU) != 0);
        return 0;
    }
    case 0x158350: { Frame f(sp_); return npc_get_copy_msg_00158350(arg(0)); }
    case 0x2d29c0: { Frame f(sp_); npc_convert_to_npc_002d5ee0(arg(0), arg(1) + 0x30); return 0; }
    case 0x2d5ee0: { Frame f(sp_); npc_convert_to_npc_002d5ee0(arg(0), arg(1)); return 0; }
    case 0x148cd0: { Frame f(sp_); npc_restore_00148cd0(arg(0), arg(1)); return 0; }   // 134lt17
    case 0x2c5460: { Frame f(sp_); return copy_message_destroy_002c5460(m, *this, arg(0), arg(1)); }
    case 0x2c54c0: { Frame f(sp_); return copy_message_clone_002c54c0(m, *this, arg(0)); }
    case 0x1325e0: case 0x139ba0: case 0x139bb0:
    case 0x132020: return transfer_vector_copy_00132020(m, arg(0), arg(1));
    case 0x2c5a70: return transfer_state_copy_002c5a70(m, arg(0), arg(1));
    case 0x2c5a80: return transfer_regions_copy_002c5a80(m, arg(0), arg(1));
    case 0x2c5f20: return npc_transfer_assign_002c5f20(m, arg(0), arg(1));
    case 0x2c5ee0: return ai_target_transfer_assign_002c5ee0(m, arg(0), arg(1));
    case 0x2c5e50: return path_navigator_transfer_assign_002c5e50(m, arg(0), arg(1));
    case 0x2c5e20: return path_transfer_assign_002c5e20(m, arg(0), arg(1));
    case 0x2c5d90: return target_awareness_assign_002c5d90(m, arg(0), arg(1));
    case 0x16e170: return state_machine_change_0016e170(m, arg(0), arg(1), arg(2));
    case 0x15ad10: return npc_transfer_construct_0015ad10(m, arg(0));
    case 0x15acd0: { Frame f(sp_); return ai_transfer_construct_0015acd0(m, *this, arg(0)); }
    case 0x15acc0: return ai_target_transfer_construct_0015acc0(arg(0));
    case 0x15acb0: return path_navigator_transfer_construct_0015acb0(arg(0));
    case 0x15aca0: return path_transfer_construct_0015aca0(arg(0));
    case 0x15ac90: return transfer_object_id_construct_0015ac90(m, arg(0), arg(1));
    case 0x15ac70: return target_awareness_construct_0015ac70(m, arg(0));
    case 0x1584b0: { Frame f(sp_); return network_transfer_construct_001584b0(m, *this, arg(0)); }
    case 0x2c5590: { Frame f(sp_); return network_transfer_copy_002c5590(m, *this, arg(0), arg(1)); }
    case 0x2c5c80: { Frame f(sp_); return copy_message_serialise_002c5c80(m, *this, arg(0), arg(1), arg(2), arg(5), arg(6)); }
    case 0x2c60f0: {
        Frame f(sp_);
        return copy_message_build_002c60f0(m, *this, arg(0), arg(1));
    }
    case 0x2c5b80: {
        const auto available = dme_->incoming_message_remaining();
        if (available != 0xffffffffU && available < 0x2f0)
            unhosted(address, "a truncated cNetCopyMsg");
        Frame f(sp_, 0x400);
        ++copy_messages_received_;
        try {
            return copy_message_receive_002c5b80(m, *this, arg(3), f.caller);
        } catch (...) {
            m.write(dme::kBusy, 1, 0);
            throw;
        }
    }
    // 134lt13: the NPC ownership transfer's NetObjectMgr part (dme_game: net_transfer_*, transfer_recv_message_*), the
    // enabled list 0x004ea1b0 (00157800 / 00157940 / 0015b060 / 0015b220) and the actor's +60(0) / 0042d790 on a block.
    case 0x42d310: { Frame f(sp_); net_add_copy_msg_0042d310(m, *this, arg(0), arg(1)); return 0; }
    case 0x42d360: { Frame f(sp_); ++transfer_requests_; net_transfer_request_0042d360(m, *this, arg(0), arg(1), f.caller); return 0; }
    case 0x15ac10: { Frame f(sp_); return switch_controllers_message_destroy_0015ac10(m, *this, arg(0), arg(1)); }
    case 0x15b470: { Frame f(sp_); return switch_controllers_message_clone_0015b470(m, *this, arg(0)); }
    case 0x1b3b60: {
        // Timer class falls through human and GOBJ handlers to container children.
        if(m.read(m.read(arg(1)+4))==m.read(0x4f8580))
            return call(m,0x3caca0,{arg(0),arg(1)});
        if (m.read(arg(1)) != 0x4d9300 && m.read(arg(1)) != 0x4e0ea0)
            unhosted(address, "an unsupported human message-handler branch");
        return npc_notice_001b3b60(arg(0), arg(1));
    }
    case 0x42ce10: { Frame f(sp_); net_transfer_received_0042ce10(m, *this, arg(0), f.caller); return 0; }
    case 0x42d300: case 0x42d110: { Frame f(sp_); ++transfer_timers_removed_; net_remove_transfer_timer_0042d110(m, *this, arg(0)); return 0; }
    case 0x42ced0: { Frame f(sp_); return transfer_recv_message_destroy_0042ced0(m, *this, arg(0), arg(1)); }
    case 0x43ff70: { Frame f(sp_); return transfer_recv_message_clone_0043ff70(m, *this, arg(0)); }
    case 0x440160: { Frame f(sp_); return transfer_recv_message_serialise_00440160(m, *this, arg(0), arg(1), arg(2), arg(5), arg(6)); }
    case 0x440450: {  // 134x3: NetLevelInfoMsg_Send (00429d30's level info)
        Frame f(sp_);
        const auto r = net_level_info_send_00440450(m, *this, arg(0), arg(1), arg(2), arg(5), arg(6));
        if (r == 12) ++level_infos_sent_;
        return r;
    }
    case 0x440370: {  // 134x3: cNetLevelInfoMsg_NetReceive
        Frame f(sp_);
        if (!level_info_canvas_)
            unhosted(0x440370, "a NetLevelInfoMsg (level " + std::to_string(static_cast<std::int32_t>(m.read(arg(3) + 8))) +
                                   ") in the network core: its GuiWidget_SendMessage(canvas, 0x1e) has no GUI here");
        return net_level_info_receive_00440370(m, arg(3), level_info_canvas_);
    }
    case 0x440100: {
        const auto available = dme_->incoming_message_remaining();
        if (available != 0xffffffffU && available < 12)
            unhosted(address, "a truncated cNetTransferRecvMsg");
        Frame f(sp_);
        ++transfer_recvs_received_;
        try {
            return transfer_recv_message_receive_00440100(m, *this, arg(3), f.caller);
        } catch (...) {
            m.write(dme::kBusy, 1, 0);
            throw;
        }
    }
    case 0x184cd0: return m.read(arg(0) + 0x3598, 1);   // jr ra; lbu v0, 0x3598(a0)
    case 0x15b060: { Frame f(sp_); return npc_get_enabled_0015b060(m, *this, arg(0)); }
    case 0x15b220: { Frame f(sp_); omega::npc_set_enabled_0015b220(m, *this, arg(0), arg(1), arg(2)); return 0; }
    case 0x157940: { Frame f(sp_); omega::npc_activate_00157940(m, *this, arg(0), arg(1)); return 0; }
    case 0x157800: { Frame f(sp_); omega::npc_activate_00157800(m, *this, arg(0), arg(1), f.caller); return 0; }
    case 0x1573d0: {
        const auto key = m.read(m.read(arg(0) + 0x30) + 0xc);
        if (!npc_transfer_hosts_.deactivate_flags_141)
            unhosted(address, "NPC deactivation without the live controller flags");
        m.write(arg(0) + 0x141, 1, npc_transfer_hosts_.deactivate_flags_141(key));
        Frame frame(sp_);
        npc_deactivate_gobj_001573d0(m, *this, arg(0), arg(1), frame.caller);
        return 0;
    }
    case 0x1577b0: {
        Frame frame(sp_);
        if (omega::npc_deactivate_local_001577b0(m, *this, arg(0), arg(1)))
            call(m, m.read(m.read(arg(0)) + 0xc0), {arg(0)});
        return 0;
    }
    case 0x157510: {
        Frame frame(sp_);
        const auto body = m.read(arg(0) + 0x30), key = m.read(body + 0xc);
        if (npc_block(key) != body || m.read(body + 0x58) != arg(0))
            unhosted(address, "DeactivateGlobal on an unregistered NPC controller");
        if (!npc_transfer_hosts_.root_bytes)
            unhosted(address, "DeactivateGlobal without the live actor root bytes");
        npc_set_enabled_0015b220(key, -1, false);
        const auto root = npc_transfer_hosts_.root_bytes(key);
        for (std::uint32_t i = 0; i < root.size(); ++i) m.write(body + 0x2c + i, 1, root[i]);
        if (m.read(body + 0x2d, 1) && m.read(body + 0x2c, 1) && !m.read(body + 0x2e, 1))
            call(m, m.read(m.read(body) + 0x60), {body, 1});
        npc_deactivate_global_00157510(key, m.read(body + 0x3598, 1) != 0);
        return 0;
    }
    case 0x1b3a60: { human_net_enable_001b3a60(m, *this, arg(0), arg(1)); return 0; }
    case 0x1b3960: { human_net_disable_001b3960(m, *this, arg(0), arg(1)); return 0; }
    case 0x15bf80:
    case 0x15bf90: {
        const auto key = m.read(arg(0) + 0xc);
        if (npc_block(key) != arg(0) || !npc_transfer_hosts_.set_enabled)
            unhosted(address, "a GOBJ enabled-byte change without a live NPC");
        const bool enabled = address == 0x15bf80;
        npc_transfer_hosts_.set_enabled(key, enabled);
        m.write(arg(0) + 0x2c, 1, enabled ? 1 : 0);
        return 0;
    }
    case 0x14afd0: {   // cNPC_GetClosestPlayer on an NPC block's controller: the play's (PORT-ONLY boundary), as GetPlayer
        const auto key = m.read(m.read(arg(0) + 0x30) + 0xc);
        if (!npc_transfer_hosts_.closest_player) unhosted(0x14afd0, "the NPC's closest player without the play's host");
        const auto slot = npc_transfer_hosts_.closest_player(key);
        return slot < 0 ? 0U : client_player_003fb8d0(slot);
    }
    case 0x42d790: {   // cNetObjectMgr_TerrainActivation on an NPC block (is_registered +7c: cHuman's +3598)
        const auto key = m.read(arg(0) + 0xc);
        if (!npc_blocks_.contains(key) || npc_blocks_.at(key) != arg(0)) unhosted(0x42d790, "an object that is not an NPC block");
        npc_terrain_activation_0042d790(key, m.read(arg(0) + 0x3598, 1) != 0, false);
        return 0;
    }
    case 0x1b5190: {   // the NPC block's +60(a1) (cHuman::Deactivate): the play's actor (PORT-ONLY boundary), then 001b5190
        const auto key = m.read(arg(0) + 0xc);
        if (!npc_blocks_.contains(key) || npc_blocks_.at(key) != arg(0)) unhosted(0x1b5190, "an object that is not an NPC block");
        if (!npc_transfer_hosts_.deactivate) unhosted(0x1b5190, "the NPC's +60 without the play's host");
        const auto [life, health] = npc_transfer_hosts_.deactivate(key);
        m.write(arg(0) + 0x2d, 1, 0);
        npc_deactivate_001b5190(key, life, health);
        return 0;
    }
    case 0x1b4f40: { Frame f(sp_); npc_net_activate_001b4f40(arg(0)); return 0; }   // 134lt7: cHuman_NetActivate
    case 0x1b4970: { Frame f(sp_); npc_net_deactivate_001b4970(arg(0)); return 0; }   // 134lt7: cHuman_NetDeactivate
    case 0x431d60: return receive_terrain_activation_00431d60(arg(3));   // 134lt7: cNetTerrainActivation's receive
    case 0x4320f0: {  // 134lt8: cNetTransferMsg_TransferMsgCallback (NetTransferMsg.c): 0x10 bytes, +8 the id, short +c
        // the peer; under the receive guard (set when clear, cleared at the end), in a level: TransferRequest
        // 0042d360(&id, peer) (134lt13: hosted, dme_game's net_transfer_request_0042d360).
        const auto buf = arg(3);
        if (!m.read(dme::kBusy, 1)) m.write(dme::kBusy, 1, 1);
        try {
            if (m.read(dme::kInLevel, 1)) {
                m.write(kGeneratorKey, 4, m.read(buf + 8));
                const auto peer = static_cast<std::uint32_t>(static_cast<std::int32_t>(static_cast<std::int16_t>(m.read(buf + 0xc, 2))));
                call(m, 0x42d360, {kGeneratorKey, peer});
            }
        } catch (...) {
            m.write(dme::kBusy, 1, 0);
            throw;
        }
        m.write(dme::kBusy, 1, 0);
        return 0x10;
    }
    case 0x431ea0: {  // 134lt7: cNetTerrainActivation_Pack (00431ea0): header, +8 short = +24, +a short = byte +28; +1c = 0x40
        if (arg(5) < 8 || !arg(6)) return 0xffffffffU;
        const auto transport = static_cast<std::int32_t>(m.read(arg(0) + 0x18));
        m.write(arg(6), 4, call(m, 0x42b1a0, {0}) << 2 |
                                 (transport < 4 ? static_cast<std::uint32_t>(transport) & 3U : 3U));
        m.write(arg(6) + 4, 4, arg(1));
        if (arg(5) < 12) return 0xffffffffU;
        m.write(arg(6) + 8, 2, m.read(arg(0) + 0x24) & 0xffffU);
        m.write(arg(6) + 0xa, 2, m.read(arg(0) + 0x28, 1));
        m.write(arg(0) + 0x1c, 4, 0x40);
        if (arg(2)) m.write(arg(2), 4, m.read(0x582758));
        return arg(2) ? 12U : 0xffffffffU;
    }
    case kFnParticleEnable:
    case kFnParticleDisable: {  // PORT-ONLY: the particle's virtual +0x28 (001c5650) / +0x2c (001c5660): the play's
        const bool on = address == kFnParticleEnable;
        const auto key = m.read(arg(0) + 0xc);
        if (!particle_receiver_)
            unhosted(on ? 0x1c5650 : 0x1c5660, "a particle placement's remote " + std::string(on ? "enable" : "disable") +
                                                   " without the play's placements");
        log_.push_back(std::string(on ? "003ff8b0: cEnableMsg" : "003ff5d0: cDisableMsg") + " for particle placement " +
                       std::to_string(key));
        ++particle_received_;
        particle_receiver_(key, on);
        return 0;
    }
    case 0x3ce810:
    case 0x3ce7d0: {
        const auto key = m.read(arg(0) + 0xc);
        const auto found = particle_blocks_.find(key);
        if (found == particle_blocks_.end() || found->second != arg(0))
            unhosted(address, "a particle presence virtual on an unregistered placement");
        if (!particle_activation_receiver_) unhosted(address, "a particle activation without the play's placements");
        const bool active = address == 0x3ce810;
        particle_activation_receiver_(key, active);
        m.write(arg(0) + 0x2d, 1, active ? 1 : 0);
        return 0;
    }
    case 0x12ed30: case 0x12ed40:  // Original cSystem NetEnable/NetDisable bodies are empty.
    case 0x1b8750: case 0x2c9270:
    case 0x242fa0:
    case kFnNop:
        return 0;
    case kFnHuman: return 1;
    case kFnRemote: return 2;
    default:
        break;
    }
    if (net_registration_has(address)) {
        Frame f(sp_, 0x1000);  // the registration frames reach 0x440 below the entry $sp
        return net_registration_call(m, *this, address, f.caller);
    }
    if (dme_library_has(address)) {
        Frame f(sp_);
        return dme_library_call(m, *this, address, list, f.caller);
    }
    if (LanDme::is_dme_api(address)) return dme_->call(m, address, list);
    if ((address >= 0x10c000 && address < 0x10f400) || address == 0x1161f8 || address == 0x1161a0) return kernel(address, a);
    unhosted(address, "not ported (LAN phase 3: research/NET_INLEVEL.md)");
}

std::uint32_t LanNetCore::call_float(LevelLoadMemory& m, std::uint32_t address,
                                    std::initializer_list<std::uint32_t> args,
                                    std::initializer_list<std::uint32_t> float_bits) {
    if (address != 0x15c880) return LevelLoadHost::call_float(m, address, args, float_bits);
    if (args.size() != 4 || float_bits.size() != 3)
        throw std::invalid_argument("alternate node constructor arguments");
    const auto* a = args.begin();
    const auto* position = float_bits.begin();
    Frame f(sp_, 0xc0);
    return node_alternate_construct_0015c880(m, *this, a[0], a[1], a[2], a[3],
                                             {position[0], position[1], position[2]}, f.caller);
}

std::uint32_t LanNetCore::call_framed(LevelLoadMemory& m, std::uint32_t address, std::initializer_list<std::uint32_t> list,
                                      std::uint32_t sp) {
    if (address == 0x3d84f0 || address == 0x3d8740 || address == 0x3caa50 ||
        address == 0x3cab50 || address == 0x3cac40 || address == 0x3cac70 ||
        address == 0x163c50 || address == 0x1642b0 || address == 0x164150 || address == 0x160e60 ||
        address == 0x164850 || address == 0x164620 || address == 0x1644b0 || address == 0x164330 ||
        address == 0x16f4d0 || address == 0x16f510 ||
        address == 0x15d170 || address == 0x15d200 ||
        address == 0x135ad0 || address == 0x1384e0 || address == 0x135b90 ||
        address == 0x135f50 || address == 0x135fb0 || address == 0x13a130 ||
        address == 0x13a1b0 || address == 0x13b430 ||
        address == 0x135e70 || address == 0x136020 || address == 0x136060 ||
        address == 0x136080 || address == 0x139bd0 || address == 0x139bc0 ||
        address == 0x139d30 || address == 0x139b00 || address == 0x139bb0 ||
        address == 0x139ba0 || address == 0x1325e0 ||
        address == 0x136200 || address == 0x136540 || address == 0x1364b0 || address == 0x1360d0 ||
        address == 0x139920 || address == 0x139df0 || address == 0x135020 || address == 0x134e00 ||
        address == 0x134fd0 ||
        address == 0x15ad70 || address == 0x138da0 || address == 0x15b860 ||
        address == 0x158b10 || address == 0x158980 || address == 0x158b40 || address == 0x15bd60 ||
        address == 0x1589d0 || address == 0x158a80 || address == 0x100440 || address == 0x15bd40 ||
        address == 0x2708c0 || address == 0x2709d0 || address == 0x270ae0 ||
        address == 0x270c00 || address == 0x270d20 || address == 0x270e40 ||
        address == 0x270f60 || address == 0x271070 || address == 0x271170 ||
        address == 0x188070 || address == 0x252610 || address == 0x1a0780 ||
        address == 0x16dab0 || address == 0x152b10 || address == 0x152b80 ||
        address == 0x14f910 || address == 0x16f160 || address == 0x16f260 ||
        address == 0x152bf0 || address == 0x16ce80) {
        Frame restore(sp_,0);sp_=sp;
        return call(m,address,list);
    }
    if (address == 0x1b8130) return human_constructor_001b8130(m, std::vector<std::uint32_t>(list), sp);
    if (address == 0x2c7110) {
        if (list.size() != 8) unhosted(address, "a named character send without its eight register arguments");
        const auto* a = list.begin();
        const auto caller = sp_;
        sp_ = sp - 0x1000;  // the function's frame (0xf0) and its callees go below the caller's $sp
        const auto r = send_named_character_002c7110(m, *this, a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], sp);
        if (r) ++named_npcs_sent_;
        sp_ = caller;
        return r;
    }
    if (address != 0x2eaf28) return LevelLoadHost::call_framed(m, address, list, sp);
    if (list.size() != 8) unhosted(address, "an object create without its eight register arguments");
    const auto* a = list.begin();
    const auto caller = sp_;
    sp_ = sp - 0x400;  // the library's own callees go below 002eaf28's frames
    const auto r = dme_library_call(m, *this, address, {a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], m.read(sp), m.read(sp + 8)}, sp);
    sp_ = caller;
    return r;
}

void LanNetCore::level_load_001693f0(LevelLoadHost* level) {
    level_load_begin(level);
    level_load_finish(level);
}

void LanNetCore::set_lobby(std::function<void()> pump) {
    lobby_ = std::move(pump);
    memory_.write(0x572480, 4, lobby_ ? kLobbySession : 0U);  // PORT-ONLY: the sentinel stands in for SFOLobby's session
    memory_.write(0x572488, 1, lobby_ ? 1U : 0U);
}

void LanNetCore::set_lobby_exit(std::function<void()> exit_game) {
    lobby_exit_ = std::move(exit_game);
}

void LanNetCore::set_lobby_fatal(std::function<std::optional<std::uint32_t>()> fatal) {
    lobby_fatal_ = std::move(fatal);
}

void LanNetCore::activate_lobby(bool on) {
    memory_.write(0x572488, 1, on ? 1U : 0U);  // 00429500: g_DmeLobbyActive = a0
}

bool LanNetCore::take_lobby_lost() {
    if (!memory_.read(dme::kPeerQuit, 1)) return false;
    memory_.write(dme::kPeerQuit, 1, 0);
    return true;
}

void LanNetCore::finish_level_teardown(bool retain_session) {
    level_loaded_ = false;
    // The original 003c8c70 already ran before the final raw flush. This is
    // defensive port-owned cleanup of any messages queued after that boundary.
    clear_actor_messages();
    for (const auto& [key, block] : npc_blocks_) {
        (void)key;
        if (memory_.read(block + 4) == 0xbebaafdeU) object_base_destroy_003cb330(memory_, *this, block, 0);
    }
    // World_Teardown has already freed the native network objects. These are
    // port-side level mirrors and delivery queues; none belongs to the lobby.
    // In particular, the callbacks and part cache may refer to play locals
    // that are destroyed before the front end resumes.
    level_ = nullptr;
    lobby_exit_ = {};
    end_level_receiver_ = {};
    agent_update_receiver_ = {};
    kick_receiver_ = {};
    global_timer_receiver_ = {};
    client_interact_receiver_ = {};
    personal_timer_receiver_ = {};
    generator_receiver_ = {};
    generator_activation_receiver_ = {};
    generator_created_reader_ = {};
    particle_receiver_ = {};
    particle_activation_receiver_ = {};
    npc_terrain_hosts_ = {};
    npc_readiness_host_ = {};
    authored_npc_control_handler_ = {};
    npc_transfer_hosts_ = {};
    floor_lookup_ = {};
    // Native world/map teardown precedes release of these port-owned mirrors.
    memory_.write(kFloorSource,4,0);
    for(const auto& [id,block]:floor_gobs_) {
        (void)id;
        call(memory_,0x36b130,{0,block,0,0});
    }
    floor_gobs_.clear();
    pathed_lookup_ = {};
    elevator_lookup_ = {};
    // The NetMap itself was emptied by the native world clear (003fbcd0).
    elevator_blocks_.clear();
    pending_elevator_infos_.clear();
    announced_elevator_ids_.clear();
    clear_pathed();

    remote_npc_messages_.clear();
    human_flags_.clear();
    star_throws_.clear();
    melee_attacks_.clear();
    force_holsters_.clear();
    player_max_active_npc_counts_.clear();
    timer_expired_.clear();
    super_jumps_.clear();
    tank_messages_.clear();
    tank_pending_creates_.clear();
    set_tank_target_binding({});
    timer_expired_binding_ = {};
    spec_fx_.clear();
    spec_fx_target_capture_ = {};
    beams_.clear();
    beam_target_generation_ = {};
    beam_who_generation_ = {};
    melee_gobj_generation_ = {};
    remote_npc_deactivates_.clear();
    particle_blocks_.clear();
    next_particle_ = kParticles;
    npc_control_handler_ = {};
    part_cache_ = nullptr;
    remote_keys_.clear();
    shocks_.clear();
    remote_human_lifecycle_.clear();
    remote_human_tokens_by_address_.clear();
    spawned_npc_visibility_={};
    shock_target_tokens_.clear();
    shock_actor_binding_ = {};
    backpack_bindings_.clear();
    backpack_target_tokens_.clear();
    retail_backpacks_.clear();
    remote_backpack_events_.clear();
    pending_backpack_creates_.clear();
    backpack_notice_who_live_ = {};
    remote_events_.clear();
    remote_moves_.clear();
    remote_left_.clear();
    remote_actions_.clear();
    remote_body_changes_.clear();
    basic_actions_.clear();
    typed_actions_.clear();
    remote_aims_.clear();
    remote_weapons_.clear();
    remote_animations_.clear();
    remote_positions_.clear();
    clear_generators();
    npc_blocks_.clear();
    npc_hotbox_blocks_.clear();
    next_npc_hotbox_block_ = kNpcHotboxBlocks;
    npc_generators_.clear();
    named_npc_registered_.clear();
    early_authored_npcs_.clear();
    early_authored_order_.clear();
    authored_netmap_registered_.clear();
    named_npc_active_.clear();
    named_npc_receiver_ = {};
    free_npc_blocks_.clear();
    remote_spawns_.clear();
    npc_controls_.clear();
    generator_notices_.clear();
    ai_notices_.clear();
    weapon_messages_.clear();
    ni_shuttles_.clear();
    remote_despawns_.clear();
    remote_healths_.clear();
    remote_damages_.clear();
    remote_deaths_.clear();
    kill_statistics_.clear();
    objective_bindings_.clear();
    objective_outcomes_.clear();
    objective_actives_.clear();
    agent_updates_.clear();
    global_timers_.clear();
    personal_timers_.clear();
    client_interacts_.clear();
    goggles_.clear();
    atmospheres_.clear();
    quip_effects_.clear();
    add_objectives_.clear();
    labels_.clear();
    removed_hud_objectives_.clear();
    quick_chats_.clear();
    callouts_.clear();
    player_sounds_.clear();
    end_levels_.clear();
    kicks_.clear();
    remote_blasts_.clear();
    blast_receiver_ = {};
    (void)dme_->take_backpacks();
    pending_health_.reset();
    pending_physical_.reset();
    pending_npc_weapon_.reset();
    local_floor_plane_.reset();
    hud_line_.clear();
    local_set_ = false;
    local_inventory_ = false;
    remote_created_ = 0;
    // The play's player/input stand-ins persist with this core, unlike the
    // level-owned originals. Forget the released cNetHuman and its lazy input
    // caches so the next level creates and links a fresh network block.
    memory_.write(kLocalPlayer + 0x3584, 4, 0);
    memory_.write(kLocalPlayer + 0x3268, 1, 0);
    memory_.write(kLocalInput + 0x13c, 4, 0);
    memory_.write(kLocalInput + 0x140, 4, 0);
    if (!retain_session) {
        lobby_ = {};
        memory_.write(0x572480, 4, 0);
        memory_.write(0x572488, 1, 0);
    }
}

void LanNetCore::level_load_begin(LevelLoadHost* level) {
    require_objective_main_thread();
    auto& m = memory_;
    const auto queued_character_map = [&] {
        const auto count = m.read(dme::kNetMap);
        const auto root = m.read(dme::kNetMap + 4);
        if (!count || !root) return count == 0 && root == 0;
        std::uint32_t visited = 0;
        const auto queued = [&](const auto& self, std::uint32_t node) -> bool {
            if (!node) return true;
            ++visited;
            const auto key = m.read(node + 0xc);
            const auto data = m.read(node + 0x1c);
            const auto live = game_live_.find(data);
            if (m.read(node + 0x10) || m.read(node + 0x18, 1) != 1 || m.read(node + 0x14) >= 4 ||
                (key >> 24) < 1 || (key >> 24) > 4 || live == game_live_.end() || live->second < 0x430)
                return false;
            return self(self, m.read(node)) && self(self, m.read(node + 4));
        };
        return queued(queued, root) && visited == count;
    };
    // The play host flushes deferred objective constructors before its
    // 001350e0 adapter. Mirror that loader's 0040c2d0 reset here, before any
    // new registration. Reusing IDs/storage requires the preceding native
    // 003fbcd0 and finish_level_teardown, not merely removing C++ bindings.
    // A retained peer may already have sent its next-level character while
    // this console was still in the front end. 002c7810 legitimately queues
    // that copied message in the otherwise-clean NetMap for 00185840.
    if (level_loaded_ || !objective_bindings_.empty() || !objective_outcomes_.empty() ||
        !objective_actives_.empty() || !queued_character_map())
        throw std::runtime_error("LAN level load requires previous world network cleanup before objective ID reuse");
    objective_counter_ = 0;
    next_objective_block_ = kObjectiveBlocks;
    level_ = level;
    if (m.read(dme::kNetworkGame, 1)) call(m, 0x42a770, {});
    call(m, 0x16a970, {});
}

void LanNetCore::level_load_finish(LevelLoadHost* level) {
    level_ = level;
    auto& m = memory_;
    const auto flag = [&] { return m.read(dme::kNetworkGame, 1); };
    call(m, 0x1350e0, {0x4ffb50});
    if (flag()) {
        call(m, 0x42a1b0, {});
        call(m, 0x42b0c0, {});
        const auto route = flag() ? m.read(dme::kHostRole, 1) : 1U;
        if (route) {
            call(m, 0x16a970, {});
        } else {
            call(m, 0x185840, {});
            call(m, 0x3fa5d0, {});
        }
    }
    if (flag()) call(m, 0x429d30, {});
    level_loaded_ = true;
    level_ = nullptr;  // the level host is the caller's (a local of the play's level setup)
}

bool LanNetCore::take_quit_request() {
    if (!memory_.read(dme::kQuitRequest, 1)) return false;
    memory_.write(dme::kQuitRequest, 1, 0);
    return true;
}

void LanNetCore::set_global_timer_receiver(std::function<void(const RemoteGlobalTimer&)> receiver){
    if(pump_.joinable())throw std::logic_error("UI receiver binding during background load pump");
    global_timer_receiver_=std::move(receiver);
}

void LanNetCore::set_client_interact_receiver(std::function<void(const RemoteClientInteract&)> receiver){
    if(pump_.joinable())throw std::logic_error("UI receiver binding during background load pump");
    client_interact_receiver_=std::move(receiver);
}

void LanNetCore::set_personal_timer_receiver(std::function<void(const RemotePersonalTimer&)> receiver){
    if(pump_.joinable())throw std::logic_error("Personal timer receiver binding during background load pump");
    personal_timer_receiver_=std::move(receiver);
}

void LanNetCore::set_kick_receiver(std::function<void(const RemoteKick&)> receiver){
    if(pump_.joinable())throw std::logic_error("Cannot bind kick gameplay during background load pump");
    kick_receiver_=std::move(receiver);
}

std::vector<LanNetCore::RemoteKick> LanNetCore::take_kicks(){
    if(pump_.joinable())throw std::runtime_error("LAN kick access during background load pump");
    std::vector<RemoteKick> out;out.swap(kicks_);return out;
}

void LanNetCore::send_kick(std::int32_t victim_client){
    // GuiGameOptions_7.c: accepted popup sub 13 constructs kind 4,
    // +24 = LocalId(human), +28 = selected client, target 0, peer -1.
    // 003fb020 sends this kind with base ctor f1c=0, and has no host gate.
    if(!local_set_)return;
    if(memory_.read(0x506448)!=26)unhosted(0x29be20,"the cNetKickMsg registration is unavailable");
    send_world_packet(0x5061c8,0x29be20,20,
        {{8,2,8},{0xa,2,26},{0xc,4,local_client_index()},
         {0x10,4,static_cast<std::uint32_t>(victim_client)}},0,0xffffffffU,0);
}

void LanNetCore::set_kick_quit_notice(const std::optional<std::string>& message){
    if(pump_.joinable())throw std::runtime_error("LAN kick notice during background load pump");
    // cDME_DoQuit(1, D_004AA970, text), 0029bd00. The native key is
    // "KickTitleGet"; an absent format string leaves the inline text empty.
    memory_.write(0x5723b0,1,1);
    memory_.write(dme::kQuitRequest,1,1);
    constexpr std::string_view key="KickTitleGet";
    for(std::uint32_t i=0;i<16;++i)
        memory_.write(0x5721e0+i,1,i<key.size()?static_cast<std::uint8_t>(key[i]):0);
    if(message){
        bool ended=false;
        for(std::uint32_t i=0;i<128;++i){
            const auto c=!ended&&i<message->size()?static_cast<std::uint8_t>((*message)[i]):0;
            if(!c)ended=true;
            memory_.write(0x5721f0+i,1,c);
        }
    }else memory_.write(0x5721f0,1,0);
}

void LanNetCore::set_host_left_game_notice() {
    if(pump_.joinable())throw std::runtime_error("LAN host-left notice during background load pump");
    // 0020e350, after its in-level/state/quit==1 gates and before Restart.
    memory_.write(dme::kQuitRequest,1,1);
    memory_.write(0x5723b0,1,2);
    constexpr std::string_view key="HOST_LEFTGAME";
    for(std::uint32_t i=0;i<16;++i)
        memory_.write(dme::kQuitText+i,1,i<key.size()?static_cast<std::uint8_t>(key[i]):0);
    memory_.write(0x5721f0,1,0); // only the terminator; later inline bytes survive
}

std::string LanNetCore::quit_text() {
    std::string text;
    for (std::uint32_t k = 0; k < 16; ++k) {
        const auto c = static_cast<char>(memory_.read(dme::kQuitText + k, 1));
        if (!c) break;
        text.push_back(c);
    }
    return text;
}

LanNetCore::QuitNotice LanNetCore::quit_notice() const {
    if (pump_.joinable())
        throw std::runtime_error("LAN quit notice access during background load pump");
    const auto bounded = [&](std::uint32_t base, std::uint32_t size) {
        std::string text;
        for (std::uint32_t i = 0; i < size; ++i) {
            const auto c = static_cast<char>(memory_.read(base + i, 1));
            if (!c) break;
            text.push_back(c);
        }
        return text;
    };
    QuitNotice out;
    out.kind = static_cast<std::uint8_t>(memory_.read(0x5723b0, 1));
    out.key = bounded(0x5721e0, 16);
    const auto message = bounded(0x5721f0, 128);
    if (!message.empty()) out.message = message;
    return out;
}

void LanNetCore::retained_frontend_tick(double milliseconds) {
    if (pump_.joinable() || level_loaded_ || memory_.read(dme::kNetworkGame, 1) ||
        memory_.read(dme::kInLevel, 1) || !lobby_)
        throw std::logic_error("LAN retained frontend tick requires a quiescent MP-off core with a lobby");
    if (!std::isfinite(milliseconds) || milliseconds < 0.0)
        throw std::invalid_argument("LAN retained frontend tick requires finite nonnegative elapsed time");
    if (!thread_alive()) call(memory_, 0x42a770, {});
    advance_timer(milliseconds);
}

void LanNetCore::summary_net_update(double milliseconds) {
    if (pump_.joinable() || !memory_.read(dme::kNetworkGame, 1))
        throw std::logic_error("LAN summary net update requires the teardown's multiplayer core without a load pump");
    if (!std::isfinite(milliseconds) || milliseconds < 0.0)
        throw std::invalid_argument("LAN summary net update requires finite nonnegative elapsed time");
    advance_timer(milliseconds);
    call(memory_, 0x169390, {});
    ++summary_updates_;
}

void LanNetCore::resume_retained_level(bool host_role) {
    if (pump_.joinable() || level_loaded_ || memory_.read(dme::kNetworkGame, 1) ||
        memory_.read(dme::kInLevel, 1) || !lobby_)
        throw std::logic_error("LAN retained level resume requires a quiescent MP-off core with a lobby");
    if (memory_.read(dme::kHostRole, 1) != (host_role ? 1U : 0U))
        throw std::runtime_error("LAN retained level resume changed the connected room's host role");
    memory_.write(dme::kNetworkGame, 1, 1);
    // 003fbcd0 marks every client's world-data slot complete. A normal new
    // room clears a peer's slot in 003faab0 when it joins, but retained peers
    // do not join again. Re-arm the existing connections so 003fac40 sends
    // each local player's fresh character snapshot for this level.
    for (const auto client : transport_.clients()) memory_.write(0x493a10 + client, 1, 0);
}

void LanNetCore::net_frame() {
    poll_network_frame();
    update_network_characters();
}

void LanNetCore::poll_network_frame() {
    if (dme_->refused_messages() != refused_logged_) {
        log_.push_back("00305a48: " + std::to_string(dme_->refused_messages() - refused_logged_) +
                       " game message(s) refused and dropped (error 7), the last by " +
                       hex8(dme_->last_refused() & 0xffffffU) + " (category " + std::to_string(dme_->last_refused() >> 24) +
                       ") from client " + std::to_string(dme_->last_refused_origin()));
        refused_logged_ = dme_->refused_messages();
    }
    call(memory_, 0x169390, {});
    if (memory_.read(dme::kNetworkGame, 1)) call(memory_, 0x3fbec0, {});
}

void LanNetCore::update_network_characters() {
    if (!level_loaded_) return;
    // 132ln5h4 (PORT-ONLY caller: the game's per-frame character traversal is the play's): each remote human's
    // update 001b1710, whose network section (human_network_section_001b1710) applies its cNetHuman block (the
    // health, +0x33a5, the held weapon 001b2d20, the leave check 001b2e90 through the controller's +0x54, the
    // animation fields and the action 0x43); its results go to the play as a RemoteAnimation.
    std::vector<std::pair<std::uint32_t, std::uint32_t>> humans(remote_keys_);
    for (const auto& [key, human] : humans) {
        const bool gated = memory_.read(human + 0x3269, 1) != 0;
        pending_health_.reset();
        pending_physical_.reset();
        human_update_001b1710(human);
        if (!human_key(human)) continue;  // released by 001b2e90 (its client left)
        RemoteAnimation a;
        a.key = key;
        a.human = human;
        a.flags_3248 = memory_.read(human + 0x3248);
        a.turn_correction_31b3 = memory_.read(human + 0x31b3, 1) != 0;
        a.accumulate_31b4 = memory_.read(human + 0x31b4, 1) != 0;
        a.byte_31b5 = memory_.read(human + 0x31b5, 1) != 0;
        a.physical_12 = pending_physical_;
        a.health = pending_health_;
        if (!gated) if (const auto block = memory_.read(human + 0x3584))
            a.flashlight_on = memory_.read(block + 0x52, 1) != 0;
        a.killed_33a5 = memory_.read(human + 0x33a5, 1) != 0;
        remote_animations_.push_back(a);
    }
    // 132ln5h (PORT-ONLY caller): each remote human's controller update, virtual +0x40 (002d83c0).
    humans = remote_keys_;
    for (const auto& [key, human] : humans) {
        const auto controller = memory_.read(human + 0x58);
        if (controller && memory_.read(controller) == 0x4de530) {
            call(memory_, memory_.read(0x4de530 + 0x40), {controller});
            ++controller_runs_;
        }
    }
    if (local_set_) {
        player_network_001b53d0();
        // 132ln5h4: the local player's update 001b1710's network section (+0x14 set: the block written from the
        // player: +0x38 the health, +0x52 the flashlight, +0x35 the killed byte; 001b2d20 the held weapon).
        if (memory_.read(kLocalPlayer + 0x3524)) human_update_001b1710(kLocalPlayer);
        // 132ln5h3 (PORT-ONLY caller: the play's player update is the port's): the player controller's network
        // update 001770f0 (its virtual update's network part), dt 1/60.
        call(memory_, 0x1770f0, {kPlayerController, std::bit_cast<std::uint32_t>(1.0F / 60.0F)});
    }
}

// 001b1710 from its entry: +0x3269 set branches to 001b2650, the function's epilogue (134lt7: the disassembly,
// 001b1730..001b1734 / 001b2650..001b266c): the update returns at once, no network section. +3269 is the revive's
// gate (Actor_Revive 001898f0 sets it at 00189d3c, Actor_FireRespawnTimer 001ba130 clears it at 001ba228). Else the
// network section (the rest, from 001b1bf0, is the play's human update). Frame 0x340.
void LanNetCore::human_update_001b1710(std::uint32_t human) {
    if (memory_.read(human + 0x3269, 1)) {
        ++sections_gated_3269_;
        return;
    }
    const auto caller = sp_;
    sp_ -= 0x400;
    section_human_ = human;
    try {
        human_network_section_001b1710(memory_, *this, human, caller);
    } catch (...) {
        sp_ = caller;
        section_human_ = 0;
        throw;
    }
    sp_ = caller;
    section_human_ = 0;
    ++sections_run_;
}

// 132ln5h14b (the header).
LanNetCore::NpcSectionOut LanNetCore::npc_section_001b1710(std::uint32_t c, const NpcSectionIn& in) {
    auto& m = memory_;
    const auto p = npc_block(c);
    m.write(p + 0x40, 4, std::bit_cast<std::uint32_t>(in.health_40));
    m.write(p + 0x33a5, 1, in.killed_33a5 ? 1U : 0U);
    m.write(p + 0x31b5, 1, in.byte_31b5 ? 1U : 0U);
    if(in.inventory){
        // Remote-human lifecycle events belong to other actors, not this NPC.
        const bool pending=std::any_of(weapon_messages_.begin(),weapon_messages_.end(),[&](const auto& message){return message.key==c;});
        if(!pending)write_inventory_snapshot(p,*in.inventory);
    }else{ // Assetless diagnostic fallback: production supplies the actual inventory.
        const auto inventory = m.read(p + 0x3524);
        std::uint32_t slot = 6;
        if (in.held_item != -1) {
            const auto item = static_cast<std::uint32_t>(in.held_item);
            for (std::uint32_t k = 0; k < 6 && slot == 6; ++k)
                if (m.read(inventory + k * 16 + 8) == item) slot = k;
            for (std::uint32_t k = 0; k < 6 && slot == 6; ++k)
                if (m.read(inventory + k * 16 + 8) == 0xffffffffU) slot = k;
            if (slot == 6) slot = 0;
            m.write(inventory + slot * 16 + 8, 4, item);
        }
        m.write(inventory + 0x84, 1, slot);
    }
    const auto data_before = m.read(p + 0x3584);
    if (m.read(p + 0x14, 1) && data_before)
        mirror_animation_block(m, data_before, in.flags_3248, in.current_3204, in.turn_correction_31b3,
                               in.accumulate_31b4, in.physical_12);
    const bool locked_before = data_before && m.read(data_before + 0x28, 1) != 0;
    pending_health_.reset();
    pending_physical_.reset();
    pending_npc_weapon_.reset();
    section_npc_ = true;
    try {
        human_update_001b1710(p);
    } catch (...) {
        section_npc_ = false;
        throw;
    }
    section_npc_ = false;
    ++npc_sections_run_;
    NpcSectionOut out;
    out.owner = m.read(p + 0x14, 1) != 0;
    const auto data = m.read(p + 0x3584);
    out.linked = data != 0;
    const bool locked_after = data && m.read(data + 0x28, 1) != 0;
    out.claimed = !locked_before && locked_after;
    out.released = locked_before && !locked_after && data == data_before;
    out.health = pending_health_;
    out.killed_33a5 = m.read(p + 0x33a5, 1) != 0;
    out.weapon = pending_npc_weapon_;
    out.physical_12 = pending_physical_;
    out.flags_3248 = m.read(p + 0x3248);
    out.turn_correction_31b3 = m.read(p + 0x31b3, 1) != 0;
    out.accumulate_31b4 = m.read(p + 0x31b4, 1) != 0;
    out.byte_31b5 = m.read(p + 0x31b5, 1) != 0;
    return out;
}

std::vector<LanNetCore::RemoteAnimation> LanNetCore::take_remote_animations() {
    std::vector<RemoteAnimation> out;
    out.swap(remote_animations_);
    return out;
}

bool LanNetCore::set_remote_actor_state(std::uint32_t key, std::uint64_t token, float health, bool killed, std::uint8_t gate) {
    if (!remote_human_script_component(key, token).has_value()) return false;
    for (const auto& [id, human] : remote_keys_) if (id == key) {
        memory_.write(human + 0x40, 4, std::bit_cast<std::uint32_t>(health));
        memory_.write(human + 0x33a5, 1, killed ? 1U : 0U);
        memory_.write(human + 0x3269, 1, gate);
        return true;
    }
    return false;
}

void LanNetCore::set_remote_state(std::uint32_t key, float health_40, bool killed_33a5) {
    for (const auto& [k, human] : remote_keys_) {
        if (k != key) continue;
        memory_.write(human + 0x40, 4, std::bit_cast<std::uint32_t>(health_40));
        memory_.write(human + 0x33a5, 1, killed_33a5 ? 1U : 0U);
    }
}

// PORT-ONLY (the header): the local player's animation fields, and their mirror into its network block.
//   block +0x50: bit 1 = +0x3248 bit 0, bit 2 = +0x3204 bit 0x10 (0019a6b0's crouch), bit 4 = +0x31b3,
//                bit 8 = +0x31b4, bit 0x40 = the physical's +0x12 is 0;
//   block +0x51: 0xc with +0x3248 bit 31, 0xb with bit 30, else 0xd (written only over 0xb / 0xc).
// Ladder bit 0x20 belongs to the 1c/1d handlers, not a periodic state replay.
void LanNetCore::set_local_animation(std::uint32_t flags_3248, std::uint32_t current_3204, bool turn_correction_31b3,
                                     bool accumulate_31b4, bool byte_31b5, std::uint8_t physical_12, bool flashlight_on,
                                     bool killed_33a5) {
    auto& m = memory_;
    const auto p = kLocalPlayer;
    m.write(p + 0x3248, 4, flags_3248);
    m.write(p + 0x3204, 4, current_3204);
    m.write(p + 0x31b3, 1, turn_correction_31b3 ? 1U : 0U);
    m.write(p + 0x31b4, 1, accumulate_31b4 ? 1U : 0U);
    m.write(p + 0x31b5, 1, byte_31b5 ? 1U : 0U);
    m.write(p + 0x33a5, 1, killed_33a5 ? 1U : 0U);
    m.write(kScratch + 0x40, 1, flashlight_on ? 1U : 0U);  // PORT-ONLY: the flashlight object +0x33ec (its byte +0)
    m.write(p + 0x33ec, 4, kScratch + 0x40);
    const auto block = m.read(p + 0x3584);
    if (!block) return;
    mirror_animation_block(m, block, flags_3248, current_3204, turn_correction_31b3, accumulate_31b4, physical_12);
}

void LanNetCore::mirror_animation_block(LevelLoadMemory& m, std::uint32_t block, std::uint32_t flags_3248,
                                        std::uint32_t current_3204, bool turn_correction_31b3, bool accumulate_31b4,
                                        std::uint8_t physical_12) {
    std::uint32_t bits = 0;
    if (flags_3248 & 1U) bits |= 1U;
    if (current_3204 & 0x10U) bits |= 2U;
    if (turn_correction_31b3) bits |= 4U;
    if (accumulate_31b4) bits |= 8U;
    if (physical_12 == 0) bits |= 0x40U;
    m.write(block + 0x50, 1, (m.read(block + 0x50, 1) & 0xb0U) | bits);
    const auto mode = m.read(block + 0x51, 1);
    if (flags_3248 & 0x80000000U) m.write(block + 0x51, 1, 0xc);
    else if (flags_3248 & 0x40000000U) m.write(block + 0x51, 1, 0xb);
    else if (mode == 0xb || mode == 0xc) m.write(block + 0x51, 1, 0xd);
}

// 001b53d0's network tail (the player's per-frame update, vtable +0x5c; PORT-ONLY caller: the play's player update
// is the port's): in a network game, the player's cNetHuman created (002d1ff0) and its NetMap entry (003fb650) while
// +0x3584 is 0 in the level, the entry's client (003fb4b0), the NPC info pass (00436c00, 004341f0, 00436ba0) with
// +0x14 = 1, the cNetHuman's ownership claimed (002d1d80); then +0x3268 = 1. Frame 0x40.
void LanNetCore::player_network_001b53d0() {
    auto& m = memory_;
    const auto p = kLocalPlayer;
    const auto caller = sp_;
    sp_ -= 0x40;
    const auto sp = sp_;
    const auto slot = [&] {
        if (!m.read(dme::kNetworkGame, 1)) return 0U;
        if (m.read(0x494178) == 0xffffffffU) call(m, 0x2ebaf8, {0x494178, m.read(0x5721a8)});
        return m.read(0x494178);
    };
    if (m.read(dme::kNetworkGame, 1)) {
        if (!m.read(p + 0x3584) && m.read(0x5721d0, 1)) {
            call(m, 0x2d1ff0, {p + 0xc, m.read(p + 0x10)});
            const auto key = m.read(p + 0x10);
            call(m, 0x3fb650, {key, slot(), p});
            if (m.read(p + 0x3584)) {
                ++local_links_;
                // PORT-ONLY: the held weapon recorded again into the new block (the play records it at the level
                // start, before the block exists; the original's equip after the link is not hosted).
                if (local_inventory_) net_record_weapon_002493c0(m, kLocalInput, kLocalPlayer);
            }
        }
        const auto key = m.read(p + 0x10);
        call(m, 0x3fb4b0, {key, slot()});
        call(m, 0x436c00, {sp + 0x3c});
        call(m, 0x4341f0, {sp + 0x3c, p + 0xc});
        m.write(p + 0x14, 1, 1);
        if (const auto block = m.read(p + 0x3584)) call(m, 0x2d1d80, {block});
        call(m, 0x436ba0, {sp + 0x3c, 0xffffffffU});
    }
    m.write(p + 0x3268, 1, 1);
    sp_ = caller;
}

// PORT-ONLY: the actor message queue 003ca0e0(out, 0x005435c0, at, entry {transport, clone, target}).
// Transfer notices retain their clones until the play's message pump. Other supported messages are
// projected into their existing per-type delivery queues. Locomotion runs the target's message
// handler 001a92a0 a frame later; that handler is the play's: the local player's own message (001770f0 sends
// flags 5: to the network and to itself) is dropped (the play moves its player), a remote human's is a RemoteMove
// (001a92a0's network branch: the stale check here, the rest in the play). The clone is released either way.
std::uint32_t LanNetCore::queue_message_003ca0e0(LevelLoadMemory& m, std::uint32_t entry) {
    const auto clone = m.read(entry + 4), target = m.read(entry + 8);
    if(m.read(clone)==0x4dcb90){
        try{pending_npc_notices_.push_back({clone,target,m.read(target+0xc),reserve_actor_message_order(),0});}
        catch(...){release_queued_message(clone);throw;}
        return 0;
    }
    if(m.read(clone)==0x4de510){
        try {
            RemoteNetPath path;
            path.origin=net_path_origin_;
            path.target_key=m.read(clone+0x14);
            path.last_2c=static_cast<std::int32_t>(m.read(clone+0x2c));
            path.first_30=static_cast<std::int32_t>(m.read(clone+0x30));
            path.point_34=m.read(clone+0x34,1)!=0;
            for(std::uint32_t k=0;k<3;++k)path.point[k]=std::bit_cast<float>(m.read(clone+0x38+4*k));
            path.target_object=target;
            path.object_key=m.read(target+0xc);
            path.target_token=shock_target_token(path.object_key);
            path.actor_incarnation=shock_actor_binding_?shock_actor_binding_(path.object_key):0;
            remote_net_paths_.push_back({path,clone,reserve_actor_message_order()});
            ++net_paths_received_;
        }catch(...){
            release_queued_message(clone);
            throw;
        }
        return 0;
    }
    if (m.read(clone) == 0x4de4d0) {
        const auto key = m.read(target + 0xc);
        if (!npc_blocks_.contains(key) || npc_blocks_.at(key) != target)
            unhosted(0x1b3b60, "a local cNetNPCMsgs copy to an object other than a registered NPC");
        if (m.read(m.read(clone + 4)) != m.read(0x51f0a8))
            unhosted(0x1b3b60, "a local cNetNPCMsgs copy with a different message class");
        // Unlike 002d7190, the local owner queue reaches 001b3b60,
        // then 003cea10 -> 003caca0, not DoNPCMethod (002d63e0).
        call(m,0x3caca0,{target,clone});
        m.write(clone + 8, 4, 0);
        call(m, m.read(m.read(clone) + 8), {clone, 0xffffffffU});
        call(m, 0x36b130, {0, clone, 0x4bd118, 0x132});
        return 0;
    }
    if (m.read(clone) == 0x4de240) {  // 132ln5h12: a spawn message to a generator (0021e0c0, the play's)
        const auto found = std::find_if(generator_blocks_.begin(), generator_blocks_.end(),
                                        [target](const auto& g) { return g.second == target; });
        if (found == generator_blocks_.end()) unhosted(0x3ca0e0, "a spawn message to an object other than a generator");
        RemoteSpawn spawn;
        spawn.generator = found->first;
        const auto f = [&](std::uint32_t at) { return std::bit_cast<float>(m.read(clone + at)); };
        for (std::uint32_t c = 0; c < 4; ++c) spawn.message.position[c] = f(0x30 + c * 4);
        for (std::uint32_t c = 0; c < 3; ++c) spawn.message.angles[c] = f(0x40 + c * 4);
        spawn.message.key_50 = m.read(clone + 0x50);
        spawn.message.key_54 = m.read(clone + 0x54);
        spawn.message.health_58 = m.read(clone + 0x58);
        spawn.message.random_5c = m.read(clone + 0x5c);
        spawn.message.node_60 = static_cast<std::int32_t>(m.read(clone + 0x60));
        remote_spawns_.push_back(spawn);
        m.write(clone + 8, 4, 0);
        call(m, m.read(m.read(clone) + 8), {clone, 0xffffffffU});
        call(m, 0x36b130, {0, clone, 0x4bd118, 0x132});
        return 0;
    }
    if (m.read(clone) == 0x4de260) {  // 132ln5h14: a despawn message to a generator (00221610 at 002216c8, the play's)
        const auto found = std::find_if(generator_blocks_.begin(), generator_blocks_.end(),
                                        [target](const auto& g) { return g.second == target; });
        if (found == generator_blocks_.end()) unhosted(0x3ca0e0, "a despawn message to an object other than a generator");
        if (m.read(m.read(clone + 4)) != m.read(0x51f068))  // 003c9c20, lw (v0): 002216dc
            unhosted(0x221610, "a message of vtable 0x004de260 whose type is not 0x0051f068");
        remote_despawns_.push_back({found->first, m.read(clone + 0x2c), m.read(clone + 0x30)});
        m.write(clone + 8, 4, 0);
        call(m, m.read(m.read(clone) + 8), {clone, 0xffffffffU});
        call(m, 0x36b130, {0, clone, 0x4bd118, 0x132});
        return 0;
    }
    if (m.read(clone) == 0x4e0ea0 || m.read(clone) == 0x4d9300) {
        const auto key = m.read(target + 0xc);
        if (!npc_blocks_.contains(key) || npc_blocks_.at(key) != target) {
            release_queued_message(clone);
            unhosted(0x1b3b60, "a transfer notice queued to an object that is not an NPC block");
        }
        try {
            pending_npc_notices_.push_back({clone, target, key, reserve_actor_message_order(), shock_target_token(key)});
        } catch (...) {
            release_queued_message(clone);
            throw;
        }
        return 0;
    }
    if (m.read(clone) == 0x4e01e0) {  // 003e4f70's cCharActionMsg_Int, transport 0
        const auto message_action = m.read(clone + 0x24);
        const auto kind = m.read(clone + 0x28, 1);
        if (message_action != 0x42 && message_action != 0x28 && message_action != 7)
            unhosted(0x3e4f70, "an unsupported cCharActionMsg_Int action");
        if (kind != 2) unhosted(0x3e4f70, "a cCharActionMsg_Int of kind other than 2");
        RemoteDeath death;
        death.code = static_cast<std::int32_t>(m.read(clone + 0x2c));
        if (target == kLocalPlayer) {
            death.local_player = true;
            death.key = local_player_key();
        }
        for (const auto& [k, human] : remote_keys_)
            if (human == target) death.key = k;
        for (const auto& [k, block] : npc_blocks_)
            if (block == target) death.key = k;
        if (!death.key) unhosted(0x3e4f70, "an Int action to an object of no LAN key");
        if (message_action == 0x42) {
            death.recipient=capture_queued_actor(death.key,target);
            death.target_token=death.recipient.target_token;
            {
                RemoteHumanLifecycle event;
                event.kind=RemoteHumanLifecycle::Kind::death;
                event.death=death;
                append_human_lifecycle(std::move(event));
            }
            remote_deaths_.push_back(death);
        } else {
            RemoteTypedAction cancel;
            cancel.key = death.key;
            cancel.vtable = 0x4e01e0;
            cancel.action = static_cast<std::uint8_t>(message_action);
            cancel.kind = 2;
            cancel.words[0] = static_cast<std::uint32_t>(death.code);
            cancel.stamp = m.read(clone + 0xc);
            cancel.recipient=capture_queued_actor(cancel.key,target);
            cancel.target_token = cancel.recipient.target_token;
            {
                RemoteHumanLifecycle event;
                event.kind=RemoteHumanLifecycle::Kind::typed_action;
                event.typed_action=cancel;
                append_human_lifecycle(std::move(event));
            }
            typed_actions_.push_back(cancel);
        }
        m.write(clone + 8, 4, 0);
        call(m, m.read(m.read(clone) + 8), {clone, 0xffffffffU});
        call(m, 0x36b130, {0, clone, 0x4bd118, 0x132});
        return 0;
    }
    if (m.read(clone) == 0x4e08a0) {  // 132ln5h14c: a DamageMsg queued here (the target's handler, the play's)
        // send_damage_message's own 003c9420 (003ccb00's flags 2 on the host, a replica to an object this console
        // owns): the play queues its ai_notification. Else 004081e0's 003c9350 of a notice (+0x2e 1) to the
        // sender's figure here: PORT-ONLY, the remote figure's handler is not the play's (counted, dropped).
        if (sending_damage_) damage_queued_ = true;
        else ++damage_notices_dropped_;
        m.write(clone + 8, 4, 0);
        call(m, m.read(m.read(clone) + 8), {clone, 0xffffffffU});
        call(m, 0x36b130, {0, clone, 0x4bd118, 0x132});
        return 0;
    }
    if (m.read(clone) == 0x4db5e0) {  // 134x3c: a GeneratorData message to a generator (00221610, the play's)
        const auto found = std::find_if(generator_blocks_.begin(), generator_blocks_.end(),
                                        [target](const auto& g) { return g.second == target; });
        if (found == generator_blocks_.end()) unhosted(0x3ca0e0, "a GeneratorData Message to an object other than a generator");
        if (m.read(m.read(clone + 4)) != m.read(0x4a4a78))  // 003c9c20, lw (v0): 002219f8 / 00221a00
            unhosted(0x221610, "a message of vtable 0x004db5e0 whose type is not 0x004a4a78");
        // 00221a0c: lbu +0x28 (the kind), +0x24 the value; the play's generator takes them (generator_receive_data).
        generator_notices_.push_back({found->first,0,static_cast<std::uint8_t>(m.read(clone+0x28,1)),
            false,true,static_cast<std::int32_t>(m.read(clone+0x24)),0,target});
        generator_notices_.back().order=reserve_actor_message_order();
        m.write(clone + 8, 4, 0);
        call(m, m.read(m.read(clone) + 8), {clone, 0xffffffffU});
        call(m, 0x36b130, {0, clone, 0x4bd118, 0x132});
        return 0;
    }
    if (m.read(clone)==0x4db660 || m.read(clone)==0x4db640 || m.read(clone)==0x4db620 ||
        (m.read(clone)==0x4db600 && m.read(m.read(clone+4))==m.read(0x4a4a70))) {
        const auto found=std::find_if(generator_blocks_.begin(),generator_blocks_.end(),
            [target](const auto& g){return g.second==target;});
        if(found==generator_blocks_.end())unhosted(0x3ca0e0,"GeneratorBase notice to a non-generator");
        // Keep receipt order; script authority is tested at the play's delivery pass,
        // not when this clone enters the queue (host role can change meanwhile).
        const auto vt=m.read(clone),subject=m.read(clone+0x24);
        const std::uint8_t kind=vt==0x4db640?1:vt==0x4db620?2:vt==0x4db600?3:0;
        generator_notices_.push_back({found->first,subject?m.read(subject+0xc):0,kind,false,false,0,subject,target});
        generator_notices_.back().order=reserve_actor_message_order();
        m.write(clone+8,4,0);call(m,m.read(m.read(clone)+8),{clone,0xffffffffU});
        call(m,0x36b130,{0,clone,0x4bd118,0x132});return 0;
    }
    if (m.read(clone) == 0x4db600) {
        const auto found=std::find_if(generator_blocks_.begin(),generator_blocks_.end(),
            [target](const auto& g){return g.second==target;});
        if(found==generator_blocks_.end())unhosted(0x3ca0e0,"Generator Message to a non-generator");
        if(m.read(m.read(clone+4))!=m.read(0x4a4a68))
            unhosted(0x221610,"Generator Message with an unsupported name");
        const auto subject=m.read(clone+0x24);
        // Local ownership release has the same script class as received kind3,
        // but its distinct message name permits GenInfo only after an unhandled filter.
        generator_notices_.push_back({found->first,subject?m.read(subject+0xc):0,3,m.read(clone+0x28,1)==1,false,0,subject,target});
        generator_notices_.back().order=reserve_actor_message_order();
        m.write(clone+8,4,0);call(m,m.read(m.read(clone)+8),{clone,0xffffffffU});
        call(m,0x36b130,{0,clone,0x4bd118,0x132});return 0;
    }
    if (m.read(clone) != 0x4e0100)
        unhosted(0x3ca0e0, "a queued actor message of vtable 0x" + hex8(m.read(clone)) +
                         ", type 0x" + hex8(m.read(clone + 4)) + ", target 0x" + hex8(target));
    if (target != kLocalPlayer) {
        std::uint32_t key = 0;
        for (const auto& [k, human] : remote_keys_)
            if (human == target) key = k;
        if (!key) unhosted(0x3ca0e0, "a locomotion message to an object other than the player or a remote human");
        const auto stamp = m.read(clone + 0xc);
        // Freshness belongs to actor delivery, after earlier respawns in the
        // same lifecycle snapshot. The raw human is not the live actor state.
        {
            RemoteMove move;
            move.key = key;
            move.human = target;
            if(const auto token=remote_human_tokens_by_address_.find(target);
               token!=remote_human_tokens_by_address_.end())move.target_token=token->second;
            else unhosted(0x1a92a0,"a remote locomotion target without its native human incarnation");
            move.stamp = stamp;
            move.clock = call(m, 0x42b1a0, {0});
            const auto f = [&](std::uint32_t at) { return std::bit_cast<float>(m.read(clone + at)); };
            for (std::uint32_t c = 0; c < 4; ++c) {
                move.position[c] = f(0x30 + c * 4);
                move.floor_plane[c] = f(0x40 + c * 4);
            }
            move.heading = f(0x50);
            move.speed = f(0x54);
            if (const auto ground = m.read(clone + 0x58)) move.ground = m.read(ground + 0xc);  // 134lt5: 003e4520's
            remote_moves_.push_back(move);
            RemoteHumanLifecycle event;
            event.kind=RemoteHumanLifecycle::Kind::move;
            event.move=move;
            append_human_lifecycle(std::move(event));
        }
    }
    m.write(clone + 8, 4, 0);
    call(m, m.read(m.read(clone) + 8), {clone, 0xffffffffU});
    call(m, 0x36b130, {0, clone, 0x4bd118, 0x132});
    return 0;
}

std::vector<LanNetCore::RemoteMove> LanNetCore::take_remote_moves() {
    std::erase_if(remote_human_lifecycle_,[](const RemoteHumanLifecycle& e){
        return e.kind==RemoteHumanLifecycle::Kind::move;});
    std::vector<RemoteMove> out;
    out.swap(remote_moves_);
    return out;
}
std::vector<LanNetCore::RemoteLeft> LanNetCore::take_remote_left() {
    std::vector<RemoteLeft> out;
    out.swap(remote_left_);
    std::erase_if(remote_human_lifecycle_,[](const RemoteHumanLifecycle& e){
        return e.kind==RemoteHumanLifecycle::Kind::left;});
    return out;
}

void LanNetCore::mirror_empty_level_objects() {
    memory_.write(0x571740, 4, kLevelObjects);
    memory_.write(0x571748, 4, kLevelObjects + 0x1000);
}

LanNetCore::~LanNetCore() {
    transport_.set_join_admission({});
    if (pump_.joinable()) {
        pump_stop_ = true;
        pump_.join();
    }
    clear_actor_messages();
}

void LanNetCore::start_load_pump() {
    if (load_transaction_depth_) throw std::logic_error("Cannot start a new load pump inside a load transaction");
    if (pump_.joinable()) throw std::logic_error("LanNetCore: the load pump is already running");
    pump_stop_ = false;
    pump_error_ = nullptr;
    pumped_ms_ = 0;
    resume_load_pump();
}

void LanNetCore::resume_load_pump() {
    if(global_timer_receiver_)throw std::logic_error("Background load pump cannot run a bound UI gameplay receiver");
    if(client_interact_receiver_)throw std::logic_error("Background load pump cannot run a bound UI gameplay receiver");
    if(personal_timer_receiver_)throw std::logic_error("Background load pump cannot run a bound personal timer gameplay receiver");
    if(kick_receiver_)throw std::logic_error("Background load pump cannot run a bound kick gameplay receiver");
    if(agent_update_receiver_)throw std::logic_error("Background load pump cannot run a bound AgentData gameplay receiver");
    if(end_level_receiver_)throw std::logic_error("Background load pump cannot run a bound ENDLEVEL gameplay receiver");
    if(npc_method_receiver_)throw std::logic_error("Background load pump cannot run a bound NPC gameplay receiver");
    pump_stop_ = false;
    pump_ = std::thread([this] {
        using clock = std::chrono::steady_clock;
        auto last = clock::now();
        try {
            while (!pump_stop_) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                const auto now = clock::now();
                const double ms = std::chrono::duration<double, std::milli>(now - last).count();
                last = now;
                pumped_ms_ += ms;
                advance_timer(ms);
            }
        } catch (...) {
            pump_error_ = std::current_exception();
        }
    });
}

double LanNetCore::stop_load_pump() {
    if (!pump_.joinable()) throw std::logic_error("LanNetCore: the load pump is not running");
    pump_stop_ = true;
    pump_.join();
    if (pump_error_) std::rethrow_exception(pump_error_);
    return pumped_ms_;
}

void LanNetCore::with_load_pump_paused(const std::function<void()>& callback) {
    if (!callback) throw std::invalid_argument("Empty load transaction");
    if (load_transaction_depth_) { callback(); return; }
    const bool resume = pump_.joinable();
    if (resume) stop_load_pump(); // propagates a failed pump before any callback
    if (pump_error_) std::rethrow_exception(pump_error_);
    ++load_transaction_depth_;
    std::exception_ptr error;
    try { callback(); } catch (...) { error = std::current_exception(); }
    --load_transaction_depth_;
    // Resume does not reset timer_ms_, pumped_ms_, or pump_error_. Time while
    // paused belongs to the synchronous caller, not to the background pump.
    if (resume) {
        try { resume_load_pump(); }
        catch (const std::exception& restart) {
            if (!error) throw;
            const std::string message = std::string("Loading pump restart failed: ") + restart.what();
            try { std::rethrow_exception(error); }
            catch (...) { std::throw_with_nested(std::runtime_error(message)); }
        }
    }
    if (error) std::rethrow_exception(error);
}

void LanNetCore::advance_timer(double milliseconds) {
    timer_ms_ += milliseconds;
    while (timer_ms_ >= kTimerEventMs) {
        timer_ms_ -= kTimerEventMs;
        memory_.write(dme::kT0Mode, 4, memory_.read(dme::kT0Mode) | 0x400U);  // the compare event's flag
        dme_timer_interrupt_004292b0(memory_, *this);
    }
}

}  // namespace omega::lan
