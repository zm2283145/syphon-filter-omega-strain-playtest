#include "dme_game.hpp"

#include "game_libm.hpp"
#include "npc_generator.hpp"
#include "population.hpp"

#include <array>
#include <bit>
#include <cmath>
#include <stdexcept>
#include <string>
#include <utility>

namespace omega {
namespace {
using namespace dme;

std::uint32_t r8(const LevelLoadMemory& m, std::uint32_t a) { return m.read(a, 1); }
std::uint32_t r32(const LevelLoadMemory& m, std::uint32_t a) { return m.read(a, 4); }
void w8(LevelLoadMemory& m, std::uint32_t a, std::uint32_t v) { m.write(a, 1, v & 0xffU); }
void w32(LevelLoadMemory& m, std::uint32_t a, std::uint32_t v) { m.write(a, 4, v); }

// The re-entry byte pattern every DME callback opens with (set when clear) and closes with (clear).
void busy_enter(LevelLoadMemory& m) {
    if (!r8(m, kBusy)) w8(m, kBusy, 1);
}

struct NetReceiveGuard {
    LevelLoadMemory& memory;
    explicit NetReceiveGuard(LevelLoadMemory& m) : memory(m) { busy_enter(memory); }
    ~NetReceiveGuard() { w8(memory, kBusy, 0); }
};

// `byte 005721c8 ? byte 005721c0 : 1`: a host or a solo game.
std::uint32_t host_or_solo(const LevelLoadMemory& m) { return r8(m, kNetworkGame) ? r8(m, kHostRole) : 1U; }

// The local client index as 00429d30 / 003faab0 / 00429790 read it: 0 in a solo game; in a network game
// 0x00494178, filled by 002ebaf8(0x00494178, world) while it is -1.
std::uint32_t local_slot(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t network, std::uint32_t world) {
    if (!network) return 0;
    if (r32(m, kLocalSlot) == 0xffffffffU) host.call(m, 0x2ebaf8, {kLocalSlot, world});
    return r32(m, kLocalSlot);
}

std::int32_t s32(std::uint32_t v) { return static_cast<std::int32_t>(v); }
}  // namespace

std::uint32_t net_next_id_003fbba0(LevelLoadMemory& m, LevelLoadHost& host) {
    const auto next = r32(m, dme::kNetIdCounter) + 1U;
    const auto world = r32(m, dme::kWorld);
    const auto network = r8(m, dme::kNetworkGame);
    w32(m, dme::kNetIdCounter, next);
    const auto slot = local_slot(m, host, network, world);
    return r32(m, dme::kNetIdCounter) + slot * 1000U;
}

std::uint32_t dme_timer_install_00429430(LevelLoadMemory& m, LevelLoadHost& host) {
    w32(m, kT0Mode, 0xc00);
    w32(m, kT0Comp, 0x24a);
    w32(m, kT0Count, 0);
    w32(m, kT0Mode, 0x382);
    w32(m, kTimerHandler, host.call(m, 0x10ce40, {9, kTimerInterrupt, 0}));
    if (r32(m, kTimerHandler) == 0xffffffffU) return 0;
    host.call(m, 0x10dca8, {9});
    return 1;
}

std::uint32_t dme_timer_interrupt_004292b0(LevelLoadMemory& m, LevelLoadHost& host) {
    const auto mode = r32(m, kT0Mode);
    w32(m, kT0Mode, mode);  // writing the flags back clears them
    if (mode & 0x400U) {
        w32(m, kTicks, r32(m, kTicks) + 1);
        w32(m, kT0Count, 0);
    }
    if (r8(m, kThreadStarted) && r32(m, kTicks) - r32(m, kLastWakeTick) >= 100U) {
        if (host.call(m, 0x10e010, {r32(m, kThreadId)}) != r32(m, kThreadId)) host.call(m, 0x10f388, {0x4bf990});
        w32(m, kT0Count, 0);
        w32(m, kThreadWake, 0);
        w32(m, kLastWakeTick, r32(m, kTicks));
    }
    return 0;  // sync; ei
}

std::uint32_t dme_thread_start_00429380(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t entry,
                                        std::uint32_t stack) {
    if (r8(m, kThreadStarted)) return 1;
    const auto param = stack - 0x40 + 0x10;  // ThreadParam on the 0x40-byte frame
    w32(m, param + 0x04, entry);
    w32(m, param + 0x00, 0x10);
    const auto main = r32(m, kThreadId);
    w32(m, param + 0x08, 0x572540);   // the thread's stack
    w32(m, param + 0x24, 0);
    w32(m, param + 0x0c, 0x10000);    // stack size
    w32(m, param + 0x2c, 0);
    w32(m, param + 0x10, 0x4e9b70);   // gp
    w32(m, kMainThread, main);
    w32(m, param + 0x14, 5);          // initial priority
    host.call(m, 0x10cff0, {main, 0xa});
    w32(m, kThreadId, host.call(m, 0x10cf60, {param}));
    host.call(m, 0x10cf80, {r32(m, kThreadId), 0});
    w8(m, kIntcInstalled, 1);
    w8(m, kThreadStarted, 1);
    return 1;
}

std::uint32_t dme_thread_start_0042a770(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t stack) {
    return dme_thread_start_00429380(m, host, kThreadEntry, stack);
}

bool DmeThreadBody::resume(LevelLoadMemory& m, LevelLoadHost& host) {
    if (at_ == At::Exited) throw std::runtime_error("DME thread 004295e0 resumed after its exit");
    if (at_ == At::AfterSleep) host.call(m, 0x1161a0, {});  // DI after SleepThread returns
    if (!r8(m, kThreadStop)) {
        host.call(m, 0x429d30, {});
        host.call(m, 0x1161f8, {});
        at_ = At::AfterSleep;
        host.call(m, 0x10d080, {});  // SleepThread: the body yields here
        return true;
    }
    host.call(m, 0x1161f8, {});
    w8(m, kThreadDone, 1);
    at_ = At::Exited;
    host.call(m, 0x10cfa0, {});      // ExitDeleteThread
    return false;
}

void dme_stop_thread_and_sync_0042a1b0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t stack) {
    const auto sp = stack - 0xe0;
    host.call(m, 0x10d060, {r32(m, kThreadId), sp + 0x60});
    host.call(m, 0x10d060, {r32(m, kMainThread), sp + 0x30});
    // Current priorities (+0x18): unless the main thread already outranks the DME thread, raise the DME thread.
    if (!(s32(r32(m, sp + 0x48)) < s32(r32(m, sp + 0x78)))) host.call(m, 0x10cff0, {r32(m, kThreadId), 0});
    w8(m, kThreadStop, 1);
    const auto woken = host.call(m, 0x10e010, {r32(m, kThreadId)});
    host.call(m, 0x10e1c0, {0xa});
    if (woken == r32(m, kThreadId) && !r8(m, kThreadDone)) {
        do host.call(m, 0x10e1c0, {0xa});
        while (!r8(m, kThreadDone));
    }
    w8(m, kThreadStop, 0);
    w8(m, kThreadStarted, 0);
    w32(m, kThreadWake, 0);
    w8(m, kThreadDone, 0);
    w8(m, kIntcInstalled, 0);
    {
        const auto state = r8(m, kState);
        if (state == 0xa || state == 7) return;
    }
    w8(m, kState, 8);
    const auto params = sp + 0x90;
    host.call(m, 0x2eabf0, {params});
    w32(m, params + 0x04, r32(m, kWorld));
    host.call(m, 0x129a70, {params + 0x08, 0x4bfa10, 0xc});  // "Foo"
    w32(m, params + 0x14, 500);
    w32(m, params + 0x18, 0);
    w32(m, params + 0x1c, host_or_solo(m) ? 1U : 0U);
    w32(m, params + 0x24, 0);
    w32(m, params + 0x2c, 0);
    w32(m, params + 0x20, kSyncCallback);
    w32(m, params + 0x28, kClientJoinedGame);
    auto failed = host.call(m, 0x2eac88, {params, sp + 0xc8});
    if (failed) return;
    const auto clock = [&](std::uint32_t slot) {
        return host.call(m, 0x2ebc48, {sp + slot}) ? 0xffffffffU : r32(m, sp + slot);
    };
    const auto deadline = clock(0xdc) + 15000U;
    if (host_or_solo(m)) {
        while (!failed && r8(m, kState) == 8) {
            failed = host.call(m, 0x429d30, {});
            if (s32(deadline) < s32(clock(0xd8))) { failed = 1; break; }
        }
    } else {
        while (!failed && r8(m, kState) - 8U < 2U) {
            failed = host.call(m, 0x429d30, {});
            if (s32(deadline) < s32(clock(0xd4))) { failed = 1; break; }
        }
    }
    if (!failed) {
        const auto state = r8(m, kState);
        if (state == 0xa || state != 0xb) return;
    }
    w8(m, 0x497540, 1);
    host.call(m, 0x437bf0, {});
    host.call(m, 0x2ec6a0, {0});
    host.call(m, 0x2ec738, {0});
    host.call(m, 0x42b230, {});
    w8(m, kQuitRequest, 1);
    host.call(m, 0x128bd0, {kQuitText, 0x4bfa18});  // "F_TO_JOINGAME"
}

void dme_voice_end_00437bf0(LevelLoadMemory& m, LevelLoadHost&) {
    if (!r8(m, 0x582b88)) return;
    throw std::runtime_error("00437bf0: the headset voice teardown (0x00582b88 set: 002eb650, 002ec460, 00325a28, 002ec878, "
                             "0042bf90, 0042c1d0) is not ported");
}

void dme_session_reset_0042b230(LevelLoadMemory& m) {
    w8(m, kQuitRequest, 0);
    w8(m, kPeerQuit, 0);
    w32(m, kWorld, 0xffffffffU);
    w32(m, 0x494180, 4);
    w32(m, kLocalSlot, 0xffffffffU);
    w32(m, 0x494198, 0xffffffffU);
    w8(m, kHostRole, 0);
    w8(m, 0x572410, 0);
    w32(m, 0x5723f0, 0);
    for (std::uint32_t k = 0; k < 4; ++k) w8(m, 0x572418 + k, 0);
    w8(m, 0x572468, 0);
    w32(m, 0x572428, 0);
    w32(m, 0x57242c, 0);
    w32(m, 0x572430, 0);
}

void dme_session_end_0042b1f0(LevelLoadMemory& m, LevelLoadHost& host) {
    w8(m, 0x497540, 1);
    host.call(m, 0x437bf0, {});
    host.call(m, 0x2ec6a0, {0});
    host.call(m, 0x2ec738, {0});
    host.call(m, 0x42b230, {});
}

void dme_sync_callback_00429c00(LevelLoadMemory& m, std::uint32_t arg) {
    busy_enter(m);
    if (r32(m, arg) == 0) {
        if (host_or_solo(m)) w8(m, kState, 0xa);
        else w8(m, kState, r8(m, kState) == 9 ? 0xa : 9);
    } else {
        w8(m, kState, 0xb);
    }
    w8(m, kBusy, 0);
}

void dme_remote_client_joined_003faab0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t arg) {
    if (r32(m, arg) != 0) return;
    host.call(m, 0x127358, {0x4be280, r32(m, arg + 4), r32(m, arg + 8)});
    const auto network = r8(m, kNetworkGame);
    if (network ? r8(m, kHostRole) : 1U) w8(m, kState, 0xa);
    else w8(m, kState, r8(m, kState) == 9 ? 0xa : 9);
    w8(m, 0x493a10 + r32(m, arg + 8), 0);
    const auto world = r32(m, kWorld);
    auto slot = r32(m, arg + 8);
    const auto local = local_slot(m, host, network, world);
    if (!(s32(slot) < s32(local))) slot -= 1;
    const auto client = r32(m, arg + 8);
    const auto record = 0x55c7c0 + slot * 0x98;
    w8(m, 0x572418 + client, 0);
    if (host.call(m, 0x2eb9a8, {record, r32(m, arg + 4), r32(m, arg + 8)})) return;
    w8(m, 0x55c7d4 + slot * 0x98, 1);
    w32(m, 0x55c7d0 + slot * 0x98, r32(m, arg + 8));
}

void dme_client_joined_00429a90(LevelLoadMemory& m, std::uint32_t arg) {
    busy_enter(m);
    w32(m, 0x5723f0, r32(m, 0x5723f0) + 1);
    w8(m, 0x572418 + r32(m, arg + 4), 0);
    if (host_or_solo(m) && r32(m, arg + 4) != 0) w32(m, 0x572424 + r32(m, arg + 4) * 4, 0x0ffffffeU);
    w8(m, kBusy, 0);
}

void dme_client_left_00429920(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t arg, std::uint32_t stack) {
    const auto sp = stack - 0x30;
    busy_enter(m);
    w32(m, 0x5723f0, r32(m, 0x5723f0) - 1);
    host.call(m, 0x2ebba0, {r32(m, kWorld), sp + 0x24});
    if (r32(m, arg + 4) == r32(m, sp + 0x24)) {  // the session host left
        w8(m, 0x572410, 1);
        w8(m, kQuitRequest, 1);
        host.call(m, 0x128aa8, {kQuitText, 0x10, 0x4bf9d0});  // "HOST_DISCONNECT"
        w8(m, kState, 7);
    }
    w8(m, 0x572418 + r32(m, arg + 4), 1);
    if (host_or_solo(m)) {
        if (r32(m, 0x572430) == 0xffffffffU) w32(m, 0x572430, 0);
        else if (r32(m, 0x57242c) == 0xffffffffU) w32(m, 0x57242c, 0);
        else if (r32(m, 0x572428) == 0xffffffffU) w32(m, 0x572428, 0);
    }
    host.call(m, 0x43b190, {sp + 0x28});
    host.call(m, 0x43acb0, {sp + 0x28, r32(m, arg + 4)});
    w8(m, kBusy, 0);
}

void geninfo_client_left_0043acb0(LevelLoadMemory& m, std::uint32_t client) {
    if (r32(m, 0x583888)) w8(m, 0x5838a0 + client, 1);
}

void dme_level_net_start_0042b0c0(LevelLoadMemory& m, LevelLoadHost& host) {
    w8(m, kInLevel, 1);
    const auto list = r32(m, 0x571740);  // 0040ca20
    const auto vector = list + 4;         // 001339a0
    const auto end = r32(m, vector + 8) + r32(m, vector + 4) * 4;  // 00133960
    for (auto at = r32(m, vector + 8); at != end; at += 4) {         // 00133990 / 00133980
        const auto object = r32(m, at);
        host.call(m, r32(m, r32(m, object) + 0xfc), {object, 0});
    }
}

std::uint32_t dme_clock_0042b1a0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t local, std::uint32_t stack) {
    const auto out = stack - 0x20 + 0x1c;
    const auto failed = host.call(m, local ? 0x2ebc48 : 0x2ebce0, {out});
    return failed ? 0xffffffffU : r32(m, out);
}

void dme_send_network_data_003fac40(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t flag) {
    const auto again = flag ? r8(m, flag) : 0U;
    const auto due = r32(m, 0x55c990);
    if (host.call(m, 0x42b1a0, {1}) < due) return;
    w32(m, 0x55c990, host.call(m, 0x42b1a0, {1}) + 100);
    const auto in_level = r8(m, kInLevel);
    for (std::uint32_t client = 0; client < 4; ++client) {
        const auto sent = r8(m, 0x493a10 + client);
        if (sent != 0 && !(again && sent == 1)) continue;
        if (!in_level) {
            if (!flag) w8(m, 0x55c780 + client, 1);
            continue;
        }
        w8(m, 0x493a10 + client, 1);
        host.call(m, 0x3fa940, {client});
        if (flag) w8(m, flag, 0);
        return;
    }
}

void dme_geninfo_update_0043a810(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t stack) {
    constexpr std::uint32_t kGenInfoHandle = 0x497578, kGenInfoDirty = 0x583890;
    const auto out = stack - 0x20 + 0x1c;
    host.call(m, 0x2eb650, {out, r32(m, kGenInfoHandle)});
    if (r8(m, kGenInfoDirty)) {
        const auto index = local_slot(m, host, r8(m, kNetworkGame), r32(m, kWorld));
        if (r32(m, r32(m, out) + 4) == index) host.call(m, 0x2ec460, {r32(m, kGenInfoHandle)});
    }
    w8(m, kGenInfoDirty, 0);
}

std::uint32_t npc_info_update_00436c00(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t arg) {
    if (!r8(m, 0x582778)) host.call(m, 0x4355d0, {arg});
    w32(m, 0x582a68, r32(m, 0x582a68) + 1);
    return arg;
}

namespace {
// NPCInfoObject.cc's five NPC info blocks (0x1d0 bytes: 29 entries of 16) and their DME objects, 8 bytes apart.
constexpr std::uint32_t kNpcBlocks = 0x5827f0, kNpcHandles = 0x582a78, kNpcDirty = 0x5827a0, kNpcSending = 0x5827c8;
constexpr std::uint32_t kNpcTimers = 0x582b60, kNpcCreated = 0x582778, kNpcReleased = 0x582780;
constexpr std::uint32_t kNpcSource = 0x4bfca0;  // "NPCInfoObject.cc"
constexpr std::uint32_t kHeapCounter = 0x533888;

// The allocator's guard around 0036b180 / 0036b130: DisableIntc(9) while 0x00533880 is set, 0x00533888 + 1; after
// the call EnableIntc(9) (0x00533880 read again) and - 1.
void heap_enter(LevelLoadMemory& m, LevelLoadHost& host) {
    if (r8(m, kIntcInstalled)) host.call(m, 0x10dc40, {9});
    w32(m, kHeapCounter, r32(m, kHeapCounter) + 1);
}
void heap_leave(LevelLoadMemory& m, LevelLoadHost& host) {
    if (r8(m, kIntcInstalled)) host.call(m, 0x10dca8, {9});
    w32(m, kHeapCounter, r32(m, kHeapCounter) - 1);
}
}  // namespace

void npc_info_objects_004355d0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t arg) {
    if (r8(m, 0x5721b8)) return;
    if (r8(m, kInLevel)) {
        if (r8(m, kNpcCreated) && !r8(m, kNpcReleased) && host_or_solo(m)) {
            std::uint32_t blocks[5];
            for (std::uint32_t k = 0; k < 5; ++k) blocks[k] = r32(m, kNpcBlocks + 8 * k);
            host.call(m, 0x433a60, {arg});
            for (std::uint32_t k = 0; k < 5; ++k) {
                if (!blocks[k]) continue;
                heap_enter(m, host);
                host.call(m, 0x36b130, {0, blocks[k], kNpcSource, 0x24e + 3 * k});
                heap_leave(m, host);
            }
            w8(m, kNpcReleased, 1);
        }
        host.call(m, 0x434740, {arg});
        return;
    }
    if (r8(m, kNpcCreated) || !r8(m, kNetworkGame)) return;
    for (std::uint32_t k = 0; k < 5; ++k) {
        heap_enter(m, host);
        const auto block = host.call(m, 0x36b180, {0, 0x1d0, kNpcSource, 0x269 + k});
        heap_leave(m, host);
        if (block)
            for (std::uint32_t e = block; e != block + 0x1d0; e += 0x10) {
                w32(m, e, 0xffffffffU);
                w8(m, e + 4, 0xff);
                w8(m, e + 5, 0xff);
                for (std::uint32_t b = 6; b < 0xa; ++b) w8(m, e + b, 0);
                for (std::uint32_t b = 0xa; b < 0xe; ++b) w8(m, e + b, 1);
            }
        w32(m, kNpcBlocks + 8 * k, block);
    }
    w8(m, kNpcCreated, 1);
}

void npc_info_objects_create_00433a60(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t stack) {
    const auto sp = stack - 0x40;
    if (!r8(m, kInLevel) || !host_or_solo(m)) return;
    for (std::uint32_t k = 0; k < 5; ++k) {
        const auto handle = kNpcHandles + 8 * k;
        const auto cls = r32(m, 0x582a70);
        w32(m, sp, 0x4bfcc8);  // "cNPCInfoObject" (sd: the upper word is 0)
        w32(m, sp + 4, 0);
        w32(m, sp + 8, cls);   // lw then sd: sign-extended
        w32(m, sp + 0xc, (cls & 0x80000000U) ? 0xffffffffU : 0U);
        if (host.call_framed(m, 0x2eaf28, {handle, 2, 4, 0, 0, 0, 0, r32(m, kNpcBlocks + 8 * k)}, sp)) continue;
        const auto out = sp + 0x3c - 4 * k;
        if (host.call(m, 0x2eb650, {out, r32(m, handle)})) continue;
        w32(m, kNpcBlocks + 8 * k, r32(m, r32(m, out) + 0x1c));
    }
}

void npc_info_send_timers_00434740(LevelLoadMemory& m, LevelLoadHost& host) {
    static constexpr std::uint32_t period[5] = {0x78, 0x96, 0xb4, 0xd2, 0xf0};
    for (std::uint32_t k = 0; k < 5; ++k) {
        const auto timer = r32(m, kNpcTimers + 8 * k);
        if (!(timer < host.call(m, 0x42b1a0, {1}))) continue;
        if (r8(m, kNpcSending + 8 * k) && host.call(m, 0x2ec3c8, {r32(m, kNpcHandles + 8 * k)}) == 0)
            w8(m, kNpcSending + 8 * k, 0);
        w32(m, kNpcTimers + 8 * k, host.call(m, 0x42b1a0, {1}) + period[k]);
    }
}

void npc_info_send_changed_004352c0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t stack) {
    const auto sp = stack - 0x40;
    for (std::uint32_t k = 0; k < 5; ++k) {
        const auto dirty = kNpcDirty + 8 * k;
        if (!r8(m, dirty)) continue;
        const auto handle = r32(m, kNpcHandles + 8 * k);
        const auto out = sp + 0x3c - 4 * k;
        host.call(m, 0x2eb650, {out, handle});  // the result is not tested: the word at `out` is read as it is
        if (const auto object = r32(m, out)) {
            const auto index = local_slot(m, host, r8(m, kNetworkGame), r32(m, kWorld));
            if (r32(m, r32(m, out) + 4) == index) host.call(m, 0x2ec460, {handle});  // the word is read again
        }
        w8(m, dirty, 0);
    }
}

std::uint32_t npc_info_release_00436ba0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t object,
                                        std::uint32_t mode) {
    if (object) {
        w32(m, 0x582a68, r32(m, 0x582a68) - 1);
        if (static_cast<std::int16_t>(mode & 0xffffU) > 0) host.call(m, 0x100740, {object, mode});
    }
    return object;
}

namespace {
// 0013a2a0: the NetMap iterator's ++ (a red-black tree node: +0 left, +4 right, +8 parent | colour bit).
template<class Read, class Write>
void rb_next(const LevelLoadMemory& m, Read read, Write write) {
    auto node = read();
    if (auto n = r32(m, node + 4)) {
        while (const auto left = r32(m, n)) n = left;
        write(n);
        return;
    }
    for (;;) {
        node = read();
        const auto parent = r32(m, node + 8) & ~1U;
        const bool done = node == r32(m, parent);
        write(parent);
        if (done) return;
    }
}
std::uint32_t net_map_next(const LevelLoadMemory& m, std::uint32_t node) {
    rb_next(m, [&] { return node; }, [&](std::uint32_t value) { node = value; });
    return node;
}
}  // namespace

std::uint32_t net_map_take_003fa780(LevelLoadMemory& m, std::uint32_t a_out, std::uint32_t flag_out,
                                    std::uint32_t data_out) {
    if (r8(m, kState) == 7) return 0;
    const auto end = kNetMap + 4;                                       // 0021d360
    for (auto it = r32(m, kNetMap + 0xc); it != end; it = net_map_next(m, it)) {  // 003fa8b0 / 0013a2a0
        if (!r32(m, it + 0x1c)) continue;
        w8(m, flag_out, r8(m, it + 0x18));
        w32(m, a_out, r32(m, it + 0x14));
        w32(m, data_out, r32(m, it + 0x1c));
        w32(m, it + 0x1c, 0);
        return 1;
    }
    return 0;
}

namespace {
// 0013cf60 / 0013cff0: the red-black tree's left / right rotation at x; *root_slot is the caller's root copy,
// the parent's link (the header's +0 for the root) is rewritten through x's parent.
template<class Read, class Write>
void rb_rotate(LevelLoadMemory& m, std::uint32_t x, Read read_root, Write write_root, bool left) {
    const auto near = left ? 4U : 0U, far = left ? 0U : 4U;  // y = x.right (left rotation) / x.left
    const auto root = read_root();
    const auto y = r32(m, x + near);
    if (root == x) write_root(y);
    w32(m, x + near, r32(m, y + far));
    if (const auto inner = r32(m, y + far)) w32(m, inner + 8, x | (r32(m, inner + 8) & 1));
    w32(m, y + 8, (r32(m, x + 8) & ~1U) | (r32(m, y + 8) & 1));
    const auto parent = r32(m, x + 8) & ~1U;
    if (x == r32(m, parent)) w32(m, parent, y);
    else w32(m, parent + 4, y);
    w32(m, y + far, x);
    w32(m, x + 8, y | (r32(m, x + 8) & 1));
}
void net_map_rotate(LevelLoadMemory& m, std::uint32_t x, std::uint32_t& root_slot, bool left) {
    rb_rotate(m, x, [&] { return root_slot; }, [&](std::uint32_t value) { root_slot = value; }, left);
}

// 0013cd40(node, root): the insert fix-up (colour bit 1 = red); the root copy ends black.
template<class Read, class Rotate>
void rb_rebalance(LevelLoadMemory& m, std::uint32_t node, Read read_root, Rotate rotate) {
    const auto parent_of = [&](std::uint32_t n) { return r32(m, n + 8) & ~1U; };
    const auto red = [&](std::uint32_t n) { return (r32(m, n + 8) & 1) != 0; };
    const auto paint = [&](std::uint32_t n, bool r) { w32(m, n + 8, (r32(m, n + 8) & ~1U) | (r ? 1U : 0U)); };
    w32(m, node + 8, r32(m, node + 8) | 1);
    while (node != read_root() && red(parent_of(node))) {
        const auto parent = parent_of(node);
        const auto grand = parent_of(parent);
        const bool on_left = parent == r32(m, grand);
        const auto uncle = r32(m, grand + (on_left ? 4 : 0));
        if (uncle && red(uncle)) {
            paint(parent, false);
            paint(uncle, false);
            node = parent_of(parent_of(node));
            paint(node, true);
            continue;
        }
        if (node == r32(m, parent + (on_left ? 4 : 0))) {
            node = parent;
            rotate(node, on_left);
        }
        paint(parent_of(node), false);
        paint(parent_of(parent_of(node)), true);
        rotate(parent_of(parent_of(node)), !on_left);
    }
    paint(read_root(), false);
}
void net_map_rebalance(LevelLoadMemory& m, std::uint32_t node, std::uint32_t root) {
    rb_rebalance(m, node, [&] { return root; },
        [&](std::uint32_t at, bool left) { net_map_rotate(m, at, root, left); });
}

// 002d1430(map, parent, left, leftmost, pair): a new 0x24-byte node ("allocator.hh" line 0x5c) holding the pair.
std::uint32_t net_map_insert(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t map, std::uint32_t parent,
                             bool left, bool leftmost, std::uint32_t key) {
    if (r32(m, map) == 0xffffffffU) {
        host.call(m, 0x123be8, {r32(m, r32(m, 0x489738) + 0xc), 0x4ad4c0});
        host.call(m, 0x121b60, {});
        throw std::runtime_error("002d1430: the NetMap's length_error (00121b60 does not return)");
    }
    heap_enter(m, host);
    const auto node = host.call(m, 0x36b180, {0, 0x24, 0x4ad508, 0x5c});  // "allocator.hh"
    heap_leave(m, host);
    if (node + 0xc != 0) {
        w32(m, node + 0xc, key);
        w32(m, node + 0x10, 0);
        w32(m, node + 0x14, 0xffffffffU);
        w8(m, node + 0x18, 0);
        w32(m, node + 0x1c, 0);
        w32(m, node + 0x20, 0);
    }
    w32(m, node + 4, 0);
    w32(m, node, 0);
    w32(m, node + 8, parent | (r32(m, node + 8) & 1));
    w32(m, parent + (left ? 0 : 4), node);
    w32(m, map, r32(m, map) + 1);
    net_map_rebalance(m, node, r32(m, map + 4));
    if (leftmost) w32(m, map + 0xc, node);
    return node;
}
}  // namespace

std::uint32_t net_map_index_002d1360(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t map, std::uint32_t key) {
    bool left = true, leftmost = true;
    std::uint32_t parent = map + 4, last_right = 0;
    for (auto n = r32(m, map + 4); n;) {
        parent = n;
        if (s32(key) < s32(r32(m, n + 0xc))) {
            n = r32(m, n);
            left = true;
        } else {
            last_right = n;
            n = r32(m, n + 4);
            left = leftmost = false;
        }
    }
    if (last_right && !(s32(r32(m, last_right + 0xc)) < s32(key))) return last_right + 0xc;
    return net_map_insert(m, host, map, parent, left, leftmost, key) + 0xc;
}

void net_map_set_003fa8c0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t a, std::uint32_t key, std::uint32_t data,
                          std::uint32_t flag) {
    w32(m, net_map_index_002d1360(m, host, kNetMap, key) + 8, a);
    w32(m, net_map_index_002d1360(m, host, kNetMap, key) + 0x10, data);
    w8(m, net_map_index_002d1360(m, host, kNetMap, key) + 0xc, flag);
}

std::uint32_t net_map_set_object_003fb650(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t key, std::uint32_t a,
                                          std::uint32_t object) {
    if (r8(m, kNetworkGame)) {
        w32(m, net_map_index_002d1360(m, host, kNetMap, key) + 4, object);
        w32(m, net_map_index_002d1360(m, host, kNetMap, key) + 8, a);
        return net_map_index_002d1360(m, host, kNetMap, key) + 4;
    }
    if (!r8(m, 0x55c9b8)) {  // the static dummy entry, built once
        w32(m, 0x55c9c0, 0);
        w32(m, 0x55c9c4, 0xffffffffU);
        w8(m, 0x55c9b8, 1);
        w8(m, 0x55c9c8, 0);
        w32(m, 0x55c9cc, 0);
        w32(m, 0x55c9d0, 0);
    }
    return 0x55c9c0;
}

std::uint32_t local_player_0040bf10(const LevelLoadMemory& m) {
    const auto player = r32(m, 0x571770);
    if (!player || r32(m, player + 0xc) != r32(m, 0x571774)) return 0;
    return player;
}

void net_client_loaded_003fa940(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t client) {
    w8(m, 0x55c780 + client, 2);
    if (r8(m, 0x572400)) host.call(m, 0x429b30, {});
    const auto player = host.call(m, 0x40bf10, {});
    if (!player) throw std::runtime_error("003fa940: no local player (0040bf10 returned 0; the original reads its vtable)");
    host.call(m, r32(m, r32(m, player) + 0x1c), {player, client});
    const auto end = kNetMap + 4;
    for (auto it = r32(m, kNetMap + 0xc); it != end; it = net_map_next(m, it)) {
        const auto object = r32(m, it + 0x10);
        if (object && r8(m, object + 0x14) && r32(m, object + 0xc) != r32(m, player + 0xc))
            host.call(m, r32(m, r32(m, object) + 0x1c), {object, client});
        host.call(m, 0x3fac40, {0});
    }
}

void net_frame_003fbec0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t stack) {
    const auto sp = stack - 0x20;
    w8(m, 0x5724d0, 1);
    if (r8(m, 0x493a18)) w8(m, 0x493a18, 0);
    host.call(m, 0x436c00, {sp + 0x1c});
    host.call(m, 0x4355d0, {sp + 0x1c});
    host.call(m, 0x43b190, {sp + 0x18});
    host.call(m, 0x43aa30, {sp + 0x18});
    w32(m, 0x55c7b8, host.call(m, 0x42b1a0, {0}) + 0x64);
    host.call(m, 0x42eb20, {});
    host.call(m, 0x438770, {0});
    host.call(m, 0x436ba0, {sp + 0x1c, 0xffffffffU});
}

void net_update_00169390(LevelLoadMemory& m, LevelLoadHost& host) {
    if (r8(m, kNetworkGame)) {
        host.call(m, 0x472080, {});
        host.call(m, 0x429d30, {});
    }
    if (r32(m, 0x4ffc04) && host.call(m, 0x4294c0, {})) host.call(m, 0x2ca580, {r32(m, 0x4ffc04)});
}

void net_throttle_send_00472080(LevelLoadMemory& m, LevelLoadHost& host) {
    host.call(m, 0x42b1a0, {1});
    // 00472070 / 00471ea0 / 00471e90: the map's leftmost node (+0xc) against its header (+4).
    if (r32(m, 0x58802c) != 0x588024)
        throw std::runtime_error("00472080: cNetMsgThrottle's queued messages (the map 0x00588020) are not ported");
}

void lobby_keepalive_002ca580(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t app) {
    if (r8(m, 0x51eeb0)) return;
    const auto s = host.call(m, 0x4294c0, {});
    if (!s) return;
    host.call(m, 0x4536b0, {s});
    if (!host.call(m, 0x452fd0, {s})) return;
    if (r32(m, s + 0x255c) == 0xa) {
        w8(m, kPeerQuit, 1);
        return;
    }
    host.call(m, 0x419260, {host.call(m, 0x414790, {})});
    host.call(m, 0x2ca6f0, {app});
    host.call(m, 0x2ca640, {app, 1});
    host.call(m, 0x453b00, {s, 1});
}

namespace {
// GenInfoObject.cc: the general-info block (0x37 entries of 8 bytes), its DME object and the send timer.
constexpr std::uint32_t kGenInfoBlock = 0x583888, kGenInfoCreated = 0x583880, kGenInfoHandle = 0x497578;
constexpr std::uint32_t kGenInfoSource = 0x4bfd60;  // "GenInfoObject.cc"
}  // namespace

void geninfo_objects_00439670(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t stack) {
    const auto sp = stack - 0x40;
    if (!r8(m, kNetworkGame) || r8(m, 0x5721b8)) return;
    if (r8(m, kInLevel)) {
        if (r8(m, kGenInfoCreated) || !host_or_solo(m)) return;
        const auto block = r32(m, kGenInfoBlock);
        const auto cls = r32(m, 0x497570);
        w32(m, sp, 0x4bfd38);  // "cGenInfoObject" (sd: the upper word is 0)
        w32(m, sp + 4, 0);
        w32(m, sp + 8, cls);   // lw then sd: sign-extended
        w32(m, sp + 0xc, (cls & 0x80000000U) ? 0xffffffffU : 0U);
        if (!host.call_framed(m, 0x2eaf28, {kGenInfoHandle, 2, 4, 0, 0, 0, 0, block}, sp) &&
            !host.call(m, 0x2eb650, {sp + 0x3c, r32(m, kGenInfoHandle)}))
            w32(m, kGenInfoBlock, r32(m, r32(m, sp + 0x3c) + 0x1c));
        if (block) {
            heap_enter(m, host);
            host.call(m, 0x36b130, {0, block, kGenInfoSource, 0x211});
            heap_leave(m, host);
        }
        w8(m, kGenInfoCreated, 1);
        return;
    }
    if (r32(m, kGenInfoBlock)) return;
    heap_enter(m, host);
    const auto block = host.call(m, 0x36b180, {0, 0x1b8, kGenInfoSource, 0x21b});
    heap_leave(m, host);
    if (block)
        for (std::uint32_t e = block; e != block + 0x1b8; e += 8) {
            w32(m, e, 0xffffffffU);
            w8(m, e + 4, 0x0f);  // two bit fields: the low nibble 0xf, the high nibble 0
        }
    w32(m, kGenInfoBlock, block);
}

std::uint32_t geninfo_create_0043b190(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t arg) {
    host.call(m, 0x439670, {});
    return arg;
}

void geninfo_send_timer_0043a8b0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t stack) {
    const auto out = stack - 0x30 + 0x2c;
    const auto due = r32(m, 0x583910);
    if (!(due < host.call(m, 0x42b1a0, {1}))) return;
    const bool changed = r32(m, 0x5838b8) || r32(m, 0x5838d8) || r32(m, 0x583900) || r8(m, 0x5838a0) ||
                         r8(m, 0x5838a1) || r8(m, 0x5838a2) || r8(m, 0x5838a3);
    if (changed) {
        host.call(m, 0x2eb650, {out, r32(m, kGenInfoHandle)});  // the result is not tested
        const auto index = local_slot(m, host, r8(m, kNetworkGame), r32(m, kWorld));
        if (r32(m, r32(m, out) + 4) != index) {
            host.call(m, 0x2ec3c8, {r32(m, kGenInfoHandle)});
        } else {
            const auto local = local_slot(m, host, r8(m, kNetworkGame), r32(m, kWorld));
            // $s2 is 00167c40's (003caa50's object), taken as nonzero (an assumption: see 00438e20).
            host.call(m, 0x439390, {local, r32(m, kGenInfoHandle), 0xfffffffeU, 1});
        }
    }
    w32(m, 0x583910, host.call(m, 0x42b1a0, {1}) + 0x1f4);
}

void geninfo_send_00439390(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t handle, std::uint32_t mode,
                           std::uint32_t stack, std::uint32_t s2) {
    const auto sp = stack - 0x40;
    if (host.call(m, 0x2eb650, {sp + 0x3c, handle})) return;
    const auto object = r32(m, sp + 0x3c);
    const auto block = r32(m, object + 0x1c);  // loaded in the branch's delay slot
    if (mode != 0xfffffffeU) return;
    if (r32(m, object + 4) != local_slot(m, host, r8(m, kNetworkGame), r32(m, kWorld))) return;
    host.call(m, 0x438e20, {block, s2});
    host.call(m, 0x439030, {block});
    host.call(m, 0x438c40, {block});
    for (std::uint32_t client = 0; client < 4; ++client) {
        if (!r8(m, 0x5838a0 + client)) continue;
        if (host_or_solo(m)) {
            const std::uint32_t bit = 1U << client;
            for (std::uint32_t e = block; e != block + 0x37 * 8; e += 8) {
                if (r32(m, e) == 0xffffffffU) continue;
                auto b = r8(m, e + 4);
                if ((b & 0xfU) == client) b &= 0xf0U;  // the low nibble (the owner): the left client's become 0
                w8(m, e + 4, (b & 0x0fU) | (((b >> 4) & ~bit & 0xfU) << 4));  // the high nibble: a client mask
            }
        }
        w8(m, 0x5838a0 + client, 0);
    }
    w8(m, 0x583890, 1);  // the GenInfo object is dirty (0043a810 sends it: 002ec460)
}

namespace {
void rb_map_erase(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t map, std::uint32_t node, std::uint32_t file);
void rb_map_clear(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t map, std::uint32_t file);
}

void net_objects_update_0042eb20(LevelLoadMemory& m, LevelLoadHost& host) {
    constexpr std::uint32_t map = 0x582700, payload_file = 0x4bfb00, node_file = 0x4bfb98;
    const auto end = map + 4;
    for (auto it = r32(m, map + 0xc); it != end;) {
        const auto node = it;
        it = net_map_next(m, it);
        const auto reference = r32(m, node + 0x10);
        const auto object = r32(m, reference);
        const bool valid = object && r32(m, object + 0xc) == r32(m, reference + 4);
        bool release = false;
        if (valid && (!r8(m, object + 0x2d) || !r8(m, object + 0x2c) || r8(m, object + 0x2e))) {
            const auto controller = r32(m, object + 0x58);
            if (controller && (host.call(m, r32(m, r32(m, controller) + 0x88), {controller}) & 0xffU) == 2 &&
                host.call(m, r32(m, r32(m, controller) + 0x94), {controller}) &&
                host.call(m, r32(m, r32(m, controller) + 0x44), {controller})) {
                host.call(m, r32(m, r32(m, object) + 0x20), {object});
                release = true;
            }
        }
        if (!valid || release) {
            heap_enter(m, host);
            host.call(m, 0x36b130, {0, reference, payload_file, release ? 0x40U : 0x4aU});
            heap_leave(m, host);
            rb_map_erase(m, host, map, node, node_file);
        }
    }
    host.call(m, 0x42cf30, {});
}

void net_objects_send_0042cf30(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t stack) {
    const auto sp = stack - 0x70;
    const auto ticks = static_cast<std::int32_t>(r32(m, 0x572538));
    const auto now = static_cast<std::uint32_t>(static_cast<std::int64_t>(
        static_cast<double>(ticks) - 0.0625 * static_cast<double>(static_cast<float>(ticks))));
    host.call(m, 0x436c00, {sp + 0x68});
    constexpr std::uint32_t map = 0x582720, node_file = 0x4bfb88;
    const auto end = map + 4;
    for (auto it = r32(m, map + 0xc); it != end;) {
        const auto node = it;
        it = net_map_next(m, it);
        if (r32(m, node + 0x10) >= now) continue;
        w32(m, sp + 0x64, r32(m, node + 0xc));
        const auto object = host.call(m, 0x40c540, {sp + 0x64});
        if (object) {
            const auto peer = host.call(m, 0x4343e0, {sp + 0x68, r32(m, node + 0xc)});
            host.call(m, 0x434600, {sp + 0x68, object + 0xc, 0xffffffffU});
            host.call(m, 0x4344c0, {sp + 0x68, object + 0xc, 0});
            if (static_cast<std::int32_t>(peer) >= 0) host.call(m, 0x42da30, {object, 0, peer});
        }
        rb_map_erase(m, host, map, node, node_file);
    }
    host.call(m, 0x436ba0, {sp + 0x68, 0xffffffffU});
}

void net_objects_reset_0042e6d0(LevelLoadMemory& m, LevelLoadHost& host) {
    if (r32(m, 0x5826c0) || r32(m, 0x5826c4) || r32(m, 0x5826cc) != 0x5826c4)
        throw std::runtime_error("0042e6d0: a nonempty short-value map 0x005826c0 is not ported");
    // 134lt8: the transfer-object map 0x005826a0 (0042e180's entries): each entry's TransferReference (line 0x61), the
    // entry (line 0x62), then the map is cleared (clear_void_2).
    for (auto it = r32(m, 0x5826a0 + 0xc); it != 0x5826a0 + 4; it = net_map_next(m, it)) {
        const auto entry = r32(m, it + 0x10);
        heap_enter(m, host);
        host.call(m, 0x36b130, {0, r32(m, entry), 0x4bfb00, 0x61});
        heap_leave(m, host);
        heap_enter(m, host);
        host.call(m, 0x36b130, {0, entry, 0x4bfb00, 0x62});
        heap_leave(m, host);
    }
    rb_map_clear(m, host, 0x5826a0, 0x4bfbb8);
    // 134lt13: the pending copies 0x005826e0 (AddCopyMsg's): each message's virtual destructor (-1) and 0036b130
    // ("NetObjectMgr.cc" line 0x6b) under the allocator guard, then the map is cleared (clear_void_3 0042f280:
    // "allocator.hh" 0x004bfba8 line 0x64).
    for (auto it = r32(m, 0x5826e0 + 0xc); it != 0x5826e0 + 4; it = net_map_next(m, it)) {
        const auto msg = r32(m, it + 0x10);
        heap_enter(m, host);
        host.call(m, r32(m, r32(m, msg) + 8), {msg, 0xffffffffU});
        host.call(m, 0x36b130, {0, msg, 0x4bfb00, 0x6b});
        heap_leave(m, host);
    }
    rb_map_clear(m, host, 0x5826e0, 0x4bfba8);
    constexpr std::uint32_t references = 0x582700, timers = 0x582720;
    constexpr std::uint32_t payload_file = 0x4bfb00, reference_node_file = 0x4bfb98, timer_node_file = 0x4bfb88;
    const auto end = references + 4;
    for (auto it = r32(m, references + 0xc); it != end; it = net_map_next(m, it)) {
        heap_enter(m, host);
        host.call(m, 0x36b130, {0, r32(m, it + 0x10), payload_file, 0x75});
        heap_leave(m, host);
    }
    rb_map_clear(m, host, references, reference_node_file);
    rb_map_clear(m, host, timers, timer_node_file);
}

std::uint32_t voice_headset_00438340(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t stack) {
    const auto sp = stack - 0x50;
    std::uint32_t result = 1;
    if (host_or_solo(m) && !r32(m, 0x582cf0)) {
        std::uint32_t data = 0;
        if (r8(m, kInLevel)) {
            const auto cls = r32(m, 0x583868);
            w32(m, sp, 0x4bfd20);  // "HeadsetSemaphore" (sd: the upper word is 0)
            w32(m, sp + 4, 0);
            w32(m, sp + 8, cls);   // lw then sd: sign-extended
            w32(m, sp + 0xc, (cls & 0x80000000U) ? 0xffffffffU : 0U);
            if (!host.call_framed(m, 0x2eaf28, {sp + 0x48, 2, 4, 0x3e8, 0, 0, 0, 0}, sp)) {
                w32(m, 0x583870, r32(m, sp + 0x48));
                if (!host.call(m, 0x2eb650, {sp + 0x44, r32(m, sp + 0x48)})) data = r32(m, r32(m, sp + 0x44) + 0x1c);
            }
        }
        w32(m, 0x582cf0, data);
    }
    if (r8(m, 0x497568)) {
        w8(m, 0x497568, 0);
        w32(m, 0x497548, 0xffffffffU);
        w8(m, 0x582b88, 0);
        if (!host.call(m, 0x3241c8, {0x2caa70, 0x2ca9b0})) w8(m, 0x582b90, 1);  // lgaud.c's init
    }
    if (r8(m, 0x582b90)) {
        host.call(m, 0x325280, {sp + 0x4c});
        if ((r32(m, sp + 0x4c) == 1 || !r8(m, 0x582b88)) && !host.call(m, 0x4384c0, {})) result = 0;
    }
    return result;
}

void voice_frame_00438770(LevelLoadMemory& m, LevelLoadHost& host) {
    if (!host.call(m, 0x438340, {}) || !r8(m, 0x582b88)) return;
    throw std::runtime_error("00438770: the headset voice stream (0x00582b88 set) is not ported");
}

void net_create_characters_00185840(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t stack) {
    const auto sp = stack - 0x30;
    const auto a = sp + 0x24, flag = sp + 0x2f, data = sp + 0x28;
    while (host.call(m, 0x3fa780, {a, flag, data})) {
        host.call(m, r8(m, flag) ? 0x2c6b70 : 0x2c6690, {r32(m, data), r32(m, a)});
        const auto block = r32(m, data);
        heap_enter(m, host);
        host.call(m, 0x36b130, {0, block, 0x49d8d0, 0x447d});  // "human.cc"
        heap_leave(m, host);
    }
}

void net_load_network_data_003fa5d0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t stack) {
    const auto sp = stack - 0x60;
    if (r8(m, kState) == 7) return;
    for (std::uint32_t client = 0; client < 4; ++client) {
        if (r8(m, 0x55c780 + client) != 1) {
            host.call(m, 0x127358, {0x4be240, client});  // "Trying to LoadNetworkData but %d is already updated"
            continue;
        }
        const auto list = r32(m, 0x571748);  // 0040ca30; the vector at +4 (001339a0)
        auto it = r32(m, list + 0xc);         // 00133990
        while (it != r32(m, list + 0xc) + 4 * r32(m, list + 8)) {  // 00133960 / 00133980
            const auto component = r32(m, r32(m, it) + 0x58);
            bool ready = false;
            if (component && host.call(m, r32(m, r32(m, component) + 0x54), {component, sp + 0x50})) ready = true;
            if (ready) {
                const auto object = r32(m, it);
                if (r8(m, object + 0x14)) {
                    host.call(m, r32(m, r32(m, object) + 0x1c), {object, client});
                    break;
                }
            }
            it += 4;
        }
    }
}

std::uint32_t dme_update_00429d30(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t stack) {
    const auto sp = stack - 0xf0;
    // The level-info sends queued by 00429a90 for clients 1..3 (0x00572428..0x00572430).
    for (std::uint32_t i = 0; i < 3; ++i) {
        const auto queued = 0x572428 + 4 * i;
        if (r32(m, queued) != 0x0ffffffeU) continue;
        const auto message = sp + 0x80;
        const auto value = r32(m, 0x494198);
        host.call(m, 0x3c9e30, {message, 0x5839a0});
        w32(m, message, 0x4e1180);         // the NetLevelInfoMsg vtable
        w32(m, sp + 0xa4, value);
        w32(m, sp + 0x9c, 0x40);           // reliable and ordered
        const auto length = host.call(m, 0x440450, {message, 0, sp + 0xd0, 0, 0, 0x20, sp + 0x60});
        if (s32(length) >= 0) {
            const auto flags = static_cast<std::uint32_t>(static_cast<std::int32_t>(static_cast<std::int8_t>(r8(m, sp + 0x9c))));
            const auto error = host.call(m, 0x2ea0a0, {flags, r32(m, kWorld), i + 1, 2, r32(m, sp + 0xd0), length, sp + 0x60});
            if (error) host.call(m, 0x127358, {0x4bf9e0, 0x4bf9b0, 0x528, error});  // "%s : %d SHIT - %d"
        }
        w32(m, queued, 0xffffffffU);
        w32(m, message, 0x4e1180);
        host.call(m, 0x3c9d60, {message, 0});
    }

    std::uint32_t result = 0x00ffffff;
    if (r8(m, kMessagesReady)) {
        if (!r8(m, kBusy)) {
            busy_enter(m);
            w8(m, kBusy, 0);
            if (r8(m, kInLevel) && r8(m, 0x572420)) w32(m, 0x5724e0, 0);
            w32(m, 0x5724d8, host.call(m, 0x2ebce0, {sp + 0xcc}) ? 0xffffffffU : r32(m, sp + 0xcc));
            if (r8(m, 0x5724d0)) host.call(m, 0x3fbeb0, {});
            if (r8(m, kInLevel)) {
                host.call(m, 0x43a810, {});
                host.call(m, 0x436c00, {sp + 0xec});
                host.call(m, 0x4352c0, {sp + 0xec});
                host.call(m, 0x436ba0, {sp + 0xec, 0xffffffffU});
            }
            result = host.call(m, 0x2ec4f8, {});
            if (r8(m, kInLevel)) {
                for (std::uint32_t client = 0; client < 4; ++client) {
                    const auto world = r32(m, kWorld);
                    if (client == local_slot(m, host, r8(m, kNetworkGame), world)) continue;
                    host.call(m, 0x2eb7a0, {sp + 0xc8, r32(m, kWorld), client});
                    if (r32(m, sp + 0xc8) < 2U) continue;
                    host.call(m, 0x2ecf08, {r32(m, kWorld), client, sp + 0xe8, sp + 0xe0, sp + 0xe4, sp + 0xdc});
                    const auto ring = 0x5724f0 + 4 * client;
                    w32(m, 0x572270 + client * 0x50 + r32(m, ring) * 4, r32(m, sp + 0xe8));
                    w32(m, ring, r32(m, ring) + 1);
                    if (s32(r32(m, ring)) >= 20) w32(m, ring, 0);
                }
            }
            if (result) {
                w32(m, sp + 0xb0, 0x18);
                host.call(m, 0x2ec580, {sp + 0xb0});
                for (std::uint32_t client = 0; client < 4; ++client) {
                    const auto status = r32(m, sp + 0xb4 + 4 * client);
                    if (!status) continue;
                    if (client != r32(m, kWorld)) {
                        if (status != 2) w8(m, kPeerQuit, 1);
                    } else if (status != 0xc) {
                        w8(m, kQuitRequest, 1);
                        host.call(m, 0x128aa8, {kQuitText, 0x10, 0x4bfa00});  // "GAME_DISCONNECT"
                    }
                }
            }
        }
        host.call(m, 0x3fac40, {0x572408});
    }
    if (r8(m, kThreadStarted) && r32(m, 0x572480) && r8(m, 0x572488) && !r8(m, kBusy)) {
        busy_enter(m);
        w8(m, kBusy, 0);
        host.call(m, 0x4536b0, {r32(m, 0x572480)});  // SFOLobby_Main's update of the lobby session
    }
    return result;
}

void dme_init_0042af00(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t stack) {
    const auto sp = stack - 0x60;
    for (std::uint32_t k = 0; k < 4; ++k) w8(m, 0x572418 + k, 0);
    if (host.call(m, 0x2ea4f0, {0x2caa70, 0x2ca9b0})) return;
    host.call(m, 0x2e9480, {sp + 0x40});
    if (host.call(m, 0x2e94e0, {sp + 0x40, sp + 0x20})) {
        w8(m, kState, 2);
        return;
    }
    host.call(m, 0x2e9320, {sp + 0x10});
    if (host.call(m, 0x2ec168, {0x6000, 0x6000})) return;
    w8(m, kState, 1);
}

namespace {
std::uint32_t r16(const LevelLoadMemory& m, std::uint32_t a) { return m.read(a, 2); }
void w16(LevelLoadMemory& m, std::uint32_t a, std::uint32_t v) { m.write(a, 2, v & 0xffffU); }
std::uint32_t sext16(std::uint32_t v) { return static_cast<std::uint32_t>(static_cast<std::int32_t>(static_cast<std::int16_t>(v))); }
std::uint32_t sext8(std::uint32_t v) { return static_cast<std::uint32_t>(static_cast<std::int32_t>(static_cast<std::int8_t>(v))); }
float rf(const LevelLoadMemory& m, std::uint32_t a) { return std::bit_cast<float>(r32(m, a)); }
void wf(LevelLoadMemory& m, std::uint32_t a, float v) { w32(m, a, std::bit_cast<std::uint32_t>(v)); }
// cvt.w.s (truncation); the port refuses what the EE would saturate.
std::uint32_t truncate_word(float v) {
    if (!(std::fabs(v) < 2147483648.0F)) throw std::runtime_error("cvt.w.s of a value outside the word range");
    return static_cast<std::uint32_t>(static_cast<std::int32_t>(v));
}
// The client byte 0x0055c780[client] the character sends test: 1 (joined) or 2 (loaded).
bool client_ready(const LevelLoadMemory& m, std::uint32_t client) {
    const auto state = r8(m, 0x55c780 + client);
    return state == 1 || state == 2;
}
constexpr std::uint32_t kCharacterList = 0x4ffd44;  // the game's character list (0040b6d0 / 0040b720 / 0040b790)
}  // namespace

std::uint32_t player_send_00185a30(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t player, std::uint32_t client,
                                   std::uint32_t stack) {
    const auto sp = stack - 0xb0;
    const auto gate = [&]() -> std::uint32_t {
        if (!r8(m, player + 0x2d)) return 0;
        if (!r8(m, player + 0x2c)) return 0;
        return r8(m, player + 0x2e) ? 0U : 1U;
    };
    if (!gate()) return 1;
    const auto weapons = sp + 0xa0;
    for (std::uint32_t k = 0; k < 12; k += 4) w32(m, weapons + k, r32(m, 0x48a2f8 + k));
    if (const auto inventory = r32(m, player + 0x3524)) {
        const auto slot = r8(m, inventory + 0x84);
        const auto current = slot == 6 ? 0xffffffffU : r32(m, inventory + slot * 16 + 8);
        w16(m, weapons, current);
        const auto held = sext16(current);
        auto out = weapons + 2;
        for (std::uint32_t k = 0; k < 6; ++k) {
            const auto weapon = r32(m, r32(m, player + 0x3524) + k * 16 + 8);
            if (weapon == 0xffffffffU || weapon == held) continue;
            w16(m, out, weapon);
            out += 2;
        }
    }
    bool human = false;
    if (const auto controller = r32(m, player + 0x58))
        human = host.call(m, r32(m, r32(m, controller) + 0x54), {controller}) != 0;
    if (human) {
        const auto health = truncate_word(rf(m, player + 0x40));
        const auto component = r32(m, player + 0x50);
        const auto key = r32(m, player + 0x10), id = r32(m, player + 0xc);
        if (r8(m, component + 0x50)) host.call(m, r32(m, r32(m, component) + 0x58), {component});
        host.call(m, 0x2c72a0, {client, key, id, component + 0x10, player + 0xa0, weapons, health});
        return 1;
    }
    const auto key = r32(m, player + 0x10), id = r32(m, player + 0xc), component = r32(m, player + 0x50);
    const auto a = gate();
    const auto health = truncate_word(rf(m, player + 0x40));
    if (r8(m, component + 0x50)) host.call(m, r32(m, r32(m, component) + 0x58), {component});
    w32(m, sp, health);  // sd: sign-extended
    w32(m, sp + 4, (health & 0x80000000U) ? 0xffffffffU : 0U);
    const auto b = r8(m, player + 0x3590);
    host.call_framed(m, 0x2c7110, {client, key, id, component + 0x10, player + 0x3318, weapons, a, b}, sp);
    return 1;
}

std::uint32_t send_named_character_002c7110(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t client,
                                            std::uint32_t key, std::uint32_t, std::uint32_t matrix, std::uint32_t name,
                                            std::uint32_t weapons, std::uint32_t a, std::uint32_t b, std::uint32_t stack) {
    const auto sp = stack - 0xf0;
    if (!client_ready(m, client)) return 0;
    const auto msg = sp + 0xa0;
    w32(m, msg + 4, key);
    w32(m, msg, 0x4de158);  // the NetCreateNamedCharacterMsg vtable
    host.call(m, 0x1bd590, {sp + 0x90, matrix});
    for (std::uint32_t k = 0; k < 12; k += 4) w32(m, msg + 8 + k, r32(m, sp + 0x90 + k));
    for (std::uint32_t k = 0; k < 12; k += 4) w32(m, msg + 0x14 + k, r32(m, matrix + 0x30 + k));
    host.call(m, 0x1260f0, {sp + 0xcc, 0, 0x20});
    const auto length = host.call(m, 0x1294f8, {name});
    host.call(m, 0x129a70, {sp + 0xcc, name, length});
    w16(m, msg + 0x4e, r32(m, stack));
    for (std::uint32_t k = 0; k < 6; ++k) w16(m, msg + 0x20 + 2 * k, r16(m, weapons + 2 * k));
    w8(m, msg + 0x4c, a);
    w8(m, msg + 0x4d, b);
    return host.call(m, 0x3fad50, {r32(m, 0x51ee78), 0x50, msg, client, 0x40}) ? 1U : 0U;
}

std::uint32_t send_character_002c72a0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t client, std::uint32_t key,
                                      std::uint32_t, std::uint32_t matrix, std::uint32_t source, std::uint32_t weapons,
                                      std::uint32_t health, std::uint32_t stack) {
    const auto sp = stack - 0x4d0;
    if (!client_ready(m, client)) return 0;
    const auto msg = sp + 0x90;
    w32(m, msg + 4, key);
    w32(m, msg, 0x4de148);  // the NetCreateCharacterMsg vtable
    host.call(m, 0x1bd590, {sp + 0x80, matrix});
    for (std::uint32_t k = 0; k < 12; k += 4) w32(m, msg + 8 + k, r32(m, sp + 0x80 + k));
    for (std::uint32_t k = 0; k < 12; k += 4) w32(m, msg + 0x14 + k, r32(m, matrix + 0x30 + k));
    w32(m, msg + 0x20, health);
    for (std::uint32_t k = 0; k < 6; ++k) w16(m, msg + 0x24 + 2 * k, r16(m, weapons + 2 * k));
    const auto data = host.call(m, 0x4073c0, {source, sp + 0x4cc});
    const auto length = s32(r32(m, sp + 0x4cc));
    // The message holds 0x400 bytes after +0x30; the original copies past it (its frame) without a check.
    if (length > 0x400) throw std::runtime_error("002c72a0: a compact appearance of more than 0x400 bytes overruns the message");
    for (std::int32_t k = 0; k < length; ++k) w8(m, msg + 0x30 + static_cast<std::uint32_t>(k), r8(m, data + static_cast<std::uint32_t>(k)));
    return host.call(m, 0x3fad50, {r32(m, 0x51ee70), 0x430, msg, client, 0x40}) ? 1U : 0U;
}

std::uint32_t net_send_003fad50(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t type, std::uint32_t size,
                                std::uint32_t msg, std::uint32_t client, std::uint32_t flags) {
    if (!r8(m, kInLevel)) return 0;
    bool reset = r8(m, 0x55c9e0) != 0;
    if (!reset) {
        const auto due = r32(m, 0x55c9d8) + 1000;
        reset = s32(due) < s32(host.call(m, 0x42b1a0, {1}));
    }
    if (reset) {
        w32(m, 0x55c9d8, host.call(m, 0x42b1a0, {1}));
        for (std::uint32_t k = 0; k < 0x14; k += 4) w32(m, 0x55c9a0 + k, 0);
        w8(m, 0x55c9e0, 0);
    }
    if (s32(client) >= 0 && !client_ready(m, client)) return 0;
    const auto mode = static_cast<std::uint32_t>(static_cast<std::int32_t>(static_cast<std::int8_t>(flags & 0xffU)));
    const auto error = host.call(m, 0x2ea0a0, {mode, r32(m, kWorld), client, 2, type, size, msg});
    if (!error) return 1;
    std::uint32_t result = 0;
    if (!host.call(m, 0x429d30, {}) && flags != 0x40) {
        const auto again = host.call(m, 0x2ea0a0, {mode, r32(m, kWorld), client, 2, type, size, msg});
        if (!again) result = 1;
        else host.call(m, 0x127358, {0x4be2b0, again});  // "cNetObj::SendMessage : unable to send: %d."
    }
    if (error != 0x25 && error != 0x23) return result;
    const auto counter = client == 0xffffffffU ? 0x55c9a0 : 0x55c9a4 + 4 * client;
    w32(m, counter, r32(m, counter) + 1);
    if (s32(r32(m, counter)) < 26) return result;
    host.call(m, 0x127358, {client == 0xffffffffU ? 0x4be2e0U : 0x4be330U});  // "Quitting because of too many send errors.."
    w8(m, 0x5723b0, 0);
    w8(m, kQuitRequest, 1);
    host.call(m, 0x129a70, {kQuitText, 0x4be320, 0x10});  // "NET_ERROR"
    w8(m, 0x5721f0, 0);
    return result;
}

std::uint32_t recv_named_character_002c7630(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t client,
                                            std::uint32_t msg) {
    busy_enter(m);
    if (r8(m, kInLevel)) host.call(m, 0x2c6690, {msg, client});
    w8(m, kBusy, 0);
    return 0x50;
}

std::uint32_t recv_character_002c7810(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t client, std::uint32_t msg) {
    busy_enter(m);
    if (r8(m, kInLevel)) {
        host.call(m, 0x2c6b70, {msg, client});
    } else {
        heap_enter(m, host);
        const auto copy = host.call(m, 0x36b180, {0, 0x430, 0x4ac980, 0x11});  // "NetCreateCharacterMsg.cc"
        heap_leave(m, host);
        if (copy) {
            w32(m, copy, 0x4de168);  // the base class's vtable, then the message's
            w32(m, copy, 0x4de148);
            w32(m, copy + 4, r32(m, msg + 4));
            for (std::uint32_t k = 8; k < 0x20; k += 4) w32(m, copy + k, r32(m, msg + k));
            w32(m, copy + 0x20, r32(m, msg + 0x20));
            for (std::uint32_t k = 0x24; k < 0x30; k += 2) w16(m, copy + k, r16(m, msg + k));
            for (std::uint32_t k = 0x30; k < 0x430; ++k) w8(m, copy + k, r8(m, msg + k));
        }
        host.call(m, 0x3fa8c0, {client, r32(m, msg + 4), copy, 1});
    }
    w8(m, kBusy, 0);
    return 0x430;
}

std::array<std::array<float,4>,4> network_character_creation_matrix(
    const std::array<float,3>& angles,const std::array<float,3>& position){
    const float x=angles[0],y=angles[1],z=angles[2];
    const float cy=game_cosf(y),sy=game_sinf(y);
    const float cx=game_cosf(x),sx=game_sinf(x);
    const float cz=game_cosf(z),sz=game_sinf(z);
    const float szcy=sz*cy,szsy=sz*sy,czcy=cz*cy,czsy=cz*sy;
    return {{{czcy-szsy*sx,szcy+czsy*sx,-cx*sy,0},
             {-sz*cx,cz*cx,sx,0},
             {czsy+szcy*sx,szsy-czcy*sx,cx*cy,0},
             {position[0],position[1],position[2],1}}};
}

void create_remote_human_002c6b70(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg, std::uint32_t client,
                                  std::uint32_t stack) {
    const auto sp = stack - 0x620;
    const auto find = [&](std::uint32_t slot) -> std::uint32_t {
        const auto list = r32(m, kCharacterList);
        w32(m, slot, r32(m, msg + 4));
        return object_scope_lookup_0040c080(m, host, list, slot);
    };
    if (find(sp + 0x618)) {
        host.call(m, 0x3fb750, {client});
        const auto old = find(sp + 0x614);
        host.call(m, 0x40b720, {r32(m, kCharacterList), old});
        host.call(m, 0x3cb230, {find(sp + 0x610), 0x3dcccccdU});  // f12 = 0.1
    }
    const auto rows=network_character_creation_matrix(
        {rf(m,msg+8),rf(m,msg+0xc),rf(m,msg+0x10)},
        {rf(m,msg+0x14),rf(m,msg+0x18),rf(m,msg+0x1c)});
    const auto matrix=sp+0x5a0;
    for(std::uint32_t r=0;r<4;++r)for(std::uint32_t c=0;c<4;++c)
        wf(m,matrix+r*16+c*4,rows[r][c]);
    w32(m, sp + 0x61c, r32(m, msg + 4));
    host.call(m, 0x406ec0, {sp + 0x160, msg + 0x30});
    const auto world = r32(m, r32(m, 0x4ffc0c) + 0x30);
    const auto loader = r32(m, world + 0x3264);
    w32(m, sp + 0x600, r32(m, 0x48c0c8));
    w32(m, sp + 0x604, r32(m, 0x48c0cc));
    heap_enter(m, host);
    auto human = host.call(m, 0x36b180, {0, 0x35a0, 0x4ac940, 0x1af});  // "human.cc"
    heap_leave(m, host);
    if (human) {
        for (std::uint32_t k = 0; k < 0x40; k += 4) w32(m, sp + 0x90 + k, r32(m, matrix + k));
        w32(m, sp, sp + 0x61c);  // sd: the key's address, 0, -1, the descriptor
        w32(m, sp + 4, 0);
        w32(m, sp + 8, 0);
        w32(m, sp + 0xc, 0);
        w32(m, sp + 0x10, 0xffffffffU);
        w32(m, sp + 0x14, 0xffffffffU);
        w32(m, sp + 0x18, sp + 0x160);
        w32(m, sp + 0x1c, 0);
        human = host.call_framed(m, 0x1b8130, {human, sp + 0x90, 0xffffffffU, 0, r32(m, msg + 0x20), sp + 0x600, 3, loader}, sp);
    }
    w8(m, human + 0x14, 0);
    for (std::uint32_t k = 0; k < 6; ++k) {
        const auto weapon = sext16(r16(m, msg + 0x24 + 2 * k));
        if (weapon != 0xffffffffU) host.call(m, 0x143df0, {r32(m, human + 0x3524), weapon, 1, 0, 1, 1});
    }
    if (const auto current = sext16(r16(m, msg + 0x24)); current != 0xffffffffU)
        host.call(m, 0x1439b0, {r32(m, human + 0x3524), current});
    const auto list = r32(m, kCharacterList);
    object_set_scope_0040c990(m, human, list);
    host.call(m, 0x40b790, {list, human});
    const auto health = r32(m, msg + 0x20);
    w32(m, human + 0x3398, health);
    host.call(m, 0x3cc990, {human, health, 0});
    const auto component = r32(m, human + 0x50);
    host.call(m, r32(m, r32(m, component) + 0xc), {component, matrix});
    heap_enter(m, host);
    auto controller = host.call(m, 0x36b180, {0, 0x54, 0x4ac940, 0x1c9});
    heap_leave(m, host);
    if (controller) controller = host.call(m, 0x2d85d0, {controller, 0, human});
    host.call(m, 0x1ae450, {human, 3, 0, controller});
    const auto team = host.call(m, 0x1b8740, {r32(m, r32(m, 0x4ffc0c) + 0x30)});
    host.call(m, 0x1b8750, {human, team & 0xffU});
    host.call(m, r32(m, r32(m, human) + 0x20), {human});
    const auto entry = host.call(m, 0x3fb650, {r32(m, msg + 4), client, human});
    host.call(m, 0x185940, {human, r32(m, msg + 4)});
    host.call(m, 0x185970, {human, entry});
    w8(m, sp + 0xd0, 0);
    host.call(m, 0x2c9270, {sp + 0xd0, human, client, 1});
    host.call(m, 0x242fa0, {r32(m, 0x4ffc2c), human + 0xc, sp + 0xd1, 0, 0, 0, 0xbf800000U, 0});  // f12 -1, f13 0
}

void human_set_key_00185940(LevelLoadMemory& m, std::uint32_t human, std::uint32_t key) {
    w32(m, human + 0x10, key == 0xffffffffU ? r32(m, human + 0xc) : key);
}

void human_set_net_entry_00185970(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t human, std::uint32_t entry) {
    const auto object = r32(m, entry + 0x10);
    if (!object) return;
    w32(m, human + 0x3584, object);
    const auto controller = r32(m, human + 0x58);
    const bool remote = (host.call(m, r32(m, r32(m, controller) + 0x88), {controller}) & 0xffU) == 2;
    const auto value = r32(m, entry + 0x10);
    w32(m, r32(m, human + 0x58) + (remote ? 0x1e0 : 0x44), value);
    const auto data = r32(m, entry + 0x10);
    w32(m, r32(m, human + 0x58) + (remote ? 0x1e4 : 0x48), data ? data + 0x1c : 0);
}

namespace {
// 0013c800(z, root): unlinks z from its red-black tree with the erase fix-up (colour bit 1 = red); root is the
// root's value, kept as a local copy the rotations (0013cf60 / 0013cff0) update.
template<class Read, class Write, class Next, class Rotate>
void rb_unlink(LevelLoadMemory& m, std::uint32_t z, Read read_root, Write write_root, Next next, Rotate rotate) {
    const auto parent_of = [&](std::uint32_t n) { return r32(m, n + 8) & ~1U; };
    const auto red = [&](std::uint32_t n) { return (r32(m, n + 8) & 1) != 0; };
    const auto paint = [&](std::uint32_t n, bool r) { w32(m, n + 8, (r32(m, n + 8) & ~1U) | (r ? 1U : 0U)); };
    auto y = z;
    if (r32(m, z) && r32(m, z + 4)) y = next(y);
    auto x = r32(m, y) ? r32(m, y) : r32(m, y + 4);
    auto x_parent = parent_of(y);
    if (x) w32(m, x + 8, x_parent | (r32(m, x + 8) & 1));
    bool x_left = false;
    if (const auto p = parent_of(y); y == r32(m, p)) {
        w32(m, p, x);
        x_left = true;
    } else {
        w32(m, p + 4, x);
    }
    bool fix = !red(y);
    if (y != z) {
        w32(m, y + 8, parent_of(z) | (r32(m, y + 8) & 1));
        const auto pz = parent_of(y);
        w32(m, pz + (z == r32(m, pz) ? 0 : 4), y);
        w32(m, y, r32(m, z));
        if (const auto l = r32(m, y)) w32(m, l + 8, y | (r32(m, l + 8) & 1));
        else x_parent = y;
        w32(m, y + 4, r32(m, z + 4));
        if (const auto r = r32(m, y + 4)) w32(m, r + 8, y | (r32(m, r + 8) & 1));
        else x_parent = y;
        paint(y, red(z));
        if (read_root() == z) write_root(y);
    } else if (!x && z == read_root()) {
        fix = false;
    }
    if (!fix) return;
    while (x != read_root() && (!x || !red(x))) {
        const auto near = x_left ? 4U : 0U;  // the sibling's side
        auto w = r32(m, x_parent + near);
        if (red(w)) {
            paint(w, false);
            paint(x_parent, true);
            rotate(x_parent, x_left);
            w = r32(m, x_parent + near);
        }
        const auto inner = r32(m, w + (x_left ? 0 : 4)), outer = r32(m, w + near);
        if ((!inner || !red(inner)) && (!outer || !red(outer))) {
            paint(w, true);
            x = x_parent;
            x_parent = parent_of(x);
            x_left = x == r32(m, x_parent);
            continue;
        }
        if (!outer || !red(outer)) {
            paint(inner, false);
            paint(w, true);
            rotate(w, !x_left);
            w = r32(m, x_parent + near);
        }
        paint(w, red(x_parent));
        paint(x_parent, false);
        paint(r32(m, w + near), false);
        rotate(x_parent, x_left);
        x = read_root();
    }
    if (x) paint(x, false);
}
void rb_unlink_0013c800(LevelLoadMemory& m, std::uint32_t z, std::uint32_t root) {
    rb_unlink(m, z, [&] { return root; }, [&](std::uint32_t value) { root = value; },
        [&](std::uint32_t node) { return net_map_next(m, node); },
        [&](std::uint32_t node, bool left) { net_map_rotate(m, node, root, left); });
}

// 003fc0c0 / 001be870(map, &it): erase the node (the leftmost +0xc moves on first), free it ("allocator.hh" line
// 0x64: 0x004be3a0 / 0x0049ed08) and count - 1.
void rb_map_erase(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t map, std::uint32_t node, std::uint32_t file) {
    if (node == r32(m, map + 0xc)) w32(m, map + 0xc, net_map_next(m, node));
    rb_unlink_0013c800(m, node, r32(m, map + 4));
    if (node) {
        heap_enter(m, host);
        host.call(m, 0x36b130, {0, node, file, 0x64});
        heap_leave(m, host);
    }
    w32(m, map, r32(m, map) - 1);
}

// 003fc200 / 003fc080: the two NetObj red-black trees free their nodes
// left subtree, right subtree, then parent. Unlike a repeated erase, clearing
// does not rebalance or run a NetObj receiver's destructor. The pair stored in
// each node contains only scalar fields and pointers; the pointed-to game
// objects are destroyed later in World_Teardown.
void rb_map_clear_nodes(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t node, std::uint32_t file) {
    if (const auto left = r32(m, node)) rb_map_clear_nodes(m, host, left, file);
    if (const auto right = r32(m, node + 4)) rb_map_clear_nodes(m, host, right, file);
    heap_enter(m, host);
    host.call(m, 0x36b130, {0, node, file, 0x64});
    heap_leave(m, host);
}

void rb_map_clear(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t map, std::uint32_t file) {
    if (const auto root = r32(m, map + 4)) {
        rb_map_clear_nodes(m, host, root, file);
        w32(m, map, 0);
        w32(m, map + 4, 0);
        w32(m, map + 0xc, map + 4);
    }
}

// 003fc000 / 001bb080(&out, map, &key): the node with the key (+0xc, signed), or the end (map + 4).
std::uint32_t rb_map_find(const LevelLoadMemory& m, std::uint32_t map, std::uint32_t key) {
    const auto end = map + 4;
    auto at = end;
    for (auto n = r32(m, map + 4); n;) {
        if (s32(r32(m, n + 0xc)) < s32(key)) {
            n = r32(m, n + 4);
        } else {
            at = n;
            n = r32(m, n);
        }
    }
    if (at == end || s32(key) < s32(r32(m, at + 0xc))) return end;
    return at;
}
}  // namespace

bool net_map_erase_system_001be870(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t key) {
    const auto node = rb_map_find(m, dme::kNetMap, key);
    if (node == dme::kNetMap + 4) return false;
    rb_map_erase(m, host, dme::kNetMap, node, 0x49ed08);
    return true;
}

// 134lt6: cNetObjectMgr_TerrainActivation 0042d790's insert (NetObjectMgr_3.c) for an object whose +7c answers 0.
bool terrain_activation_insert_0042d790(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t object) {
    constexpr std::uint32_t map = 0x582700;
    heap_enter(m, host);
    const auto reference = host.call(m, 0x36b180, {0, 8, 0x4bfb00, 0x1ba});  // "NetObjectMgr.cc" 0x1ba
    heap_leave(m, host);
    const auto id = r32(m, object + 0xc);
    if (reference) {
        w32(m, reference, object);   // +0 the object, +4 its id (reference_id: the object's +c)
        w32(m, reference + 4, id);
    }
    // insert_one (std_tree_pair_int_value_compare_insert_one_pairR_3): an existing key keeps its node and the new
    // reference is not freed, as in the original.
    if (rb_map_find(m, map, id) != map + 4) return false;
    bool left = true, leftmost = true;
    std::uint32_t parent = map + 4;
    for (auto n = r32(m, map + 4); n;) {
        parent = n;
        if (s32(id) < s32(r32(m, n + 0xc))) {
            n = r32(m, n);
            left = true;
        } else {
            n = r32(m, n + 4);
            left = leftmost = false;
        }
    }
    heap_enter(m, host);
    const auto node = host.call(m, 0x36b180, {0, 0x14, 0x4ad508, 0x5c});  // "allocator.hh"
    heap_leave(m, host);
    w32(m, node + 0xc, id);
    w32(m, node + 0x10, reference);
    w32(m, node + 4, 0);
    w32(m, node, 0);
    w32(m, node + 8, parent | (r32(m, node + 8) & 1));
    w32(m, parent + (left ? 0 : 4), node);
    w32(m, map, r32(m, map) + 1);
    net_map_rebalance(m, node, r32(m, map + 4));
    if (leftmost) w32(m, map + 0xc, node);
    return true;
}

// 134lt7 (the header): 0042d910.
bool remove_from_terrain_activation_0042d910(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t object) {
    constexpr std::uint32_t map = 0x582700;
    const auto node = rb_map_find(m, map, r32(m, object + 0xc));
    if (node == map + 4) return false;
    heap_enter(m, host);
    host.call(m, 0x36b130, {0, r32(m, node + 0x10), 0x4bfb00, 0x1a7});
    heap_leave(m, host);
    rb_map_erase(m, host, map, node, 0x4bfb98);
    return true;
}

namespace {
// 134lt8: insert_one into an int-keyed transfer map whose node payload (+0x10) is one word (the header at map + 4,
// the leftmost at map + 0xc), the shape 0042d790's insert takes: a new node (0036b180(0x14), file / line 0x5c) below
// the last node the descent visits, then the rebalance. The caller has found no node with the key. The transfer maps
// compare their GobjId keys unsigned (sltu in find_intR_3 0042edf0, find_uintR_3 0042ef70 and the inserts).
void transfer_map_insert(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t map, std::uint32_t key, std::uint32_t value,
                         std::uint32_t file) {
    bool left = true, leftmost = true;
    std::uint32_t parent = map + 4;
    for (auto n = r32(m, map + 4); n;) {
        parent = n;
        if (key < r32(m, n + 0xc)) {
            n = r32(m, n);
            left = true;
        } else {
            n = r32(m, n + 4);
            left = leftmost = false;
        }
    }
    heap_enter(m, host);
    const auto node = host.call(m, 0x36b180, {0, 0x14, file, 0x5c});
    heap_leave(m, host);
    w32(m, node + 0xc, key);
    w32(m, node + 0x10, value);
    w32(m, node + 4, 0);
    w32(m, node, 0);
    w32(m, node + 8, parent | (r32(m, node + 8) & 1));
    w32(m, parent + (left ? 0 : 4), node);
    w32(m, map, r32(m, map) + 1);
    net_map_rebalance(m, node, r32(m, map + 4));
    if (leftmost) w32(m, map + 0xc, node);
}

// find_intR_3 / find_uintR_3: the node with the key (unsigned compare), or the end (map + 4).
std::uint32_t transfer_map_find(const LevelLoadMemory& m, std::uint32_t map, std::uint32_t key) {
    const auto end = map + 4;
    auto at = end;
    for (auto n = r32(m, map + 4); n;) {
        if (r32(m, n + 0xc) < key) {
            n = r32(m, n + 4);
        } else {
            at = n;
            n = r32(m, n);
        }
    }
    if (at == end || key < r32(m, at + 0xc)) return end;
    return at;
}

// The software clock 0042cf30 and 0042d1b0 read: 0x00572538 - 0.0625 * float(0x00572538), truncated.
std::uint32_t transfer_clock(const LevelLoadMemory& m) {
    const auto ticks = static_cast<std::int32_t>(r32(m, 0x572538));
    return static_cast<std::uint32_t>(static_cast<std::int64_t>(
        static_cast<double>(ticks) - 0.0625 * static_cast<double>(static_cast<float>(ticks))));
}

// The idiom g_IsMultiplayer ? 0x005721c0 : 1 (is_host).
bool transfer_is_host(const LevelLoadMemory& m) { return r8(m, kNetworkGame) ? r8(m, kHostRole) != 0 : true; }

std::uint32_t transfer_local(LevelLoadMemory& m, LevelLoadHost& host) {
    return local_slot(m, host, r8(m, kNetworkGame), r32(m, kWorld));
}

std::uint32_t short_peer(std::uint32_t peer) {   // dsll32 / dsra32 by 0x10: the low half, sign-extended
    return static_cast<std::uint32_t>(static_cast<std::int32_t>(static_cast<std::int16_t>(peer & 0xffffU)));
}

// request_transfer: cNetTransferMsg {vtable 004e0f20, +0x1c 0x40, +0x24 the object's id, +0x28 the peer (half)} at
// `notice`, sent to `owner` (003fb020(id, notice, 0, owner)), then 0042d1b0(&object +c), the destructor.
void transfer_request_message(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t object, std::uint32_t peer,
                              std::uint32_t owner, std::uint32_t notice) {
    host.call(m, 0x3c9e30, {notice, 0x582770});
    w32(m, notice, 0x4e0f20);
    w32(m, notice + 0x24, r32(m, object + 0xc));
    w32(m, notice + 0x1c, 0x40);
    w16(m, notice + 0x28, static_cast<std::uint16_t>(peer));
    host.call(m, 0x3fb020, {r32(m, object + 0xc), notice, 0, owner});
    host.call(m, 0x42d1b0, {object + 0xc});
    w32(m, notice, 0x4e0f20);
    host.call(m, 0x3c9d60, {notice, 0});
}

// request_release: cDeactivateMsg (0x00572198, vtable 004e0e80) by cDeactivateMsg_SendDeactivated 00429200(notice, id,
// peer), the destructor.
void transfer_release_message(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t object, std::uint32_t peer,
                              std::uint32_t notice) {
    host.call(m, 0x3c9e30, {notice, 0x572198});
    w32(m, notice, 0x4e0e80);
    host.call(m, 0x429200, {notice, r32(m, object + 0xc), peer});
    w32(m, notice, 0x4e0e80);
    host.call(m, 0x3c9d60, {notice, 0});
}
}  // namespace

void net_transfer_timer_add_0042d1b0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t idp, std::uint32_t stack) {
    (void)stack;
    constexpr std::uint32_t map = 0x582720;
    const auto key = r32(m, idp);
    const auto node = transfer_map_find(m, map, key);
    host.call(m, 0x127358, {0x4bfae0, r32(m, idp)});   // "Adding transfer timer for %.8X\n"
    const auto deadline = transfer_clock(m) + 45000U;  // 0x7fff + 0x2fc9
    if (node == map + 4) transfer_map_insert(m, host, map, r32(m, idp), deadline, 0x4bfb48);
    else w32(m, node + 0x10, deadline);
}

// 0042df20: generator controller destruction removes transfer bookkeeping.
// The terrain reference cleanup is nested under a hit in the owned-object map.
void net_object_delete_0042df20(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t idp) {
    constexpr std::uint32_t objects=0x5826a0, references=0x582700;
    const auto node=transfer_map_find(m,objects,r32(m,idp));
    if(node==objects+4)return;
    const auto entry=r32(m,node+0x10);
    rb_map_erase(m,host,objects,node,0x4bfbb8);
    const auto reference=r32(m,entry);
    heap_enter(m,host);
    host.call(m,0x36b130,{0,reference,0x4bfb00,0x119});
    heap_leave(m,host);
    heap_enter(m,host);
    host.call(m,0x36b130,{0,entry,0x4bfb00,0x11a});
    heap_leave(m,host);
    const auto refnode=transfer_map_find(m,references,r32(m,idp)); // original rereads *idp
    if(refnode==references+4)return;
    const auto registered=r32(m,refnode+0x10);
    heap_enter(m,host);
    host.call(m,0x36b130,{0,registered,0x4bfb00,0x121});
    heap_leave(m,host);
    rb_map_erase(m,host,references,refnode,0x4bfb98);
}

void net_object_add_activate_0042e180(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t object, std::uint32_t peer,
                                      std::uint32_t stack) {
    const auto sp = stack - 0x110;
    constexpr std::uint32_t map = 0x5826a0;
    {
        const auto controller = r32(m, object + 0x58);
        if (!controller || !host.call(m, r32(m, r32(m, controller) + 0x44), {controller})) return;
    }
    const auto found = transfer_map_find(m, map, r32(m, object + 0xc));
    host.call(m, 0x436c00, {sp + 0x10c});
    if (found == map + 4) {
        heap_enter(m, host);
        const auto entry = host.call(m, 0x36b180, {0, 4, 0x4bfb00, 0xa6});
        heap_leave(m, host);
        if (entry) w32(m, entry, 0);
        heap_enter(m, host);
        const auto reference = host.call(m, 0x36b180, {0, 8, 0x4bfb00, 0xa8});
        heap_leave(m, host);
        if (reference) {
            w32(m, reference + 4, 0xffffffffU);
            w32(m, reference, object);
            w32(m, reference + 4, object ? r32(m, object + 0xc) : 0xffffffffU);
        }
        w32(m, entry, reference);   // no null test on the entry (0042e338)
        transfer_map_insert(m, host, map, r32(m, object + 0xc), entry, 0x4bfb78);
    }
    if (s32(peer) >= 0) {
        auto owner = host.call(m, 0x434440, {sp + 0x10c, object + 0xc});
        if (s32(owner) < 0) owner = host.call(m, 0x434380, {sp + 0x10c, object + 0xc});
        host.call(m, 0x3fb4b0, {r32(m, object + 0x10), peer});
        if (owner != peer && s32(owner) >= 0) {
            if (owner != transfer_local(m, host)) transfer_request_message(m, host, object, peer, owner, sp + 0xb0);
            else host.call(m, 0x42d360, {object + 0xc, short_peer(peer)});
        } else {
            const auto notice = sp + 0x80;
            const auto target = r32(m, object + 0x10);
            host.call(m, 0x3c9e30, {notice, 0x582680});
            w32(m, notice, 0x4e0ea0);
            w32(m, notice + 0x1c, 0x40);
            w32(m, notice + 0x2c, target);
            w8(m, notice + 0x20, peer != transfer_local(m, host) ? 8 : 1);
            host.call(m, 0x3c9420, {notice, object, 1});
            w32(m, notice, 0x4e0ea0);
            host.call(m, 0x3c9d60, {notice, 0});
        }
        if (peer != transfer_local(m, host)) {
            const auto id = r32(m, object + 0xc);
            const auto local = transfer_local(m, host);
            if (host.call(m, 0x3fb340, {id}) != local) {
                const bool live = r8(m, object + 0x2d) && r8(m, object + 0x2c) && !r8(m, object + 0x2e);
                if (!live) {
                    const auto controller = r32(m, object + 0x58);
                    if (!controller || (host.call(m, r32(m, r32(m, controller) + 0x88), {controller}) & 0xffU) != 2) {
                        const auto notice = sp + 0x50;
                        host.call(m, 0x3c9e30, {notice, 0x582730});
                        w32(m, notice, 0x4d9300);
                        w8(m, notice + 0x24, 2);
                        w8(m, notice + 0x20, 1);
                        host.call(m, 0x3c9420, {notice, object, 0});
                        w32(m, notice, 0x4d9300);
                        host.call(m, 0x3c9d60, {notice, 0});
                    }
                }
            }
        }
    }
    host.call(m, 0x436ba0, {sp + 0x10c, 0xffffffffU});
}

void net_object_add_deactivate_0042da30(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t object, std::uint32_t previous,
                                        std::uint32_t next, std::uint32_t stack) {
    const auto sp = stack - 0x130;
    constexpr std::uint32_t map = 0x5826a0;
    const auto found = transfer_map_find(m, map, r32(m, object + 0xc));
    host.call(m, 0x436c00, {sp + 0x12c});
    if (found != map + 4) {
        const auto owner = host.call(m, 0x434440, {sp + 0x12c, object + 0xc});
        const auto prior = host.call(m, 0x434380, {sp + 0x12c, object + 0xc});
        if (previous == owner) {
            if (s32(next) >= 0) {
                if (transfer_is_host(m)) {
                    host.call(m, 0x434600, {sp + 0x12c, object + 0xc, next});
                    if (owner != transfer_local(m, host)) transfer_request_message(m, host, object, next, owner, sp + 0xf0);
                    else host.call(m, 0x42d360, {object + 0xc, short_peer(next)});
                }
            } else {
                if (r32(m, object + 0x58)) {
                    if (previous != transfer_local(m, host)) {
                        transfer_release_message(m, host, object, previous, sp + 0xc0);
                    } else {
                        const auto controller = r32(m, object + 0x58);
                        host.call(m, r32(m, r32(m, controller) + 0x4c), {controller});
                    }
                }
                host.call(m, 0x42d910, {object});
            }
        } else if (s32(owner) < 0) {
            if (s32(prior) >= 0 && host.call(m, 0x3fb8d0, {prior})) {
                host.call(m, 0x434600, {sp + 0x12c, object + 0xc, next});
                if (prior != transfer_local(m, host)) transfer_request_message(m, host, object, next, prior, sp + 0x90);
                else host.call(m, 0x42d360, {object + 0xc, short_peer(next)});
            } else {
                host.call(m, 0x42d360, {object + 0xc, short_peer(next)});
            }
        } else {
            if (previous != transfer_local(m, host)) transfer_release_message(m, host, object, previous, sp + 0x60);
            else host.call(m, r32(m, r32(m, object) + 0x24), {object});
        }
    }
    host.call(m, 0x436ba0, {sp + 0x12c, 0xffffffffU});
}

// 003fbcd0, cNetObj_Clear, runs after the end screens and before the level's
// GOBJ destruction. The NetObj and client maps own their tree nodes, not the
// receivers. The NPC/GenInfo constructors make temporary stack objects whose
// clear calls reset the corresponding global stores.
void net_objects_clear_003fbcd0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t stack) {
    constexpr std::uint32_t kClientMap = 0x55c770;
    const auto frame = stack - 0x30;
    const auto npc_temp = frame + 0x2c;
    const auto gen_temp = frame + 0x28;
    w32(m, 0x55c990, 0);
    if (s32(r32(m, kNetMap)) > 0) rb_map_clear(m, host, kNetMap, 0x49ed08);
    rb_map_clear(m, host, kClientMap, 0x4be3a0);
    host.call(m, 0x436c00, {npc_temp});
    host.call(m, 0x436380, {npc_temp});
    host.call(m, 0x43b190, {gen_temp});
    host.call(m, 0x43ace0, {gen_temp});
    for (std::uint32_t slot = 0; slot < 3; ++slot) {
        const auto base = 0x55c7c0 + slot * 0x98;
        w8(m, base + 0x14, 0);
        w32(m, base + 0x18, 0);
        w16(m, base + 0x94, 0);
        for (std::uint32_t sub = 0; sub < 5; ++sub)
            for (std::uint32_t offset = 0x1c; offset <= 0x30; offset += 4)
                w32(m, base + sub * 0x18 + offset, 0);
    }
    if (const auto npc = r32(m, 0x55c988)) {
        // The global NPC object has its own outer allocator guard. The
        // original reenables interrupts, clears the pointer, then lowers the
        // guard depth; heap_leave would reverse the last two writes.
        heap_enter(m, host);
        host.call(m, 0x436ba0, {npc, 0xffffffffU});
        host.call(m, 0x36b130, {0, npc, 0x4be228, 0x12e});
        if (r8(m, kIntcInstalled)) host.call(m, 0x10dca8, {9});
        w32(m, 0x55c988, 0);
        w32(m, kHeapCounter, r32(m, kHeapCounter) - 1);
    }
    for (std::uint32_t client = 0; client < 4; ++client) w8(m, 0x55c780 + client, 0);
    for (std::uint32_t client = 0; client < 4; ++client) w8(m, 0x493a10 + client, 2);
    for (std::uint32_t offset = 0; offset < 0x14; offset += 4) w32(m, 0x55c9a0 + offset, 0);
    host.call(m, 0x436ba0, {npc_temp, 0xffffffffU});
}

std::uint32_t client_map_remove_003fb750(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t client) {
    constexpr std::uint32_t kClientMap = 0x55c770;
    if (s32(client) >= 4 || s32(client) < 0) return 0;
    const auto node = rb_map_find(m, kClientMap, client);
    if (node == kClientMap + 4) return 0;
    const auto player = r32(m, node + 0x10);
    if (player && r32(m, player + 0xc) == r32(m, node + 0x14)) {
        const auto controller = r32(m, player + 0x58);
        if (!controller || !host.call(m, r32(m, r32(m, controller) + 0x54), {controller})) return 0;
    }
    rb_map_erase(m, host, kClientMap, node, 0x4be3a0);
    return 1;
}

std::uint32_t human_left_check_001b2e90(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t human,
                                        std::uint32_t stack) {
    const auto sp = stack - 0x160;
    const auto controller_answers = [&] {
        const auto controller = r32(m, human + 0x58);
        return controller && host.call(m, r32(m, r32(m, controller) + 0x54), {controller}) != 0;
    };
    if (!controller_answers() || r8(m, human + 0x14)) return 0;
    const auto client = ((r32(m, human + 0xc) & 0x7f000000U) >> 24) - 1;
    if (!r8(m, 0x572418 + client)) return 0;
    std::uint32_t shown = 0;
    if (r8(m, kNetworkGame)) shown = controller_answers() ? client : 0xffffffffU;
    const auto text = host.call(m, 0x3fdb50, {0x49e8b0});  // "PLAYER_LEFTGAME"
    const auto name = host.call(m, 0x12f5d0, {0x4ffb50, shown});
    host.call(m, 0x128bd0, {sp + 0x50, text, name});
    w32(m, sp + 0x40, 0x3f800000U);
    w32(m, sp + 0x4c, 0x3f800000U);
    w32(m, sp + 0x44, 0);
    w32(m, sp + 0x48, 0);
    host.call(m, 0x3fa3f0, {r32(m, 0x4ffc2c) + 0x100, sp + 0x50, sp + 0x40, 1, 0});
    host.call(m, 0x18c770, {human, 3});
    w8(m, 0x55c780 + client, 0);
    // The store at 001b3010 sits after the call's delay slot: it clears +0xb70 of the returned player block.
    w8(m, host.call(m, 0x1314f0, {0x4ffb50, client}) + 0xb70, 0);
    host.call(m, 0x3fb750, {client});
    const auto key = r32(m, human + 0xc);
    w32(m, sp + 0x15c, key);
    if (const auto node = rb_map_find(m, kNetMap, key); node != kNetMap + 4) rb_map_erase(m, host, kNetMap, node, 0x49ed08);
    host.call(m, 0x40b720, {r32(m, kCharacterList), human});
    host.call(m, 0x3cb230, {human, 0x3dcccccdU});  // f12 = 0.1f
    host.call(m, r32(m, r32(m, human) + 0x60), {human, 1});
    if (host_or_solo(m) && r32(m, human + 0x3584)) host.call(m, 0x2ec2a8, {r32(m, r32(m, human + 0x3584) + 0x24)});
    host.call(m, 0x257040, {client});
    return 1;
}

namespace {
// The player input's lazily filled caches of the actor's network block (+0x3584): +0x13c the counter part
// (+0x1c into it, 0 while there is no block), +0x140 the block itself.
std::uint32_t record_counters(LevelLoadMemory& m, std::uint32_t input, std::uint32_t actor) {
    if (!r32(m, input + 0x13c)) {
        const auto block = r32(m, actor + 0x3584);
        w32(m, input + 0x13c, block ? block + 0x1c : 0);
    }
    return r32(m, input + 0x13c);
}
std::uint32_t record_block(LevelLoadMemory& m, std::uint32_t input, std::uint32_t actor) {
    if (!r32(m, input + 0x140)) w32(m, input + 0x140, r32(m, actor + 0x3584));
    return r32(m, input + 0x140);
}
// The held item of an inventory: the slot byte +0x84 (6: nothing, -1) and the slot's +8.
std::uint32_t held_item(const LevelLoadMemory& m, std::uint32_t inventory) {
    const auto slot = r8(m, inventory + 0x84);
    return slot == 6 ? 0xffffffffU : r32(m, inventory + slot * 16 + 8);
}
// The 16 zero bytes 0x004e1d90 (once guard 0x004e1d88, a signed byte) 002d7ed0 / 002d7d10 copy into +0x40.
void zero_vector_once(LevelLoadMemory& m) {
    if (r8(m, 0x4e1d88)) return;
    w32(m, 0x4e1d90, 0);
    w8(m, 0x4e1d88, 1);
    w32(m, 0x4e1d94, 0);
    w32(m, 0x4e1d98, 0);
    w32(m, 0x4e1d9c, 0);
}
// A remote action message on the stack: 003c9e30(msg, 0x0055d480), +0 = 0x004e0840 and the kind's vtable, +0x24
// the action, byte +0x28 the kind; fill writes the fields; 003c9420(msg, human, transport); +0 = 0x004e0840 and
// 003c9d60(msg, 0).
template <class F>
void remote_action(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg, std::uint32_t human, std::uint32_t action,
                   std::uint32_t kind, std::uint32_t vtable, std::uint32_t transport, F fill) {
    host.call(m, 0x3c9e30, {msg, 0x55d480});
    w32(m, msg, 0x4e0840);
    w32(m, msg + 0x24, action);
    w8(m, msg + 0x28, kind);
    if (vtable) w32(m, msg, vtable);
    fill();
    host.call(m, 0x3c9420, {msg, human, transport});
    w32(m, msg, 0x4e0840);
    host.call(m, 0x3c9d60, {msg, 0});
}
// 0x3b / 0x39 kind 0xb (vtable 0x004e0200): +0x30 the object, +0x34 the subtarget, byte +0x38 = 0, +0x40 the zero
// vector, +0x50 = 0.0f.
void object_fields(LevelLoadMemory& m, std::uint32_t msg, std::uint32_t object, std::uint32_t sub) {
    zero_vector_once(m);
    w32(m, msg + 0x30, object);
    w32(m, msg + 0x34, sub);
    w8(m, msg + 0x38, 0);
    for (std::uint32_t k = 0; k < 16; k += 4) w32(m, msg + 0x40 + k, r32(m, 0x4e1d90 + k));
    w32(m, msg + 0x50, 0);
}
}  // namespace

void net_record_weapon_002493c0(LevelLoadMemory& m, std::uint32_t input, std::uint32_t actor) {
    if (const auto c = record_counters(m, input, actor)) w16(m, c + 6, held_item(m, r32(m, actor + 0x3524)));
}

void net_record_aim_mode_00249420(LevelLoadMemory& m, std::uint32_t input, std::uint32_t actor, std::uint32_t mode) {
    if (const auto c = record_counters(m, input, actor)) w8(m, c + 5, mode);
    net_record_clear_point_00249460(m, input, actor);
}

void net_record_clear_point_00249460(LevelLoadMemory& m, std::uint32_t input, std::uint32_t actor) {
    if (const auto b = record_block(m, input, actor)) w8(m, b, 0);
}

void net_record_point_00249490(LevelLoadMemory& m, std::uint32_t input, std::uint32_t actor, std::uint32_t point) {
    if (const auto b = record_block(m, input, actor)) {
        w8(m, b, 1);
        for (std::uint32_t k = 0; k < 12; k += 4) w32(m, b + 0x10 + k, r32(m, point + k));
    }
}

void net_record_lock_002494e0(LevelLoadMemory& m, std::uint32_t input, std::uint32_t actor, std::uint32_t key,
                              std::uint32_t id, std::uint32_t subtarget) {
    if (const auto b = record_block(m, input, actor)) {
        w32(m, b + 4, key);
        w32(m, b + 8, r32(m, id));
        w8(m, r32(m, input + 0x140) + 0xc, subtarget);
    }
}

void net_record_shot_00249530(LevelLoadMemory& m, std::uint32_t input, std::uint32_t actor) {
    if (const auto c = record_counters(m, input, actor)) w16(m, c, r16(m, c) + 1);
}

std::uint32_t net_counter_take_002c4f20(LevelLoadMemory& m, std::uint32_t counters) {
    if (r8(m, 0x48c0c0)) {
        w16(m, counters + 2, 0);
        w8(m, 0x48c0c0, 0);
    }
    const auto taken = r16(m, counters + 2);
    if (!(taken < r16(m, counters))) return 0;
    w16(m, counters + 2, taken + 1);
    return 1;
}

void remote_fire_002d7d10(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t self, std::uint32_t stack) {
    const auto sp = stack - 0xb0;
    const auto block = r32(m, self + 0x44);
    if (!block) return;
    const auto sub = sext8(r8(m, block + 0xc));
    const auto object = r8(m, block) ? 0xffffffffU : r32(m, block + 8);
    remote_action(m, host, sp + 0x40, r32(m, self + 0x4c), 0x3b, 0xb, 0x4e0200, 0,
                  [&] { object_fields(m, sp + 0x40, object, sub); });
}

void remote_actions_002d7ed0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t self, std::uint32_t target,
                             std::uint32_t stack) {
    const auto sp = stack - 0x220;
    const auto human = [&] { return r32(m, self + 0x4c); };
    const auto block = [&] { return r32(m, self + 0x44); };
    const auto clear_look = [&](std::uint32_t msg) { remote_action(m, host, msg, human(), 0x3f, 0, 0, 1, [] {}); };
    // 0x39 kind 1 (vtable 0x004d9320): byte +0x2c from the byte global.
    const auto lower = [&](std::uint32_t msg, std::uint32_t global) {
        remote_action(m, host, msg, human(), 0x39, 1, 0x4d9320, 1, [&] { w8(m, msg + 0x2c, r8(m, global)); });
    };
    const bool eligible = target && r8(m, target + 0x2d) && r8(m, target + 0x2c) && !r8(m, target + 0x2e);
    if (!block() || (!eligible && !r8(m, block())) || !r32(m, self + 0x48)) {
        clear_look(sp + 0x80);  // path A (0x002d82a8)
        lower(sp + 0x50, 0x48c430);
    } else if (!r8(m, block()) && (!r8(m, r32(m, self + 0x48) + 5) || !target)) {
        clear_look(sp + 0xe0);  // 0x002d81e0
        lower(sp + 0xb0, 0x48c428);
    } else if (!r8(m, block())) {
        remote_action(m, host, sp + 0x1f0, human(), 0x3e, 5, 0x4e01a0, 1,
                      [&] { w32(m, sp + 0x1f0 + 0x2c, r32(m, target + 0xc)); });
        const auto sub = sext8(r8(m, block() + 0xc));
        remote_action(m, host, sp + 0x190, human(), 0x39, 0xb, 0x4e0200, 1,
                      [&] { object_fields(m, sp + 0x190, r32(m, target + 0xc), sub); });
    } else {
        clear_look(sp + 0x160);  // 0x002d80e8
        const auto b = block();
        for (std::uint32_t k = 0; k < 12; k += 4) w32(m, sp + 0x150 + k, r32(m, b + 0x10 + k));
        w32(m, sp + 0x15c, 0x3f800000U);
        remote_action(m, host, sp + 0x110, human(), 0x39, 4, 0x4e0140, 1, [&] {
            for (std::uint32_t k = 0; k < 16; k += 4) w32(m, sp + 0x110 + 0x30 + k, r32(m, sp + 0x150 + k));
        });
    }
    if (const auto counters = r32(m, self + 0x48); counters && net_counter_take_002c4f20(m, counters))
        remote_fire_002d7d10(m, host, self, sp);
}

void remote_controller_update_002d83c0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t self, std::uint32_t stack,
                                      const NetworkWeaponComparison& comparison,const std::function<void()>& before_target) {
    const auto sp = stack - 0x40;
    const auto net_block = [&] { return r32(m, r32(m, self + 0x4c) + 0x3584); };
    if (!r32(m, self + 0x44)) {
        if (const auto b = net_block()) w32(m, self + 0x44, b);
    }
    if (!r32(m, self + 0x48)) {
        if (const auto b = net_block()) w32(m, self + 0x48, b + 0x1c);
    }
    if (r32(m, self + 0x44) && r32(m, self + 0x48)) {
        const auto wanted = sext16(r16(m, r32(m, self + 0x48) + 6));
        const auto inventory = r32(m, r32(m, self + 0x4c) + 0x3524);
        if(comparison)comparison(inventory,wanted);
        else if (held_item(m, inventory) != wanted) host.call(m, 0x1439b0, {inventory, wanted});
    }
    if(before_target)before_target();
    std::uint32_t target = 0;
    if (const auto block = r32(m, self + 0x44)) {
        w32(m, sp + 0x3c, r32(m, block + 8));
        if (const auto v = host.call(m, 0x40c540, {sp + 0x3c})) {
            const bool alive = (host.call(m, r32(m, r32(m, v) + 0x108), {v}) & 0xffU) != 3;
            if (alive && r8(m, v + 0x2d) && r8(m, v + 0x2c) && !r8(m, v + 0x2e)) {
                const auto item = held_item(m, r32(m, r32(m, self + 0x4c) + 0x3524));
                host.call(m, r32(m, r32(m, self) + 0x60), {self, v, item, 0xffffffffU});
                target = v;
            }
        }
    }
    remote_actions_002d7ed0(m, host, self, target, sp);
}

std::uint32_t object_base_construct_003cb4b0(LevelLoadMemory& m, std::uint32_t self, std::uint32_t type) {
    w32(m, self, 0x4dfde0);
    w32(m, self + 4, 0xbebaafdeU);
    w32(m, self + 8, type);
    w32(m, self + 0xc, 0xffffffffU);
    w32(m, self + 0x10, 0xffffffffU);
    w8(m, self + 0x14, 1);
    w32(m, self + 0x18, 0);
    return self;
}

std::uint32_t system_container_construct_003cb090(LevelLoadMemory& m, std::uint32_t self,
                                                  std::uint32_t id) {
    w32(m, self, 0x4dfde0);
    w32(m, self + 4, 0xbebaafdeU);
    w32(m, self + 8, 0x543650);
    // The descriptor can alias +10, which must be read before its reset.
    w32(m, self + 0xc, r32(m, id));
    w32(m, self + 0x10, 0xffffffffU);
    w8(m, self + 0x14, 1);
    w32(m, self + 0x18, 0);
    w32(m, self, 0x4dfda0);
    pointer_list_construct_00139070(m, self + 0x20);
    return self;
}

std::uint32_t system_container_find_003caa50(LevelLoadMemory& m, LevelLoadHost& host,
                                             std::uint32_t self, std::uint32_t id, std::uint32_t stack) {
    if (!r32(m, self + 0x28))
        throw std::runtime_error("System container lookup: service list is not initialized");
    const auto sp = stack - 0x50, list = self + 0x20;
    host.call_framed(m, 0x13b160, {sp + 0x40, list}, sp);
    host.call_framed(m, 0x3cab40, {sp + 0x44, sp + 0x40}, sp);
    const auto end = r32(m, sp + 0x44);
    host.call_framed(m, 0x3cab30, {sp + 0x3c, list}, sp);
    host.call_framed(m, 0x3cab20, {sp + 0x48, sp + 0x3c}, sp);
    for (auto node = r32(m, sp + 0x48); node != end; node = r32(m, node + 4)) {
        const auto system = r32(m, node + 8);
        if (r32(m, r32(m, system + 8)) == r32(m, id)) return system;
    }
    return 0;
}

std::uint32_t system_container_remove_003cab50(LevelLoadMemory& m, LevelLoadHost& host,
                                              std::uint32_t self, std::uint32_t system,
                                              std::uint32_t stack) {
    const auto sp = stack - 0x60, list = self + 0x20;
    w32(m, sp + 0x3c, system);
    host.call_framed(m, 0x13b160, {sp + 0x4c, list}, sp);
    host.call_framed(m, 0x3cab40, {sp + 0x54, sp + 0x4c}, sp);
    const auto end = r32(m, sp + 0x54);
    host.call_framed(m, 0x3cab30, {sp + 0x48, list}, sp);
    host.call_framed(m, 0x3cab20, {sp + 0x58, sp + 0x48}, sp);
    w32(m, sp + 0x5c, r32(m, sp + 0x58));
    if (r32(m, sp + 0x5c) == end) return 0;
    const auto descriptor = r32(m, r32(m, sp + 0x3c) + 8);
    do {
        const auto candidate = r32(m, r32(m, sp + 0x5c) + 8);
        if (r32(m, r32(m, candidate + 8)) == r32(m, descriptor)) {
            w8(m, sp + 0x40, r8(m, sp + 0x50));
            w32(m, sp + 0x44, sp + 0x3c);
            host.call_framed(m, 0x138ab0, {list, sp + 0x3c}, sp);
            return r32(m, sp + 0x3c);
        }
        w32(m, sp + 0x5c, r32(m, r32(m, sp + 0x5c) + 4));
    } while (r32(m, sp + 0x5c) != end);
    return 0;
}

std::uint32_t system_container_add_003cac40(LevelLoadMemory& m, LevelLoadHost& host,
                                           std::uint32_t self, std::uint32_t system,
                                           std::uint32_t stack) {
    const auto sp = stack - 0x20;
    w32(m, sp + 0x1c, system);
    host.call_framed(m, 0x3cac70, {self + 0x20, sp + 0x1c}, sp);
    return 1;
}

std::uint32_t gobj_base_construct_003cf0e0(LevelLoadMemory& m, std::uint32_t self,
                                          std::uint32_t id, std::uint32_t kind, std::uint32_t type) {
    system_container_construct_003cb090(m, self, id);
    w32(m, self, 0x4dff50);
    w8(m, self + 0x2c, 1);
    w8(m, self + 0x2d, 0);
    w8(m, self + 0x2e, 0);
    w8(m, self + 0x2f, 0);
    w32(m, self + 0x30, 0xffffffffU);
    w32(m, self + 0x38, 0x80);
    w32(m, self + 0x3c, 0);
    w32(m, self + 0x40, 0);
    w32(m, self + 0x44, 0);
    w8(m, self + 0x48, 0);
    w8(m, self + 0x49, kind);
    w32(m, self + 0x4c, r32(m, type));
    w32(m, self + 0x50, 0);
    w32(m, self + 0x54, 0);
    w32(m, self + 0x58, 0);
    w32(m, self + 0x5c, 0);
    // Re-read after initialization: an aliased list/header descriptor can have changed.
    w32(m, self + 0x10, r32(m, id));
    return self;
}

namespace {
void xform_copy_matrix(LevelLoadMemory& m, std::uint32_t destination, std::uint32_t source) {
    const auto load = [&](std::uint32_t at) {
        return std::array{r32(m, at), r32(m, at + 4), r32(m, at + 8), r32(m, at + 12)};
    };
    const auto store = [&](std::uint32_t at, const std::array<std::uint32_t, 4>& words) {
        for (std::uint32_t i = 0; i < words.size(); ++i) w32(m, at + i * 4U, words[i]);
    };
    // Keep the original two-quadword pipeline when source and destination overlap.
    auto first = load(source);
    auto second = load(source + 0x10);
    store(destination, first);
    first = load(source + 0x20);
    store(destination + 0x10, second);
    second = load(source + 0x30);
    store(destination + 0x20, first);
    store(destination + 0x30, second);
}
}  // namespace

std::uint32_t xform_node_construct_0036fcf0(LevelLoadMemory& m, LevelLoadHost& host,
                                           std::uint32_t self, std::uint32_t matrix) {
    w32(m, self, 0x4df6a0);
    xform_copy_matrix(m, self + 0x10, matrix);
    w8(m, self + 0x50, 1);
    w32(m, self, 0x4df640);
    xform_copy_matrix(m, self + 0x60, matrix);
    w32(m, self + 0xa0, 0);
    host.call(m, 0x36fcd0, {self + 0xa4});
    w8(m, self + 0xb0, 1);
    return self;
}

std::uint32_t xform_node_construct_0036fda0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t self) {
    return xform_node_construct_0036fcf0(m, host, self, 0x55c9f0);
}

void xform_basic_set_matrix_00131c10(LevelLoadMemory& m, std::uint32_t self, std::uint32_t matrix) {
    xform_copy_matrix(m, self + 0x10, matrix);
}

std::uint32_t xform_base_destroy_0036fc80(LevelLoadMemory& m, LevelLoadHost& host,
                                         std::uint32_t self, std::uint32_t mode) {
    if (!self) return self;
    w32(m, self, 0x4df6a0);
    if (s32(sext16(mode)) > 0) host.call(m, 0x100740, {self});
    return self;
}

std::uint32_t object_base_destroy_003cb330(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t self,
                                          std::uint32_t mode) {
    if (!self) return self;
    w32(m, self, 0x4dfde0);
    w32(m, self + 4, 0);
    w32(m, self + 0xc, 0xf0fffff0U);
    if (const auto buffer = r32(m, self + 0x18)) {
        heap_enter(m, host);
        try {
            if (const auto data = r32(m, buffer)) {
                heap_enter(m, host);
                try {
                    host.call(m, 0x36b130, {0, data, 0x4bd1e8, 0x34});
                } catch (...) {
                    heap_leave(m, host);
                    throw;
                }
                heap_leave(m, host);
            }
            host.call(m, 0x36b130, {0, buffer, 0x4bd1a8, 0x54});
        } catch (...) {
            heap_leave(m, host);
            throw;
        }
        heap_leave(m, host);
    }
    if (s32(sext16(mode)) > 0) host.call(m, 0x100740, {self});
    return self;
}

namespace {
constexpr std::uint32_t kCallbackList = 0x55a2e0, kCallbackCurrent = 0x55a2f0, kCallbackClosed = 0x55a2f8;

void callback_destroy_record(LevelLoadMemory& m, LevelLoadHost& h, std::uint32_t self,
                             std::uint32_t line, std::uint32_t sp) {
    heap_enter(m, h);
    try {
        h.call_framed(m, r32(m, r32(m, self + 8) + 8), {self, 0xffffffffU}, sp);
        h.call_framed(m, 0x36b130, {0, self, 0x4bdfc8, line}, sp);
    } catch (...) {
        heap_leave(m, h);
        throw;
    }
    heap_leave(m, h);
}
}

std::uint32_t pointer_list_temporary_node_00139060(std::uint32_t self) {
    return self + 4U;
}

std::uint32_t pointer_list_construct_00139070(LevelLoadMemory& m, std::uint32_t self) {
    w32(m, self, 0);
    w32(m, self + 8, self + 4);
    w32(m, self + 4, self + 4);
    return self;
}

void destroy_array_00100440(LevelLoadMemory& m, LevelLoadHost& h, std::uint32_t block,
                             std::uint32_t destructor, std::uint32_t stride, std::uint32_t count,
                             std::uint32_t stack) {
    auto element = block + stride * count;
    while (count) {
        element -= stride;
        h.call_framed(m, destructor, {element, 0xffffffffU}, stack - 0x50);
        --count;
    }
}

namespace {
std::uint32_t destroy_pointer_list_nodes(LevelLoadMemory& m, LevelLoadHost& h, std::uint32_t self,
                                         std::uint32_t flags, std::uint32_t stack, std::uint32_t erase) {
    if (self) {
        const auto sp = stack - 0x40;
        w32(m, sp + 0x34, self + 4);
        w32(m, sp + 0x38, r32(m, self + 8));
        h.call_framed(m, erase, {sp + 0x3c, self, sp + 0x38, sp + 0x34}, sp);
        if (static_cast<std::int16_t>(flags) > 0) h.call_framed(m, 0x100740, {self}, sp);
    }
    return self;
}

std::uint32_t destroy_pointer_list_wrapper(LevelLoadMemory& m, LevelLoadHost& h, std::uint32_t self,
                                           std::uint32_t flags, std::uint32_t stack, std::uint32_t base) {
    if (self) {
        const auto sp = stack - 0x30;
        h.call_framed(m, base, {self, 0}, sp);
        if (static_cast<std::int16_t>(flags) > 0) h.call_framed(m, 0x100740, {self}, sp);
    }
    return self;
}
}

std::uint32_t pointer_list_destroy_00135c90(LevelLoadMemory& m, LevelLoadHost& h,
                                          std::uint32_t self, std::uint32_t flags, std::uint32_t stack) {
    return destroy_pointer_list_nodes(m, h, self, flags, stack, 0x138c60);
}

std::uint32_t npc_active_slot_construct_00158b10(LevelLoadMemory& m, LevelLoadHost& h,
                                                std::uint32_t self, std::uint32_t stack) {
    h.call_framed(m, 0x15bb90, {self}, stack - 0x20);
    return self;
}

void npc_active_slot_init_00158980(LevelLoadMemory& m, LevelLoadHost& h,
                                   std::uint32_t self, std::uint32_t stack) {
    const auto sp = stack - 0x30;
    w32(m, sp + 0x24, self + 4);
    w32(m, sp + 0x28, r32(m, self + 8));
    h.call_framed(m, 0x15b860, {sp + 0x2c, self, sp + 0x28, sp + 0x24}, sp);
    w32(m, self + 0xc, 0);
    w32(m, self + 0x10, 0);
}

std::uint32_t look_list_destroy_00158b40(LevelLoadMemory& m, LevelLoadHost& h,
                                         std::uint32_t self, std::uint32_t flags, std::uint32_t stack) {
    return destroy_pointer_list_nodes(m, h, self, flags, stack, 0x15b860);
}

std::uint32_t npc_active_slot_destroy_0015bd60(LevelLoadMemory& m, LevelLoadHost& h,
                                              std::uint32_t self, std::uint32_t flags, std::uint32_t stack) {
    return destroy_pointer_list_wrapper(m, h, self, flags, stack, 0x158b40);
}

void npc_active_slot_array_destroy_0015bd40(LevelLoadMemory& m, LevelLoadHost& h, std::uint32_t stack) {
    h.call_framed(m, 0x100440, {0x4ea1d0, 0x15bd60, 0x18, 0x10}, stack);
}

void npc_system_clear_001589d0(LevelLoadMemory& m, LevelLoadHost& h, std::uint32_t stack) {
    const auto sp = stack - 0x40;
    for (const auto& [list, offset] : {std::pair{0x4ea190U, 0x34U}, std::pair{0x4ea370U, 0x28U},
                                     std::pair{0x4ea1b0U, 0x1cU}}) {
        w32(m, sp + offset, list + 4);
        w32(m, sp + offset + 4, r32(m, list + 8));
        h.call_framed(m, 0x138c60, {sp + offset + 8, list, sp + offset + 4, sp + offset}, sp);
    }
}

void npc_system_init_00158a80(LevelLoadMemory& m, LevelLoadHost& h, std::uint32_t stack) {
    w32(m, 0x4ea358, 0);
    w32(m, 0x4ea350, 4);
    w32(m, 0x4ea388, 0x3f000000);
    for (std::uint32_t i = 0; i < 16; ++i) w8(m, 0x4ea1e4 + i * 0x18, 0);
    w32(m, 0x4ea380, h.call_framed(m, 0x42b1a0, {1}, stack - 0x10));
}

std::uint32_t callback_list_destroy_003ea2e0(LevelLoadMemory& m, LevelLoadHost& h,
                                           std::uint32_t self, std::uint32_t flags, std::uint32_t stack) {
    return destroy_pointer_list_wrapper(m, h, self, flags, stack, 0x135c90);
}

void callback_static_init_004d6880(LevelLoadMemory& m, LevelLoadHost& h, std::uint32_t stack) {
    const auto sp = stack - 0x10;
    h.call_framed(m, 0x139070, {kCallbackList}, sp);
    h.call_framed(m, 0x100b30, {kCallbackList, 0x3ea2e0, 0x55a2d0}, sp);
}

void object_schedule_delete_003cb230(LevelLoadMemory& m, LevelLoadHost& h, std::uint32_t target,
                                    float seconds, std::uint32_t stack) {
    const auto ticks = deferred_release_delay_ms(seconds);
    const auto sp = stack - 0x50;
    heap_enter(m, h);
    const auto event = h.call_framed(m, 0x36b180, {0, 0x10, 0x4bd1a8, 0x6c}, sp);
    heap_leave(m, h);
    if (event) {
        w32(m, event + 8, 0x4d9de0);
        w8(m, event + 4, 1);
        w32(m, event, static_cast<std::uint32_t>(ticks));
        w8(m, event + 5, 1);
        w32(m, event + 8, 0x4dfe20);
        w32(m, event + 12, target);
    }
    h.call_framed(m, 0x3ea1d0, {event}, sp);
}

std::uint32_t object_delete_timer_destroy_003cb530(LevelLoadMemory& m, LevelLoadHost& h,
                                                   std::uint32_t self, std::uint32_t flags) {
    if (self) {
        w32(m, self + 8, 0x4dfe20);
        w32(m, self + 8, 0x4d9de0);
        if (static_cast<std::int16_t>(flags) > 0) h.call(m, 0x100740, {self});
    }
    return self;
}

std::uint32_t object_delete_timer_references_003cb590(LevelLoadMemory& m, std::uint32_t self,
                                                      std::uint32_t target) {
    return r32(m, self + 12) == target;
}

void callback_list_begin_0013b180(LevelLoadMemory& m, std::uint32_t out, std::uint32_t list) {
    w32(m, out, r32(m, list + 8));
}
void callback_list_begin_003e9e10(LevelLoadMemory& m, std::uint32_t out, std::uint32_t list) {
    w32(m, out, r32(m, list + 8));
}
void callback_list_end_003e9df0(LevelLoadMemory& m, std::uint32_t out, std::uint32_t list) {
    w32(m, out, list + 4);
}
std::uint32_t callback_iterator_copy_003e9e00(LevelLoadMemory& m, std::uint32_t out, std::uint32_t source) {
    w32(m, out, r32(m, source));
    return out;
}
std::uint32_t callback_iterator_copy_003e9e20(LevelLoadMemory& m, std::uint32_t out, std::uint32_t source) {
    w32(m, out, r32(m, source));
    return out;
}

void callback_list_insert_00138ea0(LevelLoadMemory& m, LevelLoadHost& h, std::uint32_t out,
                                   std::uint32_t list, std::uint32_t position, std::uint32_t value,
                                   std::uint32_t stack) {
    const auto sp = stack - 0x90;
    w8(m, sp + 0x8c, 0);
    heap_enter(m, h);
    std::uint32_t node;
    try {
        node = h.call_framed(m, 0x36b180, {0, 12, 0x49ae70, 0x5c}, sp);
    } catch (...) {
        heap_leave(m, h);
        throw;
    }
    heap_leave(m, h);
    w32(m, sp + 0x78, list + 4);
    w32(m, sp + 0x7c, node);
    if (node + 8) w32(m, node + 8, r32(m, value));
    w32(m, sp + 0x7c, 0);
    const auto at = r32(m, position);
    w32(m, r32(m, at) + 4, node);
    w32(m, node, r32(m, at));
    w32(m, at, node);
    w32(m, node + 4, at);
    w32(m, list, r32(m, list) + 1U);
    w32(m, out, node);
    if (r32(m, sp + 0x7c)) {
        h.call_framed(m, 0x139060, {sp + 0x78}, sp);
        if (const auto owned = r32(m, sp + 0x7c)) {
            heap_enter(m, h);
            h.call_framed(m, 0x36b130, {0, owned, 0x49ae80, 0x64}, sp);
            heap_leave(m, h);
        }
    }
}

void callback_list_push_back_003ea2b0(LevelLoadMemory& m, LevelLoadHost& h, std::uint32_t list,
                                      std::uint32_t value, std::uint32_t stack) {
    const auto sp = stack - 0x20;
    w32(m, sp + 0x18, list + 4);
    h.call_framed(m, 0x138ea0, {sp + 0x1c, list, sp + 0x18, value}, sp);
}

namespace {
void erase_pointer_list_node(LevelLoadMemory& m, LevelLoadHost& h, std::uint32_t list, std::uint32_t node) {
    w32(m, r32(m, node) + 4, r32(m, node + 4));
    w32(m, r32(m, node + 4), r32(m, node));
    if (node) {
        heap_enter(m, h);
        try {
            h.call(m, 0x36b130, {0, node, 0x49ae80, 0x64});
        } catch (...) {
            heap_leave(m, h);
            throw;
        }
        heap_leave(m, h);
    }
    w32(m, list, r32(m, list) - 1U);
}

void erase_pointer_list_nodes(LevelLoadMemory& m, LevelLoadHost& h, std::uint32_t out,
                              std::uint32_t list, std::uint32_t first, std::uint32_t last,
                              std::uint32_t file) {
    const auto begin = r32(m, first), end = r32(m, last);
    if (begin != end) {
        const auto previous_end = r32(m, end);
        w32(m, r32(m, begin) + 4, r32(m, previous_end + 4));
        w32(m, r32(m, previous_end + 4), r32(m, begin));
        while (r32(m, first) != r32(m, last)) {
            const auto node = r32(m, first);
            w32(m, first, r32(m, node + 4));
            if (node) {
                heap_enter(m, h);
                try {
                    h.call(m, 0x36b130, {0, node, file, 0x64});
                } catch (...) {
                    heap_leave(m, h);
                    throw;
                }
                heap_leave(m, h);
            }
            w32(m, list, r32(m, list) - 1U);
        }
    }
    w32(m, out, r32(m, last));
}
}

void pointer_list_erase_one_00138da0(LevelLoadMemory& m, LevelLoadHost& h, std::uint32_t out,
                                     std::uint32_t list, std::uint32_t position) {
    const auto node = r32(m, position);
    w32(m, position, r32(m, node + 4));
    erase_pointer_list_node(m, h, list, node);
    w32(m, out, r32(m, position));
}

void callback_list_erase_00138c60(LevelLoadMemory& m, LevelLoadHost& h, std::uint32_t out,
                                  std::uint32_t list, std::uint32_t first, std::uint32_t last) {
    erase_pointer_list_nodes(m, h, out, list, first, last, 0x49ae80);
}

void look_list_erase_0015b860(LevelLoadMemory& m, LevelLoadHost& h, std::uint32_t out,
                              std::uint32_t list, std::uint32_t first, std::uint32_t last) {
    erase_pointer_list_nodes(m, h, out, list, first, last, 0x49c028);
}

void callback_list_remove_00138ab0(LevelLoadMemory& m, LevelLoadHost& h, std::uint32_t list,
                                   std::uint32_t event_pointer, std::uint32_t stack) {
    const auto sp = stack - 0x60, end = list + 4;
    auto node = r32(m, list + 8);
    while (node != end) {
        const auto event = r32(m, event_pointer);
        if (r32(m, node + 8) == event) {
            auto next = r32(m, node + 4);
            while (next != end && r32(m, next + 8) == event) next = r32(m, next + 4);
            w32(m, sp + 0x58, node);
            w32(m, sp + 0x54, next);
            h.call_framed(m, 0x138c60, {sp + 0x5c, list, sp + 0x58, sp + 0x54}, sp);
            node = r32(m, sp + 0x5c);
            if (node == end) break;
        }
        node = r32(m, node + 4);
    }
}

void callback_enqueue_003ea1d0(LevelLoadMemory& m, LevelLoadHost& h, std::uint32_t event, std::uint32_t stack) {
    const auto sp = stack - 0x30;
    w32(m, sp + 0x28, event);
    if (!r8(m, kCallbackClosed)) h.call_framed(m, 0x3ea2b0, {kCallbackList, sp + 0x28}, sp);
    else if (event) callback_destroy_record(m, h, event, 0x27, sp);
}

void callback_remove_003ea0e0(LevelLoadMemory& m, LevelLoadHost& h, std::uint32_t event, std::uint32_t stack) {
    const auto sp = stack - 0x40;
    w32(m, sp + 0x2c, event);
    if (r32(m, kCallbackCurrent) == event) return;
    w8(m, sp + 0x30, r8(m, sp + 0x38));
    w32(m, sp + 0x34, sp + 0x2c);
    h.call_framed(m, 0x138ab0, {kCallbackList, sp + 0x2c}, sp);
    callback_destroy_record(m, h, r32(m, sp + 0x2c), 0x36, sp);
}

void callback_process_003e9e30(LevelLoadMemory& m, LevelLoadHost& h, std::uint32_t real_delta,
                               std::uint32_t game_delta, std::uint32_t stack) {
    if (s32(real_delta) < 0 || s32(game_delta) < 0) return;
    const auto sp = stack - 0x80;
    const auto call = [&](std::uint32_t fn, std::initializer_list<std::uint32_t> args) {
        return h.call_framed(m, fn, args, sp);
    };
    const auto end = [&](std::uint32_t temporary, std::uint32_t copy) {
        call(0x3e9df0, {sp + temporary, kCallbackList});
        call(0x3e9e00, {sp + copy, sp + temporary});
    };
    call(0x13b180, {sp + 0x58, kCallbackList});
    call(0x3e9e20, {sp + 0x68, sp + 0x58});
    w32(m, sp + 0x7c, r32(m, sp + 0x68));
    end(0x54, 0x78);
    while (r32(m, sp + 0x7c) != r32(m, sp + 0x78)) {
        const auto node = r32(m, sp + 0x7c);
        w32(m, sp + 0x7c, r32(m, node + 4));
        const auto event = r32(m, node + 8);
        w32(m, event, r32(m, event) - (r8(m, event + 4) ? game_delta : real_delta));
        end(0x54, 0x78);
    }
    call(0x3e9e10, {sp + 0x50, kCallbackList});
    call(0x3e9e00, {sp + 0x74, sp + 0x50});
    w32(m, sp + 0x44, r32(m, sp + 0x74));
    end(0x48, 0x6c);
    while (r32(m, sp + 0x44) != r32(m, sp + 0x6c)) {
        const auto node = r32(m, sp + 0x44);
        w32(m, sp + 0x44, r32(m, node + 4));
        const auto event = r32(m, node + 8);
        if (s32(r32(m, event)) <= 0) {
            w32(m, kCallbackCurrent, event);
            call(r32(m, r32(m, event + 8) + 0x10), {event});
            w32(m, sp + 0x64, event);
            w32(m, kCallbackCurrent, 0);
            if (event) {
                w8(m, sp + 0x38, r8(m, sp + 0x5c));
                w32(m, sp + 0x3c, sp + 0x64);
                call(0x138ab0, {kCallbackList, sp + 0x64});
                callback_destroy_record(m, h, r32(m, sp + 0x64), 0x36, sp);
            }
            call(0x3e9e10, {sp + 0x4c, kCallbackList});
            call(0x3e9e00, {sp + 0x70, sp + 0x4c});
            w32(m, sp + 0x44, r32(m, sp + 0x70));
        }
        end(0x48, 0x6c);
    }
}

void callback_flush_003e9c20(LevelLoadMemory& m, LevelLoadHost& h, std::uint32_t stack) {
    const auto sp = stack - 0x60;
    const auto call = [&](std::uint32_t fn, std::initializer_list<std::uint32_t> args) {
        return h.call_framed(m, fn, args, sp);
    };
    const auto end = [&] {
        call(0x3e9df0, {sp + 0x38, kCallbackList});
        call(0x3e9e00, {sp + 0x54, sp + 0x38});
    };
    call(0x13b180, {sp + 0x40, kCallbackList});
    call(0x3e9e20, {sp + 0x50, sp + 0x40});
    w32(m, sp + 0x5c, r32(m, sp + 0x50));
    end();
    while (r32(m, sp + 0x5c) != r32(m, sp + 0x54)) {
        const auto event = r32(m, r32(m, sp + 0x5c) + 8);
        if (r8(m, event + 5)) {
            w32(m, kCallbackCurrent, event);
            call(r32(m, r32(m, event + 8) + 0x10), {event});
            w32(m, kCallbackCurrent, 0);
        }
        w32(m, sp + 0x4c, event);
        if (r32(m, kCallbackCurrent) != event) {
            w8(m, sp + 0x30, r8(m, sp + 0x44));
            w32(m, sp + 0x34, sp + 0x4c);
            call(0x138ab0, {kCallbackList, sp + 0x4c});
            callback_destroy_record(m, h, r32(m, sp + 0x4c), 0x36, sp);
        }
        call(0x3e9e10, {sp + 0x3c, kCallbackList});
        call(0x3e9e00, {sp + 0x58, sp + 0x3c});
        w32(m, sp + 0x5c, r32(m, sp + 0x58));
        end();
    }
    w8(m, kCallbackClosed, 0);
}

void object_delete_callback_003cb4f0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t self) {
    const auto target = r32(m, self + 0xc);
    if (r32(m, target + 4) == 0xbebaafdeU) host.call(m, 0x40bf50, {target});
}

void object_delete_now_0040bf50(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t self,
                               std::uint32_t stack) {
    const auto root = r32(m, 0x571740);
    const auto id = host.call(m, 0x12f2b0, {self});
    const auto sp = stack - 0x50;
    host.call(m, 0x40c120, {sp + 0x48, root + 0x14, id});
    host.call(m, 0x40c100, {sp + 0x44, root + 0x14});
    if (!host.call(m, 0x40c0e0, {sp + 0x48, sp + 0x44}) && host.call(m, 0x40c080, {root, id}))
        return;
    w8(m, 0x571768, 1);
    try {
        if (self) {
            heap_enter(m, host);
            try {
                host.call(m, r32(m, r32(m, self) + 8), {self, 0xffffffffU});
                host.call(m, 0x36b130, {0, self, 0x4beca8, 0x11c});
            } catch (...) {
                heap_leave(m, host);
                throw;
            }
            heap_leave(m, host);
        }
    } catch (...) {
        w8(m, 0x571768, 0);
        throw;
    }
    w8(m, 0x571768, 0);
}

std::uint32_t object_id_address_0012f2b0(std::uint32_t self) {
    return self + 0xc;
}

std::uint32_t object_id_vector_data_0040c1e0(std::uint32_t vector) {
    return vector + 8;
}

std::uint32_t object_id_iterator_ne_0040c0e0(LevelLoadMemory& m, std::uint32_t first, std::uint32_t second) {
    return r32(m, first) != r32(m, second) ? 1U : 0U;
}

void object_id_vector_end_0040c100(LevelLoadMemory& m, std::uint32_t out, std::uint32_t vector) {
    const auto count = r32(m, vector + 4);
    w32(m, out, r32(m, vector + 8) + count * 4U);
}

void object_id_vector_find_0040c120(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t out,
                                  std::uint32_t vector, std::uint32_t id) {
    auto at = r32(m, host.call(m, 0x40c1e0, {vector}));
    const auto data = host.call(m, 0x40c1e0, {vector});
    const auto count = r32(m, vector + 4);
    const auto end = r32(m, data) + count * 4U;
    if (at != end) {
        const auto wanted = r32(m, id);
        for (; at != end; at += 4U) {
            if (r32(m, at) == wanted) break;
        }
    }
    w32(m, out, at);
}

std::uint32_t object_scope_lookup_0040c080(LevelLoadMemory& m, LevelLoadHost& host,
                                         std::uint32_t scope, std::uint32_t id) {
    const auto object = host.call(m, 0x40b6d0, {scope, id});
    if (object) {
        for (auto owner = r32(m, object + 0x1c); owner; owner = r32(m, owner)) {
            if (owner == scope) return object;
        }
    }
    return 0;
}

void object_registry_find_0040ca40(LevelLoadMemory& m, std::uint32_t out,
                                  std::uint32_t map, std::uint32_t id) {
    const auto end = map + 4;
    auto candidate = end;
    auto node = r32(m, map + 4);
    if (node) {
        const auto wanted = r32(m, id);
        do {
            if (r32(m, node + 0xc) < wanted) {
                node = r32(m, node + 4);
            } else {
                candidate = node;
                node = r32(m, node);
            }
        } while (node);
    }
    if (candidate == end || r32(m, id) < r32(m, candidate + 0xc)) candidate = end;
    w32(m, out, candidate);
}

std::uint32_t object_registry_lookup_0040b6d0(LevelLoadMemory& m, LevelLoadHost& host,
                                             std::uint32_t unused_scope, std::uint32_t id,
                                             std::uint32_t stack) {
    (void)unused_scope;
    const auto out = stack - 4;
    host.call(m, 0x40ca40, {out, 0x571c10, id});
    const auto node = r32(m, out);
    return node == 0x571c14 ? 0U : r32(m, node + 0x10);
}

void object_set_scope_0040c990(LevelLoadMemory& m, std::uint32_t object, std::uint32_t scope) {
    w32(m, object + 0x1c, scope);
}

std::uint32_t object_root_scope_0040ca20(LevelLoadMemory& m) {
    return r32(m, 0x571740);
}

std::uint32_t object_world_scope_0040ca30(LevelLoadMemory& m) {
    return r32(m, 0x571748);
}

void local_player_set_0040bed0(LevelLoadMemory& m, std::uint32_t player) {
    w32(m, 0x571770, player);
    w32(m, 0x571774, player ? r32(m, player + 0xc) : 0xffffffffU);
}

std::uint32_t object_manager_lookup_id_0040c540(LevelLoadMemory& m, LevelLoadHost& host,
                                               std::uint32_t id, std::uint32_t stack) {
    const auto root = r32(m, 0x571740);
    const auto sp = stack - 0x30;
    const auto object = host.call_framed(m, 0x40b6d0, {root, id}, sp);
    if (object) {
        auto owner = host.call_framed(m, 0x40c470, {object}, sp);
        while (owner) {
            if (owner == root) return object;
            owner = host.call_framed(m, 0x40c460, {owner}, sp);
        }
    }
    return 0;
}

void object_manager_initialize_0040c2d0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t stack) {
    const auto sp = stack - 0x30;
    heap_enter(m, host);
    const auto root = host.call(m, 0x36b180, {0, 0x24, 0x4beca8, 0xcf});
    heap_leave(m, host);
    if (root) host.call_framed(m, 0x40ba10, {root, 4500, 0}, sp);
    w32(m, 0x571740, root);
    heap_enter(m, host);
    const auto world = host.call(m, 0x36b180, {0, 0x24, 0x4beca8, 0xd0});
    heap_leave(m, host);
    if (world) host.call_framed(m, 0x40ba10, {world, 2500, r32(m, 0x571740)}, sp);
    w32(m, 0x571748, world);
    for (std::uint32_t index = 0; index < 256; ++index) w32(m, 0x571780 + 4U * index, 0);
}

void object_manager_next_id_0040c240(LevelLoadMemory& m, LevelLoadHost& host,
                                    std::uint32_t out, std::uint32_t category) {
    category &= 0xffU;
    const auto counter = 0x571780 + category * 4U;
    do {
        const auto next = r32(m, counter) + 1U;
        w32(m, counter, next);
        if (s32(next) >= 0x10000) w32(m, counter, 0);
    } while (host.call(m, 0x40c480, {category, r32(m, counter)}));
    w32(m, out, r32(m, counter) | (category << 16));
}

std::uint32_t object_manager_lookup_0040c480(LevelLoadMemory& m, LevelLoadHost& host,
                                            std::uint32_t category, std::uint32_t index,
                                            std::uint32_t stack) {
    const auto root = r32(m, 0x571740);
    const auto sp = stack - 0x50;
    if (!host.call_framed(m, 0x40c530, {category}, sp) ||
        !host.call_framed(m, 0x40c520, {index}, sp)) return 0;
    const auto id = host.call_framed(m, 0x40c500, {sp + 0x4c, category, index, 0xffffffffU}, sp);
    return host.call_framed(m, 0x40c080, {root, id}, sp);
}

std::uint32_t object_id_construct_0040c500(LevelLoadMemory& m, std::uint32_t out,
                                          std::uint32_t category, std::uint32_t index,
                                          std::uint32_t kind) {
    w32(m, out, index | (category << 16) | ((kind + 1U) << 24));
    return out;
}

std::uint32_t object_id_valid_index_0040c520(std::uint32_t index) {
    return index < 0x10000U ? 1U : 0U;
}

std::uint32_t object_id_valid_category_0040c530(std::uint32_t category) {
    return category < 0x100U ? 1U : 0U;
}

std::uint32_t object_scope_parent_0040c460(LevelLoadMemory& m, std::uint32_t scope) {
    return r32(m, scope);
}

std::uint32_t object_owning_scope_0040c470(LevelLoadMemory& m, std::uint32_t object) {
    return r32(m, object + 0x1c);
}

std::uint32_t object_scope_deleting_destroy_0040c8e0(LevelLoadMemory& m, LevelLoadHost& host,
                                                     std::uint32_t scope, std::uint32_t flags,
                                                     std::uint32_t stack) {
    if (scope) {
        const auto sp = stack - 0x30;
        host.call_framed(m, 0x40b830, {scope, 0}, sp);
        if (s32(sext16(flags)) > 0) host.call_framed(m, 0x100740, {scope}, sp);
    }
    return scope;
}

void object_manager_add_node_0040c940(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t object) {
    const auto root = r32(m, 0x571740);
    host.call(m, 0x40c990, {object, root});
    host.call(m, 0x40b790, {root, object});
}

std::uint32_t object_manager_add_world_0040c9d0(LevelLoadMemory& m, LevelLoadHost& host,
                                               std::uint32_t object) {
    const auto world = r32(m, 0x571748);
    host.call(m, 0x40c990, {object, world});
    return host.call(m, 0x40b790, {world, object});
}

void object_manager_remove_world_0040c9a0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t object) {
    if (object) host.call(m, 0x40b720, {r32(m, 0x571748), object});
}

void object_manager_purge_0040c5c0(LevelLoadMemory& m, LevelLoadHost& host) {
    host.call(m, 0x40b4b0, {});
}

void object_manager_remove_all_0040c5d0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t stack) {
    const auto sp = stack - 0x60;
    const auto call = [&](std::uint32_t address, std::initializer_list<std::uint32_t> args = {}) {
        return host.call_framed(m, address, args, sp);
    };
    call(0x40c5c0);
    const auto root = r32(m, 0x571740);
    const auto end_vector = call(0x1339a0, {root});
    call(0x133960, {sp + 0x5c, end_vector});
    const auto deleting = r8(m, 0x571768);
    w8(m, 0x571768, 1);
    const auto begin_vector = call(0x1339a0, {root});
    call(0x133990, {sp + 0x54, begin_vector});
    w32(m, sp + 0x58, r32(m, sp + 0x54));
    while (r32(m, sp + 0x58) != r32(m, sp + 0x5c)) {
        const auto object = r32(m, r32(m, sp + 0x58));
        if (r32(m, object + 4) == 0xbebaafdeU) {
            heap_enter(m, host);
            call(r32(m, r32(m, object) + 8), {object, 0xffffffffU});
            call(0x36b130, {0, object, 0x4beca8, 0x9b});
            heap_leave(m, host);
        }
        w32(m, sp + 0x58, r32(m, sp + 0x58) + 4U);
    }
    w8(m, 0x571768, deleting);
    call(0x40cac0, {0x571c10});
    const auto destroy = [&](std::uint32_t self, std::uint32_t guard,
                             std::uint32_t destructor, std::uint32_t line) {
        call(0x136da0, {guard});
        call(destructor, {self, 0xffffffffU});
        call(0x36b130, {0, self, 0x4beca8, line});
        call(0x12f530, {guard, 0xffffffffU});
    };
    destroy(r32(m, 0x571748), sp + 0x4c, 0x40c8e0, 0xa0);
    destroy(r32(m, 0x571740), sp + 0x48, 0x40c8e0, 0xa1);
    w32(m, 0x571748, 0);
    w32(m, 0x571740, 0);
    if (r32(m, 0x571750)) {
        for (const auto global : {0x571750U, 0x571758U, 0x571760U}) w32(m, r32(m, global) + 4, 0);
        destroy(r32(m, 0x571750), sp + 0x44, 0x134e80, 0xac);
        destroy(r32(m, 0x571758), sp + 0x40, 0x134e80, 0xad);
        destroy(r32(m, 0x571760), sp + 0x3c, 0x134e80, 0xae);
        for (const auto global : {0x571750U, 0x571758U, 0x571760U}) w32(m, global, 0);
    }
}

std::uint32_t object_scope_vector_001339a0(std::uint32_t scope) {
    return scope + 4U;
}

void object_pointer_vector_end_00133960(LevelLoadMemory& m, std::uint32_t out, std::uint32_t vector) {
    w32(m, out, r32(m, vector + 8) + 4U * r32(m, vector + 4));
}

void object_pointer_vector_begin_00133990(LevelLoadMemory& m, std::uint32_t out, std::uint32_t vector) {
    w32(m, out, r32(m, vector + 8));
}

std::uint32_t object_heap_guard_construct_00136da0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t self) {
    heap_enter(m, host);
    return self;
}

std::uint32_t object_heap_guard_destroy_0012f530(LevelLoadMemory& m, LevelLoadHost& host,
                                                std::uint32_t self, std::uint32_t flags) {
    if (self) {
        heap_leave(m, host);
        if (s32(sext16(flags)) > 0) host.call(m, 0x100740, {self});
    }
    return self;
}

std::uint32_t object_pool_destroy_00134e80(LevelLoadMemory& m, LevelLoadHost& host,
                                           std::uint32_t self, std::uint32_t flags, std::uint32_t stack) {
    if (self) {
        host.call_framed(m, 0x134ee0, {self, 0}, stack - 0x30);
        if (s32(sext16(flags)) > 0) host.call(m, 0x100740, {self});
    }
    return self;
}

std::uint32_t object_id_vector_begin_0040b6c0(LevelLoadMemory& m, std::uint32_t vector) {
    return r32(m, vector + 8);
}

void object_id_iterator_copy_00174000(LevelLoadMemory& m, std::uint32_t out,
                                      std::uint32_t unused_vector, std::uint32_t pointer) {
    (void)unused_vector;
    w32(m, out, r32(m, pointer));
}

std::uint32_t object_id_vector_end_value_00174010(LevelLoadMemory& m, std::uint32_t vector) {
    const auto count = r32(m, vector + 4);
    return r32(m, vector + 8) + count * 4U;
}

void object_id_vector_clear_00175230(LevelLoadMemory& m, std::uint32_t vector) {
    w32(m, vector + 4, 0);
}

std::uint32_t object_pointer_vector_append_0040b810(LevelLoadMemory& m, LevelLoadHost& host,
                                                    std::uint32_t vector, std::uint32_t object_pointer) {
    const auto count = r32(m, vector + 4);
    const auto data = r32(m, vector + 8);
    return host.call(m, 0x139200, {vector, data + count * 4U, 1, object_pointer});
}

std::uint32_t object_scope_add_0040b790(LevelLoadMemory& m, LevelLoadHost& host,
                                       std::uint32_t scope, std::uint32_t object, std::uint32_t stack) {
    const auto sp = stack - 0x40;
    w32(m, sp + 0x2c, object);
    host.call(m, 0x40b810, {scope + 4, sp + 0x2c});
    if (const auto parent = r32(m, scope))
        return host.call_framed(m, 0x40b790, {parent, r32(m, sp + 0x2c)}, sp);
    const auto inserted = r32(m, sp + 0x2c);
    w32(m, sp + 0x30, r32(m, inserted + 0xc));
    w32(m, sp + 0x34, inserted);
    host.call(m, 0x40cc40, {sp + 0x38, 0x571c10, sp + 0x30});
    return r8(m, sp + 0x3c);
}

void object_scope_remove_0040b720(LevelLoadMemory& m, LevelLoadHost& host,
                                 std::uint32_t scope, std::uint32_t object) {
    if (!object) return;
    const auto count = r32(m, scope + 0x18);
    const auto data = r32(m, scope + 0x1c);
    host.call(m, 0x174b60, {scope + 0x14, data + count * 4U, 1, object + 0xc});
    if (const auto parent = r32(m, scope)) host.call(m, 0x40b720, {parent, object});
}

void object_scope_purge_0040b510(LevelLoadMemory& m, LevelLoadHost& host,
                                std::uint32_t scope, std::uint32_t stack) {
    const auto sp = stack - 0x60, ids = scope + 0x14;
    w32(m, sp + 0x3c, host.call(m, 0x40b6c0, {ids}));
    host.call(m, 0x174000, {sp + 0x48, ids, sp + 0x3c});
    w32(m, sp + 0x54, r32(m, sp + 0x48));
    w32(m, sp + 0x5c, r32(m, sp + 0x54));
    const auto refresh_end = [&] {
        w32(m, sp + 0x38, host.call(m, 0x174010, {ids}));
        host.call(m, 0x174000, {sp + 0x40, ids, sp + 0x38});
    };
    refresh_end();
    while (r32(m, sp + 0x5c) != r32(m, sp + 0x40)) {
        w32(m, sp + 0x58, r32(m, r32(m, sp + 0x5c)));
        host.call(m, 0x40ca40, {sp + 0x50, 0x571c10, sp + 0x58});
        const auto node = r32(m, sp + 0x50);
        if (node != 0x571c14) {
            auto last = r32(m, scope + 8) - 1U;
            const auto object = r32(m, node + 0x10);
            for (std::uint32_t index = 0; s32(index) <= s32(last); ++index) {
                const auto data = r32(m, scope + 0xc);
                const auto at = data + index * 4U;
                if (r32(m, at) == object) {
                    const auto tail = r32(m, data + last * 4U);
                    --last;
                    w32(m, at, tail);
                }
            }
            w32(m, sp + 0x4c, 0);
            host.call(m, 0x1bac40, {scope + 4, last + 1U, sp + 0x4c});
            if (!r32(m, scope)) {
                w32(m, sp + 0x44, node);
                host.call(m, 0x40cb00, {0x571c10, sp + 0x44});
            }
        }
        w32(m, sp + 0x5c, r32(m, sp + 0x5c) + 4U);
        refresh_end();
    }
    host.call(m, 0x175230, {ids});
}

void object_registry_insert_unique_0040cc40(LevelLoadMemory& m, LevelLoadHost& host,
                                           std::uint32_t out, std::uint32_t map, std::uint32_t pair) {
    bool left = true, first = true;
    auto parent = map + 4, candidate = std::uint32_t{0};
    for (auto node = r32(m, map + 4); node;) {
        parent = node;
        if (r32(m, pair) < r32(m, node + 0xc)) {
            node = r32(m, node);
            left = true;
        } else {
            candidate = node;
            node = r32(m, node + 4);
            left = first = false;
        }
    }
    if (!candidate || r32(m, candidate + 0xc) < r32(m, pair)) {
        w32(m, out, host.call(m, 0x40cff0, {map, parent, left ? 1U : 0U, first ? 1U : 0U, pair}));
        w8(m, out + 4, r8(m, 0x493c28));
    } else {
        w32(m, out, candidate);
        w8(m, out + 4, r8(m, 0x493c30));
    }
}

namespace {
constexpr std::uint32_t kObjectVectorLimit = 0x1800000;

std::uint32_t vector_word_distance(std::uint32_t bytes) {
    return static_cast<std::uint32_t>(s32(bytes) / 4);
}

std::uint32_t vector_grown_capacity(std::uint32_t capacity, std::uint32_t needed,
                                    std::uint32_t limit = kObjectVectorLimit) {
    if (!capacity) capacity = 1;
    while (capacity < needed) capacity = capacity < limit / 2U ? capacity * 2U : limit;
    return capacity;
}

[[noreturn]] void container_length_error(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t text,
                                         const char* message = "Original vector length-error abort returned") {
    host.call(m, 0x123be8, {r32(m, r32(m, 0x489738) + 0xc), text});
    host.call(m, 0x121b60, {});
    throw std::length_error(message);
}

void vector_copy_forward(LevelLoadMemory& m, std::uint32_t destination,
                          std::uint32_t source, std::uint32_t end) {
    while (source < end) {
        w32(m, destination, r32(m, source));
        source += 4;
        destination += 4;
    }
}

void vector_release(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t data, std::uint32_t file) {
    if (!data) return;
    heap_enter(m, host);
    host.call(m, 0x36b130, {0, data, file, 0x64});
    heap_leave(m, host);
}

void vector_construct_id(LevelLoadMemory& m, std::uint32_t destination, std::uint32_t source,
                          std::uint32_t count) {
    if (destination) w32(m, destination, r32(m, source));
    w32(m, count, r32(m, count) + 1U);
}
}  // namespace

void object_pointer_vector_insert_00139200(LevelLoadMemory& m, LevelLoadHost& host,
                                           std::uint32_t vector, std::uint32_t position,
                                           std::uint32_t count, std::uint32_t value) {
    if (!count) return;
    if (count > kObjectVectorLimit || r32(m, vector + 4) > kObjectVectorLimit - count)
        container_length_error(m, host, 0x49ab70);
    const auto needed = r32(m, vector + 4) + count;
    if (r32(m, vector) >= needed) {
        auto end = r32(m, vector + 8) + r32(m, vector + 4) * 4U;
        const auto after = vector_word_distance(end - position);
        const auto moved = end - (after - count) * 4U;
        if (value >= moved && value < end) value += count * 4U;
        if (after && position < end) {
            auto destination = end + count * 4U;
            do {
                end -= 4;
                destination -= 4;
                w32(m, destination, r32(m, end));
            } while (position < end);
        }
        for (auto remaining = count; remaining; --remaining, position += 4)
            w32(m, position, r32(m, value));
        w32(m, vector + 4, r32(m, vector + 4) + count);
        return;
    }
    const auto old = r32(m, vector + 8);
    const auto offset = vector_word_distance(position - old) * 4U;
    const auto capacity = vector_grown_capacity(r32(m, vector), needed);
    heap_enter(m, host);
    const auto data = host.call(m, 0x36b180, {0, capacity * 4U, 0x49ae50, 0x5c});
    heap_leave(m, host);
    w32(m, vector + 8, data);
    auto destination = r32(m, vector + 8) + offset;
    for (auto remaining = count; remaining; --remaining, destination += 4)
        w32(m, destination, r32(m, value));
    if (old) {
        vector_copy_forward(m, r32(m, vector + 8), old, old + offset);
        const auto end = old + r32(m, vector + 4) * 4U;
        destination = r32(m, vector + 8) + offset + count * 4U;
        vector_copy_forward(m, destination, old + offset, end);
        vector_release(m, host, old, 0x49af00);
    }
    w32(m, vector + 4, needed);
    w32(m, vector, capacity);
}

void object_pointer_vector_reserve_001396d0(LevelLoadMemory& m, LevelLoadHost& host,
                                            std::uint32_t vector, std::uint32_t capacity) {
    if (r32(m, vector) >= capacity) return;
    if (capacity > kObjectVectorLimit) container_length_error(m, host, 0x49ab90);
    const auto old = r32(m, vector + 8);
    heap_enter(m, host);
    const auto data = host.call(m, 0x36b180, {0, capacity * 4U, 0x49ae50, 0x5c});
    heap_leave(m, host);
    w32(m, vector + 8, data);
    if (old) {
        const auto end = old + r32(m, vector + 4) * 4U;
        vector_copy_forward(m, r32(m, vector + 8), old, end);
        vector_release(m, host, old, 0x49af00);
    }
    w32(m, vector, capacity);
}

void object_pointer_vector_resize_001bac40(LevelLoadMemory& m, LevelLoadHost& host,
                                           std::uint32_t vector, std::uint32_t count, std::uint32_t value) {
    const auto size = r32(m, vector + 4);
    if (size < count) {
        const auto added = count - size;
        const auto data = r32(m, vector + 8), end = r32(m, vector + 4);
        host.call(m, 0x139200, {vector, data + end * 4U, added, value});
    } else if (count < size) {
        const auto end = r32(m, vector + 4), data = r32(m, vector + 8);
        host.call(m, 0x1bd860, {vector, data + count * 4U, data + end * 4U});
    }
}

std::uint32_t object_pointer_vector_erase_001bd860(LevelLoadMemory& m, std::uint32_t vector,
                                                  std::uint32_t first, std::uint32_t last) {
    if (first == last) return first;
    const auto end = r32(m, vector + 8) + r32(m, vector + 4) * 4U;
    if (vector_word_distance(end - last) && last < end) vector_copy_forward(m, first, last, end);
    const auto removed = vector_word_distance(last - first);
    w32(m, vector + 4, r32(m, vector + 4) - removed);
    return first;
}

void object_id_vector_swap_00174ff0(LevelLoadMemory& m, std::uint32_t first, std::uint32_t second) {
    if (first == second) return;
    for (auto offset : {0U, 8U, 4U}) {
        const auto value = r32(m, first + offset), other = r32(m, second + offset);
        w32(m, first + offset, other);
        w32(m, second + offset, value);
    }
}

void object_id_vector_insert_00174b60(LevelLoadMemory& m, LevelLoadHost& host,
                                     std::uint32_t vector, std::uint32_t position,
                                     std::uint32_t count, std::uint32_t value, std::uint32_t stack) {
    if (!count) return;
    if (count > kObjectVectorLimit || r32(m, vector + 4) > kObjectVectorLimit - count)
        container_length_error(m, host, 0x49ca80);
    if (r32(m, vector) >= r32(m, vector + 4) + count) {
        auto end = r32(m, vector + 8) + r32(m, vector + 4) * 4U;
        const auto after = vector_word_distance(end - position);
        auto destination = end;
        if (after < count) {
            while (after < count) {
                vector_construct_id(m, destination, value, vector + 4);
                --count;
                destination += 4;
            }
            for (auto source = position; source < end; source += 4, destination += 4)
                vector_construct_id(m, destination, source, vector + 4);
        } else {
            for (auto source = end - count * 4U; source < end; source += 4, destination += 4)
                vector_construct_id(m, destination, source, vector + 4);
            const auto shifted = (after - count) * 4U;
            if (value >= end - shifted && value < end) value += count * 4U;
            auto source = position + shifted;
            if (position < source) {
                do {
                    source -= 4;
                    end -= 4;
                    w32(m, end, r32(m, source));
                } while (position < source);
            }
        }
        for (; count; --count, position += 4) w32(m, position, r32(m, value));
        return;
    }
    const auto temporary = stack - 0xb0 + 0x98;
    w32(m, temporary, 0);
    w32(m, temporary + 4, 0);
    w32(m, temporary + 8, 0);
    const auto capacity = vector_grown_capacity(r32(m, vector), r32(m, vector + 4) + count);
    heap_enter(m, host);
    const auto data = host.call(m, 0x36b180, {0, capacity * 4U, 0x49cad8, 0x5c});
    heap_leave(m, host);
    w32(m, temporary + 8, data);
    w32(m, temporary, capacity);
    auto source = r32(m, vector + 8);
    const auto end = source + r32(m, vector + 4) * 4U;
    auto destination = r32(m, temporary + 8);
    for (; source < position; source += 4, destination += 4)
        vector_construct_id(m, destination, source, temporary + 4);
    for (; count; --count, destination += 4)
        vector_construct_id(m, destination, value, temporary + 4);
    for (; source < end; source += 4, destination += 4)
        vector_construct_id(m, destination, source, temporary + 4);
    host.call(m, 0x174ff0, {temporary, vector});
    w32(m, temporary + 4, 0);
    vector_release(m, host, r32(m, temporary + 8), 0x49cac8);
}

void object_id_vector_reserve_00175030(LevelLoadMemory& m, LevelLoadHost& host,
                                      std::uint32_t vector, std::uint32_t capacity, std::uint32_t stack) {
    if (r32(m, vector) >= capacity) return;
    if (capacity > kObjectVectorLimit) container_length_error(m, host, 0x49caa0);
    const auto temporary = stack - 0x80 + 0x68;
    w32(m, temporary, 0);
    w32(m, temporary + 4, 0);
    w32(m, temporary + 8, 0);
    heap_enter(m, host);
    const auto data = host.call(m, 0x36b180, {0, capacity * 4U, 0x49cad8, 0x5c});
    heap_leave(m, host);
    w32(m, temporary + 8, data);
    w32(m, temporary, capacity);
    auto source = r32(m, vector + 8);
    const auto end = source + r32(m, vector + 4) * 4U;
    auto destination = r32(m, temporary + 8);
    for (; source < end; source += 4, destination += 4)
        vector_construct_id(m, destination, source, temporary + 4);
    host.call(m, 0x174ff0, {temporary, vector});
    w32(m, temporary + 4, 0);
    vector_release(m, host, r32(m, temporary + 8), 0x49cac8);
}

namespace {
constexpr std::uint32_t kNodeLinkVectorLimit = 0xc00000;

struct NativeObjectHeapGuard {
    LevelLoadMemory& memory;
    LevelLoadHost& host;
    NativeObjectHeapGuard(LevelLoadMemory& m, LevelLoadHost& h) : memory(m), host(h) { heap_enter(memory, host); }
    ~NativeObjectHeapGuard() noexcept(false) { heap_leave(memory, host); }
};

void node_link_copy(LevelLoadMemory& m, std::uint32_t destination, std::uint32_t source) {
    const auto first = r32(m, source), second = r32(m, source + 4);
    w32(m, destination, first);
    w32(m, destination + 4, second);
}

void node_link_construct(LevelLoadMemory& m, std::uint32_t destination,
                          std::uint32_t source, std::uint32_t count) {
    if (destination) node_link_copy(m, destination, source);
    w32(m, count, r32(m, count) + 1U);
}
}  // namespace

void node_link_vector_insert_0015cc70(LevelLoadMemory& m, LevelLoadHost& host,
                                      std::uint32_t vector, std::uint32_t position,
                                      std::uint32_t count, std::uint32_t value, std::uint32_t stack) {
    if (!count) return;
    if (count > kNodeLinkVectorLimit || r32(m, vector + 4) > kNodeLinkVectorLimit - count)
        container_length_error(m, host, 0x49c150);
    const auto size = r32(m, vector + 4);
    if (size + count <= r32(m, vector)) {
        auto end = r32(m, vector + 8) + size * 8U;
        const auto after = static_cast<std::uint32_t>(s32(end - position) / 8);
        auto destination = end;
        if (after < count) {
            while (after < count) {
                node_link_construct(m, destination, value, vector + 4);
                --count;
                destination += 8;
            }
            for (auto source = position; source < end; source += 8, destination += 8)
                node_link_construct(m, destination, source, vector + 4);
        } else {
            for (auto source = end - count * 8U; source < end; source += 8, destination += 8)
                node_link_construct(m, destination, source, vector + 4);
            const auto shifted = (after - count) * 8U;
            if (value >= end - shifted && value < end) value += count * 8U;
            auto source = position + shifted;
            while (position < source) {
                source -= 8;
                end -= 8;
                node_link_copy(m, end, source);
            }
        }
        for (; count; --count, position += 8) node_link_copy(m, position, value);
        return;
    }
    const auto temporary = stack - 0xb0 + 0x98;
    w32(m, temporary, 0);
    w32(m, temporary + 4, 0);
    w32(m, temporary + 8, 0);
    const auto capacity = vector_grown_capacity(r32(m, vector), r32(m, vector + 4) + count, kNodeLinkVectorLimit);
    std::uint32_t data;
    {
        NativeObjectHeapGuard guard(m, host);
        data = host.call(m, 0x36b180, {0, capacity * 8U, 0x49c198, 0x5c});
    }
    w32(m, temporary + 8, data);
    w32(m, temporary, capacity);
    auto source = r32(m, vector + 8);
    const auto end = source + r32(m, vector + 4) * 8U;
    auto destination = r32(m, temporary + 8);
    for (; source < position; source += 8, destination += 8)
        node_link_construct(m, destination, source, temporary + 4);
    for (; count; --count, destination += 8)
        node_link_construct(m, destination, value, temporary + 4);
    for (; source < end; source += 8, destination += 8)
        node_link_construct(m, destination, source, temporary + 4);
    host.call(m, 0x15d130, {temporary, vector});
    w32(m, temporary + 4, 0);
    if (const auto old = r32(m, temporary + 8)) {
        NativeObjectHeapGuard guard(m, host);
        host.call(m, 0x36b130, {0, old, 0x49c1a8, 0x64});
    }
}

void node_link_vector_resize_0015c9a0(LevelLoadMemory& m, LevelLoadHost& host,
                                      std::uint32_t vector, std::uint32_t count, std::uint32_t value) {
    const auto size = r32(m, vector + 4);
    if (size < count) {
        const auto data = r32(m, vector + 8), end = r32(m, vector + 4);
        host.call(m, 0x15cc70, {vector, data + end * 8U, count - size, value});
    } else if (count < size) {
        const auto data = r32(m, vector + 8), end = r32(m, vector + 4);
        host.call(m, 0x15cb10, {vector, data + count * 8U, data + end * 8U});
    }
}

std::uint32_t node_link_vector_erase_0015cb10(LevelLoadMemory& m, std::uint32_t vector,
                                            std::uint32_t first, std::uint32_t last) {
    if (first == last) return first;
    const auto end = r32(m, vector + 8) + r32(m, vector + 4) * 8U;
    for (auto source = last, destination = first; source < end; source += 8, destination += 8)
        node_link_copy(m, destination, source);
    const auto removed = static_cast<std::uint32_t>(s32(last - first) / 8);
    w32(m, vector + 4, r32(m, vector + 4) - removed);
    return first;
}

std::uint32_t node_link_vector_destroy_0015ca20(LevelLoadMemory& m, LevelLoadHost& host,
                                              std::uint32_t vector, std::uint32_t mode) {
    if (!vector) return vector;
    w32(m, vector + 4, 0);
    if (const auto data = r32(m, vector + 8)) {
        NativeObjectHeapGuard guard(m, host);
        host.call(m, 0x36b130, {0, data, 0x49c1a8, 0x64});
    }
    if (s32(sext16(mode)) > 0) host.call(m, 0x100740, {vector});
    return vector;
}

void gobj_create_xform_003cdff0(LevelLoadMemory& m, LevelLoadHost& host,
                               std::uint32_t self, std::uint32_t matrix, std::uint32_t node) {
    const auto existing = r32(m, self + 0x50);
    if (!existing) {
        std::uint32_t allocation;
        {
            NativeObjectHeapGuard guard(m, host);
            allocation = host.call(m, 0x36b180, {0, node ? 0xc0U : 0x60U, 0x4bd228, node ? 0x151U : 0x153U});
        }
        if (allocation) {
            if (node) allocation = host.call(m, 0x36fcf0, {allocation, matrix});
            else {
                w32(m, allocation, 0x4df6a0);
                xform_copy_matrix(m, allocation + 0x10, matrix);
                w8(m, allocation + 0x50, 1);
            }
        }
        w32(m, self + 0x50, allocation);
        w8(m, self + 0x48, 1);
    } else if (node && !host.call(m, r32(m, r32(m, existing) + 0x44), {existing})) {
        if (const auto previous = r32(m, self + 0x50)) {
            if (r8(m, self + 0x48)) {
                {
                    NativeObjectHeapGuard guard(m, host);
                    host.call(m, r32(m, r32(m, previous) + 8), {previous, 0xffffffffU});
                    host.call(m, 0x36b130, {0, previous, 0x4bd228, 0x174});
                }
                w8(m, self + 0x48, 0);
            }
            w32(m, self + 0x50, 0);
        }
        host.call(m, r32(m, r32(m, self) + 0x90), {self, matrix, node});
    } else {
        const auto current = r32(m, self + 0x50);
        host.call(m, r32(m, r32(m, current) + 0xc), {current, matrix});
    }
}

std::uint32_t node_population_construct_0015c390(LevelLoadMemory& m, LevelLoadHost& host,
                                                std::uint32_t self, std::uint32_t reader,
                                                std::uint32_t index, std::uint32_t stack) {
    const auto sp = stack - 0x140;
    w32(m, sp + 0x138, 0xffffffffU);
    host.call(m, 0x3cf0e0, {self, sp + 0x138, 10, 0x4ea770});
    w32(m, self, 0x4d95b0);
    host.call(m, 0x15c860, {self + 0x68});
    w8(m, self + 0x74, 1);
    const auto word = [&] {
        const auto cursor = r32(m, reader + 0xc), value = r32(m, cursor);
        w32(m, reader + 0xc, cursor + 4U);
        return value;
    };
    const auto read_into = [&](std::uint32_t destination) {
        w32(m, destination, r32(m, r32(m, reader + 0xc)));
        w32(m, reader + 0xc, r32(m, reader + 0xc) + 4U);
    };
    const auto category = word(), item = word();
    w32(m, sp + 0x13c, item | (category << 16));
    w32(m, self + 0xc, r32(m, sp + 0x13c));
    w32(m, self + 0x60, 0);
    if (s32(r32(m, reader)) >= 0x40) {
        const auto parent = word();
        if (s32(parent) >= 0) w32(m, self + 0x60, host.call(m, 0x40c480, {category, parent}));
    }
    read_into(self + 0x64);
    std::array<std::uint32_t, 3> position;
    for (auto& coordinate : position) coordinate = word();
    PopulationNode node;
    for (auto& component : node.basis) component = std::bit_cast<float>(word());
    const auto yaw = population_node_yaw(node);
    for (std::uint32_t axis = 0; axis < position.size(); ++axis) w32(m, self + 0x80 + axis * 4U, position[axis]);
    w32(m, self + 0x8c, 0x3f800000);
    w32(m, self + 0x8c, std::bit_cast<std::uint32_t>(yaw));
    w32(m, self + 0x78, index);
    read_into(self + 0x7c);
    const auto links = word();
    w32(m, sp + 0x130, 0);
    w32(m, sp + 0x134, 0);
    host.call(m, 0x15c9a0, {self + 0x68, links, sp + 0x130});
    for (std::uint32_t link = 0; s32(link) < s32(links); ++link) {
        const auto destination = r32(m, self + 0x70) + link * 8U;
        read_into(destination);
        read_into(destination + 4U);
    }
    w8(m, self + 0x2d, 0);
    return self;
}

std::uint32_t node_alternate_construct_0015c880(LevelLoadMemory& m, LevelLoadHost& host,
                                               std::uint32_t self, std::uint32_t a,
                                               std::uint32_t b, std::uint32_t c,
                                               std::array<std::uint32_t, 3> position_bits, std::uint32_t stack) {
    const auto sp = stack - 0xc0, matrix = sp + 0x70;
    w32(m, sp + 0xbc, 0xffffffffU);
    host.call(m, 0x3cf0e0, {self, sp + 0xbc, 10, 0x4ea770});
    w32(m, self, 0x4d95b0);
    host.call(m, 0x15c860, {self + 0x68});
    w8(m, self + 0x74, 1);
    xform_copy_matrix(m, matrix, 0x55c9f0);
    w32(m, self + 0x64, a);
    for (std::uint32_t axis = 0; axis < position_bits.size(); ++axis)
        w32(m, matrix + 0x30 + axis * 4U, position_bits[axis]);
    w32(m, matrix + 0x3c, 0x3f800000);
    host.call(m, r32(m, r32(m, self) + 0x90), {self, matrix, 0});
    w32(m, self + 0x78, c);
    w32(m, self + 0x7c, b);
    w8(m, self + 0x2d, 0);
    return self;
}

std::uint32_t node_destroy_0015c2f0(LevelLoadMemory& m, LevelLoadHost& host,
                                   std::uint32_t self, std::uint32_t mode) {
    if (!self) return self;
    w32(m, self, 0x4d95b0);
    host.call(m, 0x15ca10, {self + 0x68});
    if (const auto vector = self + 0x68) host.call(m, 0x15ca20, {vector, 0});
    host.call(m, 0x3cef20, {self, 0});
    if (s32(sext16(mode)) > 0) host.call(m, 0x100740, {self});
    return self;
}

std::uint32_t gobj_destroy_003cef20(LevelLoadMemory& m, LevelLoadHost& host,
                                   std::uint32_t self, std::uint32_t mode) {
    if (!self) return self;
    w32(m, self, 0x4dff50);
    if (const auto component = r32(m, self + 0x50)) {
        if (r8(m, self + 0x48)) {
            {
                NativeObjectHeapGuard guard(m, host);
                host.call(m, r32(m, r32(m, component) + 8), {component, 0xffffffffU});
                host.call(m, 0x36b130, {0, component, 0x4bd228, 0x174});
            }
            w8(m, self + 0x48, 0);
        }
        w32(m, self + 0x50, 0);
    }
    if (const auto controller = r32(m, self + 0x58)) {
        host.call(m, r32(m, r32(m, controller) + 0x8c), {controller, 0});
        w32(m, self + 0x58, 0);
    }
    if (const auto extra = r32(m, self + 0x54)) {
        {
            NativeObjectHeapGuard guard(m, host);
            host.call(m, 0x36b130, {0, extra, 0x4bd228, 0x210});
        }
        w32(m, self + 0x54, 0);
    }
    host.call(m, 0x3cad70, {self, 0});
    if (s32(sext16(mode)) > 0) host.call(m, 0x100740, {self});
    return self;
}

std::uint32_t system_container_destroy_003cad70(LevelLoadMemory& m, LevelLoadHost& host,
                                               std::uint32_t self, std::uint32_t mode,
                                               std::uint32_t stack) {
    if (!self) return self;
    const auto sp = stack - 0x70, list = self + 0x20;
    w32(m, self, 0x4dfda0);
    w32(m, sp + 0x54, list + 4);
    w32(m, sp + 0x64, r32(m, sp + 0x54));
    const auto end = r32(m, sp + 0x64);
    w32(m, sp + 0x50, r32(m, list + 8));
    w32(m, sp + 0x68, r32(m, sp + 0x50));
    w32(m, sp + 0x6c, r32(m, sp + 0x68));
    while (r32(m, sp + 0x6c) != end) {
        const auto child = r32(m, r32(m, sp + 0x6c) + 8);
        {
            NativeObjectHeapGuard guard(m, host);
            host.call(m, r32(m, r32(m, child) + 8), {child, 0xffffffffU});
            host.call(m, 0x36b130, {0, child, 0x4bd1a8, 0x9e});
        }
        w32(m, sp + 0x6c, r32(m, r32(m, sp + 0x6c) + 4));
    }
    if (list) host.call(m, 0x3cb010, {list, 0});
    return object_base_destroy_003cb330(m, host, self, mode);
}

std::uint32_t xform_node_destroy_0036e600(LevelLoadMemory& m, LevelLoadHost& host,
                                          std::uint32_t self, std::uint32_t mode) {
    if (!self) return self;
    w32(m, self, 0x4df640);
    host.call(m, r32(m, r32(m, self) + 0x4c), {self, 1});
    while (r32(m, self + 0xa8)) {
        const auto count = r32(m, self + 0xa8), data = r32(m, self + 0xac);
        host.call(m, r32(m, r32(m, self) + 0x54), {self, r32(m, data + count * 4U - 4U), 1});
    }
    if (const auto vector = self + 0xa4) host.call(m, 0x36e6e0, {vector, 0xffffffffU});
    w32(m, self, 0x4df6a0);
    if (s32(sext16(mode)) > 0) host.call(m, 0x100740, {self});
    return self;
}

std::uint32_t object_vector_construct_001c29f0(LevelLoadMemory& m, std::uint32_t vector) {
    w32(m, vector, 0);
    w32(m, vector + 4, 0);
    w32(m, vector + 8, 0);
    return vector;
}

std::uint32_t object_array_capacity_001361d0(LevelLoadMemory& m, std::uint32_t capacity) {
    return r32(m, capacity);
}

void object_pointer_vector_reserve_0040bc90(LevelLoadMemory& m, LevelLoadHost& host,
                                            std::uint32_t vector, std::uint32_t capacity) {
    host.call(m, 0x1396d0, {vector, capacity});
}

void object_scope_list_resize_0040bc50(LevelLoadMemory& m, LevelLoadHost& host,
                                       std::uint32_t vector, std::uint32_t count, std::uint32_t value) {
    host.call(m, 0x1bac40, {vector, count, value});
}

std::uint32_t object_scope_list_size_0040bc60(LevelLoadMemory& m, std::uint32_t vector) {
    return r32(m, vector + 4);
}

std::uint32_t object_scope_list_front_0040bb70(LevelLoadMemory& m, std::uint32_t vector) {
    return r32(m, vector + 8);
}

std::uint32_t object_scope_reverse_dereference_0040bb80(LevelLoadMemory& m, std::uint32_t iterator) {
    return r32(m, iterator) - 4U;
}

std::uint32_t object_scope_reverse_increment_0040bb90(LevelLoadMemory& m, std::uint32_t iterator) {
    w32(m, iterator, r32(m, iterator) - 4U);
    return iterator;
}

std::uint32_t object_scope_reverse_ne_0040bbb0(LevelLoadMemory& m, std::uint32_t first,
                                              std::uint32_t second) {
    return r32(m, first) != r32(m, second);
}

void object_scope_reverse_end_0040bbd0(LevelLoadMemory& m, std::uint32_t out, std::uint32_t vector) {
    w32(m, out, r32(m, vector + 8));
}

std::uint32_t object_scope_reverse_copy_0040bc00(LevelLoadMemory& m, std::uint32_t out,
                                                std::uint32_t source) {
    w32(m, out, r32(m, source));
    return out;
}

void object_scope_reverse_begin_0040bc10(LevelLoadMemory& m, std::uint32_t out, std::uint32_t vector) {
    w32(m, out, r32(m, vector + 8) + r32(m, vector + 4) * 4U);
}

std::uint32_t object_pointer_vector_destroy_0040b920(LevelLoadMemory& m, LevelLoadHost& host,
                                                     std::uint32_t vector, std::uint32_t flags) {
    if (vector) {
        vector_release(m, host, r32(m, vector + 8), 0x49af00);
        if (static_cast<std::int16_t>(flags) > 0) host.call(m, 0x100740, {vector});
    }
    return vector;
}

std::uint32_t object_id_vector_destroy_00175240(LevelLoadMemory& m, LevelLoadHost& host,
                                               std::uint32_t vector, std::uint32_t flags) {
    if (vector) {
        w32(m, vector + 4, 0);
        vector_release(m, host, r32(m, vector + 8), 0x49cac8);
        if (static_cast<std::int16_t>(flags) > 0) host.call(m, 0x100740, {vector});
    }
    return vector;
}

std::uint32_t object_scope_list_destroy_0040bd50(LevelLoadMemory& m, LevelLoadHost& host,
                                                 std::uint32_t vector, std::uint32_t flags,
                                                 std::uint32_t stack) {
    if (vector) {
        host.call_framed(m, 0x40bdb0, {vector, 0}, stack - 0x30);
        if (static_cast<std::int16_t>(flags) > 0) host.call(m, 0x100740, {vector});
    }
    return vector;
}

std::uint32_t object_scopes_purge_list_0040bcc0(LevelLoadMemory& m, LevelLoadHost& host,
                                               std::uint32_t stack) {
    constexpr std::uint32_t list = 0x571c40;
    if (!r8(m, 0x571c20)) {
        const auto sp = stack - 0x30, capacity = sp + 0x2c;
        const auto call = [&](std::uint32_t address, std::initializer_list<std::uint32_t> args) {
            return host.call_framed(m, address, args, sp);
        };
        w32(m, capacity, 0x20);
        call(0x40beb0, {list});
        const auto requested = call(0x1361d0, {capacity});
        call(0x40bea0, {list, requested});
        w8(m, list + 0xc, 1);
        call(0x100b30, {list, 0x40bd50, 0x571c28});
        w8(m, 0x571c20, 1);
    }
    return list;
}

std::uint32_t object_scope_construct_0040ba10(LevelLoadMemory& m, LevelLoadHost& host,
                                             std::uint32_t scope, std::uint32_t capacity,
                                             std::uint32_t parent, std::uint32_t stack) {
    const auto sp = stack - 0x50, self_slot = sp + 0x38, zero_slot = sp + 0x3c;
    const auto end = sp + 0x40, destination = sp + 0x44, source = sp + 0x48, capacity_slot = sp + 0x4c;
    const auto call = [&](std::uint32_t address, std::initializer_list<std::uint32_t> args = {}) {
        return host.call_framed(m, address, args, sp);
    };
    w32(m, self_slot, scope);
    w32(m, capacity_slot, capacity);
    const auto objects = r32(m, self_slot) + 4U;
    call(0x40bca0, {objects});
    const auto requested = call(0x1361d0, {capacity_slot});
    call(0x40bc90, {objects, requested});
    w8(m, objects + 0xc, 0);
    const auto ids = r32(m, self_slot) + 0x14U;
    call(0x1c29f0, {ids});
    w8(m, ids + 0xc, 1);
    w32(m, r32(m, self_slot), parent);
    const auto list = call(0x40bcc0);
    if (parent) {
        call(0x40bc70, {list, self_slot});
    } else {
        w32(m, zero_slot, 0);
        const auto count = call(0x40bc60, {list});
        call(0x40bc50, {list, count + 1U, zero_slot});
        call(0x40bc10, {source, list});
        call(0x40bc00, {destination, source});
        call(0x40bbd0, {end, list});
        if (call(0x40bbb0, {source, end})) call(0x40bb90, {source});
        while (call(0x40bbb0, {source, end})) {
            const auto value = r32(m, call(0x40bb80, {source}));
            const auto at = call(0x40bb80, {destination});
            w32(m, at, value);
            call(0x40bb90, {source});
            call(0x40bb90, {destination});
        }
        const auto value = r32(m, self_slot);
        const auto front = call(0x40bb70, {list});
        w32(m, front, value);
    }
    return r32(m, self_slot);
}

std::uint32_t object_scope_destroy_0040b830(LevelLoadMemory& m, LevelLoadHost& host,
                                           std::uint32_t scope, std::uint32_t flags,
                                           std::uint32_t stack) {
    if (scope) {
        const auto sp = stack - 0x40, zero = sp + 0x3c;
        const auto call = [&](std::uint32_t address, std::initializer_list<std::uint32_t> args = {}) {
            return host.call_framed(m, address, args, sp);
        };
        const auto list = call(0x40bcc0);
        auto last = r32(m, list + 4) - 1U;
        for (auto index = 0U; static_cast<std::int32_t>(index) <= static_cast<std::int32_t>(last); ++index) {
            const auto data = r32(m, list + 8), at = data + index * 4U;
            if (r32(m, at) == scope) {
                w32(m, at, r32(m, data + last * 4U));
                --last;
            }
        }
        w32(m, zero, 0);
        call(0x1bac40, {list, last + 1U, zero});
        if (const auto ids = scope + 0x14U) call(0x175240, {ids, 0});
        if (const auto objects = scope + 4U) call(0x40b920, {objects, 0xffffffffU});
        if (static_cast<std::int16_t>(flags) > 0) call(0x100740, {scope});
    }
    return scope;
}

void object_scopes_purge_removals_0040b4b0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t stack) {
    const auto sp = stack - 0x30;
    const auto list = host.call_framed(m, 0x40bcc0, {}, sp);
    for (auto index = r32(m, list + 4) - 1U; static_cast<std::int32_t>(index) >= 0; --index)
        host.call_framed(m, 0x40b510, {r32(m, r32(m, list + 8) + index * 4U)}, sp);
}

void red_black_iterator_next_0013a2a0(LevelLoadMemory& m, std::uint32_t iterator) {
    rb_next(m, [&] { return r32(m, iterator); },
        [&](std::uint32_t node) { w32(m, iterator, node); });
}

void red_black_rotate_left_0013cf60(LevelLoadMemory& m, std::uint32_t node, std::uint32_t root_slot) {
    rb_rotate(m, node, [&] { return r32(m, root_slot); },
        [&](std::uint32_t root) { w32(m, root_slot, root); }, true);
}

void red_black_rotate_right_0013cff0(LevelLoadMemory& m, std::uint32_t node, std::uint32_t root_slot) {
    rb_rotate(m, node, [&] { return r32(m, root_slot); },
        [&](std::uint32_t root) { w32(m, root_slot, root); }, false);
}

void red_black_balance_insert_0013cd40(LevelLoadMemory& m, LevelLoadHost& host,
                                      std::uint32_t node, std::uint32_t root, std::uint32_t stack) {
    const auto root_slot = stack - 0x30 + 0x2c;
    w32(m, root_slot, root);
    rb_rebalance(m, node, [&] { return r32(m, root_slot); },
        [&](std::uint32_t at, bool left) { host.call(m, left ? 0x13cf60U : 0x13cff0U, {at, root_slot}); });
}

void red_black_balance_erase_0013c800(LevelLoadMemory& m, LevelLoadHost& host,
                                     std::uint32_t node, std::uint32_t root, std::uint32_t stack) {
    const auto root_slot = stack - 0x50 + 0x48, next_slot = root_slot + 4;
    w32(m, root_slot, root);
    w32(m, next_slot, node);
    rb_unlink(m, node, [&] { return r32(m, root_slot); },
        [&](std::uint32_t value) { w32(m, root_slot, value); },
        [&](std::uint32_t) {
            host.call(m, 0x13a2a0, {next_slot});
            return r32(m, next_slot);
        },
        [&](std::uint32_t at, bool left) { host.call(m, left ? 0x13cf60U : 0x13cff0U, {at, root_slot}); });
}

std::uint32_t object_registry_insert_node_0040cff0(LevelLoadMemory& m, LevelLoadHost& host,
                                                  std::uint32_t map, std::uint32_t parent,
                                                  std::uint32_t left, std::uint32_t first,
                                                  std::uint32_t pair, std::uint32_t stack) {
    if (r32(m, map) == 0xffffffffU)
        container_length_error(m, host, 0x4becc0, "Original registry length-error abort returned");
    heap_enter(m, host);
    const auto node = host.call(m, 0x36b180, {0, 0x14, 0x4bece0, 0x5c});
    heap_leave(m, host);
    if (node + 0xc) {
        w32(m, node + 0xc, r32(m, pair));
        w32(m, node + 0x10, r32(m, pair + 4));
    }
    w32(m, node + 4, 0);
    w32(m, node, 0);
    w32(m, node + 8, parent | (r32(m, node + 8) & 1U));
    w32(m, parent + (left ? 0U : 4U), node);
    w32(m, map, r32(m, map) + 1U);
    host.call_framed(m, 0x13cd40, {node, r32(m, map + 4)}, stack - 0x80);
    if (first) w32(m, map + 0xc, node);
    return node;
}

void object_registry_erase_0040cb00(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t map,
                                  std::uint32_t iterator, std::uint32_t stack) {
    const auto node = r32(m, iterator);
    if (node == r32(m, map + 0xc)) {
        red_black_iterator_next_0013a2a0(m, iterator);
        w32(m, map + 0xc, r32(m, iterator));
    }
    host.call_framed(m, 0x13c800, {node, r32(m, map + 4)}, stack - 0x40);
    vector_release(m, host, node, 0x4becf0);
    w32(m, map, r32(m, map) - 1U);
}

void object_registry_clear_0040cac0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t map,
                                   std::uint32_t stack) {
    if (const auto root = r32(m, map + 4)) {
        host.call_framed(m, 0x40cd10, {map, root}, stack - 0x20);
        w32(m, map, 0);
        w32(m, map + 4, 0);
        w32(m, map + 0xc, map + 4);
    }
}

namespace {
template <typename Grandchild, typename Child>
void destroy_two_level_tree_children(LevelLoadMemory& m, std::uint32_t node,
                                     Grandchild destroy_grandchild, Child destroy_child) {
    const auto visit_child = [&](std::uint32_t child) {
        if (const auto left = r32(m, child)) destroy_grandchild(left);
        if (const auto right = r32(m, child + 4)) destroy_grandchild(right);
        destroy_child(child);
    };
    if (const auto left = r32(m, node)) visit_child(left);
    if (const auto right = r32(m, node + 4)) visit_child(right);
}
}

void object_registry_destroy_subtree_0040cd10(LevelLoadMemory& m, LevelLoadHost& host,
                                             std::uint32_t map, std::uint32_t node, std::uint32_t stack) {
    const auto call = [&](std::uint32_t address, std::initializer_list<std::uint32_t> args) {
        return host.call_framed(m, address, args, stack - 0x60);
    };
    const auto destroy_grandchild = [&](std::uint32_t grandchild) {
        if (const auto left = r32(m, grandchild)) call(0x40cd10, {map, left});
        if (const auto right = r32(m, grandchild + 4)) call(0x40cd10, {map, right});
        const auto value_allocator = call(0x40d2d0, {map});
        call(0x40d2c0, {value_allocator, grandchild + 0xc});
        const auto node_allocator = call(0x40d2b0, {map});
        call(0x40d210, {node_allocator, grandchild, 1});
    };
    const auto destroy_child = [&](std::uint32_t child) {
        call(0x40d2d0, {map});
        call(0x40d2b0, {map});
        call(0x40d160, {child, 0, 0, 0x4becf0, 0x64});
    };
    destroy_two_level_tree_children(m, node, destroy_grandchild, destroy_child);
    vector_release(m, host, node, 0x4becf0);
}

void object_registry_guarded_delete_0040d160(LevelLoadMemory& m, LevelLoadHost& host,
                                            std::uint32_t node, std::uint32_t allocator,
                                            std::uint32_t, std::uint32_t file, std::uint32_t line) {
    heap_enter(m, host);
    host.call(m, 0x36b130, {allocator, node, file, line});
    heap_leave(m, host);
}

void object_registry_deallocate_node_0040d210(LevelLoadMemory& m, LevelLoadHost& host,
                                             std::uint32_t, std::uint32_t node, std::uint32_t) {
    vector_release(m, host, node, 0x4becf0);
}

std::uint32_t object_registry_node_allocator_0040d2b0(std::uint32_t map) { return map + 4; }
void object_registry_destroy_pair_0040d2c0(std::uint32_t, std::uint32_t) {}
std::uint32_t object_registry_value_allocator_0040d2d0(std::uint32_t map) { return map; }

std::uint32_t aim_base_construct_003ea630(LevelLoadMemory& m, std::uint32_t self) {
    object_base_construct_003cb4b0(m, self, 0x55a840);
    w32(m, self, 0x4e06c0);
    w32(m, self + 0x2c, 0xfffffffeU);
    w32(m, self + 0x28, 0);
    w32(m, self + 0x30, 0);
    w32(m, self + 0x20, 0);
    w32(m, self + 0x24, 0);
    w32(m, self + 0x28, 0);
    w32(m, self + 0x2c, 0xffffffffU);  // through the stack word -1
    w8(m, self + 0x34, 0);
    return self;
}

std::uint32_t aim_base_destroy_003ea5b0(LevelLoadMemory& m, LevelLoadHost& host,
                                       std::uint32_t self, std::uint32_t mode) {
    if (!self) return self;
    w32(m, self, 0x4e06c0);
    if (const auto owner = r32(m, self + 0x30)) {
        w32(m, owner + 0x58, 0);
        w32(m, self + 0x30, 0);
    }
    host.call(m, 0x3cb330, {self, 0});
    if (s32(sext16(mode)) > 0) host.call(m, 0x100740, {self});
    return self;
}

std::uint32_t aim_component_construct_00230240(LevelLoadMemory& m, LevelLoadHost&, std::uint32_t self) {
    aim_base_construct_003ea630(m, self);
    w32(m, self, 0x4dba20);
    w32(m, self + 0x38, 0x3f800000U);
    w32(m, self + 0x3c, 0xffffffffU);
    w32(m, self + 0x40, 0);
    return self;
}

std::uint32_t aim_component_destroy_002301e0(LevelLoadMemory& m, LevelLoadHost& host,
                                            std::uint32_t self, std::uint32_t mode) {
    if (!self) return self;
    w32(m, self, 0x4dba20);
    host.call(m, 0x3ea5b0, {self, 0});
    if (s32(sext16(mode)) > 0) host.call(m, 0x100740, {self});
    return self;
}

std::uint32_t ai_base_destroy_0016f550(LevelLoadMemory& m, LevelLoadHost& host,
                                      std::uint32_t self, std::uint32_t mode) {
    if (!self) return self;
    w32(m, self, 0x4d9890);
    host.call(m, 0x2301e0, {self, 0});
    if (s32(sext16(mode)) > 0) host.call(m, 0x100740, {self});
    return self;
}

std::uint32_t remote_controller_construct_002d85d0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t self,
                                                  std::uint32_t block, std::uint32_t human) {
    aim_component_construct_00230240(m, host, self);
    w32(m, self, 0x4de530);
    w32(m, self + 0x44, block);
    w32(m, self + 0x48, 0);
    w32(m, self + 0x4c, human);
    w16(m, self + 0x50, 0);
    if (const auto h = r32(m, self + 0x4c); h && r32(m, h + 0x3584)) {
        if (!r32(m, self + 0x44)) w32(m, self + 0x44, r32(m, h + 0x3584));
        const auto b = r32(m, r32(m, self + 0x4c) + 0x3584);
        w32(m, self + 0x48, b ? b + 0x1c : 0);
    }
    return self;
}

void ai_system_clear_0016f4d0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t stack) {
    const auto sp = stack - 0x10;
    host.call_framed(m, 0x1589d0, {}, sp);
    const auto path = host.call_framed(m, 0x3caa50, {0x4ffb50, 0x4ed9b0}, sp);
    host.call_framed(m, 0x164330, {path}, sp);
}

void ai_system_init_0016f510(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t stack) {
    const auto sp = stack - 0x10;
    const auto path = host.call_framed(m, 0x3caa50, {0x4ffb50, 0x4ed9b0}, sp);
    host.call_framed(m, 0x1644b0, {path}, sp);
    host.call_framed(m, 0x158a80, {}, sp);
}

void ai_set_team_0016f490(LevelLoadMemory& m, std::uint32_t self, std::uint32_t team) {
    w32(m, self + 0x54, team);
    if (r8(m, dme::kNetworkGame))
        if (const auto owner = r32(m, self + 0x30))
            if (const auto link = r32(m, owner + 0x3584))
                w16(m, link + 0x30, team);
}

std::uint32_t gobj_team_003cc950(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t self) {
    const auto controller = r32(m, self + 0x58);
    return controller ? host.call(m, r32(m, r32(m, controller) + 0x68), {controller}) : 0xffffffffU;
}

std::uint32_t remote_npc_team_002d5ea0(LevelLoadMemory& m, std::uint32_t self) {
    if (const auto owner = r32(m, self + 0x30))
        if (const auto link = r32(m, owner + 0x3584)) return sext16(r16(m, link + 0x30));
    return 4;
}

std::uint32_t los_zero_vector_00136080(LevelLoadMemory& m) {
    zero_vector_once(m);
    return 0x4e1d90;
}

std::uint32_t los_result_construct_00136060(LevelLoadMemory& m, std::uint32_t self) {
    w8(m, self + 0x60, 0);
    w8(m, self + 0x62, 0);
    w32(m, self + 0x80, 0);
    w32(m, self + 0x84, 0);
    return self;
}

std::uint32_t los_collision_face_construct_00139b00(LevelLoadMemory& m, LevelLoadHost& host,
                                                    std::uint32_t self, std::uint32_t source,
                                                    std::uint32_t stack) {
    const auto sp = stack - 0x30;
    w8(m, self + 0x40, 0);
    w8(m, self + 0x42, 0);
    w32(m, self + 0x60, 0);
    w32(m, self + 0x64, 0);
    for (std::uint32_t offset = 0; offset < 0x40; offset += 0x10)
        host.call_framed(m, 0x1325e0, {self + offset, source + offset}, sp);
    w8(m, self + 0x50, r8(m, source + 0x50));
    host.call_framed(m, 0x139bb0, {self + 0x40, source + 0x40}, sp);
    host.call_framed(m, 0x139ba0, {self + 0x60, source + 0x60}, sp);
    w8(m, self + 0x51, r8(m, source + 0x51));
    w8(m, self + 0x52, r8(m, source + 0x52));
    return self;
}

std::uint32_t los_request_construct_00139d30(LevelLoadMemory& m, LevelLoadHost& host,
                                             std::uint32_t self, std::uint32_t source,
                                             std::uint32_t stack) {
    const auto sp = stack - 0x40;
    transfer_vector_copy_00132020(m, self, source);
    transfer_vector_copy_00132020(m, self + 0x10, source + 0x10);
    w8(m, self + 0x20, r8(m, source + 0x20));
    w32(m, self + 0x24, r32(m, source + 0x24));
    w32(m, self + 0x28, r32(m, source + 0x28));
    w8(m, self + 0x30, r8(m, source + 0x30));
    host.call_framed(m, 0x132020, {self + 0x40, source + 0x40}, sp);
    host.call_framed(m, 0x139b00, {self + 0x50, source + 0x50}, sp);
    w32(m, self + 0xc0, r32(m, source + 0xc0));
    for (std::uint32_t offset = 0xd0; offset < 0xe0; offset += 4)
        w32(m, self + offset, r32(m, source + offset));
    return self;
}

void los_request_vector_init_00139bd0(LevelLoadMemory& m, LevelLoadHost& host,
                                      std::uint32_t self, std::uint32_t count,
                                      std::uint32_t value, std::uint32_t stack) {
    if (!count) return;
    if (count > 0x6db6d) container_length_error(m, host, 0x49abb0);
    const auto sp = stack - 0x80;
    const auto bytes = count * 0xe0U;
    std::uint32_t allocation;
    {
        NativeObjectHeapGuard guard(m, host);
        allocation = host.call_framed(m, 0x36b180, {0, bytes, 0x49ae30, 0x5c}, sp);
    }
    w32(m, self + 8, allocation);
    w32(m, self, count);
    auto destination = r32(m, self + 8);
    const auto end = destination + bytes;
    while (destination < end) {
        const auto object = host.call_framed(m, 0x139bc0, {0xe0, destination}, sp);
        if (object) host.call_framed(m, 0x139d30, {object, value}, sp);
        w32(m, self + 4, r32(m, self + 4) + 1U);
        destination += 0xe0U;
    }
}

std::uint32_t los_request_vector_construct_00136020(LevelLoadMemory& m, LevelLoadHost& host,
                                                    std::uint32_t self, std::uint32_t count,
                                                    std::uint32_t value, std::uint32_t stack) {
    const auto sp = stack - 0x20;
    w32(m, self, 0);
    w32(m, self + 4, 0);
    w32(m, self + 8, 0);
    host.call_framed(m, 0x139bd0, {self, count, value}, sp);
    return self;
}

std::uint32_t los_manager_construct_00135e70(LevelLoadMemory& m, LevelLoadHost& host,
                                             std::uint32_t self, std::uint32_t count,
                                             std::uint32_t stack) {
    const auto sp = stack - 0x120;
    const auto value = sp + 0x40;
    host.call_framed(m, 0x3cb4b0, {self, 0x4ea0b0}, sp);
    w32(m, self, 0x4d90a0);
    auto zero = host.call_framed(m, 0x136080, {}, sp);
    host.call_framed(m, 0x132020, {value, zero}, sp);
    zero = host.call_framed(m, 0x136080, {}, sp);
    host.call_framed(m, 0x132020, {value + 0x10, zero}, sp);
    w8(m, value + 0x20, 0);
    w32(m, value + 0x28, sp + 0x70);
    w32(m, value + 0x24, 0);
    host.call_framed(m, 0x136060, {sp + 0x70}, sp);
    w32(m, value + 0xdc, 4);
    w32(m, value + 0xd0, 0);
    w32(m, value + 0xd4, 0);
    w32(m, value + 0xd8, 0);
    host.call_framed(m, 0x136020, {self + 0x20, count, value}, sp);
    w8(m, self + 0x2c, 1);
    w8(m, value + 0x20, 0);
    host.call_framed(m, 0x139070, {self + 0x30}, sp);
    host.call_framed(m, 0x139070, {self + 0x3c}, sp);
    w32(m, self + 0x48, 0);
    return self;
}

// Static collision resources (game_42.c 00136200, game_41.c 001360d0, game_37.c 00135020) and the
// LOS provider's vtable +8 (00134e00). Order, frames and selective writes follow the retail executable.
std::uint32_t los_region_tracker_construct_001364b0(LevelLoadMemory& m, std::uint32_t self, std::uint32_t stack) {
    zero_vector_once(m);
    transfer_vector_copy_00132020(m, self, 0x4e1d90);  // lq/sq of the shared zero vector
    w32(m, self + 0x14, 0xffffffffU);
    w32(m, self + 0x10, 0);
    w32(m, stack - 0x10 + 0xc, 0xffffffffU);  // the leaf's own stack temporary, reread into +0x14
    w32(m, self + 0x14, r32(m, stack - 0x10 + 0xc));
    return self;
}

std::uint32_t los_provider_base_construct_00136540(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t self,
                                                   std::uint32_t capacity, std::uint32_t stack) {
    const auto sp = stack - 0x40;
    w32(m, self, 0x4d9140);
    host.call_framed(m, 0x1365c0, {self + 4}, sp);
    const auto count = host.call_framed(m, 0x1361d0, {capacity}, sp);
    host.call_framed(m, 0x1365b0, {self + 4, count}, sp);
    w8(m, self + 0x10, 1);
    w32(m, self + 0x14, 0);
    return self;
}

void los_request_init_statics_00136200(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t capacity,
                                       std::uint32_t stack) {
    if (r32(m, 0x4ea0b8)) return;
    const auto sp = stack - 0x40;
    std::uint32_t self;
    {
        NativeObjectHeapGuard guard(m, host);
        self = host.call_framed(m, 0x36b180, {0, 0x70, 0x49aea8, 0xae}, sp);
    }
    if (self) {
        w32(m, sp + 0x3c, 2);
        w32(m, sp + 0x38, capacity);
        host.call_framed(m, 0x136540, {self, sp + 0x38, sp + 0x3c}, sp);
        w32(m, self, 0x4da2f0);
        w32(m, self + 0x20, 0);
        const auto zero = host.call_framed(m, 0x136080, {}, sp);
        host.call_framed(m, 0x132020, {self + 0x30, zero}, sp);
        host.call_framed(m, 0x1364b0, {self + 0x40}, sp);
        w32(m, self + 0x60, 0);
    }
    w32(m, 0x4ea0b8, self);  // published even when the allocation returned null
}

void collision_face_vector_swap_00139ac0(LevelLoadMemory& m, std::uint32_t a, std::uint32_t b) {
    if (a == b) return;
    for (const std::uint32_t offset : {0U, 8U, 4U}) {
        const auto first = r32(m, a + offset), second = r32(m, b + offset);
        w32(m, a + offset, second);
        w32(m, b + offset, first);
    }
}

std::uint32_t collision_face_vector_destroy_00139df0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t self,
                                                     std::uint32_t flags, std::uint32_t stack) {
    if (self) {
        const auto sp = stack - 0x50;
        host.call_framed(m, 0x13b260, {self}, sp);
        if (const auto data = r32(m, self + 8)) {
            NativeObjectHeapGuard guard(m, host);
            host.call_framed(m, 0x36b130, {0, data, 0x49ae20, 0x64}, sp);
        }
        if (s32(sext16(flags)) > 0) host.call_framed(m, 0x100740, {self}, sp);
    }
    return self;
}

void collision_face_vector_reserve_00139920(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t self,
                                            std::uint32_t capacity, std::uint32_t stack) {
    if (r32(m, self) >= capacity) return;
    if (capacity >= 0xdb6dcU) container_length_error(m, host, 0x49ab90);
    const auto sp = stack - 0x70, temporary = sp + 0x60;
    w32(m, temporary, 0);
    w32(m, temporary + 4, 0);
    w32(m, temporary + 8, 0);
    std::uint32_t data;
    {
        NativeObjectHeapGuard guard(m, host);
        data = host.call_framed(m, 0x36b180, {0, capacity * 0x70U, 0x49ae40, 0x5c}, sp);
    }
    w32(m, temporary + 8, data);
    w32(m, temporary, capacity);
    const auto count = r32(m, self + 4);
    auto destination = r32(m, temporary + 8);
    auto source = r32(m, self + 8);
    const auto end = source + count * 0x70U;
    while (source < end) {
        const auto face = host.call_framed(m, 0x139bc0, {0x70, destination}, sp);
        if (face) host.call_framed(m, 0x139b00, {face, source}, sp);
        source += 0x70U;
        destination += 0x70U;
        w32(m, temporary + 4, r32(m, temporary + 4) + 1U);
    }
    host.call_framed(m, 0x139ac0, {temporary, self}, sp);
    host.call_framed(m, 0x139df0, {temporary, 0xffffffffU}, sp);
}

void collision_box_init_statics_001360d0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t capacity,
                                         std::uint32_t stack) {
    const auto sp = stack - 0x40;
    if (const auto held = r32(m, 0x4ea0c0)) {
        host.call_framed(m, 0x139920, {held, capacity}, sp);  // an existing vector is only grown
        return;
    }
    std::uint32_t self;
    {
        NativeObjectHeapGuard guard(m, host);
        self = host.call_framed(m, 0x36b180, {0, 0x10, 0x49aee0, 0xae6}, sp);
    }
    if (self) {
        w32(m, sp + 0x3c, capacity);
        host.call_framed(m, 0x1361e0, {self}, sp);
        const auto count = host.call_framed(m, 0x1361d0, {sp + 0x3c}, sp);
        host.call_framed(m, 0x1361c0, {self, count}, sp);
        w8(m, self + 0xc, 1);
    }
    w32(m, 0x4ea0c0, self);  // published even when the allocation returned null
}

void collision_box_uninit_statics_00135020(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t stack) {
    const auto held = r32(m, 0x4ea0c0);
    if (!held) return;
    const auto sp = stack - 0x30;
    heap_enter(m, host);
    host.call_framed(m, 0x139df0, {held, 0}, sp);
    host.call_framed(m, 0x36b130, {0, held, 0x49aef0, 0xaf2}, sp);
    if (r8(m, kIntcInstalled)) host.call_framed(m, 0x10dca8, {9}, sp);
    w32(m, 0x4ea0c0, 0);
    w32(m, kHeapCounter, r32(m, kHeapCounter) - 1);
}

std::uint32_t los_provider_flag_destroy_00134fd0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t self,
                                                 std::uint32_t flags, std::uint32_t stack) {
    if (self && s32(sext16(flags)) > 0) host.call_framed(m, 0x100740, {self}, stack - 0x20);
    return self;
}

std::uint32_t los_provider_destroy_00134e00(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t self,
                                            std::uint32_t flags, std::uint32_t stack) {
    if (self) {
        const auto sp = stack - 0x30;
        w32(m, self, 0x4da2f0);
        w32(m, self, 0x4d9140);
        host.call_framed(m, 0x134fd0, {self + 0x14, 0xffffffffU}, sp);
        host.call_framed(m, 0x134e80, {self + 4, 0xffffffffU}, sp);
        if (s32(sext16(flags)) > 0) host.call_framed(m, 0x100740, {self}, sp);
    }
    return self;
}

void los_request_vector_clear_0013b430(LevelLoadMemory& m, std::uint32_t self) {
    const auto data = r32(m, self + 8);
    auto end = data + r32(m, self + 4) * 0xe0U;
    while (data < end) {
        end -= 0xe0U;
        if (end) w8(m, end + 0x20, 0);
    }
    w32(m, self + 4, 0);
}

void los_request_release_0013a1b0(LevelLoadMemory& m, LevelLoadHost& host,
                                  std::uint32_t allocation, std::uint32_t pool, std::uint32_t destroy,
                                  std::uint32_t file, std::uint32_t line, std::uint32_t stack) {
    NativeObjectHeapGuard guard(m, host);
    if (destroy && allocation) w8(m, allocation + 0x20, 0);
    host.call_framed(m, 0x36b130, {pool, allocation, file, line}, stack - 0x70);
}

std::uint32_t los_request_vector_destroy_0013a130(LevelLoadMemory& m, LevelLoadHost& host,
                                                  std::uint32_t self, std::uint32_t mode,
                                                  std::uint32_t stack) {
    if (self) {
        const auto sp = stack - 0x30;
        host.call_framed(m, 0x13b430, {self}, sp);
        if (const auto data = r32(m, self + 8))
            host.call_framed(m, 0x13a1b0, {data, 0, 0, 0x49ae00, 0x64}, sp);
        if (s32(sext16(mode)) > 0) host.call_framed(m, 0x100740, {self}, sp);
    }
    return self;
}

std::uint32_t los_list_destroy_00135f50(LevelLoadMemory& m, LevelLoadHost& host,
                                        std::uint32_t self, std::uint32_t mode, std::uint32_t stack) {
    return destroy_pointer_list_wrapper(m, host, self, mode, stack, 0x135c90);
}

std::uint32_t los_vector_destroy_00135fb0(LevelLoadMemory& m, LevelLoadHost& host,
                                          std::uint32_t self, std::uint32_t mode, std::uint32_t stack) {
    return destroy_pointer_list_wrapper(m, host, self, mode, stack, 0x13a130);
}

std::uint32_t los_manager_destroy_00135ad0(LevelLoadMemory& m, LevelLoadHost& host,
                                           std::uint32_t self, std::uint32_t mode, std::uint32_t stack) {
    if (self) {
        const auto sp = stack - 0x30;
        w32(m, self, 0x4d90a0);
        if (const auto list = self + 0x3c) host.call_framed(m, 0x135b90, {list, 0}, sp);
        if (const auto list = self + 0x30) host.call_framed(m, 0x135b90, {list, 0}, sp);
        if (const auto vector = self + 0x20) host.call_framed(m, 0x13a130, {vector, 0}, sp);
        host.call_framed(m, 0x3cb330, {self, 0}, sp);
        if (s32(sext16(mode)) > 0) host.call_framed(m, 0x100740, {self}, sp);
    }
    return self;
}

std::uint32_t los_system_destroy_001384e0(LevelLoadMemory& m, LevelLoadHost& host,
                                          std::uint32_t self, std::uint32_t mode, std::uint32_t stack) {
    if (self) {
        const auto sp = stack - 0x30;
        w32(m, self, 0x4d9100);
        w32(m, self, 0x4d90a0);
        host.call_framed(m, 0x135f50, {self + 0x3c, 0xffffffffU}, sp);
        host.call_framed(m, 0x135f50, {self + 0x30, 0xffffffffU}, sp);
        host.call_framed(m, 0x135fb0, {self + 0x20, 0xffffffffU}, sp);
        host.call_framed(m, 0x3cb330, {self, 0}, sp);
        if (s32(sext16(mode)) > 0) host.call_framed(m, 0x100740, {self}, sp);
    }
    return self;
}

std::uint32_t path_system_destroy_0015d170(LevelLoadMemory& m, LevelLoadHost& host,
                                            std::uint32_t self, std::uint32_t mode, std::uint32_t stack) {
    if (self) {
        const auto sp = stack - 0x30;
        w32(m, self, 0x4d96c0);
        if (const auto list = self + 0x2c) host.call_framed(m, 0x15d200, {list, 0}, sp);
        if (const auto list = self + 0x20) host.call_framed(m, 0x15d200, {list, 0}, sp);
        host.call_framed(m, 0x3cb330, {self, 0}, sp);
        if (static_cast<std::int16_t>(mode) > 0) host.call_framed(m, 0x100740, {self}, sp);
    }
    return self;
}

std::uint32_t path_system_construct_00164620(LevelLoadMemory& m, LevelLoadHost& host,
                                              std::uint32_t self, std::uint32_t stack) {
    const auto sp = stack - 0x20;
    host.call_framed(m, 0x3cb4b0, {self, 0x4ed9b0}, sp);
    w32(m, self, 0x4d96c0);
    host.call_framed(m, 0x139070, {self + 0x20}, sp);
    host.call_framed(m, 0x139070, {self + 0x2c}, sp);
    return self;
}

void path_system_init_001644b0(LevelLoadMemory& m, LevelLoadHost& host,
                                std::uint32_t self, std::uint32_t stack) {
    const auto sp = stack - 0x70, list = self + 0x2c;
    w32(m, sp + 0x5c, list + 4);
    w32(m, sp + 0x60, r32(m, list + 8));
    host.call_framed(m, 0x138c60, {sp + 0x64, list, sp + 0x60, sp + 0x5c}, sp);
    std::uint32_t pool;
    heap_enter(m, host);
    try {
        pool = host.call_framed(m, 0x36b180, {0, 0x6100, 0x49c1b8, 0x28}, sp);
    } catch (...) {
        heap_leave(m, host);
        throw;
    }
    heap_leave(m, host);
    w32(m, self + 0x38, pool);
    w32(m, sp + 0x6c, r32(m, self + 0x38));
    for (std::uint32_t i = 0; i < 16; ++i) {
        const auto slot = self + 0x3c + i * 4;
        w32(m, slot, r32(m, sp + 0x6c));
        const auto request = r32(m, slot);
        w32(m, request, 0);
        w32(m, sp + 0x58, 0xffffffffU);
        w32(m, request + 4, r32(m, sp + 0x58));
        host.call_framed(m, 0x164150, {list, sp + 0x6c}, sp);
        w32(m, sp + 0x6c, r32(m, sp + 0x6c) + 0x610);
    }
    w8(m, 0x4ed9d0, 0);
    for (const auto address : {0x4ed9c0U, 0x4ed9c4U, 0x4ed9c8U, 0x4ed9ccU})
        w32(m, address, 0xffffffffU);
    w32(m, 0x4ea798, 0);
}

void path_system_clear_00164330(LevelLoadMemory& m, LevelLoadHost& host,
                                 std::uint32_t self, std::uint32_t stack) {
    const auto sp = stack - 0x50;
    host.call_framed(m, 0x163c50, {self, 0}, sp);
    const auto pool = r32(m, self + 0x38);
    heap_enter(m, host);
    try {
        host.call_framed(m, 0x36b130, {0, pool, 0x49c1b8, 0x41}, sp);
    } catch (...) {
        heap_leave(m, host);
        throw;
    }
    heap_leave(m, host);
    const auto list = self + 0x2c;
    w32(m, sp + 0x40, list + 4);
    w32(m, sp + 0x44, r32(m, list + 8));
    host.call_framed(m, 0x138c60, {sp + 0x48, list, sp + 0x44, sp + 0x40}, sp);
    if (const auto vector = r32(m, 0x4ee118)) {
        heap_enter(m, host);
        try {
            host.call_framed(m, 0x164850, {vector, 0}, sp);
            host.call_framed(m, 0x36b130, {0, vector, 0x49c1b8, 0xb2e}, sp);
        } catch (...) {
            heap_leave(m, host);
            throw;
        }
        heap_leave(m, host);
        w32(m, 0x4ee118, 0);
    }
}

void path_box_vector_clear_001651f0(LevelLoadMemory& m, std::uint32_t self) {
    w32(m, self + 4, 0);
}

std::uint32_t path_box_vector_destroy_00164850(LevelLoadMemory& m, LevelLoadHost& host,
                                               std::uint32_t self, std::uint32_t mode, std::uint32_t stack) {
    if (self) {
        const auto sp = stack - 0x50;
        host.call_framed(m, 0x1651f0, {self}, sp);
        if (const auto buffer = r32(m, self + 8)) {
            heap_enter(m, host);
            try {
                host.call_framed(m, 0x36b130, {0, buffer, 0x49c240, 0x64}, sp);
            } catch (...) {
                heap_leave(m, host);
                throw;
            }
            heap_leave(m, host);
        }
        if (static_cast<std::int16_t>(mode) > 0) host.call_framed(m, 0x100740, {self}, sp);
    }
    return self;
}

void npc_route_request_recycle_001642b0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t self,
                                        std::uint32_t request, std::uint32_t stack) {
    const auto sp = stack - 0x20;
    w32(m, sp + 0x1c, request);
    host.call_framed(m, 0x164150, {self + 0x2c, sp + 0x1c}, sp);
}

void npc_active_list_remove_0015ad70(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t actor,
                                      std::uint32_t stack) {
    constexpr std::uint32_t list = 0x4ea190;
    if (!r32(m, list + 8)) throw std::runtime_error("0015ad70: unconstructed NPC active list");
    const auto sp = stack - 0x60;
    host.call_framed(m, 0x13b180, {sp + 0x40, list}, sp);
    host.call_framed(m, 0x14abc0, {sp + 0x50, sp + 0x40}, sp);
    w32(m, sp + 0x5c, r32(m, sp + 0x50));
    for (;;) {
        host.call_framed(m, 0x14ab80, {sp + 0x34, list}, sp);
        host.call_framed(m, 0x14ab70, {sp + 0x54, sp + 0x34}, sp);
        const auto node = r32(m, sp + 0x5c);
        if (node == r32(m, sp + 0x54)) break;
        const auto handle = r32(m, node + 8), owner = r32(m, handle);
        const auto resolved = owner && r32(m, owner + 0xc) != r32(m, handle + 4) ? 0U : owner;
        if (resolved == actor) {
            heap_enter(m, host);
            try {
                host.call_framed(m, 0x36b130, {0, handle, 0x49b670, 0x128}, sp);
            } catch (...) {
                heap_leave(m, host);
                throw;
            }
            heap_leave(m, host);
            host.call_framed(m, 0x15af40, {sp + 0x44, sp + 0x5c}, sp);
            host.call_framed(m, 0x15af30, {sp + 0x38, sp + 0x44}, sp);
            host.call_framed(m, 0x138da0, {sp + 0x3c, list, sp + 0x38}, sp);
            host.call_framed(m, 0x14abc0, {sp + 0x48, sp + 0x3c}, sp);
            w32(m, sp + 0x58, r32(m, sp + 0x48));
            w32(m, sp + 0x5c, r32(m, sp + 0x58));
        } else {
            w32(m, sp + 0x5c, r32(m, node + 4));
        }
    }
}

void npc_route_requests_clear_00163c50(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t self,
                                       std::uint32_t actor, std::uint32_t stack) {
    if (!r32(m, self + 0x28))
        throw std::runtime_error("NPC route cleanup: request list is not initialized");
    const auto sp = stack - 0x90, list = self + 0x20;
    const auto call = [&](std::uint32_t fn, std::initializer_list<std::uint32_t> args) {
        return host.call_framed(m, fn, args, sp);
    };
    call(0x15f770, {sp + 0x74, list});
    call(0x15f760, {sp + 0x88, sp + 0x74});
    const auto first = r32(m, sp + 0x88);
    for (;;) {
        call(0x15f770, {sp + 0x70, list});
        call(0x15f760, {sp + 0x80, sp + 0x70});
        w32(m, sp + 0x84, r32(m, sp + 0x80));
        w32(m, sp + 0x8c, r32(m, sp + 0x84));
        for (;;) {
            call(0x15f750, {sp + 0x6c, list});
            call(0x15f760, {sp + 0x7c, sp + 0x6c});
            const auto node = r32(m, sp + 0x8c);
            if (node == r32(m, sp + 0x7c)) return;
            if (actor) {
                const auto request = r32(m, node + 8);
                const auto owner = request ? r32(m, request) : 0;
                if (!owner || r32(m, owner + 0xc) != r32(m, request + 4))
                    throw std::runtime_error("NPC route cleanup: queued request has an unresolved actor");
                if (r32(m, owner + 0xc) != r32(m, actor + 0xc)) {
                    w32(m, sp + 0x8c, r32(m, node + 4));
                    continue;
                }
            }
            if (node == first && r8(m, 0x4ed9d0) == 1) w8(m, 0x4ed9d0, 2);
            call(0x1642b0, {self, r32(m, node + 8)});
            w8(m, sp + 0x60, r8(m, sp + 0x68));
            w32(m, sp + 0x64, node + 8);
            call(0x138ab0, {list, r32(m, sp + 0x64)});
            break;
        }
    }
}

void npc_awareness_clear_0016dc60(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t self,
                                  std::uint32_t stack) {
    const auto sp = stack - 0x60, list = self + 0x30;
    host.call(m, 0x16bba0, {sp + 0x40, list});
    host.call(m, 0x16bb90, {sp + 0x58, sp + 0x40});
    auto node = r32(m, sp + 0x58);
    for (;;) {
        host.call(m, 0x16bb80, {sp + 0x3c, list});
        host.call(m, 0x16bb90, {sp + 0x54, sp + 0x3c});
        if (node == r32(m, sp + 0x54)) break;
        const auto value = r32(m, node + 8);
        heap_enter(m, host);
        try {
            host.call(m, 0x36b130, {0, value, 0x49c650, 0x235});
        } catch (...) {
            heap_leave(m, host);
            throw;
        }
        heap_leave(m, host);
        node = r32(m, node + 4);
    }
    w32(m, sp + 0x44, list + 4);
    w32(m, sp + 0x48, r32(m, list + 8));
    host.call(m, 0x138c60, {sp + 0x4c, list, sp + 0x48, sp + 0x44});
}

std::uint32_t npc_awareness_destroy_0016dfd0(LevelLoadMemory& m, LevelLoadHost& host,
                                             std::uint32_t self, std::uint32_t mode) {
    if (!self) return 0;
    host.call(m, 0x16dc60, {self});
    if (const auto list = self + 0x30) host.call(m, 0x16e040, {list, 0});
    if (s32(sext16(mode)) > 0) host.call(m, 0x100740, {self});
    return self;
}

std::uint32_t npc_path_construct_00161840(LevelLoadMemory& m, std::uint32_t self, std::uint32_t owner,
                                          std::uint32_t capacity, std::uint32_t hold) {
    w32(m, self + 0x4c, hold);
    w32(m, self + 0x70, owner);
    w32(m, self + 0x78, capacity);
    w32(m, self + 0x74, 0);
    for (const auto offset : {0x5cU, 0x50U, 0x54U, 0x58U}) w32(m, self + offset, 0xffffffffU);
    w8(m, self + 0x60, (r8(m, self + 0x60) & 0x80U) | 0x78U);
    for (unsigned i = 0; i < 4; ++i) w32(m, self + 0x10 + i * 4, 0);
    return self;
}

namespace {
void npc_route_release_ids(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t self) {
    const auto count = r32(m, self + 0x28);
    if (s32(count) > 0) {
        const auto ids = r32(m, self + 0x20);
        w32(m, self + 0x14, r32(m, ids + (count - 1) * 4));
        w32(m, self + 0x18, r32(m, ids));
    } else {
        w32(m, self + 0x14, 0xffffffffU);
    }
    if (const auto ids = r32(m, self + 0x20)) {
        heap_enter(m, host);
        try {
            host.call(m, 0x36b130, {0, ids, 0x49c1b8, 0x508});
        } catch (...) {
            heap_leave(m, host);
            throw;
        }
        heap_leave(m, host);
        w32(m, self + 0x20, 0);
        w32(m, self + 0x28, 0);
    }
}
}  // namespace

void npc_path_deactivate_00160e60(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t self) {
    if (const auto route = r32(m, self + 0x74)) npc_route_release_ids(m, host, route);
}

std::uint32_t npc_route_destroy_00161720(LevelLoadMemory& m, LevelLoadHost& host,
                                          std::uint32_t self, std::uint32_t mode) {
    if (!self) return 0;
    npc_route_release_ids(m, host, self);
    if (s32(sext16(mode)) > 0) host.call(m, 0x100740, {self});
    return self;
}

std::uint32_t npc_path_destroy_00161680(LevelLoadMemory& m, LevelLoadHost& host,
                                         std::uint32_t self, std::uint32_t mode, std::uint32_t stack) {
    if (!self) return 0;
    if (const auto route = r32(m, self + 0x74)) {
        const auto guard = stack - 4;
        host.call(m, 0x136da0, {guard});
        try {
            host.call(m, 0x161720, {route, 0xffffffffU});
            host.call(m, 0x36b130, {0, route, 0x49c1b8, 0x542});
        } catch (...) {
            host.call(m, 0x12f530, {guard, 0xffffffffU});
            throw;
        }
        host.call(m, 0x12f530, {guard, 0xffffffffU});
        // The containing NPC clears +1b0; this destructor retains its own +74.
    }
    if (s32(sext16(mode)) > 0) host.call(m, 0x100740, {self});
    return self;
}

std::uint32_t remote_controller_team_002d7c80(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t self) {
    const auto network = r8(m, dme::kNetworkGame);
    const auto owner = r32(m, self + 0x30);
    if (!network) return 0;
    const auto controller = r32(m, owner + 0x58);
    if (!controller || !host.call(m, r32(m, r32(m, controller) + 0x54), {controller}))
        return 0xffffffffU;
    return ((r32(m, owner + 0xc) & 0x7f000000U) >> 24) - 1U;
}

std::uint32_t remote_controller_destroy_002d8570(LevelLoadMemory& m, LevelLoadHost& host,
                                                std::uint32_t self, std::uint32_t mode) {
    if (!self) return self;
    w32(m, self, 0x4de530);
    host.call(m, 0x2301e0, {self, 0});
    if (s32(sext16(mode)) > 0) host.call(m, 0x100740, {self});
    return self;
}

// ---- cNetHuman, the team data and the GenInfo object's class callbacks (checkpoint 132ln5h) ------------------
namespace {
constexpr std::uint32_t kHumanCreated = 0x51f080, kHumanCount = 0x51f088, kHumanClass = 0x51f078;

// The controller type (virtual +0x88 & 0xff) of the character's controller +0x58: 4 (the remote human's) or 2.
std::uint32_t controller_type(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t controller) {
    return host.call(m, r32(m, r32(m, controller) + 0x88), {controller}) & 0xffU;
}
}  // namespace

void net_human_link_block_00316980(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t data, std::uint32_t character) {
    const auto controller = r32(m, character + 0x58);
    if (!controller) return;
    const auto type = controller_type(m, host, controller);
    if (type == 4) w32(m, r32(m, character + 0x58) + 0x44, data);
    else if (type == 2) w32(m, r32(m, character + 0x58) + 0x1e0, data);
}

void net_human_link_counters_002c4ea0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t counters,
                                      std::uint32_t character) {
    const auto controller = r32(m, character + 0x58);
    if (!controller) return;
    const auto type = controller_type(m, host, controller);
    if (type == 4) w32(m, r32(m, character + 0x58) + 0x48, counters);
    else if (type == 2) w32(m, r32(m, character + 0x58) + 0x1e4, counters);
}

void net_record_init_00316a00(LevelLoadMemory& m, std::uint32_t p) {
    w32(m, p + 8, 0xffffffffU);
    w8(m, p, 0);
    w8(m, p + 1, 0);
    w32(m, p + 4, 0xffffffffU);
    w32(m, p + 8, 0xffffffffU);
    w8(m, p + 0xc, 0xff);
    w32(m, p + 0x10, 0);
    w32(m, p + 0x14, 0);
    w32(m, p + 0x18, 0);
}

std::uint32_t net_record_release_00316a30(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t p, std::uint32_t mode) {
    if (p && static_cast<std::int16_t>(mode & 0xffffU) > 0) host.call(m, 0x100740, {p, mode});
    return p;
}

std::uint32_t net_map_field_001bb080(const LevelLoadMemory& m, std::uint32_t id) {
    const auto node = rb_map_find(m, kNetMap, id);
    return node == kNetMap + 4 ? 0U : node + 0x10;
}

std::uint32_t net_map_object_003fbb10(LevelLoadMemory& m, std::uint32_t id) {
    const auto node = rb_map_find(m, kNetMap, id);
    if (node == kNetMap + 4 || !r32(m, node + 0x10)) return 0;
    return node + 0x10;
}

void net_human_create_002d1ff0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t, std::uint32_t id,
                               std::uint32_t stack) {
    const auto sp = stack - 0x90, data = sp + 0x30;
    if (!r8(m, kInLevel)) return;
    // PORT-ONLY: the original leaves the block's other bytes (+2, +0xd, +0x1e, +0x23..+0x27, +0x2a, +0x34..,
    // +0x44.., +0x51..) as its frame held them and 002eaf28 copies all 0x58; the port zeroes them.
    for (std::uint32_t k = 0; k < 0x58; k += 4) w32(m, data + k, 0);
    w16(m, sp + 0x60, 4);
    w32(m, sp + 0x34, 0xffffffffU);
    w32(m, sp + 0x68, 0x447a0000U);  // 1000.0f
    w32(m, sp + 0x38, 0xffffffffU);
    w8(m, sp + 0x3c, 0xff);
    w8(m, sp + 0x30, 0);
    w8(m, sp + 0x31, 0);
    w32(m, sp + 0x40, 0);
    w32(m, sp + 0x44, 0);
    w32(m, sp + 0x48, 0);
    w8(m, sp + 0x58, 0);
    w8(m, sp + 0x62, 0);
    w8(m, sp + 0x63, 0);
    w32(m, sp + 0x6c, 0);
    w32(m, sp + 0x70, 0);
    w8(m, sp + 0x80, 0);
    w16(m, sp + 0x52, 0);
    w8(m, sp + 0x51, 0);
    w16(m, sp + 0x4c, 0);
    w8(m, sp + 0x50, 0);
    host.call(m, 0x316a00, {data});
    w32(m, sp + 0x5c, id);
    w8(m, sp + 0x59, 1);
    const auto cls = r32(m, kHumanClass);
    w32(m, sp, 0x4ad588);  // "cNetHuman" (sd: the upper word is 0)
    w32(m, sp + 4, 0);
    w32(m, sp + 8, cls);   // lw then sd: sign-extended
    w32(m, sp + 0xc, (cls & 0x80000000U) ? 0xffffffffU : 0U);
    if (!host.call_framed(m, 0x2eaf28, {sp + 0x8c, 2, 4, 0, 0, 0, 0, data}, sp)) {
        const auto handle = r32(m, sp + 0x8c);
        w8(m, kHumanCreated, 1);
        host.call(m, 0x2ec3c8, {handle});
        w32(m, kHumanCount, r32(m, kHumanCount) + 1);
    }
    host.call(m, 0x316a30, {data, 0});
}

void net_human_owner_002d1dc0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t, std::uint32_t handle,
                              std::uint32_t mode, std::uint32_t stack) {
    const auto sp = stack - 0x50;
    busy_enter(m);
    if (!host.call(m, 0x2eb650, {sp + 0x48, handle})) {
        const auto data = r32(m, r32(m, sp + 0x48) + 0x1c);
        if (mode == 0xfffffffeU) {
            const auto local = local_slot(m, host, r8(m, kNetworkGame), r32(m, kWorld));
            if (r32(m, r32(m, sp + 0x48) + 4) == local && r8(m, kHumanCreated)) {
                w32(m, data + 0x24, handle);
                w8(m, data + 0x28, 1);
                if (r8(m, data + 0x29)) {
                    w32(m, sp + 0x44, r32(m, data + 0x2c));
                    if (const auto character = host.call(m, 0x40c540, {sp + 0x44})) {
                        host.call(m, 0x2c4ea0, {data + 0x1c, character});
                        host.call(m, 0x316980, {data, character});
                        w32(m, character + 0x3584, data);
                    }
                    w8(m, kHumanCreated, 0);
                    w8(m, data + 0x29, 0);
                }
            }
        }
    }
    w8(m, kBusy, 0);
}

void net_human_created_002d1f00(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t master, std::uint32_t handle,
                                std::uint32_t stack) {
    const auto sp = stack - 0x50;
    busy_enter(m);
    if (!host.call(m, 0x2eb650, {sp + 0x48, handle})) {
        const auto data = r32(m, r32(m, sp + 0x48) + 0x1c);
        w8(m, data + 0x29, 0);
        w8(m, data + 0x28, 0);
        w32(m, data + 0x24, handle);
        w32(m, sp + 0x44, r32(m, data + 0x2c));
        if (const auto character = host.call(m, 0x40c540, {sp + 0x44})) {
            host.call(m, 0x2c4ea0, {data + 0x1c, character});
            host.call(m, 0x316980, {data, character});
            w32(m, character + 0x3584, data);
        } else if (const auto slot = host.call(m, 0x3fbb10, {r32(m, data + 0x2c)})) {
            w32(m, slot + 0x10, data);
        } else {
            w32(m, host.call(m, 0x3fb650, {r32(m, data + 0x2c), master, 0}) + 0x10, data);
        }
    }
    w8(m, kBusy, 0);
}

void net_human_removed_002d1d50(LevelLoadMemory& m) {
    busy_enter(m);
    w8(m, kBusy, 0);
}

void net_human_send_002d1d80(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t data) {
    if (r8(m, data + 0x28)) return;
    if (!host.call(m, 0x2ec3c8, {r32(m, data + 0x24)})) w8(m, data + 0x28, 1);
}

bool net_human_owned_002d2210(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t data, std::uint32_t stack) {
    const auto sp = stack - 0x40;
    bool owner = false;
    if (!host.call(m, 0x2eb650, {sp + 0x3c, r32(m, data + 0x24)}) && r32(m, sp + 0x3c)) {
        const auto local = local_slot(m, host, r8(m, kNetworkGame), r32(m, kWorld));
        const auto who = r32(m, r32(m, sp + 0x3c) + 4);
        owner = who == local || (who == 0xffffffffU && host_or_solo(m));
    }
    return owner;
}

void net_human_release_002d2110(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t data, std::uint32_t stack) {
    if (net_human_owned_002d2210(m, host, data, stack) &&
        !host.call(m, 0x2ec460, {r32(m, data + 0x24)})) w8(m, data + 0x28, 0);
}

namespace {
constexpr std::uint32_t kTeamData = 0x4ee620, kTeamDataNet = 0x4ee628;

void heap_free(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t block, std::uint32_t file, std::uint32_t line) {
    heap_enter(m, host);
    host.call(m, 0x36b130, {0, block, file, line});
    heap_leave(m, host);
}
}  // namespace

void team_data_created_0016a580(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t handle, std::uint32_t stack) {
    const auto sp = stack - 0x40;
    busy_enter(m);
    if (!host.call(m, 0x2eb650, {sp + 0x38, handle})) {
        const auto data = r32(m, r32(m, sp + 0x38) + 0x1c);
        if (const auto old = r32(m, kTeamData); old && !r8(m, kTeamDataNet)) heap_free(m, host, old, 0x49c800, 0x1fe);
        w32(m, kTeamData, data);
        w8(m, kTeamDataNet, 1);
    }
    w8(m, kBusy, 0);
}

void team_data_owner_0016a550(LevelLoadMemory& m) {
    busy_enter(m);
    w8(m, kBusy, 0);
}

void team_data_removed_0016a450(LevelLoadMemory& m, LevelLoadHost& host) {
    busy_enter(m);
    if (const auto old = r32(m, kTeamData); old && !r8(m, kTeamDataNet)) heap_free(m, host, old, 0x49c650, 0x6fe);
    w32(m, kTeamData, 0);
    w8(m, kTeamDataNet, 0);
    w8(m, 0x48a100, 1);
    w8(m, kBusy, 0);
}

void geninfo_created_00439560(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t handle, std::uint32_t stack) {
    const auto sp = stack - 0x40;
    busy_enter(m);
    if (!host.call(m, 0x2eb650, {sp + 0x38, handle})) {
        if (const auto old = r32(m, kGenInfoBlock)) heap_free(m, host, old, kGenInfoSource, 0x234);
        w32(m, kGenInfoBlock, r32(m, r32(m, sp + 0x38) + 0x1c));
        w8(m, kGenInfoCreated, 1);
        w32(m, kGenInfoHandle, handle);
    }
    w8(m, kBusy, 0);
}

void geninfo_removed_00438c20(LevelLoadMemory& m) {
    w32(m, kGenInfoBlock, 0);
    w8(m, kGenInfoCreated, 0);
}

namespace {
// GenInfoObject.cc's queues: two std::lists of 8-byte entry copies (+0 count, +4 the header: +0 prev, +4 next;
// 0xc-byte nodes: +0 prev, +4 next, +8 the copy) and a map keyed by the copy's address (unsigned; 0x14-byte
// nodes: +0xc the copy, +0x10 a byte; +4 the root, +0xc the leftmost).
constexpr std::uint32_t kGenInfoAdds = 0x5838b8, kGenInfoOwners = 0x5838d8, kGenInfoInterest = 0x583900;
constexpr std::uint32_t kGenInfoEntries = 0x37;

// The inline lookup of 00439c70 / 004398e0 / ...: the key is read, then the block; no block, no entry.
std::uint32_t geninfo_find(const LevelLoadMemory& m, std::uint32_t keyp) {
    const auto key = r32(m, keyp);
    const auto block = r32(m, kGenInfoBlock);
    if (!block) return 0;
    for (std::uint32_t i = 0; i < kGenInfoEntries; ++i)
        if (r32(m, block + 8 * i) == key) return block + 8 * i;
    return 0;
}
// The drains' lookup in their block argument (no null test) and the first free entry (key -1).
std::uint32_t geninfo_find_in(const LevelLoadMemory& m, std::uint32_t block, std::uint32_t key) {
    for (std::uint32_t i = 0; i < kGenInfoEntries; ++i)
        if (r32(m, block + 8 * i) == key) return block + 8 * i;
    return 0;
}
std::uint32_t geninfo_free_entry(const LevelLoadMemory& m, std::uint32_t block) {
    for (std::uint32_t i = 0; i < kGenInfoEntries; ++i)
        if (r32(m, block + 8 * i) == 0xffffffffU) return block + 8 * i;
    return 0;
}
void geninfo_set_low(LevelLoadMemory& m, std::uint32_t entry, std::uint32_t low) {
    w8(m, entry + 4, (r8(m, entry + 4) & 0xf0U) | (low & 0xfU));
}
// The interest mask (the high nibble) with the bit set / cleared.
void geninfo_set_mask_bit(LevelLoadMemory& m, std::uint32_t entry, std::uint32_t bit) {
    const auto b = r8(m, entry + 4);
    w8(m, entry + 4, (b & 0x0fU) | ((((b >> 4) | (bit & 0xffU)) & 0xfU) << 4));
}
void geninfo_clear_mask_bit(LevelLoadMemory& m, std::uint32_t entry, std::uint32_t bit) {
    const auto b = r8(m, entry + 4);
    w8(m, entry + 4, (b & 0x0fU) | ((((b >> 4) & (~bit & 0xffU)) & 0xfU) << 4));
}
std::uint32_t local_bit(LevelLoadMemory& m, LevelLoadHost& host) {
    return 1U << (local_slot(m, host, r8(m, kNetworkGame), r32(m, kWorld)) & 31U);
}

// A new 8-byte copy {key, low nibble, high nibble 0} (0036b180 under the guard; the fields only when allocated).
std::uint32_t geninfo_new_copy(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t keyp, std::uint32_t low,
                               std::uint32_t line) {
    heap_enter(m, host);
    const auto copy = host.call(m, 0x36b180, {0, 8, kGenInfoSource, line});
    heap_leave(m, host);
    if (copy) {
        w32(m, copy, r32(m, keyp));
        w8(m, copy + 4, low & 0xfU);
    }
    return copy;
}

// 00439c40 -> 00138ea0: push_back (a 0xc-byte node, "list.hh"-style allocator 0x0049ae70 line 0x5c).
void geninfo_list_push(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t list, std::uint32_t data) {
    heap_enter(m, host);
    const auto node = host.call(m, 0x36b180, {0, 0xc, 0x49ae70, 0x5c});
    heap_leave(m, host);
    if (node + 8 != 0) w32(m, node + 8, data);
    const auto header = list + 4;
    w32(m, r32(m, header) + 4, node);
    w32(m, node, r32(m, header));
    w32(m, header, node);
    w32(m, node + 4, header);
    w32(m, list, r32(m, list) + 1);
}
// 00138da0: erase one node (freed, 0x0049ae80 line 0x64, when nonzero).
void geninfo_list_erase(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t list, std::uint32_t node) {
    erase_pointer_list_node(m, host, list, node);
}
// 00138c60(out, list, &first, &last): unlink [first, last), then free each node (when nonzero), count - 1 each.
void geninfo_list_erase_range(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t list, std::uint32_t first,
                              std::uint32_t last) {
    if (first == last) return;
    const auto last_prev = r32(m, last);
    w32(m, r32(m, first) + 4, r32(m, last_prev + 4));
    w32(m, r32(m, last_prev + 4), r32(m, first));
    for (auto node = first; node != last;) {
        const auto next = r32(m, node + 4);
        if (node) heap_free(m, host, node, 0x49ae80, 0x64);
        w32(m, list, r32(m, list) - 1);
        node = next;
    }
}

// 0043b340 -> 0043b6f0: insert {copy, byte} unless the copy's address is already a key (unsigned compares). NPCInfo's
// twin 00436dd0 -> 00437180 is the same code with the node allocated under 0x004bfd00 (checkpoint 132ln5h13).
void geninfo_map_insert(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t map, std::uint32_t copy,
                        std::uint32_t byte, std::uint32_t source = 0x4bfda0) {
    bool left = true, leftmost = true;
    std::uint32_t parent = map + 4, last_right = 0;
    for (auto n = r32(m, map + 4); n;) {
        parent = n;
        if (copy < r32(m, n + 0xc)) {
            n = r32(m, n);
            left = true;
        } else {
            last_right = n;
            n = r32(m, n + 4);
            left = leftmost = false;
        }
    }
    if (last_right && !(r32(m, last_right + 0xc) < copy)) return;
    if (r32(m, map) == 0xffffffffU)
        throw std::runtime_error(source == 0x4bfda0
                                     ? "0043b6f0: the GenInfo interest map's length_error (00121b60) is not ported"
                                     : "00437180: the NPC alive map's length_error (00121b60) is not ported");
    heap_enter(m, host);
    const auto node = host.call(m, 0x36b180, {0, 0x14, source, 0x5c});
    heap_leave(m, host);
    if (node + 0xc != 0) {
        w32(m, node + 0xc, copy);
        w8(m, node + 0x10, byte);
    }
    w32(m, node + 4, 0);
    w32(m, node, 0);
    w32(m, node + 8, parent | (r32(m, node + 8) & 1));
    w32(m, parent + (left ? 0 : 4), node);
    w32(m, map, r32(m, map) + 1);
    net_map_rebalance(m, node, r32(m, map + 4));
    if (leftmost) w32(m, map + 0xc, node);
}
// 0043b410 / 00436c50: both info maps free their nodes left, right, root;
// NPCInfo's allocator source is 004bfd10 rather than GenInfo's 004bfdb0.
void info_map_free_subtree(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t node, std::uint32_t source) {
    if (const auto left = r32(m, node)) info_map_free_subtree(m, host, left, source);
    if (const auto right = r32(m, node + 4)) info_map_free_subtree(m, host, right, source);
    heap_free(m, host, node, source, 0x64);
}
// 0043b1c0 / 00436c50: with a root, every node is freed and the map emptied.
void info_map_clear(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t map, std::uint32_t source) {
    const auto root = r32(m, map + 4);
    if (!root) return;
    info_map_free_subtree(m, host, root, source);
    w32(m, map, 0);
    w32(m, map + 4, 0);
    w32(m, map + 0xc, map + 4);
}

// The queue's send in 004398e0 / 00439d00 / 0043a030 / 0043a420: 002eb650 (result untested) and, with the object
// owned locally (the local slot read twice), 00439390(local, handle, -2) with the caller's $s2.
void geninfo_queue_send(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t out, std::uint32_t s2) {
    host.call(m, 0x2eb650, {out, r32(m, kGenInfoHandle)});
    const auto local = local_slot(m, host, r8(m, kNetworkGame), r32(m, kWorld));
    if (r32(m, r32(m, out) + 4) != local) return;
    const auto again = local_slot(m, host, r8(m, kNetworkGame), r32(m, kWorld));
    host.call(m, 0x439390, {again, r32(m, kGenInfoHandle), 0xfffffffeU, s2});
}
}  // namespace

std::uint32_t geninfo_owner_00439c70(const LevelLoadMemory& m, std::uint32_t keyp) {
    const auto e = geninfo_find(m, keyp);
    if (!e) return 0xffffffffU;
    const auto owner = r8(m, e + 4) & 0xfU;
    return owner == 0xf ? 0xffffffffU : owner;
}

std::uint32_t geninfo_owned_0043aa40(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t keyp) {
    const auto e = geninfo_find(m, keyp);
    if (!e) return 0;
    const auto local = local_slot(m, host, r8(m, kNetworkGame), r32(m, kWorld));
    return (r8(m, e + 4) & 0xfU) == local ? 1U : 0U;
}

std::uint32_t geninfo_claimed_0043ab20(const LevelLoadMemory& m, std::uint32_t keyp) {
    const auto e = geninfo_find(m, keyp);
    return e && (r8(m, e + 4) & 0xfU) != 0xf ? 1U : 0U;
}

std::uint32_t geninfo_interest_0043aba0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t keyp,
                                        std::uint32_t client) {
    if (s32(client) >= 5) return 0;
    const auto e = geninfo_find(m, keyp);
    if (!e) return 0;
    if (client == 0xffffffffU) client = local_slot(m, host, r8(m, kNetworkGame), r32(m, kWorld));
    return ((r8(m, e + 4) >> 4) & (1U << (client & 31U))) != 0 ? 1U : 0U;
}

void geninfo_add_004398e0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t keyp, std::uint32_t owner,
                          std::uint32_t stack) {
    const auto sp = stack - 0x70;
    const auto key = r32(m, keyp);
    const auto block = r32(m, kGenInfoBlock);
    if (block && geninfo_find_in(m, block, key)) return;
    const auto low = s32(owner) < 0 ? 0xfU : owner;
    if (r8(m, kInLevel)) {
        for (auto n = r32(m, kGenInfoAdds + 8); n != kGenInfoAdds + 4; n = r32(m, n + 4))
            if (r32(m, r32(m, n + 8)) == r32(m, keyp)) return;
        const auto copy = geninfo_new_copy(m, host, keyp, low, 0x1ec);
        geninfo_list_push(m, host, kGenInfoAdds, copy);
        geninfo_queue_send(m, host, sp + 0x58, keyp);
        return;
    }
    // Before the level: the block as read above (not tested for null here).
    for (std::uint32_t i = 0; i < kGenInfoEntries; ++i) {
        const auto e = block + 8 * i;
        if (r32(m, e) != 0xffffffffU) continue;
        w32(m, e, key);
        geninfo_set_low(m, e, low);
        return;
    }
}

void geninfo_set_owner_00439d00(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t keyp, std::uint32_t owner,
                                std::uint32_t stack) {
    const auto sp = stack - 0x80;
    const auto e = geninfo_find(m, keyp);
    if (!e) return;
    const auto low = s32(owner) < 0 ? 0xfU : owner;
    if ((r8(m, e + 4) & 0xfU) == low) return;
    for (auto n = r32(m, kGenInfoOwners + 8); n != kGenInfoOwners + 4; n = r32(m, n + 4)) {
        const auto copy = r32(m, n + 8);
        if (r32(m, copy) != r32(m, keyp)) continue;
        if ((r8(m, copy + 4) & 0xfU) != low) geninfo_set_low(m, copy, owner);
        return;
    }
    const auto copy = geninfo_new_copy(m, host, keyp, low, 0x1bb);
    geninfo_list_push(m, host, kGenInfoOwners, copy);
    geninfo_queue_send(m, host, sp + 0x68, owner);
}

void geninfo_clear_interest_0043a030(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t keyp,
                                     std::uint32_t stack, std::uint32_t s2) {
    const auto sp = stack - 0x60;
    const auto e = geninfo_find(m, keyp);
    if (!e) return;
    if (!((r8(m, e + 4) >> 4) & local_bit(m, host))) return;
    for (auto n = r32(m, kGenInfoInterest + 0xc); n != kGenInfoInterest + 4; n = net_map_next(m, n)) {
        if (r32(m, r32(m, n + 0xc)) != r32(m, keyp)) continue;
        w8(m, n + 0x10, 0);
        return;
    }
    geninfo_clear_mask_bit(m, e, local_bit(m, host));
    const auto copy = geninfo_new_copy(m, host, keyp, 0xf, 0x196);
    geninfo_map_insert(m, host, kGenInfoInterest, copy, 0);  // 0x00497588: false
    geninfo_queue_send(m, host, sp + 0x4c, s2);
}

void geninfo_set_interest_0043a420(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t keyp,
                                   std::uint32_t stack, std::uint32_t s2) {
    const auto sp = stack - 0x60;
    const auto e = geninfo_find(m, keyp);
    if (!e) return;
    if ((r8(m, e + 4) >> 4) & local_bit(m, host)) return;
    for (auto n = r32(m, kGenInfoInterest + 0xc); n != kGenInfoInterest + 4; n = net_map_next(m, n)) {
        if (r32(m, r32(m, n + 0xc)) != r32(m, keyp)) continue;
        w8(m, n + 0x10, 1);
        return;
    }
    geninfo_set_mask_bit(m, e, local_bit(m, host));
    const auto copy = geninfo_new_copy(m, host, keyp, 0xf, 0x173);
    geninfo_map_insert(m, host, kGenInfoInterest, copy, 1);  // 0x00497580: true
    geninfo_queue_send(m, host, sp + 0x4c, s2);
}

void geninfo_apply_owners_00438c40(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t block) {
    for (auto n = r32(m, kGenInfoOwners + 8); n != kGenInfoOwners + 4;) {
        const auto copy = r32(m, n + 8);
        const auto next = r32(m, n + 4);
        if (const auto e = geninfo_find_in(m, block, r32(m, copy))) geninfo_set_low(m, e, r8(m, copy + 4));
        heap_free(m, host, copy, kGenInfoSource, 0x32a);
        geninfo_list_erase(m, host, kGenInfoOwners, n);
        n = next;
    }
}

void geninfo_apply_adds_00438e20(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t block, std::uint32_t s2,
                                 std::uint32_t stack) {
    const auto sp = stack - 0x90;
    for (auto n = r32(m, kGenInfoAdds + 8); n != kGenInfoAdds + 4;) {
        const auto copy = r32(m, n + 8);
        const auto next = r32(m, n + 4);
        if (const auto e = geninfo_find_in(m, block, r32(m, copy))) s2 = e;
        if (!s2) {
            host.call(m, 0x43b190, {sp + 0x8c});
            const auto low = r8(m, copy + 4) & 0xfU;
            const auto key = r32(m, copy);
            if (const auto e = geninfo_free_entry(m, block)) {
                w32(m, e, key);
                geninfo_set_low(m, e, low);
            }
        }
        heap_free(m, host, copy, kGenInfoSource, 0x2fd);
        geninfo_list_erase(m, host, kGenInfoAdds, n);
        n = next;
    }
}

void geninfo_apply_interest_00439030(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t block) {
    std::uint32_t found = 0;  // $s3: kept from an earlier copy when a later key is not in the block
    for (auto n = r32(m, kGenInfoInterest + 0xc); n != kGenInfoInterest + 4;) {
        const auto copy = r32(m, n + 0xc);
        const auto set = r8(m, n + 0x10);
        const auto next = net_map_next(m, n);
        if (const auto e = geninfo_find_in(m, block, r32(m, copy))) found = e;
        if (found) {
            if (set) {
                geninfo_set_mask_bit(m, found, local_bit(m, host));
            } else if ((r8(m, found + 4) >> 4) & local_bit(m, host)) {
                geninfo_clear_mask_bit(m, found, local_bit(m, host));
            }
        }
        heap_free(m, host, copy, kGenInfoSource, 0x2b6);
        rb_map_erase(m, host, kGenInfoInterest, n, 0x4bfdb0);
        n = next;
    }
    info_map_clear(m, host, kGenInfoInterest, 0x4bfdb0);
}

void geninfo_reset_0043ace0(LevelLoadMemory& m, LevelLoadHost& host) {
    if (const auto block = r32(m, kGenInfoBlock); block && !r8(m, kGenInfoCreated))
        heap_free(m, host, block, kGenInfoSource, 0x2b);
    w8(m, kGenInfoCreated, 0);
    w32(m, kGenInfoBlock, 0);
    w32(m, kGenInfoHandle, 0xffffffffU);
    w8(m, 0x583890, 0);
    w32(m, 0x583898, 0);
    w32(m, 0x583910, 0);
    for (const auto [list, line] : {std::pair{kGenInfoAdds, 0x38U}, std::pair{kGenInfoOwners, 0x41U}}) {
        for (auto n = r32(m, list + 8); n != list + 4; n = r32(m, n + 4))
            heap_free(m, host, r32(m, n + 8), kGenInfoSource, line);
        geninfo_list_erase_range(m, host, list, r32(m, list + 8), list + 4);
    }
    for (auto n = r32(m, kGenInfoInterest + 0xc); n != kGenInfoInterest + 4; n = net_map_next(m, n))
        heap_free(m, host, r32(m, n + 0xc), kGenInfoSource, 0x4c);
    info_map_clear(m, host, kGenInfoInterest, 0x4bfdb0);
    for (std::uint32_t client = 0; client < 4; ++client) w8(m, 0x5838a0 + client, 0);
}

void npc_info_created_00433160(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t handle, std::uint32_t stack) {
    const auto sp = stack - 0x60;
    busy_enter(m);
    if (!host.call(m, 0x2eb650, {sp + 0x58, handle})) {
        const auto data = [&] { return r32(m, r32(m, sp + 0x58) + 0x1c); };
        if (!r8(m, kNpcReleased)) {
            const auto old = r32(m, kNpcBlocks);
            w32(m, kNpcBlocks, data());
            w8(m, kNpcCreated, 1);
            w8(m, kNpcReleased, 1);
            const auto host_side = r8(m, kNetworkGame) ? r8(m, kHostRole) : 1U;
            if (!host_side && old) {
                // 00433218..004332d4: retain the joiner's local entry after the
                // replicated block replaces slot 0. The two calls use the same
                // stack key and original owner byte before the old block is freed.
                w32(m, 0x582a68, r32(m, 0x582a68) + 1);
                w32(m, sp + 0x50, r32(m, old));
                host.call(m, 0x435f30, {sp + 0x54, sp + 0x50, r8(m, old + 4)});
                host.call(m, 0x434600, {sp + 0x54, sp + 0x50, r8(m, old + 4)});
                heap_free(m, host, old, kNpcSource, 0x620);
                w32(m, 0x582a68, r32(m, 0x582a68) - 1);
            }
            w32(m, kNpcHandles, handle);
        } else {
            static constexpr std::uint32_t line[5] = {0x620, 0x629, 0x635, 0x640, 0x64a};
            std::uint32_t k = 1;
            while (k < 4 && r8(m, kNpcReleased + 8 * k)) ++k;
            if (const auto old = r32(m, kNpcBlocks + 8 * k)) heap_free(m, host, old, kNpcSource, line[k]);
            w32(m, kNpcBlocks + 8 * k, data());
            w32(m, kNpcHandles + 8 * k, handle);
            if (k < 4) w8(m, kNpcReleased + 8 * k, 1);
        }
    }
    w8(m, kBusy, 0);
}

// ---- NPCInfoObject.cc's queues and the owner's drains (checkpoint 132ln5h12; NET_INLEVEL.md 4.22) ----------------
namespace {
// The queued 0x14-byte entry copies: +0 the NPC's +c, +4..+0xd the entry's bytes, +0x10 the NPC info object's handle.
constexpr std::uint32_t kNpcAdds = 0x582af0, kNpcInterestSet = 0x582ab0, kNpcInterestClear = 0x582ad0;
constexpr std::uint32_t kNpcOwners = 0x582b10, kNpcOwnerChanges = 0x582b30, kNpcAlive = 0x582b50;
constexpr std::uint32_t kNpcEntries = 0x1d;

// The drains' inline lookup in their block argument (no null test): the first entry with the copy's +0.
std::uint32_t npc_entry_in(const LevelLoadMemory& m, std::uint32_t data, std::uint32_t id) {
    for (std::uint32_t i = 0; i < kNpcEntries; ++i)
        if (r32(m, data + 16 * i) == id) return data + 16 * i;
    return 0;
}
std::uint32_t local_of(LevelLoadMemory& m, LevelLoadHost& host) {
    return local_slot(m, host, r8(m, kNetworkGame), r32(m, kWorld));
}
// The common drain over a queue: each copy with the handle (+0x10) applied to its entry (when found), freed and
// erased (found or not); `next` is read before the body.
template <class Apply>
void npc_drain(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t list, std::uint32_t data, std::uint32_t handle,
               std::uint32_t line, Apply apply) {
    for (auto node = r32(m, list + 8); node != list + 4;) {
        const auto copy = r32(m, node + 8);
        const auto next = r32(m, node + 4);
        if (r32(m, copy + 0x10) == handle) {
            if (const auto entry = npc_entry_in(m, data, r32(m, copy))) apply(entry, copy);
            heap_free(m, host, copy, kNpcSource, line);
            geninfo_list_erase(m, host, list, node);
        }
        node = next;
    }
}
}  // namespace

void npc_info_drain_adds_00432b10(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t data, std::uint32_t stack) {
    const auto sp = stack - 0x80;
    for (auto node = r32(m, kNpcAdds + 8); node != kNpcAdds + 4;) {
        const auto copy = r32(m, node + 8);
        const auto next = r32(m, node + 4);
        w32(m, sp + 0x7c, r32(m, copy));
        if (!host.call(m, 0x4361c0, {sp + 0x7c, 0})) {
            if (const auto entry = npc_entry_in(m, data, 0xffffffffU)) {
                w32(m, entry, r32(m, copy));
                for (std::uint32_t b = 4; b < 0xa; ++b) w8(m, entry + b, r8(m, copy + b));
                heap_free(m, host, copy, kNpcSource, 0x6ec);
                geninfo_list_erase(m, host, kNpcAdds, node);
            }
        }
        node = next;
    }
}

void npc_info_drain_interest_set_00432f50(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t data,
                                          std::uint32_t handle) {
    npc_drain(m, host, kNpcInterestSet, data, handle, 0x683,
              [&](std::uint32_t entry, std::uint32_t) { w8(m, entry + 6 + local_of(m, host), 1); });
}

void npc_info_drain_interest_clear_00432910(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t data,
                                            std::uint32_t handle) {
    npc_drain(m, host, kNpcInterestClear, data, handle, 0x71e,
              [&](std::uint32_t entry, std::uint32_t) { w8(m, entry + 6 + local_of(m, host), 0); });
}

void npc_info_drain_owners_00432750(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t data, std::uint32_t handle) {
    npc_drain(m, host, kNpcOwners, data, handle, 0x74f, [&](std::uint32_t entry, std::uint32_t copy) {
        w8(m, entry + 4, r8(m, copy + 4));
        w8(m, entry + 5, r8(m, copy + 5));
    });
}

void npc_info_drain_alive_00432d00(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t data, std::uint32_t handle) {
    for (auto node = r32(m, kNpcAlive + 0xc); node != kNpcAlive + 4;) {
        const auto copy = r32(m, node + 0xc);
        const auto value = r8(m, node + 0x10);
        const auto at = node;
        node = net_map_next(m, node);
        if (r32(m, copy + 0x10) != handle) continue;
        if (const auto entry = npc_entry_in(m, data, r32(m, copy))) w8(m, entry + 0xa + local_of(m, host), value);
        heap_free(m, host, copy, kNpcSource, 0x6b6);
        rb_map_erase(m, host, kNpcAlive, at, 0x4bfd10);
    }
}

void npc_info_drain_owner_changes_00432510(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t data,
                                           std::uint32_t handle) {
    if (!(r8(m, kNetworkGame) ? r8(m, kHostRole) : 1U) || !r32(m, kNpcOwnerChanges)) return;
    npc_drain(m, host, kNpcOwnerChanges, data, handle, 0x78b, [&](std::uint32_t entry, std::uint32_t copy) {
        if (r8(m, entry + 4) != 0xffU) {
            w8(m, entry + 4, r8(m, copy + 4));
            w8(m, entry + 5, 0xff);
        } else {
            w8(m, entry + 5, r8(m, copy + 4));
        }
        w8(m, entry + 6 + r8(m, copy + 5), 0);
    });
}

void npc_info_owner_00432230(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t handle, std::uint32_t mode,
                             std::uint32_t stack) {
    const auto sp = stack - 0x50;
    w32(m, sp + 0x4c, 0);
    const auto r = host.call(m, 0x2eb650, {sp + 0x4c, handle});
    if (!r32(m, kNpcBlocks + 8) || !r32(m, sp + 0x4c) || r) return;
    if (mode != 0xfffffffeU) return;
    if (r32(m, r32(m, sp + 0x4c) + 4) != local_of(m, host)) return;
    const auto data = r32(m, r32(m, sp + 0x4c) + 0x1c);
    if (!r8(m, kNpcCreated)) host.call(m, 0x4355d0, {sp + 0x48});
    w32(m, 0x582a68, r32(m, 0x582a68) + 1);
    for (const auto drain : {0x432b10U, 0x432f50U, 0x432910U, 0x432750U, 0x432d00U, 0x432510U})
        host.call(m, drain, {sp + 0x48, data, handle});
    // The entries the local console owns whose character is gone (no +58 controller or its +44 false) are freed.
    for (std::uint32_t e = 0; e < kNpcEntries; ++e) {
        const auto entry = data + 16 * e;
        if (r32(m, entry) == 0xffffffffU) continue;
        if (r8(m, entry + 4) != local_of(m, host)) continue;
        w32(m, sp + 0x40, r32(m, entry));
        const auto character = host.call(m, 0x40c540, {sp + 0x40});
        if (!character) continue;
        const auto controller = r32(m, character + 0x58);
        if (!controller || host.call(m, r32(m, r32(m, controller) + 0x44), {controller})) continue;
        w32(m, sp + 0x44, r32(m, entry));
        if (const auto found = host.call(m, 0x4361c0, {sp + 0x44, 0})) {
            w32(m, found, 0xffffffffU);
            w8(m, found + 4, 0xff);
            for (std::uint32_t b = 6; b < 0xa; ++b) w8(m, found + b, 0);
        }
    }
    for (std::uint32_t k = 0; k < 5; ++k)
        if (handle == r32(m, kNpcHandles + 8 * k)) w8(m, kNpcDirty + 8 * k, 1);
    w32(m, 0x582a68, r32(m, 0x582a68) - 1);
}

namespace {
// 00434aa0 / 00435070's 0x14-byte copy ("NPCInfoObject.cc"; the fields only when allocated).
std::uint32_t npc_copy(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t src, std::uint32_t line) {
    heap_enter(m, host);
    const auto copy = host.call(m, 0x36b180, {0, 0x14, kNpcSource, line});
    heap_leave(m, host);
    if (copy) {
        w32(m, copy, r32(m, src));
        for (std::uint32_t b = 4; b < 0xe; ++b) w8(m, copy + b, r8(m, src + b));
        w32(m, copy + 0x10, r32(m, src + 0x10));
    }
    return copy;
}
}  // namespace

void npc_info_queue_add_00434aa0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t src) {
    geninfo_list_push(m, host, kNpcAdds, npc_copy(m, host, src, 0x30b));
}

void npc_info_queue_owner_00434d10(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t src) {
    geninfo_list_push(m, host, kNpcOwners, npc_copy(m, host, src, 0x2f4));
}

void npc_info_set_owner_00434600(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t a0, std::uint32_t idp,
                                 std::uint32_t owner, std::uint32_t stack) {
    const auto sp = stack - 0x60;
    if (!r8(m, kNetworkGame)) return;
    host.call(m, 0x4355d0, {a0});
    if (r8(m, kNetworkGame) && !r8(m, kHostRole)) return;
    const auto found = host.call(m, 0x4361c0, {idp, sp + 0x5c});
    if (s32(owner) < 0) owner = 0xff;
    if (!found || r8(m, found + 4) == owner) return;
    const auto c = sp + 0x40;
    w8(m, c + 4, r8(m, found + 4));
    w32(m, c, r32(m, found));
    for (std::uint32_t b = 5; b < 0xe; ++b) w8(m, c + b, r8(m, found + b));
    w8(m, c + 5, r8(m, found + 4));
    w8(m, c + 4, owner);
    w32(m, c + 0x10, r32(m, sp + 0x5c));
    w8(m, found + 5, r8(m, found + 4));
    w8(m, found + 4, owner);
    host.call(m, 0x434d10, {a0, c});
    host.call(m, 0x434920, {a0, r32(m, sp + 0x5c)});
}

// 134lt17: cNPCInfoObject::DisconnectOwner 00435d80 (NPCInfoObject_15.c). Only where NpcAuth_IsLocal (the host in a
// network game): the entry of *idp (004361c0); found: a 0x14-byte copy ("NPCInfoObject.cc" line 0x20e) with the old
// owner's active byte +6+o cleared, +5 the old owner, +4 v and +10 the handle, pushed to 0x00582b30 (the owner-change
// list 004352c0 sends); the entry's +6+o cleared and +4 = v (its +5 is left); then 00434920(a0, handle). No 004355d0.
void npc_info_disconnect_owner_00435d80(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t a0, std::uint32_t idp,
                                        std::uint32_t v, std::uint32_t stack) {
    const auto sp = stack - 0x60;
    if (r8(m, kNetworkGame) && !r8(m, kHostRole)) return;
    const auto found = host.call(m, 0x4361c0, {idp, sp + 0x5c});
    if (!found) return;
    heap_enter(m, host);
    const auto copy = host.call(m, 0x36b180, {0, 0x14, kNpcSource, 0x20e});
    heap_leave(m, host);
    if (!copy) return;
    w8(m, copy + 4, r8(m, found + 4));
    w32(m, copy, r32(m, found));
    w8(m, copy + 5, r8(m, found + 5));
    for (std::uint32_t s = 0; s < 4; ++s) {
        w8(m, copy + 6 + s, r8(m, found + 6 + s));
        w8(m, copy + 0xa + s, r8(m, found + 0xa + s));
    }
    const auto owner = r8(m, found + 4);
    w8(m, copy + 6 + owner, 0);
    w8(m, copy + 5, owner);
    w8(m, copy + 4, v & 0xffU);
    w32(m, copy + 0x10, r32(m, sp + 0x5c));
    w8(m, found + 6 + owner, 0);
    w8(m, found + 4, v & 0xffU);
    geninfo_list_push(m, host, kNpcOwnerChanges, copy);
    host.call(m, 0x434920, {a0, r32(m, sp + 0x5c)});
}

void npc_info_set_owner_key_004344a0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t a0, std::uint32_t key,
                                     std::uint32_t owner, std::uint32_t stack) {
    const auto keyp = stack - 0x20 + 0x1c;
    w32(m, keyp, key);
    host.call(m, 0x434600, {a0, keyp, owner});
}

void npc_info_queue_interest_00435070(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t src) {
    geninfo_list_push(m, host, kNpcInterestSet, npc_copy(m, host, src, 0x2b5));
    for (auto node = r32(m, kNpcInterestClear + 8); node != kNpcInterestClear + 4;) {
        const auto copy = r32(m, node + 8);
        const auto next = r32(m, node + 4);
        if (r32(m, copy) == r32(m, src)) {
            heap_free(m, host, copy, kNpcSource, 0x2c6);
            geninfo_list_erase(m, host, kNpcInterestClear, node);
        }
        node = next;
    }
}

void npc_info_queue_uninterest_00434e20(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t src) {
    geninfo_list_push(m, host, kNpcInterestClear, npc_copy(m, host, src, 0x2d5));
    for (auto node = r32(m, kNpcInterestSet + 8); node != kNpcInterestSet + 4;) {
        const auto copy = r32(m, node + 8);
        const auto next = r32(m, node + 4);
        if (r32(m, copy) == r32(m, src)) {
            heap_free(m, host, copy, kNpcSource, 0x2e6);
            geninfo_list_erase(m, host, kNpcInterestSet, node);
        }
        node = next;
    }
}

void npc_info_flush_00434920(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t handle, std::uint32_t stack) {
    const auto sp = stack - 0x30;
    host.call(m, 0x2eb650, {sp + 0x2c, handle});
    const auto object = r32(m, sp + 0x2c);
    if (object && r32(m, object + 4) != local_of(m, host)) {
        for (std::uint32_t k = 0; k < 5; ++k)
            if (handle == r32(m, kNpcHandles + 8 * k)) {
                w8(m, kNpcSending + 8 * k, 1);
                break;
            }
        return;
    }
    host.call(m, 0x432230, {local_of(m, host), handle, 0xfffffffeU});
}

void npc_info_add_00435f30(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t a0, std::uint32_t idp,
                           std::uint32_t client, std::uint32_t stack) {
    const auto sp = stack - 0x60;
    host.call(m, 0x4355d0, {a0});
    if (r8(m, kNpcReleased)) {
        const auto e = sp + 0x40;
        w32(m, e, r32(m, idp));
        w8(m, e + 4, client);
        w8(m, e + 5, 0xff);
        for (std::uint32_t b = 6; b < 0xa; ++b) w8(m, e + b, 0);
        for (std::uint32_t b = 0xa; b < 0xe; ++b) w8(m, e + b, 1);
        w32(m, e + 0x10, 0);
        host.call(m, 0x434aa0, {a0, e});
        for (std::uint32_t k = 0; k < 5; ++k) host.call(m, 0x434920, {a0, r32(m, kNpcHandles + 8 * k)});
        return;
    }
    if (const auto found = host.call(m, 0x4361c0, {idp, 0})) {
        w32(m, found, r32(m, idp));
        return;
    }
    for (std::uint32_t k = 0; k < 5; ++k)
        if (const auto entry = npc_entry_in(m, r32(m, kNpcBlocks + 8 * k), 0xffffffffU)) {
            w32(m, entry, r32(m, idp));
            return;
        }
}

std::uint32_t npc_info_owner_of_00434440(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t a0, std::uint32_t idp) {
    host.call(m, 0x4355d0, {a0});
    const auto found = host.call(m, 0x4361c0, {idp, 0});
    return found && r8(m, found + 4) != 0xffU ? r8(m, found + 4) : 0xffffffffU;
}

std::uint32_t npc_info_next_owner_00434380(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t a0, std::uint32_t idp) {
    host.call(m, 0x4355d0, {a0});
    const auto found = host.call(m, 0x4361c0, {idp, 0});
    return found && r8(m, found + 5) != 0xffU ? r8(m, found + 5) : 0xffffffffU;
}

std::uint32_t npc_info_others_interested_004340c0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t idp) {
    std::uint32_t result = 0;
    if (const auto found = host.call(m, 0x4361c0, {idp, 0}))
        for (std::uint32_t s = 0; s < 4; ++s)
            if (s != local_of(m, host) && r8(m, found + 6 + s)) result = 1;
    return result;
}

std::uint32_t npc_info_interested_00434190(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t idp, std::uint32_t s) {
    const auto found = host.call(m, 0x4361c0, {idp, 0});
    return found && s < 4 ? r8(m, found + 6 + s) : 0;
}

std::uint32_t npc_info_contact_00433ec0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t idp, std::uint32_t s) {
    const auto found = host.call(m, 0x4361c0, {idp, 0});
    return found && s < 4 ? r8(m, found + 0xa + s) : 0;
}

void npc_info_queue_alive_00434be0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t src, std::uint32_t value,
                                   std::uint32_t stack) {
    const auto sp = stack - 0x60;
    const auto copy = npc_copy(m, host, src, 0x300);
    w32(m, sp + 0x48, copy);
    w8(m, sp + 0x4c, value);
    geninfo_map_insert(m, host, kNpcAlive, copy, value & 0xff, 0x4bfd00);
}

void npc_info_set_contact_00433f20(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t a0, std::uint32_t idp,
                                   std::uint32_t value, std::uint32_t stack) {
    const auto sp = stack - 0x70;
    if (!r8(m, kNetworkGame)) return;
    host.call(m, 0x4355d0, {a0});
    const auto found = host.call(m, 0x4361c0, {idp, sp + 0x6c});
    if (!found) return;
    const auto c = sp + 0x50;
    w8(m, c + 4, r8(m, found + 4));
    w32(m, c, r32(m, found));
    for (std::uint32_t b = 5; b < 0xe; ++b) w8(m, c + b, r8(m, found + b));
    w8(m, c + 0xa + local_of(m, host), value);
    w32(m, c + 0x10, r32(m, sp + 0x6c));
    w8(m, found + 0xa + local_of(m, host), value);
    host.call(m, 0x434be0, {a0, c, value & 0xff});
    host.call(m, 0x434920, {a0, r32(m, sp + 0x6c)});
}

void npc_info_removed_004321d0(LevelLoadMemory& m) {
    for (std::uint32_t k = 0; k < 5; ++k) w32(m, kNpcBlocks + 8 * k, 0);
    for (std::uint32_t k = 0; k < 5; ++k) w8(m, kNpcCreated + 8 * k, 0);
}

// 00436380: the five NPCInfo queues and one alive tree are cleared before
// the five block pointers and module state. This is only the Clear body;
// 003fbcd0's surrounding NPCInfo ctor/dtor own the shared-reference count.
void npc_info_clear_00436380(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t self) {
    (void)self;  // 00433760's DestroyNPCInfoStruct ignores the temporary object.
    const auto clear_list = [&](std::uint32_t list, std::uint32_t line) {
        for (auto node = r32(m, list + 8); node != list + 4; node = r32(m, node + 4))
            heap_free(m, host, r32(m, node + 8), kNpcSource, line);
        geninfo_list_erase_range(m, host, list, r32(m, list + 8), list + 4);
    };
    clear_list(kNpcInterestSet, 0x7b);
    clear_list(kNpcInterestClear, 0x86);
    clear_list(kNpcAdds, 0x91);
    for (auto node = r32(m, kNpcAlive + 0xc); node != kNpcAlive + 4; node = net_map_next(m, node))
        heap_free(m, host, r32(m, node + 0xc), kNpcSource, 0x9c);
    info_map_clear(m, host, kNpcAlive, 0x4bfd10);
    clear_list(kNpcOwnerChanges, 0xa7);
    clear_list(kNpcOwners, 0xb1);

    // 00433760: when block 0 is not owned by the DME object, free every
    // non-null block in order, then clear all five pointers. Otherwise the
    // blocks belong to the DME object and only the pointers are cleared.
    if (!r8(m, kNpcReleased)) {
        for (std::uint32_t k = 0; k < 5; ++k)
            if (const auto block = r32(m, kNpcBlocks + 8 * k))
                heap_free(m, host, block, kNpcSource, 0x5aa + 3 * k);
    }
    for (std::uint32_t k = 0; k < 5; ++k) w32(m, kNpcBlocks + 8 * k, 0);
    for (std::uint32_t k = 0; k < 5; ++k) w8(m, kNpcCreated + 8 * k, 0);
    for (std::uint32_t k = 0; k < 5; ++k) w32(m, kNpcTimers + 8 * k, 0);
}

namespace {
constexpr std::uint32_t kHeadsetHandle = 0x583870, kHeadsetData = 0x582cf0, kHeadsetDevice = 0x497548;
}  // namespace

void headset_created_00437830(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t handle, std::uint32_t stack) {
    const auto sp = stack - 0x30;
    busy_enter(m);
    if (!host.call(m, 0x2eb650, {sp + 0x28, handle})) {
        const auto data = r32(m, r32(m, sp + 0x28) + 0x1c);
        w32(m, kHeadsetHandle, handle);
        w32(m, kHeadsetData, data);
    }
    w8(m, kBusy, 0);
}

void headset_owner_00437640(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t handle, std::uint32_t mode,
                            std::uint32_t stack) {
    const auto sp = stack - 0x30;
    busy_enter(m);
    const auto local = [&] { return local_slot(m, host, r8(m, kNetworkGame), r32(m, kWorld)); };
    if (!host.call(m, 0x2eb650, {sp + 0x28, handle}) && mode == 0xfffffffeU &&
        r32(m, r32(m, sp + 0x28) + 4) == local()) {
        if (r8(m, 0x583860)) {
            if (r8(m, 0x582b88)) {
                const auto r = host.call(m, 0x325960, {r32(m, kHeadsetDevice)});
                if (!r) w8(m, 0x583050, 1);
                else if (r == 0x80000006U) w8(m, 0x582b88, 0);
            }
            w8(m, 0x583860, 0);
            w8(m, 0x582d20, 1);
        } else {
            host.call(m, 0x2eb650, {sp + 0x24, r32(m, kHeadsetHandle)});
            const auto object = r32(m, sp + 0x24);
            const auto owner = object ? r32(m, object + 4) : 0xffffffffU;
            if (owner == local()) {
                host.call(m, 0x2ec460, {r32(m, kHeadsetHandle)});
                w8(m, 0x582d28, 1);
            }
            if (r8(m, 0x582b88)) {
                if (host.call(m, 0x325a28, {r32(m, kHeadsetDevice)}) == 0x80000006U) w8(m, 0x582b88, 0);
                w32(m, 0x582d08, host.call(m, 0x42b1a0, {1}) + 0x7d0);
            }
            w8(m, 0x583860, 0);
        }
    }
    w8(m, kBusy, 0);
}

void headset_removed_004375d0(LevelLoadMemory& m) {
    busy_enter(m);
    w32(m, kHeadsetData, 0);
    w8(m, kBusy, 0);
}

void net_map_set_client_003fb4b0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t key, std::uint32_t client,
                                 std::uint32_t stack) {
    const auto sp = stack - 0x60;
    const auto slot = host.call(m, 0x3fbb10, {key});
    w32(m, sp + 0x5c, key);
    const auto character = host.call(m, 0x40c540, {sp + 0x5c});
    if (!slot) return;
    if (character && r32(m, character + 0x58) && r8(m, character + 0x49) == 2) {
        const auto controller = r32(m, character + 0x58);
        bool npc = (host.call(m, r32(m, r32(m, controller) + 0x88), {controller}) & 0xffU) == 2;
        if (!npc) {
            const auto again = r32(m, character + 0x58);
            npc = (host.call(m, r32(m, r32(m, again) + 0x88), {again}) & 0xffU) == 1;
        }
        if (npc) {  // 132ln5h12: the NPC info object (made once: NetObj.cc 0x20c, 00436c00) takes the owner
            constexpr std::uint32_t kNpcInfoObj = 0x55c988;
            if (!r32(m, kNpcInfoObj)) {
                heap_enter(m, host);
                auto made = host.call(m, 0x36b180, {0, 1, 0x4be228, 0x20c});
                heap_leave(m, host);
                if (made) made = host.call(m, 0x436c00, {made});
                w32(m, kNpcInfoObj, made);
            }
            host.call(m, 0x4344a0, {r32(m, kNpcInfoObj), key, client});
            return;
        }
    }
    w32(m, slot + 4, client);
}

std::uint32_t npc_info_find_004361c0(LevelLoadMemory& m, std::uint32_t idp, std::uint32_t out) {
    std::uint32_t first[5];
    for (std::uint32_t k = 0; k < 5; ++k) first[k] = r32(m, kNpcBlocks + 8 * k);
    for (std::uint32_t e = 0; e < 0x1d; ++e)
        for (std::uint32_t k = 0; k < 5; ++k) {
            if (!first[k] || r32(m, first[k] + 16 * e) != r32(m, idp)) continue;
            if (out) w32(m, out, r32(m, kNpcHandles + 8 * k));
            return r32(m, kNpcBlocks + 8 * k) + 16 * e;
        }
    if (out) w32(m, out, 0xffffffffU);
    return 0;
}

void npc_info_apply_004341f0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t a0, std::uint32_t idp,
                             std::uint32_t stack) {
    const auto sp = stack - 0x60;
    if (!r8(m, kNetworkGame)) return;
    host.call(m, 0x4355d0, {a0});
    const auto found = host.call(m, 0x4361c0, {idp, sp + 0x5c});
    if (!found) return;
    // The entry copied to sp+40 with the local client's interest byte set, in the entry as well.
    w8(m, sp + 0x44, r8(m, found + 4));
    w32(m, sp + 0x40, r32(m, found));
    w8(m, sp + 0x45, r8(m, found + 5));
    for (std::uint32_t b = 0; b < 4; ++b) {
        w8(m, sp + 0x46 + b, r8(m, found + 6 + b));
        w8(m, sp + 0x4a + b, r8(m, found + 0xa + b));
    }
    w8(m, sp + 0x46 + local_of(m, host), 1);
    w8(m, found + 6 + local_of(m, host), 1);
    w32(m, sp + 0x50, r32(m, sp + 0x5c));
    host.call(m, 0x435070, {a0, sp + 0x40});
    host.call(m, 0x434920, {a0, r32(m, sp + 0x5c)});
}

void npc_info_clear_interest_00433ce0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t a0, std::uint32_t idp,
                                      std::uint32_t stack) {
    const auto sp = stack - 0x60;
    host.call(m, 0x4355d0, {a0});
    const auto found = host.call(m, 0x4361c0, {idp, sp + 0x5c});
    if (!found) return;
    w8(m, sp + 0x44, r8(m, found + 4));
    w32(m, sp + 0x40, r32(m, found));
    w8(m, sp + 0x45, r8(m, found + 5));
    for (std::uint32_t b = 0; b < 4; ++b) {
        w8(m, sp + 0x46 + b, r8(m, found + 6 + b));
        w8(m, sp + 0x4a + b, r8(m, found + 0xa + b));
    }
    if (!r8(m, kInLevel)) {  // 00433e50: only the entry's local interest byte
        w8(m, found + 6 + local_of(m, host), 0);
        return;
    }
    w32(m, sp + 0x50, r32(m, sp + 0x5c));
    w8(m, sp + 0x46 + local_of(m, host), 0);
    w8(m, found + 6 + local_of(m, host), 0);
    host.call(m, 0x434e20, {a0, sp + 0x40});
    host.call(m, 0x434920, {a0, r32(m, sp + 0x5c)});
}

// ---- the actor messages and the locomotion replication (checkpoint 132ln5h3; NET_INLEVEL.md 4.14) -------------
namespace {
constexpr std::uint32_t kMessageBase = 0x4dfd80, kActionMessage = 0x4e0840, kMoveMessage = 0x4e0100;
constexpr std::uint32_t kActionType = 0x55d480, kMoveLast = 0x55a228;

// cvt.w.s: truncation, saturated to the word range.
std::uint32_t cvt_w_s(float v) {
    if (v >= 2147483647.0F) return 0x7fffffffU;
    if (v <= -2147483648.0F) return 0x80000000U;
    return static_cast<std::uint32_t>(static_cast<std::int32_t>(v));
}
void copy16(LevelLoadMemory& m, std::uint32_t to, std::uint32_t from) {
    for (std::uint32_t k = 0; k < 16; k += 4) w32(m, to + k, r32(m, from + k));
}

// ---- the ground-relative locomotion (003e5a48 / 003e4520; checkpoint 134lt5) ------------------------------------
// The VU0 forms, row-vector convention (v' = v.x row0 + v.y row1 + v.z row2 [+ v.w row3]), in the ACC order.
using Quad = std::array<float, 4>;
using Matrix16 = std::array<float, 16>;

float xform_vu(float value) {
    if (!std::isfinite(value)) throw std::runtime_error("Nonfinite VU transform matrix arithmetic");
    return std::fpclassify(value) == FP_SUBNORMAL ? std::copysign(0.0F, value) : value;
}

float xform_vu_madd(float accumulator, float a, float b) {
    // A VU multiply-add rounds the product before the sum, but only flushes the final result.
    volatile float product = xform_vu(a) * xform_vu(b);
    volatile float sum = accumulator + product;
    return xform_vu(sum);
}

Matrix16 xform_read_matrix(const LevelLoadMemory& m, std::uint32_t address) {
    Matrix16 matrix;
    for (std::uint32_t i = 0; i < matrix.size(); ++i) matrix[i] = rf(m, address + i * 4U);
    return matrix;
}

void xform_write_matrix(LevelLoadMemory& m, std::uint32_t address, const Matrix16& matrix) {
    for (std::uint32_t i = 0; i < matrix.size(); ++i) wf(m, address + i * 4U, matrix[i]);
}

Matrix16 xform_multiply(const Matrix16& a, const Matrix16& b) {
    Matrix16 result;
    for (std::uint32_t row = 0; row < 4; ++row) {
        for (std::uint32_t column = 0; column < 4; ++column) {
            auto accumulator = xform_vu(xform_vu(a[column]) * xform_vu(b[row * 4U]));
            for (std::uint32_t axis = 1; axis < 4; ++axis)
                accumulator = xform_vu_madd(accumulator, a[axis * 4U + column], b[row * 4U + axis]);
            result[row * 4U + column] = accumulator;
        }
    }
    return result;
}

void xform_update_self(LevelLoadMemory& m, std::uint32_t self) {
    if (const auto parent = r32(m, self + 0xa0))
        xform_write_matrix(m, self + 0x10,
                           xform_multiply(xform_read_matrix(m, parent + 0x10), xform_read_matrix(m, self + 0x60)));
    else xform_copy_matrix(m, self + 0x10, self + 0x60);
}

void xform_update_ancestors(LevelLoadMemory& m, std::uint32_t self) {
    if (!r8(m, self + 0x50)) return;
    if (const auto parent = r32(m, self + 0xa0); parent && r8(m, parent + 0x50))
        xform_update_ancestors(m, parent);
    xform_update_self(m, self);
    w8(m, self + 0x50, 0);
}

void xform_mark_children(LevelLoadMemory& m, std::uint32_t self) {
    const auto begin = r32(m, self + 0xac);
    const auto end = r32(m, self + 0xac) + r32(m, self + 0xa8) * 4U;
    for (auto at = begin; at != end; at += 4U) {
        const auto child = r32(m, at);
        if (!r8(m, child + 0x50)) {
            w8(m, child + 0x50, 1);
            xform_mark_children(m, child);
        }
    }
}

Quad read_quad(const LevelLoadMemory& m, std::uint32_t a) { return {rf(m, a), rf(m, a + 4), rf(m, a + 8), rf(m, a + 12)}; }
// 00171b30 cVector_Transform_cMatrixR: vmulax / vmadday / vmaddaz / vmaddw .xyzw.
Quad transform_00171b30(const Quad& v, const Matrix16& x) {
    Quad o{};
    for (int c = 0; c < 4; ++c) o[c] = ((x[c] * v[0] + x[4 + c] * v[1]) + x[8 + c] * v[2]) + x[12 + c] * v[3];
    return o;
}
// 0013ed60 cVector_Rotate_cMatrixR: .xyz only (w kept).
Quad rotate_0013ed60(const Quad& v, const Matrix16& x) {
    Quad o = v;
    for (int c = 0; c < 3; ++c) o[c] = (x[c] * v[0] + x[4 + c] * v[1]) + x[8 + c] * v[2];
    return o;
}
// 00133200 cMatrix_InvertRotTrans: transpose the 3x3; a nonzero translation becomes R^T(-t) (.xyz, w kept).
void invert_rot_trans_00133200(Matrix16& x) {
    std::swap(x[1], x[4]);
    std::swap(x[2], x[8]);
    std::swap(x[6], x[9]);
    if (!(x[12] == 0.0F && x[13] == 0.0F && x[14] == 0.0F)) {
        const Quad t{0.0F - x[12], 0.0F - x[13], 0.0F - x[14], x[15]};  // vsub.xyz vf0 - t: +0 for a zero lane
        const auto r = rotate_0013ed60(t, x);
        x[12] = r[0];
        x[13] = r[1];
        x[14] = r[2];
    }
}
// A plane (normal, d) moved by a rigid transform: the normal (w 0) rotated, the point normal * -d (0017dc00) plus the
// translation row (00133ec0 / 001bc490), d = -(normal . point) (003e5e80's Dot3: xyz). 003e5a48's sequence and
// 003e4720's are the same.
Quad plane_transform(const Quad& plane, const Matrix16& x) {
    const auto n = rotate_0013ed60({plane[0], plane[1], plane[2], 0.0F}, x);  // 003e5ef0 / 003e4720: w = 0
    Quad point{};
    for (int c = 0; c < 4; ++c) point[c] = n[c] * -plane[3];
    for (int c = 0; c < 3; ++c) point[c] = point[c] + x[12 + c];
    const float d = (n[0] * point[0] + n[1] * point[1]) + n[2] * point[2];
    return {n[0], n[1], n[2], -d};
}
// cXform_GetMatrix (001831b0): the node's +0x10 matrix after its virtual +0x58 when the byte +0x50 is set.
Matrix16 xform_matrix_001831b0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t node) {
    if (r8(m, node + 0x50)) host.call(m, r32(m, r32(m, node) + 0x58), {node});
    Matrix16 x{};
    for (std::uint32_t k = 0; k < 16; ++k) x[k] = rf(m, node + 0x10 + k * 4);
    return x;
}
// 003e5a48..003e5c34 (003e57b0's branch for a ground object with +0x50 / +0x54): the position (w 1) through the
// inverse of the ground's +0x50 node matrix (00133300 copies, 00133200 inverts), the floor plane moved by the same
// inverse; +0x14 the ground's object id (+0xc), +0x18 the plane's x / y as s16 2.14 values (low / high half,
// cvt.w.s of x * 16384), +0x1c / +0x20 its z / d, u16 +0x26 0xffff (the marker; no speed).
void move_ground_relative_003e5a48(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg, std::uint32_t ground,
                                   std::uint32_t buf) {
    Quad position = read_quad(m, msg + 0x30);
    position[3] = 1.0F;
    const auto plane = read_quad(m, msg + 0x40);
    auto inverse = xform_matrix_001831b0(m, host, r32(m, ground + 0x50));
    invert_rot_trans_00133200(inverse);
    const auto local = transform_00171b30(position, inverse);
    const auto local_plane = plane_transform(plane, inverse);
    wf(m, buf + 8, local[0]);
    wf(m, buf + 0xc, local[1]);
    wf(m, buf + 0x10, local[2]);
    w32(m, buf + 0x14, r32(m, ground + 0xc));
    const auto x = cvt_w_s(16384.0F * local_plane[0]) & 0xffffU;
    const auto y = cvt_w_s(16384.0F * local_plane[1]) & 0xffffU;
    w32(m, buf + 0x18, x | (y << 16));
    wf(m, buf + 0x1c, local_plane[2]);
    wf(m, buf + 0x20, local_plane[3]);
    m.write(buf + 0x26, 2, 0xffffU);
}
// 003e4520..003e4668 (matched: character_4.c func_003E4430): the normal from the two 2.14 values (Fixed14ToFloat)
// and z, normalised (cVector_Normalize_void: xyz by vrsqrt), the plane (normal, +0x20); for an object id other than
// -1 (003e4830) found by nGobjManager_LookupGOBJ (0040c540 through cObjectId 0015ac90, the handle at `handle`) with
// a transform node (00133330: +0x50), the position and the plane through that node's matrix, and the message's
// ground (+0x58, 003e4710) the object. Then +0x30 the position, +0x40 the plane, +0x54 speed 1 (003e46e0).
void move_ground_relative_003e4520(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg, std::uint32_t buf,
                                   std::uint32_t handle) {
    const auto w = r32(m, buf + 0x18);
    Quad d{(1.0F / 16384.0F) * static_cast<float>(static_cast<std::int16_t>(w & 0xffffU)),
           (1.0F / 16384.0F) * static_cast<float>(static_cast<std::int16_t>(w >> 16)), rf(m, buf + 0x1c), 0.0F};
    const float length = (d[0] * d[0] + d[1] * d[1]) + d[2] * d[2];
    const float q = 1.0F / std::sqrt(length);
    for (int c = 0; c < 3; ++c) d[c] = d[c] * q;
    Quad plane{d[0], d[1], d[2], rf(m, buf + 0x20)};
    Quad position = read_quad(m, msg + 0x30);
    const auto id = r32(m, buf + 0x14);
    if (id != 0xffffffffU) {
        w32(m, handle, id);  // 0015ac90 cObjectId(uint): the word
        if (const auto object = host.call(m, 0x40c540, {handle})) {
            if (const auto node = r32(m, object + 0x50)) {
                const auto x = xform_matrix_001831b0(m, host, node);
                position = transform_00171b30(position, x);
                plane = plane_transform(plane, x);
            }
            w32(m, msg + 0x58, object);
        }
    }
    for (int c = 0; c < 4; ++c) wf(m, msg + 0x30 + c * 4, position[c]);
    for (int c = 0; c < 4; ++c) wf(m, msg + 0x40 + c * 4, plane[c]);
    wf(m, msg + 0x54, 1.0F);
}
// The message queue 003ca0e0(out, 0x005435c0, &0x005435c4, {transport, clone, target}) at the frame's slots.
void queue_message(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t out, std::uint32_t at, std::uint32_t entry,
                   std::uint32_t transport, std::uint32_t clone, std::uint32_t target) {
    w32(m, at, 0x5435c4);
    w32(m, entry, transport);
    w32(m, entry + 4, clone);
    w32(m, entry + 8, target);
    host.call(m, 0x3ca0e0, {out, 0x5435c0, at, entry});
}
}  // namespace

void xform_node_refresh_0036ecf0(LevelLoadMemory& m, std::uint32_t self) {
    if (!r8(m, self + 0x50)) return;
    if (const auto parent = r32(m, self + 0xa0)) xform_update_ancestors(m, parent);
    xform_update_self(m, self);
    w8(m, self + 0x50, 0);
}

void xform_node_set_matrix_0036f920(LevelLoadMemory& m, LevelLoadHost& host,
                                   std::uint32_t self, std::uint32_t matrix) {
    if (const auto parent = r32(m, self + 0xa0)) {
        if (r8(m, parent + 0x50)) host.call(m, r32(m, r32(m, parent) + 0x58), {parent});
        auto inverse = xform_read_matrix(m, parent + 0x10);
        std::swap(inverse[1], inverse[4]);
        std::swap(inverse[2], inverse[8]);
        std::swap(inverse[6], inverse[9]);
        if (!(xform_vu(inverse[12]) == 0.0F && xform_vu(inverse[13]) == 0.0F && xform_vu(inverse[14]) == 0.0F)) {
            const Quad translation{xform_vu(0.0F - xform_vu(inverse[12])),
                                   xform_vu(0.0F - xform_vu(inverse[13])),
                                   xform_vu(0.0F - xform_vu(inverse[14])), xform_vu(inverse[15])};
            for (std::uint32_t column = 0; column < 3; ++column) {
                auto accumulator = xform_vu(xform_vu(inverse[column]) * translation[0]);
                accumulator = xform_vu_madd(accumulator, inverse[4U + column], translation[1]);
                inverse[12U + column] = xform_vu_madd(accumulator, inverse[8U + column], translation[2]);
            }
            inverse[15] = translation[3];
        }
        xform_write_matrix(m, self + 0x60, xform_multiply(inverse, xform_read_matrix(m, matrix)));
    } else xform_copy_matrix(m, self + 0x60, matrix);
    if (!r8(m, self + 0x50)) {
        w8(m, self + 0x50, 1);
        xform_mark_children(m, self);
    }
}

void xform_node_remove_child_0036f110(LevelLoadMemory& m, LevelLoadHost& host,
                                      std::uint32_t self, std::uint32_t child, std::uint32_t keep) {
    const auto node = child ? host.call(m, r32(m, r32(m, child) + 0x44), {child}) : 0;
    if (node && r32(m, node + 0xa0) == self)
        host.call(m, r32(m, r32(m, node) + 0x4c), {node, keep});
}

void xform_node_remove_parent_0036f210(LevelLoadMemory& m, LevelLoadHost& host,
                                       std::uint32_t self, std::uint32_t keep, std::uint32_t stack) {
    const auto parent = r32(m, self + 0xa0);
    if (!parent) return;
    const auto sp = stack - 0x90, matrix = sp + 0x40;
    if (r8(m, self + 0x50)) host.call(m, r32(m, r32(m, self) + 0x58), {self});
    xform_copy_matrix(m, matrix, self + 0x10);
    w32(m, self + 0xa0, 0);
    auto last = r32(m, parent + 0xa8) - 1U;
    for (std::uint32_t i = 0; s32(i) <= s32(last); ++i) {
        const auto data = r32(m, parent + 0xac), at = data + i * 4U;
        if (r32(m, at) == self) {
            w32(m, at, r32(m, data + last * 4U));
            --last;
        }
    }
    w32(m, sp + 0x8c, 0);
    host.call(m, 0x1bac40, {parent + 0xa4, last + 1U, sp + 0x8c});
    if (keep) host.call(m, r32(m, r32(m, self) + 0xc), {self, matrix});
    else if (!r8(m, self + 0x50)) {
        w8(m, self + 0x50, 1);
        xform_mark_children(m, self);
    }
}

// 003c9ca0(msg, key, .., cap t1, buf t2): the header word (the clock << 2 | the transport, 3 when above 3) and the
// key; always -1.
std::uint32_t message_header_003c9ca0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg, std::uint32_t key,
                                      std::uint32_t cap, std::uint32_t buf) {
    if (cap < 8 || !buf) return 0xffffffffU;
    const auto low = s32(r32(m, msg + 0x18)) < 4 ? r32(m, msg + 0x18) & 3U : 3U;
    w32(m, buf, host.call(m, 0x42b1a0, {0}) << 2 | low);
    w32(m, buf + 4, key);
    return 0xffffffffU;
}
namespace {
// 003ff330(msg, key, typeptr, .., cap t1, buf t2): the action header (+8 the action byte, +9 the kind), *typeptr the
// action type 0x0055d490; 0xc, or -1 when there is no room or no typeptr.
std::uint32_t action_header_003ff330(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg, std::uint32_t key,
                                     std::uint32_t typeptr, std::uint32_t cap, std::uint32_t buf) {
    if (cap < 0xc || !buf) return 0xffffffffU;
    message_header_003c9ca0(m, host, msg, key, cap, buf);
    w8(m, buf + 8, r32(m, msg + 0x24));
    w8(m, buf + 9, r8(m, msg + 0x28));
    if (!typeptr) return 0xffffffffU;
    w32(m, typeptr, r32(m, 0x55d490));
    return 0xc;
}
}  // namespace

std::uint32_t message_base_value_003c8c60(const LevelLoadMemory& m) {
    return r32(m,0x543610);
}

void message_script_construct_003c8c40() {}

std::uint32_t message_type_address_003c8c50() { return 0x543610; }

void message_globals_construct_004d5890(LevelLoadMemory& m, LevelLoadHost& h, std::uint32_t stack) {
    const auto sp=stack-0x20;
    h.call_framed(m,0x3ca2e0,{0x5435c0},sp);
    h.call_framed(m,0x100b30,{0x5435c0,0x3ca4d0,0x5435b0},sp);
    h.call_framed(m,0x3ca2e0,{0x5435e0},sp);
    h.call_framed(m,0x100b30,{0x5435e0,0x3ca4d0,0x5435d0},sp);
    h.call_framed(m,0x3ca2c0,{0x543600,sp+0x1c},sp);
    h.call_framed(m,0x100b30,{0x543600,0x3ca460,0x5435f0},sp);
    w32(m,0x543610,h.call_framed(m,0x3d8c50,{0x4bd168,0x3c8c40,1,0},sp));
    w32(m,0x543618,r32(m,0x543610));
}

std::uint32_t script_type_name_last_character_00129c30(const LevelLoadMemory& m, std::uint32_t name,
                                                      std::uint32_t character) {
    const auto wanted=static_cast<std::uint8_t>(character);
    std::uint32_t found=0;
    for (;;) {
        const auto byte=r8(m,name);
        if (byte==wanted) found=name;
        if (!byte) return found;
        ++name;
    }
}

std::uint32_t script_type_capacity_temporary_00290bb0(LevelLoadMemory& m, std::uint32_t self,
                                                      std::uint32_t value) {
    w32(m,self,value);
    return self;
}

std::uint32_t script_type_vector_base_construct_003d8e60(LevelLoadMemory& m, std::uint32_t self) {
    w32(m,self,0);w32(m,self+4,0);w32(m,self+8,0);
    return self;
}
std::uint32_t script_type_vector_base_construct_003d8ed0(LevelLoadMemory& m, std::uint32_t self) {
    return script_type_vector_base_construct_003d8e60(m,self);
}
std::uint32_t script_type_vector_base_construct_003d8f40(LevelLoadMemory& m, std::uint32_t self) {
    return script_type_vector_base_construct_003d8e60(m,self);
}

std::uint32_t script_type_vector_construct_003d8e30(LevelLoadMemory& m, LevelLoadHost& h,
                                                   std::uint32_t self, std::uint32_t stack) {
    h.call_framed(m,0x3d8e60,{self},stack-0x20);
    w8(m,self+0xc,1);
    return self;
}

namespace {
std::uint32_t construct_script_type_vector(LevelLoadMemory& m, LevelLoadHost& h, std::uint32_t self,
                                           std::uint32_t capacity, std::uint32_t flag,
                                           std::uint32_t base, std::uint32_t stack) {
    h.call_framed(m,base,{self},stack-0x40);
    h.call_framed(m,0x1396d0,{self,r32(m,capacity)},stack-0x40);
    w8(m,self+0xc,flag);
    return self;
}
}

std::uint32_t script_type_vector_reserve_construct_003d8e80(LevelLoadMemory& m, LevelLoadHost& h,
                                                           std::uint32_t self, std::uint32_t capacity,
                                                           std::uint32_t flag, std::uint32_t stack) {
    return construct_script_type_vector(m,h,self,capacity,flag,0x3d8ed0,stack);
}
std::uint32_t script_type_vector_reserve_construct_003d8ef0(LevelLoadMemory& m, LevelLoadHost& h,
                                                           std::uint32_t self, std::uint32_t capacity,
                                                           std::uint32_t flag, std::uint32_t stack) {
    return construct_script_type_vector(m,h,self,capacity,flag,0x3d8f40,stack);
}

void script_type_append_003d8e10(LevelLoadMemory& m, LevelLoadHost& h, std::uint32_t types,
                                std::uint32_t value, std::uint32_t stack) {
    h.call_framed(m,0x139200,{types,r32(m,types+8)+4U*r32(m,types+4),1,value},stack);
}

void script_field_append_003d8a10(LevelLoadMemory& m, LevelLoadHost& h, std::uint32_t fields,
                                  std::uint32_t value, std::uint32_t stack) {
    script_type_append_003d8e10(m,h,fields,value,stack);
}

void script_field_register_003d88e0(LevelLoadMemory& m, LevelLoadHost& h, std::uint32_t type,
                                    std::uint32_t name, std::uint32_t value, std::uint32_t offset,
                                    std::uint32_t stack) {
    const auto sp=stack-0x70;
    if(r8(m,name)=='m' && (r8(m,0x499c71+static_cast<std::int8_t>(r8(m,name+1)))&1U))++name;
    const auto owner=r32(m,r32(m,r32(m,0x554f28)+8)+4U*(type-0x64U));
    heap_enter(m,h);
    std::uint32_t record;
    try{record=h.call_framed(m,0x36b180,{0,12,0x4bd3b0,0x96},sp);}
    catch(...){heap_leave(m,h);throw;}
    heap_leave(m,h);
    if(record){w32(m,record+4,value);w32(m,record+8,offset);w32(m,record,name);}
    w32(m,sp+0x6c,record);
    h.call_framed(m,0x3d8a10,{owner+4,sp+0x6c},sp);
}

void script_registry_check_init_003d7e90(LevelLoadMemory& m, LevelLoadHost& h, std::uint32_t stack) {
    if (r8(m,0x554f10)) return;
    const auto sp=stack-0x40;
    const auto call=[&](std::uint32_t fn,std::initializer_list<std::uint32_t> args) {
        return h.call_framed(m,fn,args,sp);
    };
    w8(m,0x554f10,1);
    const std::array<std::array<std::uint32_t,5>,4> tables={{
        {0x554f28,0x100,0x3d84d0,0x3d84c0,0x3c},
        {0x554f30,0x80,0x3d84a0,0x3d8490,0x38},
        {0x554f20,0x800,0x3d8380,0x3d8370,0x34},
        {0x554f18,0x400,0x3d8350,0x3d8340,0x30}}};
    for(unsigned i=0;i<tables.size();++i){
        heap_enter(m,h);
        std::uint32_t header;
        try{header=call(0x36b180,{0,16,0x4bd3b0,0xde + i});}
        catch(...){heap_leave(m,h);throw;}
        heap_leave(m,h);
        const auto& table=tables[i];
        if(header){
            w32(m,sp+table[4],table[1]);
            call(table[2],{header});
            const auto capacity=call(0x1361d0,{sp+table[4]});
            call(table[3],{header,capacity});
            w8(m,header+12,0);
        }
        w32(m,table[0],header);
    }
}

std::uint32_t script_type_table_construct_003d84d0(LevelLoadMemory& m, std::uint32_t self) {
    return object_vector_construct_001c29f0(m,self);
}
std::uint32_t script_function_table_construct_003d84a0(LevelLoadMemory& m, std::uint32_t self) {
    return object_vector_construct_001c29f0(m,self);
}
std::uint32_t script_variable_table_construct_003d8380(LevelLoadMemory& m, std::uint32_t self) {
    return object_vector_construct_001c29f0(m,self);
}
std::uint32_t script_constant_table_construct_003d8350(LevelLoadMemory& m, std::uint32_t self) {
    return object_vector_construct_001c29f0(m,self);
}
void script_type_table_reserve_003d84c0(LevelLoadMemory& m, LevelLoadHost& h,
                                      std::uint32_t self, std::uint32_t capacity, std::uint32_t stack) {
    h.call_framed(m,0x1396d0,{self,capacity},stack);
}
void script_function_table_reserve_003d8490(LevelLoadMemory& m, LevelLoadHost& h,
                                          std::uint32_t self, std::uint32_t capacity, std::uint32_t stack) {
    h.call_framed(m,0x1396d0,{self,capacity},stack);
}
void script_variable_table_reserve_003d8370(LevelLoadMemory& m, LevelLoadHost& h,
                                          std::uint32_t self, std::uint32_t capacity, std::uint32_t stack) {
    h.call_framed(m,0x1396d0,{self,capacity},stack);
}
void script_constant_table_reserve_003d8340(LevelLoadMemory& m, LevelLoadHost& h,
                                          std::uint32_t self, std::uint32_t capacity, std::uint32_t stack) {
    h.call_framed(m,0x1396d0,{self,capacity},stack);
}

namespace {
std::uint32_t destroy_script_table_storage(LevelLoadMemory& m, LevelLoadHost& h,
                                          std::uint32_t self,std::uint32_t flags,std::uint32_t stack,
                                          std::uint32_t file=0x49af00) {
    if(!self)return self;
    const auto sp=stack-0x50;
    if(const auto data=r32(m,self+8)){
        heap_enter(m,h);
        try{h.call_framed(m,0x36b130,{0,data,file,0x64},sp);}
        catch(...){heap_leave(m,h);throw;}
        heap_leave(m,h);
    }
    if(static_cast<std::int16_t>(flags)>0)h.call_framed(m,0x100740,{self},sp);
    return self;
}
}
std::uint32_t script_type_table_destroy_003d7280(LevelLoadMemory& m, LevelLoadHost& h,
                                              std::uint32_t self,std::uint32_t flags,std::uint32_t stack) {
    return destroy_script_table_storage(m,h,self,flags,stack);
}
std::uint32_t script_variable_table_destroy_003d8160(LevelLoadMemory& m, LevelLoadHost& h,
                                                  std::uint32_t self,std::uint32_t flags,std::uint32_t stack) {
    return destroy_script_table_storage(m,h,self,flags,stack);
}
std::uint32_t script_constant_table_destroy_003d8250(LevelLoadMemory& m, LevelLoadHost& h,
                                                  std::uint32_t self,std::uint32_t flags,std::uint32_t stack) {
    return destroy_script_table_storage(m,h,self,flags,stack);
}
std::uint32_t script_function_table_destroy_003d83a0(LevelLoadMemory& m, LevelLoadHost& h,
                                                  std::uint32_t self,std::uint32_t flags,std::uint32_t stack) {
    return destroy_script_table_storage(m,h,self,flags,stack);
}

std::uint32_t script_field_vector_destroy_003d7190(LevelLoadMemory& m, LevelLoadHost& h,
                                                  std::uint32_t self,std::uint32_t flags,std::uint32_t stack) {
    return destroy_script_table_storage(m,h,self,flags,stack);
}
std::uint32_t script_variable_member_vector_destroy_00397f80(LevelLoadMemory& m, LevelLoadHost& h,
                                                            std::uint32_t self,std::uint32_t flags,std::uint32_t stack) {
    return destroy_script_table_storage(m,h,self,flags,stack);
}
std::uint32_t script_type_auxiliary_vector_destroy_0013a040(LevelLoadMemory& m, LevelLoadHost& h,
                                                           std::uint32_t self,std::uint32_t flags,std::uint32_t stack) {
    return destroy_script_table_storage(m,h,self,flags,stack);
}
std::uint32_t script_field_vector_slot_003d7370(const LevelLoadMemory& m,std::uint32_t self,std::uint32_t index) {
    return r32(m,self+8)+4U*index;
}
std::uint32_t script_argument_vector_construct_003d6010(LevelLoadMemory& m,std::uint32_t self) {
    return object_vector_construct_001c29f0(m,self);
}
std::uint32_t script_member_function_construct_003d7380(LevelLoadMemory& m,LevelLoadHost& h,
    std::uint32_t self,std::uint32_t name,std::uint32_t function,std::uint32_t result_type,
    std::uint32_t count,std::uint32_t arguments,std::uint32_t stack) {
    const auto sp=stack-0x90,vector=self+8;
    h.call_framed(m,0x3d6010,{vector},sp);
    w8(m,vector+12,1);
    w32(m,self,name);w32(m,self+4,function);w32(m,self+24,result_type);
    w32(m,sp+0x8c,0);
    h.call_framed(m,0x1bac40,{vector,count,sp+0x8c},sp);
    for(std::uint32_t i=0;s32(i)<s32(count);++i){
        const auto data=r32(m,self+16),value=r32(m,arguments+4U*i);
        w32(m,data+4U*i,value);
    }
    return self;
}
void script_enum_vector_clear_003d96c0(LevelLoadMemory& m,std::uint32_t self) {
    w32(m,self+4,0);
}
std::uint32_t script_enum_vector_destroy_003d95d0(LevelLoadMemory& m, LevelLoadHost& h,
                                                 std::uint32_t self,std::uint32_t flags,std::uint32_t stack) {
    if(self)h.call_framed(m,0x3d96c0,{self},stack-0x50);
    return destroy_script_table_storage(m,h,self,flags,stack,0x4bd3f8);
}

namespace {
void release_script_record_data(LevelLoadMemory& m,LevelLoadHost& h,std::uint32_t data,
                                 std::uint32_t line,std::uint32_t sp) {
    heap_enter(m,h);
    try{h.call_framed(m,0x36b130,{0,data,0x4bd3b0,line},sp);}
    catch(...){heap_leave(m,h);throw;}
    heap_leave(m,h);
}
}

std::uint32_t script_variable_record_destroy_003d5dd0(LevelLoadMemory& m,LevelLoadHost& h,
                                                      std::uint32_t self,std::uint32_t flags,std::uint32_t stack) {
    if(!self)return self;
    const auto sp=stack-0x50;
    release_script_record_data(m,h,r32(m,self),0x222,sp);
    if(const auto member=self+8)h.call_framed(m,0x397f80,{member,0xffffffffU},sp);
    if(static_cast<std::int16_t>(flags)>0)h.call_framed(m,0x100740,{self},sp);
    return self;
}

std::uint32_t script_type_record_destroy_003d6f40(LevelLoadMemory& m,LevelLoadHost& h,
                                                  std::uint32_t self,std::uint32_t flags,std::uint32_t stack) {
    if(!self)return self;
    const auto sp=stack-0x70;
    release_script_record_data(m,h,r32(m,self),0x170,sp);
    for(std::uint32_t i=0;s32(i)<s32(r32(m,self+8));++i){
        const auto slot=h.call_framed(m,0x3d7370,{self+4,i},sp);
        const auto field=r32(m,slot);
        heap_enter(m,h);
        try{
            if(field)release_script_record_data(m,h,r32(m,field),0x15c,sp);
            h.call_framed(m,0x36b130,{0,field,0x4bd3b0,0x173},sp);
        }catch(...){heap_leave(m,h);throw;}
        heap_leave(m,h);
    }
    if(const auto member=self+0x24)h.call_framed(m,0x13a040,{member,0xffffffffU},sp);
    if(const auto member=self+0x14)h.call_framed(m,0x3d7280,{member,0xffffffffU},sp);
    if(const auto member=self+4)h.call_framed(m,0x3d7190,{member,0xffffffffU},sp);
    if(static_cast<std::int16_t>(flags)>0)h.call_framed(m,0x100740,{self},sp);
    return self;
}

void script_registry_capture_game_counts_003d7e30(LevelLoadMemory& m) {
    const auto type_count=r32(m,r32(m,0x554f28)+4);
    const auto functions=r32(m,0x554f30),variables=r32(m,0x554f20),constants=r32(m,0x554f18);
    w32(m,0x554f48,type_count);
    w32(m,0x554f50,r32(m,functions+4));
    w32(m,0x554f40,r32(m,variables+4));
    w32(m,0x554f38,r32(m,constants+4));
}

void script_registry_clear_symbol_records_003d7960(LevelLoadMemory& m,LevelLoadHost& h,std::uint32_t stack) {
    const auto sp=stack-0x50;
    const auto last=[&](std::uint32_t global){
        const auto table=r32(m,global);
        return r32(m,r32(m,table+8)+4U*r32(m,table+4)-4U);
    };
    const auto more=[&](std::uint32_t global,std::uint32_t cutoff){
        return s32(r32(m,r32(m,global)+4))>s32(r32(m,cutoff));
    };
    const auto pop=[&](std::uint32_t global){
        const auto table=r32(m,global);
        w32(m,table+4,r32(m,table+4)-1U);
    };
    while(more(0x554f30,0x554f50)){
        const auto record=last(0x554f30);
        heap_enter(m,h);
        try{
            if(record){
                release_script_record_data(m,h,r32(m,record),0x1d8,sp);
                if(const auto member=record+4)h.call_framed(m,0x3d95d0,{member,0},sp);
            }
            h.call_framed(m,0x36b130,{0,record,0x4bd3b0,0xf2},sp);
        }catch(...){heap_leave(m,h);throw;}
        heap_leave(m,h);
        pop(0x554f30);
    }
    while(more(0x554f20,0x554f40)){
        const auto record=last(0x554f20);
        h.call_framed(m,0x136da0,{sp+0x38},sp);
        try{
            h.call_framed(m,0x3d5dd0,{record,0xffffffffU},sp);
            h.call_framed(m,0x36b130,{0,record,0x4bd3b0,0xf8},sp);
        }catch(...){h.call_framed(m,0x12f530,{sp+0x38,0xffffffffU},sp);throw;}
        h.call_framed(m,0x12f530,{sp+0x38,0xffffffffU},sp);
        pop(0x554f20);
    }
    while(more(0x554f18,0x554f38)){
        const auto record=last(0x554f18);
        heap_enter(m,h);
        try{
            if(record){
                release_script_record_data(m,h,r32(m,record),0x1f9,sp);
                if(const auto data=r32(m,record+0x14))release_script_record_data(m,h,data,0x1fc,sp);
            }
            h.call_framed(m,0x36b130,{0,record,0x4bd3b0,0xfe},sp);
        }catch(...){heap_leave(m,h);throw;}
        heap_leave(m,h);
        pop(0x554f18);
    }
    while(more(0x554f28,0x554f48)){
        const auto record=last(0x554f28);
        h.call_framed(m,0x136da0,{sp+0x34},sp);
        try{
            h.call_framed(m,0x3d6f40,{record,0xffffffffU},sp);
            h.call_framed(m,0x36b130,{0,record,0x4bd3b0,0x104},sp);
        }catch(...){h.call_framed(m,0x12f530,{sp+0x34,0xffffffffU},sp);throw;}
        h.call_framed(m,0x12f530,{sp+0x34,0xffffffffU},sp);
        pop(0x554f28);
    }
}


std::uint32_t script_function_construct_003d6030(LevelLoadMemory& m,LevelLoadHost& h,
    std::uint32_t self,std::uint32_t name,std::uint32_t function,std::uint32_t flag,std::uint32_t stack) {
    const auto sp=stack-0x80;
    object_vector_construct_001c29f0(m,self+8); // same three stores as 003d6010
    w8(m,self+0x14,1);
    std::uint32_t owned_name=0;
    if(name){
        const auto length=h.call_framed(m,0x1294f8,{name},sp);
        // ADDIU wraps before the signed division rounded toward zero (003d6088..609c).
        const auto count=static_cast<std::uint32_t>((static_cast<std::int64_t>(s32(length+32U))/32)*32);
        heap_enter(m,h);
        try{owned_name=h.call_framed(m,0x36b180,{0,count,0x4bd3b0,0x130},sp);}
        catch(...){heap_leave(m,h);throw;}
        heap_leave(m,h);
        // Retail memcpy copies the complete padded allocation, including bytes beyond NUL.
        // Valid allocator results are disjoint from the source; no invented zero-fill.
        for(std::uint32_t k=0;k<count;++k)w8(m,owned_name+k,r8(m,name+k));
    }
    w32(m,self,owned_name);w32(m,self+0x18,0);w32(m,self+0x1c,function);
    w32(m,self+0x20,0);w8(m,self+0x34,1);w32(m,self+0x28,0xffffffffU);
    w32(m,self+0x2c,0);w32(m,self+0x24,0);w32(m,self+0x30,0);
    w8(m,self+0x35,flag);w32(m,self+0x38,0);w8(m,self+0x40,0);w8(m,self+0x41,0);
    return self;
}

void script_game_function_register_003d76d0(LevelLoadMemory& m,LevelLoadHost& h,
    std::uint32_t name,std::uint32_t function,std::uint32_t result_type,std::uint32_t count,
    std::uint32_t arguments,std::uint32_t flag,std::uint32_t stack) {
    const auto sp=stack-0x90;
    const auto call=[&](std::uint32_t fn,std::initializer_list<std::uint32_t> args){return h.call_framed(m,fn,args,sp);};
    heap_enter(m,h);std::uint32_t record;
    try{record=call(0x36b180,{0,0x44,0x4bd3b0,0x119});}
    catch(...){heap_leave(m,h);throw;}
    heap_leave(m,h);
    if(record)record=call(0x3d6030,{record,name,function,flag});
    w32(m,sp+0x8c,record);w32(m,record+4,result_type);
    w32(m,r32(m,sp+0x8c)+0x38,1);w32(m,sp+0x88,0);
    call(0x1bac40,{r32(m,sp+0x8c)+8,count,sp+0x88});
    for(std::uint32_t i=0;s32(i)<s32(count);++i){
        const auto current=r32(m,sp+0x8c),value=r32(m,arguments+4U*i);
        w32(m,r32(m,current+0x10)+4U*i,value);
    }
    call(0x3d7910,{r32(m,0x554f20),sp+0x8c});
}

std::uint32_t script_member_function_register_003d84f0(LevelLoadMemory& m,LevelLoadHost& h,
    std::initializer_list<std::uint32_t> registers,std::uint32_t stack) {
    const auto arg=[&](unsigned i){return i<registers.size()?registers.begin()[i]:0U;};
    const auto sp=stack-0x130;
    w32(m,sp+0x108,arg(4));
    for(unsigned i=0;i<3;++i)w32(m,sp+0x118+8*i,arg(5+i));
    const auto owner=r32(m,r32(m,r32(m,0x554f28)+8)+4U*(arg(0)-100U));
    // EE varargs occupy eight-byte slots: three saved registers, then caller stack.
    const auto count=r32(m,sp+0x108);
    for(std::uint32_t i=0;s32(i)<s32(count);++i)
        w32(m,sp+0x60+4*i,r32(m,sp+0x118+8*i));
    const auto call=[&](std::uint32_t fn,std::initializer_list<std::uint32_t> args){return h.call_framed(m,fn,args,sp);};
    heap_enter(m,h);std::uint32_t record;
    try{record=call(0x36b180,{0,0x1c,0x4bd3b0,0xca});}
    catch(...){heap_leave(m,h);throw;}
    heap_leave(m,h);
    if(record)record=call(0x3d7380,{record,arg(3),arg(1),arg(2),r32(m,sp+0x108),sp+0x60});
    w32(m,sp+0xbc,record);
    call(0x3d8720,{owner+0x14,sp+0xbc});
    call(0x3d76d0,{arg(3),arg(1),arg(2),r32(m,sp+0x108),sp+0x60,1});
    return 0;
}

std::uint32_t script_name_with_prefix_003d9280(LevelLoadMemory& m,LevelLoadHost& h,
    std::uint32_t path,std::uint32_t stack) {
    const auto sp=stack-0x40;
    const auto call=[&](std::uint32_t fn,std::initializer_list<std::uint32_t> args){return h.call_framed(m,fn,args,sp);};
    auto name=path;
    if(const auto colon=call(0x129c30,{path,':'})){
        name=colon+1;auto cursor=colon-2;
        while(cursor>path&&r8(m,cursor)!=':')--cursor;
        auto source=cursor>path?cursor+1:path;
        if((r8(m,source)=='c'||r8(m,source)=='n')&&
            (r8(m,0x499c71+static_cast<std::int8_t>(r8(m,source+1)))&1U))++source;
        const auto length=name-source-2;
        call(0x129a70,{0x554f60,source,length});w8(m,0x554f60+length,0);
        call(0x128f58,{0x554f60,0x4bd3d8});
    }else w8(m,0x554f60,0);
    if(r8(m,name)=='e'&&(r8(m,0x499c71+static_cast<std::int8_t>(r8(m,name+1)))&1U))++name;
    call(0x128f58,{0x554f60,name});
    return 0x554f60;
}

std::uint32_t script_global_function_register_003d8740(LevelLoadMemory& m,LevelLoadHost& h,
    std::initializer_list<std::uint32_t> registers,std::uint32_t stack) {
    const auto arg=[&](unsigned i){return i<registers.size()?registers.begin()[i]:0U;};
    const auto sp=stack-0x200;
    w32(m,sp+0x1d0,arg(3));
    for(unsigned i=0;i<4;++i)w32(m,sp+0x1e0+8*i,arg(4+i));
    const auto call=[&](std::uint32_t fn,std::initializer_list<std::uint32_t> args){return h.call_framed(m,fn,args,sp);};
    call(0x3d7e90,{});
    auto name=arg(2);if(const auto colon=call(0x129c30,{name,':'}))name=colon+1;
    const auto normalized=call(0x3d9280,{name});
    call(0x128bd0,{sp+0x50,0x4bd3c8,normalized});
    const auto count=r32(m,sp+0x1d0);
    for(std::uint32_t i=0;s32(i)<s32(count);++i)w32(m,sp+0x150+4*i,r32(m,sp+0x1e0+8*i));
    call(0x3d76d0,{sp+0x50,arg(0),arg(1),r32(m,sp+0x1d0),sp+0x150,0});
    return 0;
}

std::uint32_t script_type_register_003d8c50(LevelLoadMemory& m, LevelLoadHost& h, std::uint32_t name,
                                           std::uint32_t construct, std::uint32_t clone, std::uint32_t id,
                                           std::uint32_t stack) {
    const auto sp=stack-0x70;
    const auto call=[&](std::uint32_t fn,std::initializer_list<std::uint32_t> args) {
        return h.call_framed(m,fn,args,sp);
    };
    call(0x3d7e90,{});
    if (const auto colon=call(0x129c30,{name,0x3a})) name=colon+1;
    if (r8(m,name)==0x63 &&
        (r8(m,0x499c71+static_cast<std::int8_t>(r8(m,name+1)))&1U)) ++name;
    heap_enter(m,h);
    std::uint32_t record;
    try {record=call(0x36b180,{0,0x50,0x4bd3b0,0x79});}
    catch (...) {heap_leave(m,h);throw;}
    heap_leave(m,h);
    if (record) {
        const auto first=call(0x290bb0,{sp+0x64,5});
        call(0x3d8ef0,{record+4,first,1});
        const auto second=call(0x290bb0,{sp+0x60,5});
        call(0x3d8e80,{record+0x14,second,1});
        call(0x3d8e30,{record+0x24});
        w32(m,record,name);w32(m,record+0x34,construct);
        w8(m,record+0x3c,0);w32(m,record+0x40,0xffffffffU);
        w8(m,record+0x44,0);w8(m,record+0x45,clone);
        w32(m,record+0x48,0);w8(m,record+0x4c,id);
    }
    w32(m,sp+0x6c,record);
    w32(m,record+0x38,r32(m,r32(m,0x554f28)+4)+0x64);
    w8(m,r32(m,sp+0x6c)+0x44,1);
    call(0x3d8e10,{r32(m,0x554f28),sp+0x6c});
    return r32(m,r32(m,sp+0x6c)+0x38);
}

std::uint32_t queued_message_iterator_value_003c92d0(const LevelLoadMemory& m, std::uint32_t iterator) {
    return r32(m, iterator) + 8U;
}

void queued_message_iterator_advance_003c92e0(LevelLoadMemory& m, std::uint32_t iterator,
                                             std::uint32_t distance) {
    auto count = s32(distance);
    while (count > 0) {
        w32(m, iterator, r32(m, r32(m, iterator) + 4));
        --count;
    }
    while (count < 0) {
        w32(m, iterator, r32(m, r32(m, iterator)));
        ++count;
    }
}

void queued_message_list_begin_003c9340(LevelLoadMemory& m, std::uint32_t out, std::uint32_t list) {
    w32(m, out, r32(m, list + 8));
}

void queued_message_list_erase_003c9ea0(LevelLoadMemory& m, LevelLoadHost& h, std::uint32_t out,
                                       std::uint32_t list, std::uint32_t first, std::uint32_t last) {
    erase_pointer_list_nodes(m, h, out, list, first, last, 0x4bd198);
}

void queued_message_list_erase_one_003c9fe0(LevelLoadMemory& m, LevelLoadHost& h, std::uint32_t out,
                                           std::uint32_t list, std::uint32_t position) {
    const auto node = r32(m, position);
    w32(m, position, r32(m, node + 4));
    w32(m, r32(m, node) + 4, r32(m, node + 4));
    w32(m, r32(m, node + 4), r32(m, node));
    if (node) {
        heap_enter(m, h);
        try {
            h.call(m, 0x36b130, {0, node, 0x4bd198, 0x64});
        } catch (...) {
            heap_leave(m, h);
            throw;
        }
        heap_leave(m, h);
    }
    w32(m, list, r32(m, list) - 1U);
    w32(m, out, r32(m, position));
}

std::uint32_t queued_message_list_insert_003ca0e0(LevelLoadMemory& m, LevelLoadHost& h, std::uint32_t out,
                                                  std::uint32_t list, std::uint32_t position,
                                                  std::uint32_t value, std::uint32_t stack) {
    const auto sp = stack - 0x90;
    w8(m, sp + 0x8c, 0);
    heap_enter(m, h);
    std::uint32_t allocation;
    try {
        allocation = h.call_framed(m, 0x36b180, {0, 20, 0x4bd188, 0x5c}, sp);
    } catch (...) {
        heap_leave(m, h);
        throw;
    }
    heap_leave(m, h);
    w32(m, sp + 0x78, list + 4);
    w32(m, sp + 0x7c, allocation);
    const auto destination = r32(m, sp + 0x7c) + 8U;
    if (destination) {
        for (std::uint32_t k = 0; k < 3; ++k) w32(m, destination + 4 * k, r32(m, value + 4 * k));
    }
    const auto node = r32(m, sp + 0x7c);
    w32(m, sp + 0x7c, 0);
    const auto at = r32(m, position);
    w32(m, r32(m, at) + 4, node);
    w32(m, node, r32(m, at));
    w32(m, at, node);
    w32(m, node + 4, at);
    w32(m, list, r32(m, list) + 1U);
    w32(m, out, node);
    if (r32(m, sp + 0x7c)) {
        h.call_framed(m, 0x3ca2b0, {sp + 0x78}, sp);
        if (const auto owned = r32(m, sp + 0x7c)) {
            heap_enter(m, h);
            try {
                h.call_framed(m, 0x36b130, {0, owned, 0x4bd198, 0x64}, sp);
            } catch (...) {
                heap_leave(m, h);
                throw;
            }
            heap_leave(m, h);
        }
    }
    return 0;
}

std::uint32_t queued_message_list_temporary_node_003ca2b0(std::uint32_t self) {
    return pointer_list_temporary_node_00139060(self);
}

std::uint32_t queued_message_list_construct_003ca2e0(LevelLoadMemory& m, std::uint32_t list) {
    return pointer_list_construct_00139070(m, list);
}

void queued_message_list_end_003ca3e0(LevelLoadMemory& m, std::uint32_t out, std::uint32_t list) {
    w32(m, out, list + 4);
}

std::uint32_t queued_message_list_destroy_003ca300(LevelLoadMemory& m, LevelLoadHost& h,
                                                  std::uint32_t self, std::uint32_t flags, std::uint32_t stack) {
    return destroy_pointer_list_wrapper(m, h, self, flags, stack, 0x3ca3f0);
}

std::uint32_t queued_message_list_impl_destroy_003ca360(LevelLoadMemory& m, LevelLoadHost& h,
                                                       std::uint32_t self, std::uint32_t flags, std::uint32_t stack) {
    if (self) {
        const auto sp = stack - 0x40;
        h.call_framed(m, 0x3c9340, {sp + 0x38, self}, sp);
        h.call_framed(m, 0x3ca3e0, {sp + 0x34, self}, sp);
        h.call_framed(m, 0x3c9ea0, {sp + 0x3c, self, sp + 0x38, sp + 0x34}, sp);
        if (static_cast<std::int16_t>(flags) > 0) h.call_framed(m, 0x100740, {self}, sp);
    }
    return self;
}

std::uint32_t queued_message_list_base_destroy_003ca3f0(LevelLoadMemory& m, LevelLoadHost& h,
                                                       std::uint32_t self, std::uint32_t flags, std::uint32_t stack) {
    return destroy_pointer_list_nodes(m, h, self, flags, stack, 0x3c9ea0);
}

std::uint32_t queued_message_list_wrapper_destroy_003ca4d0(LevelLoadMemory& m, LevelLoadHost& h,
                                                          std::uint32_t self, std::uint32_t flags, std::uint32_t stack) {
    return destroy_pointer_list_wrapper(m, h, self, flags, stack, 0x3ca360);
}

std::uint32_t queued_message_tree_construct_003ca2c0(LevelLoadMemory& m, std::uint32_t self,
                                                    std::uint32_t compare) {
    w32(m, self, 0);
    w32(m, self + 4, 0);
    w8(m, self + 8, r8(m, compare));
    w32(m, self + 0xc, self + 4);
    return self;
}

std::uint32_t queued_message_tree_destroy_003ca460(LevelLoadMemory& m, LevelLoadHost& h,
                                                   std::uint32_t self, std::uint32_t flags, std::uint32_t stack) {
    if (self) {
        const auto sp = stack - 0x30;
        if (const auto node = r32(m, self + 4)) h.call_framed(m, 0x3ca530, {self, node}, sp);
        if (static_cast<std::int16_t>(flags) > 0) h.call_framed(m, 0x100740, {self}, sp);
    }
    return self;
}

void queued_message_tree_destroy_subtree_003ca530(LevelLoadMemory& m, LevelLoadHost& h,
                                                  std::uint32_t map, std::uint32_t node, std::uint32_t stack) {
    const auto call = [&](std::uint32_t fn, std::initializer_list<std::uint32_t> args) {
        return h.call_framed(m, fn, args, stack - 0x60);
    };
    const auto destroy_grandchild = [&](std::uint32_t grandchild) {
        if (const auto left = r32(m, grandchild)) call(0x3ca530, {map, left});
        if (const auto right = r32(m, grandchild + 4)) call(0x3ca530, {map, right});
        const auto values = call(0x3caa40, {map});
        call(0x3caa10, {values, grandchild + 0xc});
        const auto nodes = call(0x3caa00, {map});
        call(0x3ca9a0, {nodes, grandchild, 1});
    };
    const auto destroy_child = [&](std::uint32_t child) {
        call(0x3caa40, {map});
        call(0x3ca940, {child + 0xc, 0xffffffffU});
        call(0x3caa00, {map});
        call(0x3ca860, {child, 0, 0, 0x4bd178, 0x64});
    };
    destroy_two_level_tree_children(m, node, destroy_grandchild, destroy_child);
    if (node + 0xc && node + 0x10) call(0x3ca3f0, {node + 0x10, 0});
    if (node) {
        heap_enter(m, h);
        try {
            call(0x36b130, {0, node, 0x4bd178, 0x64});
        } catch (...) {
            heap_leave(m, h);
            throw;
        }
        heap_leave(m, h);
    }
}

void queued_message_tree_guarded_delete_003ca860(LevelLoadMemory& m, LevelLoadHost& h,
                                                std::uint32_t node, std::uint32_t pool, std::uint32_t destroy,
                                                std::uint32_t file, std::uint32_t line, std::uint32_t stack) {
    heap_enter(m, h);
    try {
        if (destroy && node) h.call_framed(m, 0x3ca940, {node + 0xc, 0xffffffffU}, stack - 0x70);
        h.call_framed(m, 0x36b130, {pool, node, file, line}, stack - 0x70);
    } catch (...) {
        heap_leave(m, h);
        throw;
    }
    heap_leave(m, h);
}

std::uint32_t queued_message_pair_destroy_003ca940(LevelLoadMemory& m, LevelLoadHost& h,
                                                   std::uint32_t self, std::uint32_t flags, std::uint32_t stack) {
    if (self) {
        const auto sp = stack - 0x30;
        if (self + 4) h.call_framed(m, 0x3ca300, {self + 4, 0}, sp);
        if (static_cast<std::int16_t>(flags) > 0) h.call_framed(m, 0x100740, {self}, sp);
    }
    return self;
}

void queued_message_tree_deallocate_node_003ca9a0(LevelLoadMemory& m, LevelLoadHost& h,
                                                 std::uint32_t, std::uint32_t node, std::uint32_t,
                                                 std::uint32_t stack) {
    if (!node) return;
    const auto sp = stack - 0x30, guard = sp + 0x2c;
    h.call_framed(m, 0x136da0, {guard}, sp);
    try {
        h.call_framed(m, 0x36b130, {0, node, 0x4bd178, 0x64}, sp);
    } catch (...) {
        h.call_framed(m, 0x12f530, {guard, 0xffffffffU}, sp);
        throw;
    }
    h.call_framed(m, 0x12f530, {guard, 0xffffffffU}, sp);
}

std::uint32_t queued_message_tree_node_allocator_003caa00(std::uint32_t self) {
    return object_registry_node_allocator_0040d2b0(self);
}

void queued_message_tree_destroy_pair_003caa10(LevelLoadMemory& m, LevelLoadHost& h,
                                              std::uint32_t, std::uint32_t pair, std::uint32_t stack) {
    if (pair) h.call_framed(m, 0x3ca4d0, {pair + 4, 0xffffffffU}, stack - 0x10);
}

std::uint32_t queued_message_tree_value_allocator_003caa40(std::uint32_t self) {
    return object_registry_value_allocator_0040d2d0(self);
}

void queued_message_release(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t message, std::uint32_t line) {
    w32(m, message + 8, 0);
    heap_enter(m, host);
    try {
        host.call(m, r32(m, r32(m, message) + 8), {message, 0xffffffffU});
        host.call(m, 0x36b130, {0, message, 0x4bd118, line});
    } catch (...) {
        heap_leave(m, host);
        throw;
    }
    heap_leave(m, host);
}

namespace {
std::uint32_t queued_message_node(const LevelLoadMemory& m, std::uint32_t list, std::uint32_t index) {
    auto node = r32(m, list + 8);
    for (std::uint32_t i = 0; i < index; ++i) node = r32(m, node + 4);
    return node;
}
void queued_message_erase_all(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t list,
                              std::uint32_t out, std::uint32_t first, std::uint32_t last) {
    w32(m, last, list + 4);
    w32(m, first, r32(m, list + 8));
    host.call(m, 0x3c9ea0, {out, list, first, last});
}
}

void message_clear_003c8c70(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t stack) {
    const auto sp = stack - 0x50;
    const auto count = s32(r32(m, 0x5435c0));
    for (std::int32_t i = 0; i < count; ++i)
        queued_message_release(m, host, r32(m, queued_message_node(m, 0x5435c0, i) + 0xc), 0x1c2);
    queued_message_erase_all(m, host, 0x5435c0, sp + 0x48, sp + 0x44, sp + 0x40);
}

std::uint32_t message_pump_003c8de0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t stack) {
    const auto sp = stack - 0xd0;
    const auto pending = s32(r32(m, 0x5435c0));
    for (std::int32_t i = 0; i < pending; ++i) {
        const auto message = r32(m, queued_message_node(m, 0x5435c0, i) + 0xc);
        const auto target = r32(m, queued_message_node(m, 0x5435c0, i) + 0x10);
        const auto clone = host.call(m, r32(m, r32(m, message) + 0xc), {message});
        w32(m, sp + 0x90, r32(m, queued_message_node(m, 0x5435c0, i) + 8));
        w32(m, sp + 0x94, clone);
        w32(m, sp + 0x98, target);
        w32(m, sp + 0xc0, 0x5435e4);
        host.call(m, 0x3ca0e0, {sp + 0xc4, 0x5435e0, sp + 0xc0, sp + 0x90});
        queued_message_release(m, host, message, 0x183);
    }
    queued_message_erase_all(m, host, 0x5435c0, sp + 0xbc, sp + 0xb8, sp + 0xb4);
    const auto active = s32(r32(m, 0x5435e0));
    for (std::int32_t i = 0; i < active; ++i) {
        const auto node = queued_message_node(m, 0x5435e0, i);
        const auto target = r32(m, node + 0x10);
        const auto message = r32(m, node + 0xc);
        bool deliver = false;
        if (r8(m, kNetworkGame)) {
            if (r32(m, message + 8) == 0xbebaafdeU && target && r32(m, target + 4) == 0xbebaafdeU)
                deliver = !r8(m, kHostRole) || !host.call(m, r32(m, r32(m, target) + 0x38), {target, message});
        } else if (r32(m, target + 4) == 0xbebaafdeU) {
            deliver = !host.call(m, r32(m, r32(m, target) + 0x38), {target, message});
        }
        if (deliver) host.call(m, r32(m, r32(m, target) + 0xc), {target, message});
        queued_message_release(m, host, message, 0x1ae);
    }
    queued_message_erase_all(m, host, 0x5435e0, sp + 0xb0, sp + 0xac, sp + 0xa8);
    return 1;
}

std::uint32_t object_message_filter_003cc850(LevelLoadMemory& m, LevelLoadHost& host,
                                           std::uint32_t object, std::uint32_t message) {
    return host.call(m, 0x3e1aa0, {0x555070, object, message});
}

std::uint32_t script_message_filter_003e1aa0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t manager,
                                            std::uint32_t object, std::uint32_t message, std::uint32_t stack) {
    if (!r8(m, 0x4938d0)) return 0;
    const auto scratch = stack - 0x90 + 0x50;
    const auto first = host.call(m, r32(m, r32(m, object) + 0x14), {object});
    const auto result = host.call(m, 0x3e0510, {manager, first, message, scratch, 2, 0}) & 0xffU;
    const auto second = host.call(m, r32(m, r32(m, object) + 0x14), {object});
    return host.call(m, 0x3e0510, {manager, second, message, scratch, 2, 1}) ? 1U : result;
}

std::uint32_t human_script_projection_0015c060(const LevelLoadMemory& m, std::uint32_t human) {
    const auto controller = r32(m, human + 0x58);
    return controller ? controller : human;
}

std::uint32_t message_construct_003c9e30(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg, std::uint32_t type) {
    w32(m, msg, kMessageBase);
    w32(m, msg + 4, type);
    w32(m, msg + 0x18, 0);
    w32(m, msg + 0x1c, 0);
    w8(m, msg + 0x20, 5);
    if (r8(m, kNetworkGame) && r8(m, kInLevel)) w32(m, msg + 0xc, host.call(m, 0x42b1a0, {0}));
    return msg;
}

std::uint32_t message_destroy_003c9d60(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg, std::uint32_t flag) {
    if (!msg) return msg;
    w32(m, msg, kMessageBase);
    if (static_cast<std::int16_t>(flag & 0xffffU) > 0) host.call(m, 0x100740, {msg, flag});
    return msg;
}

void net_latency_00429cb0(LevelLoadMemory& m, std::uint32_t delay) {
    if (s32(delay) >= 1000 || s32(delay) < 0) return;
    const auto count = r32(m, 0x5723e8) + 1;
    w32(m, 0x5723e8, count);
    const float total = rf(m, 0x5723e0) + std::bit_cast<float>(0x3a83126fU) * static_cast<float>(s32(delay));
    wf(m, 0x5723e0, total);
    wf(m, 0x5723d8, total / static_cast<float>(s32(count)));
}

std::uint32_t message_construct_received_003c9db0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg,
                                                  std::uint32_t type, std::uint32_t buf) {
    w32(m, msg, kMessageBase);
    w32(m, msg + 4, type);
    w32(m, msg + 0x14, r32(m, buf + 4));
    w32(m, msg + 0x1c, 0);
    w8(m, msg + 0x20, 5);
    w32(m, msg + 0xc, r32(m, buf) >> 2);
    w32(m, msg + 0x18, r8(m, buf) & 3U);
    net_latency_00429cb0(m, host.call(m, 0x42b1a0, {0}) - r32(m, msg + 0xc));
    return msg;
}

std::uint32_t move_message_destroy_0014d270(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg, std::uint32_t flag) {
    if (!msg) return msg;
    w32(m, msg, kMoveMessage);
    w32(m, msg, kActionMessage);
    host.call(m, 0x3c9d60, {msg, 0});
    if (static_cast<std::int16_t>(flag & 0xffffU) > 0) host.call(m, 0x100740, {msg, 0});  // $a1 still 003c9d60's 0
    return msg;
}

std::uint32_t move_message_clone_003e5d70(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg) {
    heap_enter(m, host);
    const auto copy = host.call(m, 0x36b180, {0, 0x60, 0x4bdde8, 0x40e});  // "character.cc"
    heap_leave(m, host);
    if (copy) {
        w32(m, copy, kMessageBase);
        for (std::uint32_t o = 4; o < 0x20; o += 4) w32(m, copy + o, r32(m, msg + o));
        w8(m, copy + 0x20, r8(m, msg + 0x20));
        w32(m, copy, kActionMessage);
        w32(m, copy + 0x24, r32(m, msg + 0x24));
        w8(m, copy + 0x28, r8(m, msg + 0x28));
        copy16(m, copy + 0x30, msg + 0x30);
        copy16(m, copy + 0x40, msg + 0x40);
        for (std::uint32_t o = 0x50; o < 0x5c; o += 4) w32(m, copy + o, r32(m, msg + o));
        w32(m, copy, kMoveMessage);
    }
    w32(m, copy + 0xc, r32(m, msg + 0xc));
    return copy;
}

std::uint32_t move_message_serialise_003e57b0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg,
                                              std::uint32_t key, std::uint32_t typeptr, std::uint32_t, std::uint32_t,
                                              std::uint32_t cap, std::uint32_t buf) {
    std::uint32_t size = 0xffffffffU;
    if (!r32(m, kMoveLast)) {
        heap_enter(m, host);
        const auto first = host.call(m, 0x36b180, {0, 0x60, 0x4bdd08, 0x2c5});  // "character.cc"
        heap_leave(m, host);
        if (first) {
            host.call(m, 0x3c9e30, {first, kActionType});
            w32(m, first, kActionMessage);
            w32(m, first + 0x24, 0);
            w8(m, first + 0x28, 0xd);
            for (std::uint32_t o = 0x30; o < 0x5c; o += 4) w32(m, first + o, 0);
            w32(m, first, kMoveMessage);
        }
        w32(m, kMoveLast, first);
    }
    const auto last = r32(m, kMoveLast);
    if (rf(m, last + 0x30) == rf(m, msg + 0x30) && rf(m, last + 0x34) == rf(m, msg + 0x34) &&
        rf(m, last + 0x38) == rf(m, msg + 0x38))
        return size;
    if (cap < 0x28 || !buf) return size;
    action_header_003ff330(m, host, msg, key, 0, cap, buf);
    if (const auto ground = r32(m, msg + 0x58); ground && r32(m, ground + 0x50) && r32(m, ground + 0x54)) {
        move_ground_relative_003e5a48(m, host, msg, ground, buf);
    } else {
        for (std::uint32_t k = 0; k < 12; k += 4) w32(m, buf + 8 + k, r32(m, msg + 0x30 + k));
        for (std::uint32_t k = 0; k < 16; k += 4) w32(m, buf + 0x14 + k, r32(m, msg + 0x40 + k));
        m.write(buf + 0x26, 2, cvt_w_s(32768.0F * rf(m, msg + 0x54)) & 0xffffU);
    }
    m.write(buf + 0x24, 2, cvt_w_s(8192.0F * rf(m, msg + 0x50)) & 0xffffU);
    if (typeptr) {
        w32(m, typeptr, r32(m, 0x55a210));
        size = 0x28;
    }
    heap_enter(m, host);
    const auto old = r32(m, kMoveLast);
    host.call(m, r32(m, r32(m, old) + 8), {old, 0xffffffffU});
    host.call(m, 0x36b130, {0, old, 0x4bdd08, 0x363});
    heap_leave(m, host);
    w32(m, kMoveLast, host.call(m, r32(m, r32(m, msg) + 0xc), {msg}));
    return size;
}

std::uint32_t net_message_send_003fb020(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t key, std::uint32_t msg,
                                        std::uint32_t client, std::uint32_t a3, std::uint32_t stack) {
    const auto sp = stack - 0x470, type = sp + 0x46c, buf = sp + 0x60;
    const auto clock = host.call(m, 0x42b1a0, {0});
    auto size = host.call(m, r32(m, r32(m, msg) + 0x10), {msg, key, type, clock, r32(m, 0x55c7b8), 0x400, buf});
    const auto done = [&] { return size != 0 ? 1U : 0U; };
    if (!r8(m, kInLevel) || s32(key) < 0 || s32(size) < 0) return done();
    if (r32(m, r32(m, msg + 4)) == r32(m, kActionType)) {
        const auto kind = r8(m, msg + 0x28), action = r32(m, msg + 0x24);
        if (kind == 1 || kind == 0xc || action - 1 < 2 || action == 0x43 || action - 0x3e < 2 || action - 0x39 < 2 ||
            action == 0xd)
            return done();
    }
    const auto flags = r8(m, msg + 0x20);
    if (flags == 1) return done();
    if (flags & 0x15) {
        if (!host.call(m, 0x3fad50, {r32(m, type), size, buf, a3, r32(m, msg + 0x1c)})) size = 0xffffffffU;
    }
    if (r8(m, msg + 0x20) & 8) {
        if (!host.call(m, 0x3fad50, {r32(m, type), size, buf, client, r32(m, msg + 0x1c)})) size = 0xffffffffU;
    }
    if ((r8(m, msg + 0x20) & 2) && !host_or_solo(m)) {
        const auto flag = r32(m, msg + 0x1c);
        host.call(m, 0x2ebba0, {r32(m, kWorld), sp + 0x468});
        if (!host.call(m, 0x3fad50, {r32(m, type), size, buf, r32(m, sp + 0x468), flag})) size = 0xffffffffU;
    }
    return done();
}

std::uint32_t actor_message_send_003c9420(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg,
                                          std::uint32_t target, std::uint32_t transport, std::uint32_t stack) {
    const auto sp = stack - 0x100;
    bool delivered = false;
    if (transport == 1 && (r8(m, msg + 0x20) & 1)) {
        host.call(m, r32(m, r32(m, target) + 0xc), {target, msg});
        delivered = true;
        if (!r8(m, kNetworkGame)) return 1;
    }
    const auto clone = host.call(m, r32(m, r32(m, msg) + 0xc), {msg});
    if (!clone) {
        host.call(m, 0x127358, {0x4bd150, delivered ? msg : target, transport});  // the registers left over
        return 0;
    }
    w32(m, clone + 8, 0xbebaafdeU);
    if (!r8(m, kNetworkGame)) {
        queue_message(m, host, sp + 0xd8, sp + 0xd4, sp + 0x88, transport, clone, target);
        return 1;
    }
    if (!target) return 1;
    const auto slot = [&] { return local_slot(m, host, r8(m, kNetworkGame), r32(m, kWorld)); };
    const auto client_of = [&] { return ((r32(m, target + 0xc) & 0x7f000000U) >> 24) - 1; };
    if (r8(m, kInLevel) && host.call(m, r32(m, r32(m, target) + 0x18), {target})) {
        const auto flags = r8(m, msg + 0x20);
        bool sent = false;
        if (flags & 4) {
            w32(m, msg + 0x18, transport);
            host.call(m, 0x3fb020, {r32(m, target + 0x10), clone, 0xffffffffU, 0xffffffffU});
            sent = true;
        } else if (flags & 8) {
            const auto key = r32(m, target + 0x10);
            const auto here = slot();
            if (host.call(m, 0x3fb340, {key}) != here) {
                w32(m, msg + 0x18, transport);
                const auto k2 = r32(m, target + 0x10);
                host.call(m, 0x3fb020, {k2, clone, host.call(m, 0x3fb340, {k2}), 0xffffffffU});
                sent = true;
            }
        }
        if (!sent) {
            const auto again = r8(m, msg + 0x20);
            if ((again & 2) && !host_or_solo(m)) {
                w32(m, msg + 0x18, transport);
                host.call(m, 0x3fb020, {r32(m, target + 0x10), clone, 0xffffffffU, 0xffffffffU});
            } else if (again & 0x20) {
                const auto c = client_of();
                if (slot() != c) {
                    w32(m, msg + 0x18, transport);
                    host.call(m, 0x3fb020, {r32(m, target + 0x10), clone, client_of(), 0xffffffffU});
                }
            }
        }
    }
    const auto flags = [&] { return r8(m, msg + 0x20); };
    if (!delivered && (flags() & 1)) {
        queue_message(m, host, sp + 0xf8, sp + 0xf4, sp + 0xc8, transport, clone, target);
        return 1;
    }
    if (flags() & 8) {
        const auto key = r32(m, target + 0xc);
        const auto here = slot();
        if (host.call(m, 0x3fb340, {key}) == here) {
            queue_message(m, host, sp + 0xf0, sp + 0xec, sp + 0xb8, transport, clone, target);
            return 1;
        }
    }
    const auto f = flags();
    if ((f & 2) && host_or_solo(m)) {
        queue_message(m, host, sp + 0xe8, sp + 0xe4, sp + 0xa8, transport, clone, target);
        return 1;
    } else if (f & 0x20) {
        const auto c = client_of();
        if (slot() == c) {
            queue_message(m, host, sp + 0xe0, sp + 0xdc, sp + 0x98, transport, clone, target);
            return 1;
        }
    }
    w32(m, clone + 8, 0);
    heap_enter(m, host);
    host.call(m, r32(m, r32(m, clone) + 8), {clone, 0xffffffffU});
    host.call(m, 0x36b130, {0, clone, 0x4bd118, 0x132});  // "message.cc"
    heap_leave(m, host);
    return 1;
}

std::uint32_t actor_message_deliver_003c9350(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg,
                                             std::uint32_t target, std::uint32_t transport, std::uint32_t stack) {
    const auto sp = stack - 0x50;
    if (!target) return 1;
    if (transport == 1) {
        host.call(m, r32(m, r32(m, target) + 0xc), {target, msg});
        return 1;
    }
    const auto clone = host.call(m, r32(m, r32(m, msg) + 0xc), {msg});
    if (!clone) {
        host.call(m, 0x127358, {0x4bd130, target, transport});  // the registers left over
        return 0;
    }
    w32(m, clone + 8, 0xbebaafdeU);
    queue_message(m, host, sp + 0x4c, sp + 0x48, sp + 0x38, transport, clone, target);
    return 1;
}

std::uint32_t move_message_receive_003e4430(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t buf,
                                            std::uint32_t stack) {
    const auto sp = stack - 0x130, msg = sp + 0xc0;
    busy_enter(m);
    if (r8(m, kInLevel)) {
        message_construct_received_003c9db0(m, host, msg, kActionType, buf);  // 003e4940(msg, buf, 0, 0xd)
        w32(m, msg, kActionMessage);
        w32(m, msg + 0x24, 0);
        w8(m, msg + 0x28, 0xd);
        for (std::uint32_t k = 0; k < 12; k += 4) w32(m, msg + 0x30 + k, r32(m, buf + 8 + k));  // 003e4880
        w32(m, msg + 0x3c, 0x3f800000U);
        for (std::uint32_t k = 0; k < 16; k += 4) w32(m, msg + 0x40 + k, r32(m, buf + 0x14 + k));
        const float heading = static_cast<float>(static_cast<std::int16_t>(m.read(buf + 0x24, 2))) * 0.0001220703125F;
        const float speed = static_cast<float>(m.read(buf + 0x26, 2)) * 0.000030517578125F;
        wf(m, msg + 0x50, heading);
        wf(m, msg + 0x54, speed < 1.0F ? speed : 1.0F);
        w32(m, msg + 0x58, 0);
        w32(m, msg, kMoveMessage);
        if (m.read(buf + 0x26, 2) == 0xffffU) move_ground_relative_003e4520(m, host, msg, buf, sp + 0x128);
        if (const auto entry = host.call(m, 0x3fbb10, {r32(m, buf + 4)}))
            host.call(m, 0x3c9350, {msg, r32(m, entry), 0, 0});
        w32(m, msg, kActionMessage);
        host.call(m, 0x3c9d60, {msg, 0});
    }
    w8(m, kBusy, 0);
    return 0x28;
}

void player_net_update_001770f0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t self, std::uint32_t f12,
                                std::uint32_t stack) {
    const auto sp = stack - 0x140;
    if (r8(m, kNetworkGame)) {
        const auto human = r32(m, self + 0x30);
        if (r8(m, human + 0x14)) {
            if (human) {
                if (const auto block = r32(m, human + 0x3584)) w8(m, block + 0x33, r8(m, 0x582b88));
            }
            const auto due = r32(m, self + 0x1c0);
            if (s32(due) < s32(host.call(m, 0x42b1a0, {1}))) {
                const auto me = r32(m, self + 0x30);
                host.call(m, r32(m, r32(m, me) + 0xf4), {sp + 0x100, me});
                std::uint32_t ground = 0;
                if (!host.call(m, r32(m, r32(m, human) + 0xf8), {human, sp + 0xf0})) {
                    for (std::uint32_t k = 0; k < 16; k += 4) w32(m, sp + 0xf0 + k, 0);
                } else if (const auto v = host.call(m, r32(m, r32(m, human) + 0x110), {human})) {
                    ground = r32(m, r32(m, v + 0x64));
                }
                copy16(m, sp + 0x70, sp + 0x100);  // 00151780(m, 0) / (m, 1): the rows
                copy16(m, sp + 0x60, sp + 0x110);
                const float heading = rf(m, sp + 0x78) < rf(m, sp + 0x68)
                                          ? game_atan2f(rf(m, sp + 0x74), rf(m, sp + 0x70))
                                          : game_atan2f(-rf(m, sp + 0x60), rf(m, sp + 0x64));
                const auto msg = sp + 0x80;
                host.call(m, 0x3c9e30, {msg, kActionType});
                w32(m, msg, kActionMessage);
                w32(m, msg + 0x24, 0);
                w8(m, msg + 0x28, 0xd);
                copy16(m, msg + 0x30, sp + 0x130);
                copy16(m, msg + 0x40, sp + 0xf0);
                wf(m, msg + 0x50, heading);
                w32(m, msg + 0x54, 0x3f800000U);
                w32(m, msg + 0x58, ground);
                w32(m, msg, kMoveMessage);
                host.call(m, 0x3c9420, {msg, r32(m, self + 0x30), 0});
                w32(m, msg, kActionMessage);
                host.call(m, 0x3c9d60, {msg, 0});
                w32(m, self + 0x1c0, host.call(m, 0x42b1a0, {1}) + 0xfa);
            }
        }
    }
    host.call(m, 0x24b5d0, {self + 0x50, r32(m, self + 0x1a0), r32(m, self + 0x30), f12});
    host.call(m, 0x24aaf0, {self + 0x50, r32(m, self + 0x1a0), r32(m, self + 0x30)});
    host.call(m, 0x261540, {r32(m, 0x4ffc2c) + 0xd0, 1, r32(m, self + 0x1ac)});
    w32(m, self + 0x1a8, 0);
    w32(m, self + 0x1ac, 0);
}

// ---- the human's network section and the animation fields (checkpoint 132ln5h4; NET_INLEVEL.md 4.15) ----------
void human_weapon_sync_001b2d20(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t human,
                              const NetworkWeaponComparison& comparison) {
    const auto held_weapon = [&] {
        const auto inv = r32(m, human + 0x3524);
        const auto slot = r8(m, inv + 0x84);
        return slot == 6 ? 0xffffffffU : r32(m, inv + slot * 16 + 8);
    };
    if (!r8(m, human + 0x14)) {
        if (!r32(m, human + 0x3584)) {
            const auto entry = host.call(m, 0x3fbb10, {r32(m, human + 0xc)});
            if (entry && r32(m, entry + 0x10)) w32(m, human + 0x3584, r32(m, entry + 0x10));
        }
        const auto block = r32(m, human + 0x3584);
        const auto counters = block ? block + 0x1c : 0U;
        if (!counters) return;
        const auto inv = r32(m, human + 0x3524);
        const auto want = static_cast<std::uint32_t>(static_cast<std::int32_t>(static_cast<std::int16_t>(m.read(counters + 6, 2))));
        if(comparison)comparison(inv,want);
        else if (held_weapon() != want) host.call(m, 0x1439b0, {inv, want});
        return;
    }
    const auto block = r32(m, human + 0x3584);
    const auto counters = block ? block + 0x1c : 0U;
    if (!counters) return;
    const auto want = static_cast<std::uint32_t>(static_cast<std::int32_t>(static_cast<std::int16_t>(m.read(counters + 6, 2))));
    const auto held = held_weapon();
    if (held != want) m.write(counters + 6, 2, held & 0xffffU);
}

// 001b1710's network part (001b173c..001b1bec): runs only in a network game; the rest of the function (from
// 001b1bf0, 0019f6c0 on) is the play's own human update.
void human_network_section_001b1710(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t human, std::uint32_t stack) {
    const auto sp = stack - 0x340;
    if (!r8(m, kNetworkGame)) return;
    const auto block_of = [&] { return r32(m, human + 0x3584); };
    const auto controller_says = [&](std::uint32_t slot) {
        const auto controller = r32(m, human + 0x58);
        return controller && host.call(m, r32(m, r32(m, controller) + slot), {controller}) != 0;
    };
    const auto flashlight_on = [&]() -> std::uint32_t {
        const auto light = r32(m, human + 0x33ec);
        return light && r8(m, light) ? 1U : 0U;
    };
    if (const auto block = block_of()) {
        if (!r8(m, human + 0x14)) {
            if (cvt_w_s(rf(m, human + 0x40)) != cvt_w_s(rf(m, block + 0x38))) {
                bool set = true;
                if (controller_says(0x5c))
                    set = s32(cvt_w_s(rf(m, human + 0x40))) > 0 && s32(cvt_w_s(rf(m, block_of() + 0x38))) > 0;
                if (set) host.call(m, 0x3cc990, {human, cvt_w_s(rf(m, block_of() + 0x38)), 1});
            }
            const auto killed = r8(m, block_of() + 0x35);
            if (r8(m, human + 0x33a5) != killed) w8(m, human + 0x33a5, killed);
            if (flashlight_on() != r8(m, block_of() + 0x52)) {
                const auto light = r32(m, human + 0x33ec);
                const auto want = r8(m, block_of() + 0x52) != 0 ? 1U : 0U;
                if (light) host.call(m, 0x45b610, {light, want});
            }
        } else {
            wf(m, block + 0x38, static_cast<float>(s32(cvt_w_s(rf(m, human + 0x40)))));
            w8(m, block_of() + 0x52, flashlight_on());
            w8(m, block_of() + 0x35, r8(m, human + 0x33a5));
        }
    }
    host.call(m, 0x1b2d20, {human});
    if (controller_says(0x5c)) {
        if (const auto block = block_of(); block && r8(m, block + 0x28)) {
            host.call(m, 0x127358, {0x49e850, r32(m, human + 0xc)});
            host.call(m, 0x2d2110, {block_of()});
        }
        if (r8(m, human + 0x14)) {
            host.call(m, 0x127358, {0x49e880, r32(m, human + 0xc)});
            w8(m, human + 0x14, 0);
        }
    } else if (controller_says(0x58)) {
        if (const auto block = block_of()) {
            w32(m, block + 0x54, host.call(m, 0x42b1a0, {1}));
            const auto now = block_of();
            if (!r8(m, now + 0x28)) host.call(m, 0x2d1d80, {now});
        }
    }
    if (controller_says(0x54) && !r8(m, human + 0x14)) host.call(m, 0x1b2e90, {human});
    const auto block = block_of();
    if (!block || r8(m, human + 0x14)) return;
    auto flags = r32(m, human + 0x3248);
    flags = r8(m, block + 0x50) & 1 ? flags | 1U : flags & ~1U;
    flags = r8(m, block_of() + 0x50) & 2 ? flags | 2U : flags & ~2U;
    w32(m, human + 0x3248, flags);
    w8(m, human + 0x31b3, r8(m, block_of() + 0x50) & 4 ? 1 : 0);
    w8(m, human + 0x31b4, r8(m, block_of() + 0x50) & 8 ? 1 : 0);
    w8(m, human + 0x31b5, r8(m, block_of() + 0x50) & 0x20 ? 1 : 0);
    const auto mode = r8(m, block_of() + 0x51);
    if (mode == 0xc) flags = (flags & 0xbfffffffU) | 0x80000000U;
    else if (mode == 0xb) flags = (flags & 0x7fffffffU) | 0x40000000U;
    else flags &= 0x3fffffffU;
    w32(m, human + 0x3248, flags);
    // action 0x43: the physical's +0x12 / +0x13 (001ad5e0); payload 0 when +0x50 bit 0x40 is set
    const auto payload = r8(m, block_of() + 0x50) & 0x40 ? 0U : 1U;
    const auto msg = sp + 0x100;
    host.call(m, 0x3c9e30, {msg, kActionType});
    w32(m, msg, kActionMessage);
    w32(m, msg + 0x24, 0x43);
    w8(m, msg + 0x28, 1);
    w32(m, msg, 0x4d9320);
    w8(m, msg + 0x2c, payload);
    w8(m, msg + 0x20, 1);
    host.call(m, 0x3c9420, {msg, human, 1});
    w32(m, msg, kActionMessage);
    host.call(m, 0x3c9d60, {msg, 0});
}

// ---- the generators' cEnableMsg / cDisableMsg and 003ce850 (checkpoint 132ln5h11; NET_INLEVEL.md 4.21) --------
namespace {
constexpr std::uint32_t kDisableMessage = 0x4e0860, kEnableMessage = 0x4e0880;

void copy_message_base_members(LevelLoadMemory& m, std::uint32_t copy, std::uint32_t msg) {
    w32(m, copy, kMessageBase);
    for (std::uint32_t o = 4; o < 0x20; o += 4) w32(m, copy + o, r32(m, msg + o));
    w8(m, copy + 0x20, r8(m, msg + 0x20));
}

std::uint32_t generator_message_destroy(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg, std::uint32_t flag,
                                        std::uint32_t vtable, std::uint32_t parent = 0) {
    if (!msg) return msg;
    w32(m, msg, vtable);
    if(parent)w32(m,msg,parent);
    host.call(m, 0x3c9d60, {msg, 0});
    if (static_cast<std::int16_t>(flag & 0xffffU) > 0) host.call(m, 0x100740, {msg, 0});  // $a1 still 003c9d60's 0
    return msg;
}
std::uint32_t generator_message_clone(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg, std::uint32_t name,
                                      std::uint32_t vtable) {
    heap_enter(m, host);
    const auto copy = host.call(m, 0x36b180, {0, 0x28, name, 0x21});
    heap_leave(m, host);
    if (copy) {
        copy_message_base_members(m, copy, msg);
        w32(m, copy, vtable);
        w32(m, copy + 0x24, r32(m, msg + 0x24));
    }
    return copy;
}
std::uint32_t generator_message_serialise(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg, std::uint32_t key,
                                          std::uint32_t typeptr, std::uint32_t cap, std::uint32_t buf,
                                          std::uint32_t type) {
    message_header_003c9ca0(m, host, msg, key, cap, buf);
    w32(m, buf + 8, r32(m, msg + 0x24));
    w32(m, typeptr, r32(m, type));
    return 0xc;
}
std::uint32_t generator_message_receive(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t buf, std::uint32_t slot) {
    NetReceiveGuard guard(m);
    if (r8(m, kInLevel)) {
        if (const auto entry = host.call(m, 0x3fbb10, {r32(m, buf + 4)})) {
            const auto object = r32(m, entry);
            host.call(m, r32(m, r32(m, object) + slot), {object, r32(m, buf + 8)});
        }
    }
    return 0xc;
}
std::uint32_t human_toggle_player(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t client) {
    if (s32(client) >= 0 && host_or_solo(m))
        for (std::uint32_t i = 0; i < 4; ++i)
            if (const auto player = host.call(m, 0x3fb8d0, {i}))
                if (host.call(m, 0x3fb340, {r32(m, player + 0xc)}) == client) return player;
    return 0;
}
}  // namespace

std::uint32_t ai_notice_clone(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t entry, std::uint32_t msg) {
    struct Shape { std::uint32_t entry, vtable, size, file, line, payload; };
    constexpr Shape shapes[]{
        {0x2708c0,0x4dcc30,0x28,0x4a8c30,0x158,4},
        {0x2709d0,0x4dcc50,0x28,0x4a8c40,0x13c,4},
        {0x270ae0,0x4dcc70,0x2c,0x4a8c50,0x11e,5},
        {0x270c00,0x4dcc90,0x2c,0x4a8c80,0xe4,5},
        {0x270d20,0x4dccb0,0x2c,0x4a8c90,0xc7,8},
        {0x270e40,0x4dccd0,0x2c,0x4a8ca0,0xad,8},
        {0x270f60,0x4dccf0,0x2c,0x4a8cc0,0x86,5},
        {0x271070,0x4dcd10,0x24,0x4a8cd0,0x65,0},
        {0x271170,0x4dcd30,0x28,0x4a8ce0,0x4a,4},
    };
    const auto shape=std::find_if(std::begin(shapes),std::end(shapes),
                                  [entry](const Shape& item){return item.entry==entry;});
    if(shape==std::end(shapes))throw std::invalid_argument("Unknown native AI notice clone");
    heap_enter(m,host);
    std::uint32_t copy;
    try { copy=host.call(m,0x36b180,{0,shape->size,shape->file,shape->line}); }
    catch(...) { heap_leave(m,host);throw; }
    heap_leave(m,host);
    if(copy) {
        copy_message_base_members(m,copy,msg);
        w32(m,copy,shape->vtable);
        if(shape->payload)w32(m,copy+0x24,r32(m,msg+0x24));
        if(shape->payload==5)w8(m,copy+0x28,r8(m,msg+0x28));
        else if(shape->payload==8)w32(m,copy+0x28,r32(m,msg+0x28));
    }
    return copy;
}

std::uint32_t ai_notice_destroy(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t entry,
                                std::uint32_t msg, std::uint32_t flag) {
    struct Shape { std::uint32_t entry, vtable, parent; };
    constexpr Shape shapes[]{
        {0x188070,0x4dcc30,0x4dcd70},{0x252610,0x4dcc50,0x4dcd70},
        {0x1a0780,0x4dcc70,0x4dcd70},{0x16dab0,0x4dcc90,0x4dcd70},
        {0x152b10,0x4dccb0,0x4dcd50},{0x152b80,0x4dccd0,0x4dcd50},
        {0x14f910,0x4dccf0,0},{0x16f160,0x4dcd10,0},{0x16f260,0x4dcd30,0x4dcd70},
        {0x152bf0,0x4dcd50,0},{0x16ce80,0x4dcd70,0},
    };
    const auto shape=std::find_if(std::begin(shapes),std::end(shapes),
                                  [entry](const Shape& item){return item.entry==entry;});
    if(shape==std::end(shapes))throw std::invalid_argument("Unknown native AI notice destructor");
    return generator_message_destroy(m,host,msg,flag,shape->vtable,shape->parent);
}

std::uint32_t ai_notice_class_id(const LevelLoadMemory& m, std::uint32_t entry) {
    switch(entry) {
    case 0x26ed40:return r32(m,0x4ff250);
    case 0x26ed80:return r32(m,0x4ff240);
    case 0x26ee00:return r32(m,0x4ff220);
    case 0x26ef20:return r32(m,0x4ff1d0);
    case 0x26ef60:return r32(m,0x4ff1c0);
    case 0x26efa0:return r32(m,0x4ff1b0);
    case 0x26f090:return r32(m,0x4ff148);
    case 0x26f0c0:return r32(m,0x4ff138);
    case 0x26f100:return r32(m,0x4ff128);
    case 0x26efd0:return r32(m,0x4ff198);
    case 0x26f010:return r32(m,0x4ff178);
    default:throw std::invalid_argument("Unknown native AI notice class-ID getter");
    }
}

std::uint32_t disable_message_destroy_0016fc70(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg, std::uint32_t flag) {
    return generator_message_destroy(m, host, msg, flag, kDisableMessage);
}
std::uint32_t enable_message_destroy_0016fd90(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg, std::uint32_t flag) {
    return generator_message_destroy(m, host, msg, flag, kEnableMessage);
}
std::uint32_t disable_message_clone_003ff3b0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg) {
    return generator_message_clone(m, host, msg, 0x4be5a0, kDisableMessage);
}
std::uint32_t enable_message_clone_003ff690(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg) {
    return generator_message_clone(m, host, msg, 0x4be5e0, kEnableMessage);
}
std::uint32_t disable_message_serialise_003ff570(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg,
                                                 std::uint32_t key, std::uint32_t typeptr, std::uint32_t cap,
                                                 std::uint32_t buf) {
    return generator_message_serialise(m, host, msg, key, typeptr, cap, buf, 0x55d4a0);
}
std::uint32_t enable_message_serialise_003ff850(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg,
                                                std::uint32_t key, std::uint32_t typeptr, std::uint32_t cap,
                                                std::uint32_t buf) {
    return generator_message_serialise(m, host, msg, key, typeptr, cap, buf, 0x55d4c0);
}
std::uint32_t disable_message_receive_003ff5d0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t buf) {
    return generator_message_receive(m, host, buf, 0x2c);
}
std::uint32_t enable_message_receive_003ff8b0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t buf) {
    return generator_message_receive(m, host, buf, 0x28);
}
void human_net_enable_001b3a60(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t object, std::uint32_t client) {
    const auto player = human_toggle_player(m, host, client);
    const auto human = r32(m, r32(m, object + 0x58) + 0x30);
    host.call(m, r32(m, r32(m, human) + 0x64), {human, 0xffffffffU});
    if (player && host_or_solo(m)) host.call(m, 0x157800, {r32(m, object + 0x58), player});
}
void human_net_disable_001b3960(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t object, std::uint32_t client) {
    if (s32(client) < 0) host.call(m, r32(m, r32(m, object) + 0x60), {object, 1});
    else if (const auto player = human_toggle_player(m, host, client))
        if (host_or_solo(m)) host.call(m, 0x1573d0, {r32(m, object + 0x58), player});
}
std::uint32_t activate_message_receive_00428ef0(LevelLoadMemory& m, LevelLoadHost& host,
                                               std::uint32_t buf, std::uint32_t stack) {
    NetReceiveGuard guard(m);
    if (r8(m, kInLevel)) {
        const auto entry = host.call(m, 0x3fbb10, {r32(m, buf + 4)});
        std::uint32_t object;
        if (entry) object = r32(m, entry);
        else {
            const auto key = stack - 8;
            w32(m, key, r32(m, buf + 4));
            object = host.call(m, 0x40c540, {key});
        }
        if (object) {
            const bool transfer = std::bit_cast<std::int32_t>(r32(m, buf + 8)) >= 0;
            host.call(m, r32(m, r32(m, object) + 0x20), {object});
            if (transfer) {
                host.call(m, 0x3fb4b0, {r32(m, object + 0x10), r32(m, buf + 8)});
                w8(m, object + 0x14, 0);
            }
        }
    }
    return 0x10;
}

std::uint32_t deactivate_message_receive_00429190(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t buf) {
    NetReceiveGuard guard(m);
    if (r8(m, kInLevel)) {
        if (const auto entry = host.call(m, 0x3fbb10, {r32(m, buf + 4)})) {
            const auto object = r32(m, entry);
            host.call(m, r32(m, r32(m, object) + 0x24), {object});
        }
    }
    return 8;
}

void disable_message_send_003ff650(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg, std::uint32_t key,
                                   std::uint32_t a2) {
    if (r8(m, kNetworkGame)) host.call(m, 0x3fb020, {key, msg, 0xffffffffU, a2});
}
void enable_message_send_003ff930(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg, std::uint32_t key) {
    if (r8(m, kNetworkGame)) host.call(m, 0x3fb020, {key, msg, 0xffffffffU, 0xffffffffU});
}

// ---- cNetPathMsg (004de510) ----
namespace {
constexpr std::uint32_t kNetPathMessage=0x4de510, kNetPathType=0x51f0c0, kNetPathSerialType=0x51f0c8;
}

std::uint32_t net_path_message_destroy_001606c0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg,
                                                std::uint32_t flag) {
    return generator_message_destroy(m,host,msg,flag,kNetPathMessage);
}

std::uint32_t net_path_message_clone_002d7780(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg) {
    heap_enter(m,host);
    const auto copy=host.call(m,0x36b180,{0,0x44,0x4ad740,0x28});
    heap_leave(m,host);
    if(copy){
        w32(m,copy,kMessageBase);
        for(std::uint32_t off=4;off<0x20;off+=4)w32(m,copy+off,r32(m,msg+off));
        w8(m,copy+0x20,r8(m,msg+0x20));
        w32(m,copy,kNetPathMessage);
        for(std::uint32_t off=0x24;off<=0x30;off+=4)w32(m,copy+off,r32(m,msg+off));
        w8(m,copy+0x34,r8(m,msg+0x34));
        for(std::uint32_t off=0x38;off<=0x40;off+=4)w32(m,copy+off,r32(m,msg+off));
    }
    return copy;
}

void net_path_message_destination_002d79a0(LevelLoadMemory& m, std::uint32_t msg, std::uint32_t out) {
    for(std::uint32_t off=0;off<12;off+=4)w32(m,out+off,r32(m,msg+0x38+off));
    w32(m,out+12,0x3f800000);
}

std::uint32_t net_path_message_serialise_002d79d0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg,
                                                  std::uint32_t key, std::uint32_t typeptr, std::uint32_t cap,
                                                  std::uint32_t buf) {
    if(cap<0x20||!buf)return 0xffffffffU;
    message_header_003c9ca0(m,host,msg,key,cap,buf);
    w32(m,buf+8,r32(m,msg+0x2c));
    w32(m,buf+0xc,r32(m,msg+0x30));
    w8(m,buf+0x10,r8(m,msg+0x34));
    for(std::uint32_t off=0;off<12;off+=4)w32(m,buf+0x14+off,r32(m,msg+0x38+off));
    w32(m,msg+0x1c,0x40);
    if(!typeptr)return 0xffffffffU;
    w32(m,typeptr,r32(m,kNetPathSerialType));
    return 0x20;
}

std::uint32_t net_path_message_receive_002d7a80(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t buf,
                                                std::uint32_t stack) {
    const auto sp=stack-0xa0, msg=sp+0x40;
    NetReceiveGuard guard(m);
    if(r8(m,kInLevel)){
        message_construct_received_003c9db0(m,host,msg,kNetPathType,buf);
        w32(m,msg,kNetPathMessage);
        for(std::uint32_t off=0x38;off<=0x40;off+=4)w32(m,msg+off,0xbf800000);
        w32(m,msg+0x2c,0xffffffffU);w32(m,msg+0x30,0xffffffffU);
        for(std::uint32_t off=0;off<12;off+=4)w32(m,msg+0x38+off,r32(m,buf+0x14+off));
        w8(m,msg+0x34,r8(m,buf+0x10));
        w32(m,msg+0x2c,r32(m,buf+8));w32(m,msg+0x30,r32(m,buf+0xc));
        w32(m,sp+0x98,r32(m,buf+4));
        const auto node=rb_map_find(m,kNetMap,r32(m,sp+0x98));
        w32(m,sp+0x90,node);w32(m,sp+0x8c,kNetMap+4);w32(m,sp+0x94,kNetMap+4);
        try {
            if(node!=kNetMap+4)host.call(m,0x3c9350,{msg,r32(m,node+0x10),0,0});
        }catch(...){
            w32(m,msg,kNetPathMessage);
            host.call(m,0x3c9d60,{msg,0});
            throw;
        }
        w32(m,msg,kNetPathMessage);
        host.call(m,0x3c9d60,{msg,0});
    }
    return 0x20;
}

void net_path_message_send_002d7be0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg,
                                    std::uint32_t key, std::uint32_t route) {
    const auto count=r32(m,route+0x28);
    const auto nodes=r32(m,route+0x20);
    w32(m,msg+0x2c,count?r32(m,nodes+4*(count-1)):0xffffffffU);
    w32(m,msg+0x30,count?r32(m,nodes):0xffffffffU);
    for(std::uint32_t off=0;off<12;off+=4)w32(m,msg+0x38+off,r32(m,route+off));
    w8(m,msg+0x34,s32(r32(m,route+0x10))<0?1:0);
    host.call(m,0x3fb020,{key,msg,0xffffffffU,0xffffffffU});
}

// ---- cNetNPCMsgs (134lt6): the NPC command channel 002d7290 (key 0x0051f0a8, vtable 0x004de4d0, type *0x0051f0a0) ----
std::uint32_t npc_message_destroy_002d6380(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg, std::uint32_t flag) {
    return generator_message_destroy(m, host, msg, flag, 0x4de4d0);  // DEFINE_VTABLE_BASE_DTOR(cNetNPCMsgs_dtor, 004de4d0)
}
std::uint32_t npc_message_clone_002d6250(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg) {
    // NetNPC_18.c: 0x3c bytes ("NetNPCMsgs.hh" 0x26): +4..+1c, byte +20, then the 16 bytes at +24 and the 8 at +34.
    heap_enter(m, host);
    const auto copy = host.call(m, 0x36b180, {0, 0x3c, 0, 0x26});  // PORT-ONLY: no file-name pointer (debug only)
    heap_leave(m, host);
    if (copy) {
        w32(m, copy, kMessageBase);
        for (std::uint32_t o = 4; o < 0x20; o += 4) w32(m, copy + o, r32(m, msg + o));
        w8(m, copy + 0x20, r8(m, msg + 0x20));
        w32(m, copy, 0x4de4d0);
        for (std::uint32_t o = 0x24; o < 0x3c; o += 4) w32(m, copy + o, r32(m, msg + o));
    }
    return copy;
}
std::uint32_t npc_message_serialise_002d7100(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg,
                                             std::uint32_t key, std::uint32_t typeptr, std::uint32_t cap,
                                             std::uint32_t buf) {
    // DEFINE_MESSAGE_PACK(cNetNPCMsgs_Pack, 0x18, D_0051F0A0): +8 the type byte (s8 +2c), +c / +10 / +14 = +30 / +34 / +38.
    if (cap < 0x18 || !buf) return 0xffffffffU;
    message_header_003c9ca0(m, host, msg, key, cap, buf);
    w8(m, buf + 8, r8(m, msg + 0x2c));
    w32(m, buf + 0xc, r32(m, msg + 0x30));
    w32(m, buf + 0x10, r32(m, msg + 0x34));
    w32(m, buf + 0x14, r32(m, msg + 0x38));
    if (!typeptr) return 0xffffffffU;
    w32(m, typeptr, r32(m, 0x51f0a0));
    return 0x18;
}
std::uint32_t nearest_player_003ce850(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t object,
                                      std::uint32_t outdist, std::uint32_t stack) {
    const auto sp = stack - 0x90;
    auto best = host.call(m, 0x40bf10, {});
    float dist = std::bit_cast<float>(0x4cbebc20U);  // 1.0e8
    for (std::uint32_t c = 0; c < 4; ++c) {
        const auto player = host.call(m, 0x3fb8d0, {c});
        if (!player) continue;
        host.call(m, r32(m, r32(m, object) + 0xc0), {sp + 0x80, object, 0xffffffffU});
        host.call(m, r32(m, r32(m, player) + 0xc0), {sp + 0x70, player, 0xffffffffU});
        // vsub.xyzw, vmul.xyz, vmulax.x / vmadday.x / vmaddz.x with vf3.x = 1: (x*x + y*y) + z*z
        const float dx = rf(m, sp + 0x80) - rf(m, sp + 0x70), dy = rf(m, sp + 0x84) - rf(m, sp + 0x74),
                    dz = rf(m, sp + 0x88) - rf(m, sp + 0x78);
        const float d = (dx * dx + dy * dy) + dz * dz;
        if (!std::isfinite(d)) throw std::runtime_error("003ce850: non-finite distance (the VU clamp is not hosted)");
        if (d < dist) {
            dist = d;
            best = player;
        }
    }
    if (outdist) wf(m, outdist, dist);
    return best;
}

// ---- the generator's spawn message (vtable 0x004de240; checkpoint 132ln5h12; NET_INLEVEL.md 4.22) -------------
namespace {
constexpr std::uint32_t kSpawnMessage = 0x4de240, kSpawnType = 0x51f058, kSpawnSerialType = 0x51f060;
}  // namespace

std::uint32_t spawn_message_destroy_0021df80(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg,
                                             std::uint32_t flag) {
    return generator_message_destroy(m, host, msg, flag, kSpawnMessage);
}

std::uint32_t spawn_message_clone_002d0ee0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg) {
    heap_enter(m, host);
    const auto copy = host.call(m, 0x36b180, {0, 0x70, 0x4ad520, 0x22});
    heap_leave(m, host);
    if (copy) {
        w32(m, copy, kMessageBase);
        for (std::uint32_t o = 4; o < 0x20; o += 4) w32(m, copy + o, r32(m, msg + o));
        w8(m, copy + 0x20, r8(m, msg + 0x20));
        w32(m, copy, kSpawnMessage);
        for (std::uint32_t o = 0x30; o < 0x4c; o += 4) w32(m, copy + o, r32(m, msg + o));  // +0x4c not copied
        for (std::uint32_t o = 0x50; o < 0x64; o += 4) w32(m, copy + o, r32(m, msg + o));
    }
    return copy;
}

std::uint32_t spawn_message_serialise_002d1100(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg,
                                               std::uint32_t key, std::uint32_t typeptr, std::uint32_t cap,
                                               std::uint32_t buf) {
    if (cap < 0x34 || !buf) return 0xffffffffU;
    message_header_003c9ca0(m, host, msg, key, cap, buf);
    for (std::uint32_t i = 0; i < 3; ++i) {
        w32(m, buf + 8 + 4 * i, r32(m, msg + 0x50 + 4 * i));
        w32(m, buf + 0x14 + 4 * i, r32(m, msg + 0x40 + 4 * i));
        w32(m, buf + 0x20 + 4 * i, r32(m, msg + 0x30 + 4 * i));
    }
    w32(m, buf + 0x2c, r32(m, msg + 0x5c));
    w32(m, buf + 0x30, r32(m, msg + 0x60));
    if (!typeptr) return 0xffffffffU;
    w32(m, typeptr, r32(m, kSpawnSerialType));
    return 0x34;
}

std::uint32_t spawn_message_build_002d1290(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg,
                                           std::uint32_t buf, std::uint32_t stack) {
    host.call(m, 0x3c9e30, {msg, kSpawnType});
    w32(m, msg, kSpawnMessage);
    for (std::uint32_t i = 0; i < 3; ++i) {
        w32(m, msg + 0x50 + 4 * i, r32(m, buf + 8 + 4 * i));
        w32(m, msg + 0x40 + 4 * i, r32(m, buf + 0x14 + 4 * i));
        w32(m, msg + 0x30 + 4 * i, r32(m, buf + 0x20 + 4 * i));
    }
    w32(m, msg + 0x4c, r32(m, stack - 4));  // the quadword store carries the frame's unwritten word
    w32(m, msg + 0x3c, 0x3f800000);
    w32(m, msg + 0x5c, r32(m, buf + 0x2c));
    w32(m, msg + 0x60, r32(m, buf + 0x30));
    return msg;
}

std::uint32_t spawn_message_receive_002d11d0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t buf,
                                             std::uint32_t stack) {
    const auto sp = stack - 0xb0;
    busy_enter(m);
    if (r8(m, kInLevel)) {
        host.call(m, 0x2d1290, {sp + 0x30, buf});
        if (host.call(m, 0x3fbb10, {r32(m, buf + 4)})) {
            w32(m, sp + 0xa8, r32(m, buf + 4));
            const auto entry = net_map_index_002d1360(m, host, kNetMap, r32(m, sp + 0xa8));
            host.call(m, 0x3c9350, {sp + 0x30, r32(m, entry + 4), 0, 0});
        }
        w32(m, sp + 0x30, kSpawnMessage);
        host.call(m, 0x3c9d60, {sp + 0x30, 0});
    }
    w8(m, kBusy, 0);
    return 0x34;
}

// ---- the generator's despawn message (vtable 0x004de260; checkpoint 132ln5h14; NET_INLEVEL.md 4.24) ------------
namespace {
constexpr std::uint32_t kDespawnMessage = 0x4de260, kDespawnType = 0x51f068, kDespawnSerialType = 0x51f070;
}  // namespace

std::uint32_t despawn_message_destroy_00220350(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg,
                                               std::uint32_t flag) {
    return generator_message_destroy(m, host, msg, flag, kDespawnMessage);
}

std::uint32_t despawn_message_clone_002d15c0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg) {
    heap_enter(m, host);
    const auto copy = host.call(m, 0x36b180, {0, 0x34, 0x4ad570, 0x1a});
    heap_leave(m, host);
    if (copy) {
        w32(m, copy, kMessageBase);
        for (std::uint32_t o = 4; o < 0x20; o += 4) w32(m, copy + o, r32(m, msg + o));
        w8(m, copy + 0x20, r8(m, msg + 0x20));
        w32(m, copy, kDespawnMessage);
        for (std::uint32_t o = 0x24; o < 0x34; o += 4) w32(m, copy + o, r32(m, msg + o));
    }
    return copy;
}

std::uint32_t despawn_message_serialise_002d1790(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg,
                                                 std::uint32_t key, std::uint32_t typeptr, std::uint32_t cap,
                                                 std::uint32_t buf) {
    if (cap < 0x10 || !buf) return 0xffffffffU;
    message_header_003c9ca0(m, host, msg, key, cap, buf);
    w32(m, buf + 8, r32(m, msg + 0x2c));
    w32(m, buf + 0xc, r32(m, msg + 0x30));
    if (!typeptr) return 0xffffffffU;
    w32(m, typeptr, r32(m, kDespawnSerialType));
    return 0x10;
}

std::uint32_t despawn_message_receive_002d1810(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t buf,
                                               std::uint32_t stack) {
    const auto sp = stack - 0x90, msg = sp + 0x40;
    busy_enter(m);
    if (r8(m, kInLevel)) {
        host.call(m, 0x3c9e30, {msg, kDespawnType});
        w32(m, msg, kDespawnMessage);
        w32(m, msg + 0x2c, r32(m, buf + 8));
        w32(m, msg + 0x30, r32(m, buf + 0xc));
        w32(m, sp + 0x88, r32(m, buf + 4));
        const auto node = rb_map_find(m, kNetMap, r32(m, sp + 0x88));  // 001bb080
        w32(m, sp + 0x7c, node);
        w32(m, sp + 0x78, kNetMap + 4);  // 0021d360 / 0021d350: the end
        w32(m, sp + 0x84, kNetMap + 4);
        if (node != kNetMap + 4) {
            w32(m, sp + 0x80, r32(m, buf + 4));
            const auto entry = net_map_index_002d1360(m, host, kNetMap, r32(m, sp + 0x80));
            host.call(m, 0x3c9350, {msg, r32(m, entry + 4), 0, 0});
        }
        w32(m, msg, kDespawnMessage);
        host.call(m, 0x3c9d60, {msg, 0});
    }
    w8(m, kBusy, 0);
    return 0x10;
}

// ---- the NPC copy message cNetCopyMsg (vtable 0x004de110; 134lt11; NET_INLEVEL.md "The NPC ownership transfer") --
namespace {
constexpr std::uint32_t kCopyMessage = 0x4de110, kCopyType = 0x51ee58, kCopySerialType = 0x51ee50;
void transfer_words(LevelLoadMemory& m, std::uint32_t to, std::uint32_t from,
                    std::uint32_t begin, std::uint32_t end) {
    for (auto o = begin; o < end; o += 4) w32(m, to + o, r32(m, from + o));
}

void transfer_bytes(LevelLoadMemory& m, std::uint32_t to, std::uint32_t from,
                    std::uint32_t begin, std::uint32_t end) {
    for (auto o = begin; o < end; ++o) w8(m, to + o, r8(m, from + o));
}

void transfer_quad(LevelLoadMemory& m, std::uint32_t to, std::uint32_t from) {
    const std::array<std::uint32_t, 4> q{r32(m, from), r32(m, from + 4), r32(m, from + 8), r32(m, from + 12)};
    for (std::uint32_t i = 0; i < q.size(); ++i) w32(m, to + 4 * i, q[i]);
}

void transfer_awareness_tail(LevelLoadMemory& m, std::uint32_t to, std::uint32_t from) {
    transfer_quad(m, to + 0x10, from + 0x10);
    w8(m, to + 0x20, r8(m, from + 0x20));
    transfer_words(m, to, from, 0x24, 0x38);
    transfer_bytes(m, to, from, 0x38, 0x3d);
}

void transfer_wire_members(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t to, std::uint32_t from) {
    host.call(m, 0x2c5f20, {to, from});
    // Both wire directions load all four float words before storing any; the clone instead copies +fc as a byte.
    transfer_quad(m, to + 0xf0, from + 0xf0);
    w32(m, to + 0x100, r32(m, from + 0x100));
    host.call(m, 0x2c5ee0, {to + 0x110, from + 0x110});
    host.call(m, 0x2c5e50, {to + 0x140, from + 0x140});
    host.call(m, 0x2c5e20, {to + 0x1b0, from + 0x1b0});
    w32(m, to + 0x1d0, r32(m, from + 0x1d0));
    for (std::uint32_t o = 0x1e0; o < 0x2e0; o += 0x40)
        host.call(m, 0x2c5d90, {to + o, from + o});
}
}  // namespace

std::uint32_t transfer_vector_copy_00132020(LevelLoadMemory& m, std::uint32_t to, std::uint32_t from) {
    transfer_quad(m, to, from);
    return to;
}

std::uint32_t transfer_state_copy_002c5a70(LevelLoadMemory& m, std::uint32_t to, std::uint32_t from) {
    w32(m, to, r32(m, from));
    return to;
}

std::uint32_t transfer_regions_copy_002c5a80(LevelLoadMemory& m, std::uint32_t to, std::uint32_t from) {
    transfer_words(m, to, from, 0, 0x24);
    return to;
}

std::uint32_t npc_transfer_assign_002c5f20(LevelLoadMemory& m, std::uint32_t to, std::uint32_t from) {
    transfer_words(m, to, from, 0, 0x98);
    transfer_quad(m, to + 0xa0, from + 0xa0);
    transfer_words(m, to, from, 0xb0, 0xdc);
    transfer_bytes(m, to, from, 0xdc, 0xe2);
    w32(m, to + 0xe4, r32(m, from + 0xe4));
    return to;
}

std::uint32_t ai_target_transfer_assign_002c5ee0(LevelLoadMemory& m, std::uint32_t to, std::uint32_t from) {
    transfer_quad(m, to, from);
    transfer_words(m, to, from, 0x10, 0x20);
    transfer_bytes(m, to, from, 0x20, 0x22);
    return to;
}

std::uint32_t path_navigator_transfer_assign_002c5e50(LevelLoadMemory& m, std::uint32_t to, std::uint32_t from) {
    for (std::uint32_t o = 0; o < 0x40; o += 0x10) transfer_quad(m, to + o, from + o);
    transfer_words(m, to, from, 0x40, 0x60);
    w8(m, to + 0x60, r8(m, from + 0x60));
    return to;
}

std::uint32_t path_transfer_assign_002c5e20(LevelLoadMemory& m, std::uint32_t to, std::uint32_t from) {
    transfer_quad(m, to, from);
    transfer_words(m, to, from, 0x10, 0x1c);
    return to;
}

std::uint32_t target_awareness_assign_002c5d90(LevelLoadMemory& m, std::uint32_t to, std::uint32_t from) {
    const auto x = r32(m, from), y = r32(m, from + 4);
    w32(m, to, x);
    w32(m, to + 4, y);
    w32(m, to + 8, r32(m, from + 8));
    transfer_awareness_tail(m, to, from);
    return to;
}

std::uint32_t state_machine_change_0016e170(LevelLoadMemory& m, std::uint32_t self, std::uint32_t value,
                                           std::uint32_t priority) {
    if (s32(priority) < s32(r32(m, self + 8))) return 0;
    w32(m, self + 4, value);
    w8(m, self + 0xc, 1);
    w32(m, self + 8, priority);
    return 1;
}

std::uint32_t npc_transfer_construct_0015ad10(LevelLoadMemory& m, std::uint32_t self) {
    for (std::uint32_t o = 0x5c; o < 0x80; o += 4) w32(m, self + o, 0);
    return self;
}

std::uint32_t ai_transfer_construct_0015acd0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t self) {
    w32(m, self, 0);
    w32(m, self + 8, 0);
    host.call(m, 0x16e170, {self, 0, 0});
    return self;
}

std::uint32_t ai_target_transfer_construct_0015acc0(std::uint32_t self) { return self; }
std::uint32_t path_navigator_transfer_construct_0015acb0(std::uint32_t self) { return self; }
std::uint32_t path_transfer_construct_0015aca0(std::uint32_t self) { return self; }

std::uint32_t transfer_object_id_construct_0015ac90(LevelLoadMemory& m, std::uint32_t self, std::uint32_t value) {
    w32(m, self, value);
    return self;
}

std::uint32_t target_awareness_construct_0015ac70(LevelLoadMemory& m, std::uint32_t self) {
    w32(m, self + 4, 0xfffffffeU);
    w32(m, self, 0);
    w32(m, self + 8, 0xffffffffU);
    return self;
}

std::uint32_t network_transfer_construct_001584b0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t self) {
    npc_transfer_construct_0015ad10(m, self);
    ai_transfer_construct_0015acd0(m, host, self + 0xf0);
    transfer_object_id_construct_0015ac90(m, self + 0x1d0, 0xffffffffU);
    for (std::uint32_t o = 0x1e0; o < 0x2e0; o += 0x40) target_awareness_construct_0015ac70(m, self + o);
    return self;
}

std::uint32_t network_transfer_copy_002c5590(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t to,
                                            std::uint32_t from) {
    transfer_words(m, to, from, 0, 0x5c);
    host.call(m, 0x2c5a80, {to + 0x5c, from + 0x5c});
    transfer_words(m, to, from, 0x80, 0x98);
    host.call(m, 0x132020, {to + 0xa0, from + 0xa0});
    host.call(m, 0x2c5a70, {to + 0xb0, from + 0xb0});
    transfer_words(m, to, from, 0xb4, 0xdc);
    transfer_bytes(m, to, from, 0xdc, 0xe2);
    w32(m, to + 0xe4, r32(m, from + 0xe4));
    transfer_words(m, to, from, 0xf0, 0xfc);
    w8(m, to + 0xfc, r8(m, from + 0xfc));
    w32(m, to + 0x100, r32(m, from + 0x100));
    ai_target_transfer_assign_002c5ee0(m, to + 0x110, from + 0x110);
    for (std::uint32_t o = 0x140; o < 0x180; o += 0x10)
        host.call(m, 0x132020, {to + o, from + o});
    transfer_words(m, to, from, 0x180, 0x1a0);
    w8(m, to + 0x1a0, r8(m, from + 0x1a0));
    path_transfer_assign_002c5e20(m, to + 0x1b0, from + 0x1b0);
    w32(m, to + 0x1d0, r32(m, from + 0x1d0));
    for (std::uint32_t o = 0x1e0; o < 0x2e0; o += 0x40) {
        transfer_words(m, to + o, from + o, 0, 0xc);
        transfer_awareness_tail(m, to + o, from + o);
    }
    return to;
}

std::uint32_t copy_message_destroy_002c5460(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg, std::uint32_t flag) {
    if (!msg) return msg;
    w32(m, msg, kCopyMessage);
    host.call(m, 0x3c9d60, {msg, 0});
    if (static_cast<std::int16_t>(flag & 0xffffU) > 0) host.call(m, 0x100740, {msg, 0});
    return msg;
}

std::uint32_t copy_message_clone_002c54c0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg) {
    heap_enter(m, host);
    const auto copy = host.call(m, 0x36b180, {0, 0x310, 0x4ac8e8, 0x16});   // "NetCopyMsg.hh" (0x004ac8e8), line 0x16
    heap_leave(m, host);
    if (copy) {
        w32(m, copy, kMessageBase);                                            // cMessage_ctor_cMessageR
        for (std::uint32_t o = 4; o < 0x20; o += 4) w32(m, copy + o, r32(m, msg + o));
        w8(m, copy + 0x20, r8(m, msg + 0x20));
        w32(m, copy, kCopyMessage);
        w32(m, copy + 0x24, r32(m, msg + 0x24));
        host.call(m, 0x2c5590, {copy + 0x30, msg + 0x30});
    }
    return copy;
}

std::uint32_t copy_message_serialise_002c5c80(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg, std::uint32_t key,
                                              std::uint32_t typeptr, std::uint32_t cap, std::uint32_t buf) {
    if (cap < 0x2f0 || !buf) return 0xffffffffU;
    message_header_003c9ca0(m, host, msg, key, cap, buf);
    w32(m, buf + 8, r32(m, msg + 0x24));
    transfer_wire_members(m, host, buf + 0x10, msg + 0x30);
    if (!typeptr) return 0xffffffffU;
    w32(m, typeptr, r32(m, kCopySerialType));
    return 0x2f0;
}

std::uint32_t copy_message_build_002c60f0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg, std::uint32_t buf) {
    host.call(m, 0x3c9e30, {msg, kCopyType});
    w32(m, msg, kCopyMessage);
    const auto payload = msg + 0x30;
    host.call(m, 0x15ad10, {payload});
    host.call(m, 0x15acd0, {payload + 0xf0});
    host.call(m, 0x15acc0, {payload + 0x110});
    host.call(m, 0x15acb0, {payload + 0x140});
    host.call(m, 0x15aca0, {payload + 0x1b0});
    host.call(m, 0x15ac90, {payload + 0x1d0, 0xffffffffU});
    for (std::uint32_t o = 0x1e0; o < 0x2e0; o += 0x40) host.call(m, 0x15ac70, {payload + o});
    w32(m, msg + 0x24, r32(m, buf + 8));
    transfer_wire_members(m, host, payload, buf + 0x10);
    return msg;
}

std::uint32_t copy_message_receive_002c5b80(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t buf, std::uint32_t stack) {
    const auto sp = stack - 0x340, msg = sp + 0x20, id = sp + 0x338;
    busy_enter(m);
    if (r8(m, kInLevel)) {
        w32(m, id, r32(m, buf + 8));
        host.call(m, 0x2c60f0, {msg, buf});
        const auto object = host.call(m, 0x40c540, {id});
        const auto ctl = [&] { return r32(m, object + 0x58); };
        if (object && ctl() && host.call(m, r32(m, r32(m, ctl()) + 0x44), {ctl()}) &&
            (host.call(m, r32(m, r32(m, ctl()) + 0x88), {ctl()}) & 0xffU) == 2)
            host.call(m, 0x2d5ee0, {ctl(), msg + 0x30});                    // cNetNPC_ConvertToNpc
        host.call(m, 0x42ce10, {id});
        w32(m, msg, kCopyMessage);
        host.call(m, 0x3c9d60, {msg, 0});
    }
    w8(m, kBusy, 0);
    return 0x2f0;
}

// ---- the NPC ownership transfer's NetObjectMgr part (134lt13; NET_INLEVEL.md "The NPC ownership transfer") --------
namespace {
constexpr std::uint32_t kPendingCopies = 0x5826e0;   // map<cObjectId, cMessage*>: AddCopyMsg / TransferRequest
constexpr std::uint32_t kTransferRecvMessage = 0x4e1160, kTransferRecvType = 0x583990, kTransferRecvSerialType = 0x583988;
constexpr std::uint32_t kEnabledList = 0x4ea1b0;     // npc.cc's std::list<cEnabledListItem*>

std::string transfer_hex(std::uint32_t v) {
    constexpr char digits[] = "0123456789abcdef";
    std::string s(8, '0');
    for (int i = 7; i >= 0; --i, v >>= 4) s[static_cast<std::size_t>(i)] = digits[v & 0xfU];
    return s;
}

// MW's delete of a cMessage in NetObjectMgr.cc: the allocator guard, the virtual destructor (+8) with -1 (it frees
// nothing), 0036b130(0, msg, "NetObjectMgr.cc" 0x004bfb00, line), the guard's end. There is no null test.
void release_transfer_message(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg, std::uint32_t line,
                              std::uint32_t at) {
    if (!msg)
        throw std::runtime_error(transfer_hex(at) + ": the release of a null message (the original calls its "
                                                    "destructor through null)");
    heap_enter(m, host);
    host.call(m, r32(m, r32(m, msg) + 8), {msg, 0xffffffffU});
    host.call(m, 0x36b130, {0, msg, 0x4bfb00, line});
    heap_leave(m, host);
}
}  // namespace

void net_add_copy_msg_0042d310(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t idp, std::uint32_t msg) {
    if (!msg) throw std::runtime_error("0042d310: AddCopyMsg of a null message (the original calls its +0xc through null)");
    const auto value = host.call(m, r32(m, r32(m, msg) + 0xc), {msg});
    const auto key = r32(m, idp);
    if (transfer_map_find(m, kPendingCopies, key) == kPendingCopies + 4)
        transfer_map_insert(m, host, kPendingCopies, key, value, 0x4bfb68);
}

void net_transfer_request_0042d360(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t idp, std::uint32_t peer,
                                   std::uint32_t stack) {
    const auto sp = stack - 0x80;
    const auto object = host.call(m, 0x40c540, {idp});
    const auto ctl = [&] { return r32(m, object + 0x58); };
    const auto virt = [&](std::uint32_t self, std::uint32_t slot) { return r32(m, r32(m, self) + slot); };
    if (object && ctl() && host.call(m, virt(ctl(), 0x58), {ctl()})) {
        const auto node = transfer_map_find(m, kPendingCopies, r32(m, idp));
        if (node != kPendingCopies + 4) {
            const auto msg = r32(m, node + 0x10);
            host.call(m, 0x3fb020, {r32(m, idp), msg, 0, short_peer(peer)});
            release_transfer_message(m, host, msg, 0x202, 0x42d360);
            rb_map_erase(m, host, kPendingCopies, node, 0x4bfba8);   // 0042f2c0
        } else if (host.call(m, virt(ctl(), 0x58), {ctl()}) && host.call(m, virt(ctl(), 0x44), {ctl()})) {
            const auto msg = host.call(m, virt(ctl(), 0x90), {ctl()});
            if (msg) host.call(m, 0x3fb020, {r32(m, idp), msg, 0, short_peer(peer)});
            release_transfer_message(m, host, msg, 0x211, 0x42d360);
        }
        if (r8(m, object + 0x2d) && r8(m, object + 0x2c) && !r8(m, object + 0x2e)) {
            host.call(m, virt(ctl(), 0x98), {ctl(), 1});
            host.call(m, virt(object, 0x60), {object, 0});
            host.call(m, 0x42d790, {object});
        }
        return;
    }
    host.call(m, 0x436c00, {sp + 0x7c});
    if (transfer_is_host(m)) {
        if (!object || !ctl())
            throw std::runtime_error("0042d360: the host's message for an object that is not here (the original reads "
                                     "its controller through null)");
        const auto msg = host.call(m, virt(ctl(), 0x90), {ctl()});
        if (msg) {
            if (!(peer & 0xffffU)) host.call(m, virt(ctl(), 0x9c), {ctl(), msg});
            else host.call(m, 0x3fb020, {r32(m, idp), msg, 0, short_peer(peer)});
        }
        release_transfer_message(m, host, msg, 0x22f, 0x42d360);
    }
    host.call(m, 0x436ba0, {sp + 0x7c, 0xffffffffU});
}

std::uint32_t switch_controllers_message_destroy_0015ac10(LevelLoadMemory& m, LevelLoadHost& host,
                                                          std::uint32_t msg, std::uint32_t flag) {
    return generator_message_destroy(m, host, msg, flag, 0x4d9300);
}

std::uint32_t switch_controllers_message_clone_0015b470(LevelLoadMemory& m, LevelLoadHost& host,
                                                        std::uint32_t msg) {
    heap_enter(m, host);
    const auto copy = host.call(m, 0x36b180, {0, 0x28, 0x49c050, 0xe});
    heap_leave(m, host);
    if (copy) {
        w32(m, copy, kMessageBase);
        for (std::uint32_t o = 4; o < 0x20; o += 4) w32(m, copy + o, r32(m, msg + o));
        w8(m, copy + 0x20, r8(m, msg + 0x20));
        w32(m, copy, 0x4d9300);
        w8(m, copy + 0x24, r8(m, msg + 0x24));
    }
    return copy;
}

void net_remove_transfer_timer_0042d110(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t idp) {
    constexpr std::uint32_t map = 0x582720;
    const auto key = r32(m, idp);
    const auto node = transfer_map_find(m, map, key);
    host.call(m, 0x127358, {0x4bfab0, key});   // "RemoveTransferTimer timer for %.8X\n"
    if (node != map + 4) rb_map_erase(m, host, map, node, 0x4bfb88);   // 0042f760
}

void net_transfer_received_0042ce10(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t idp, std::uint32_t stack) {
    if (transfer_is_host(m)) {
        host.call(m, 0x42d300, {idp});
        return;
    }
    const auto msg = stack - 0x50 + 0x20;
    host.call(m, 0x3c9e30, {msg, kTransferRecvType});
    w32(m, msg, kTransferRecvMessage);
    w32(m, msg + 0x24, r32(m, idp));
    w32(m, msg + 0x1c, 0x40);
    w8(m, msg + 0x20, 2);
    host.call(m, 0x3fb020, {0, msg, 0, 0});
    w32(m, msg, kTransferRecvMessage);
    host.call(m, 0x3c9d60, {msg, 0});
}

std::uint32_t transfer_recv_message_destroy_0042ced0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg,
                                                     std::uint32_t flag) {
    return generator_message_destroy(m, host, msg, flag, kTransferRecvMessage);
}

std::uint32_t transfer_recv_message_clone_0043ff70(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg) {
    heap_enter(m, host);
    const auto copy = host.call(m, 0x36b180, {0, 0x28, 0x4c0300, 0x14});   // "NetTransferRecvMsg.hh"
    heap_leave(m, host);
    if (copy) {
        w32(m, copy, kMessageBase);
        for (std::uint32_t o = 4; o < 0x20; o += 4) w32(m, copy + o, r32(m, msg + o));
        w8(m, copy + 0x20, r8(m, msg + 0x20));
        w32(m, copy, kTransferRecvMessage);
        w32(m, copy + 0x24, r32(m, msg + 0x24));
    }
    return copy;
}

std::uint32_t transfer_recv_message_serialise_00440160(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg,
                                                       std::uint32_t key, std::uint32_t typeptr, std::uint32_t cap,
                                                       std::uint32_t buf) {
    if (cap < 0xc || !buf) return 0xffffffffU;
    message_header_003c9ca0(m, host, msg, key, cap, buf);
    w32(m, buf + 8, r32(m, msg + 0x24));
    if (!typeptr) return 0xffffffffU;
    w32(m, typeptr, r32(m, kTransferRecvSerialType));
    return 0xc;
}

std::uint32_t net_level_info_send_00440450(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg, std::uint32_t key,
                                           std::uint32_t typeptr, std::uint32_t cap, std::uint32_t buf) {
    std::uint32_t r = 0xffffffffU;
    if (cap >= 12 && buf) {
        message_header_003c9ca0(m, host, msg, key, cap, buf);
        w32(m, buf + 8, r32(m, msg + 0x24));
        if (typeptr) {
            r = 12;
            w32(m, typeptr, r32(m, 0x583998));
        }
    }
    host.call(m, 0x127358, {0x4c0330});  // "\n\n*** cNetLevelInfoMsg: sending\n"
    return r;
}

NetLevelInfoCanvasMessage net_level_info_message_00440370(std::int32_t received_level, std::int32_t local_level) {
    if (received_level == local_level) return {1, 0};
    return {0, kNetLevelInfoFToConnect};
}

std::uint32_t net_level_info_receive_00440370(LevelLoadMemory& m, std::uint32_t buf,
                                              const std::function<void(const NetLevelInfoCanvasMessage&)>& canvas) {
    busy_enter(m);  // ReentGuard: set when clear, cleared on exit
    const auto message = net_level_info_message_00440370(s32(r32(m, buf + 8)), s32(r32(m, 0x494198)));
    if (canvas) canvas(message);
    w8(m, kBusy, 0);
    return 12;
}

std::uint32_t transfer_recv_message_receive_00440100(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t buf,
                                                     std::uint32_t stack) {
    const auto sp = stack - 0x20;
    busy_enter(m);
    if (r8(m, kInLevel)) {
        w32(m, sp + 0x18, r32(m, buf + 8));
        host.call(m, 0x42d300, {sp + 0x18});
    }
    w8(m, kBusy, 0);
    return 0xc;
}

std::uint32_t npc_enabled_item(const LevelLoadMemory& m, std::uint32_t id) {
    for (auto n = r32(m, kEnabledList + 8); n != kEnabledList + 4; n = r32(m, n + 4))
        if (r32(m, r32(m, n + 8)) == id) return r32(m, n + 8);
    return 0;
}

std::uint32_t npc_enabled_find_or_add(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t controller, std::uint32_t line) {
    const auto actor = r32(m, controller + 0x30);
    if (const auto found = npc_enabled_item(m, r32(m, actor + 0xc))) return found;
    heap_enter(m, host);
    const auto item = host.call(m, 0x36b180, {0, 0xc, 0x49b670, line});
    heap_leave(m, host);
    if (item) {
        const auto current_actor = r32(m, controller + 0x30);
        w32(m, item, 0xffffffffU);
        w32(m, item, r32(m, current_actor + 0xc));
        w32(m, item + 4, 0);
        w32(m, item + 8, 0);
    }
    geninfo_list_push(m, host, kEnabledList, item);   // 0015b1f0 -> 00138ea0
    return item;
}

std::uint32_t npc_get_enabled_0015b060(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t controller) {
    return r32(m, npc_enabled_find_or_add(m, host, controller, 0xff) + 4);
}

void npc_set_enabled_0015b220(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t controller, std::uint32_t bit,
                              std::uint32_t set) {
    const auto item = npc_enabled_find_or_add(m, host, controller, 0xd7);
    auto mask = r32(m, item + 4);
    if (set) mask = s32(bit) >= 0 ? mask | (1U << (bit & 31U)) : 0xffU;
    else mask = s32(bit) >= 0 ? mask & ~(1U << (bit & 31U)) : 0U;
    w32(m, item + 4, mask);
}

void npc_activate_00157940(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t controller, std::uint32_t v) {
    const auto was = npc_get_enabled_0015b060(m, host, controller);
    if (s32(v) >= 0) {
        npc_set_enabled_0015b220(m, host, controller, v, 1);
    } else {
        npc_set_enabled_0015b220(m, host, controller, 0xffffffffU, 1);
        const auto body = host.call(m, r32(m, r32(m, controller) + 0xf0), {controller});   // 0014afd0
        v = body ? ((r32(m, body + 0xc) & 0x7f000000U) >> 24) - 1 : local_slot(m, host, r8(m, kNetworkGame), r32(m, kWorld));
    }
    if (!was) host.call(m, 0x42e180, {r32(m, controller + 0x30), v});
}

bool npc_wants_to_be_active_00157a40(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t controller) {
    const auto actor = r32(m, controller + 0x30);
    const auto life = host.call(m, r32(m, r32(m, actor) + 0x108), {actor}) & 0xffU;
    if (life != 2 && life != 3) return true;
    return host.call(m, r32(m, r32(m, controller) + 0x164), {controller}) == 0;
}

namespace {
std::uint32_t npc_target_client(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t gobj, std::uint32_t stack) {
    std::uint32_t client = 0xffffffffU;
    if (gobj) {
        const auto predicate = [&](std::uint32_t slot) {
            const auto sub = r32(m, gobj + 0x58);
            return sub && host.call(m, r32(m, r32(m, sub) + slot), {sub});
        };
        if (predicate(0x58) || predicate(0x5c)) {
            const auto info = stack - 0x50 + 0x4c;
            host.call(m, 0x436c00, {info});
            client = host.call(m, 0x434440, {info, gobj + 0xc});
            host.call(m, 0x436ba0, {info, 0xffffffffU});
        } else client = ((r32(m, gobj + 0xc) & 0x7f000000U) >> 24) - 1;
    }
    return client;
}
}

void npc_activate_00157800(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t controller,
                            std::uint32_t gobj, std::uint32_t stack) {
    if (!r8(m, kNetworkGame)) {
        const auto body = r32(m, controller + 0x30);
        host.call(m, r32(m, r32(m, body) + 0x5c), {body, 1});
        return;
    }
    if (!host.call(m, r32(m, r32(m, controller) + 0x44), {controller})) return;
    const auto client = npc_target_client(m, host, gobj, stack);
    host.call(m, r32(m, r32(m, controller) + 0xc8), {controller, client});
}

void npc_deactivate_gobj_001573d0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t controller,
                                  std::uint32_t gobj, std::uint32_t stack) {
    if (r8(m, controller + 0x141) & 0x80U) return;
    if (!r8(m, kNetworkGame)) {
        const auto body = r32(m, controller + 0x30);
        host.call(m, r32(m, r32(m, body) + 0x60), {body, 1});
        return;
    }
    const auto client = npc_target_client(m, host, gobj, stack);
    host.call(m, r32(m, r32(m, controller) + 0xc4), {controller, client});
}

bool npc_deactivate_local_001577b0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t controller, std::uint32_t a) {
    npc_set_enabled_0015b220(m, host, controller, a, 0);
    return npc_get_enabled_0015b060(m, host, controller) == 0;
}

void npc_critical_net_0015a440(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t controller, float dt,
                               std::uint32_t stack) {
    if (!host_or_solo(m)) return;
    const auto obj = r32(m, controller + 0x30);
    if (!obj) return;
    if (!r8(m, kNetworkGame) || host.call(m, r32(m, r32(m, obj) + 0x7c), {obj})) return;
    const auto sp = stack - 0x400;
    const auto idp = sp + 0x3a8, info = sp + 0x3a0;   // the local id copy and lk2
    const auto objid = obj + 0xc;
    w32(m, idp, r32(m, objid));
    const auto active = [&](std::uint32_t p, std::uint32_t j) { return host.call(m, 0x434190, {info, p, j}) != 0; };
    const auto in_terrain = [&](std::uint32_t p, std::uint32_t j) { return host.call(m, 0x433ec0, {info, p, j}) != 0; };
    const auto player = [&](std::uint32_t j) { return host.call(m, 0x3fb8d0, {j}) != 0; };
    const auto copy_msg = [&] { return host.call(m, r32(m, r32(m, controller) + 0x90), {controller}); };
    host.call(m, 0x436c00, {info});
    try {
        const auto slot = host.call(m, 0x434440, {info, idp});
        const auto alt = host.call(m, 0x434380, {info, idp});
        const auto rec = s32(slot) >= 0 ? npc_enabled_item(m, r32(m, objid)) : 0U;
        if (rec && r8(m, controller + 0x169)) {
            if (slot == 0) {
                if (!r8(m, obj + 0x14)) {
                    // 134lt17: the host takes over a dropped owner's NPC (npc_57.c, slot 0 with +169 set and the human's
                    // +14 clear): a cNetworkTransferNpc of this controller (001584b0, 00148b50), the 0x00582730 notice
                    // (vtable 0x004d9300, +24 kind 1) to the human at once (001b3b60: the AI controller again), the new
                    // controller's human +14 = 1, 00148cd0 on the new controller from the transfer, its +169 = 1, printf
                    // 0x0049b6d0. PORT-ONLY: the transfer is the one 00158350 builds in a heap cNetCopyMsg (+0x30, the
                    // same 001584b0 / 00148b50 bytes) instead of the original's stack object; it is released after.
                    const auto copy = copy_msg();
                    if (!copy) throw std::runtime_error("0015a440: the takeover's transfer (00158350) answered null");
                    const auto notice = sp + 0x340;
                    host.call(m, 0x3c9e30, {notice, 0x582730});
                    w32(m, notice, 0x4d9300);
                    w8(m, notice + 0x24, 1);
                    host.call(m, 0x3c9420, {notice, obj, 1});
                    w32(m, notice, 0x4d9300);
                    host.call(m, 0x3c9d60, {notice, 0});
                    const auto n = r32(m, obj + 0x58);
                    w8(m, r32(m, n + 0x30) + 0x14, 1);
                    host.call(m, 0x148cd0, {n, copy + 0x30});
                    w8(m, n + 0x169, 1);
                    host.call(m, 0x127358, {0x49b6d0, r32(m, idp)});
                    release_transfer_message(m, host, copy, 0, 0x15a440);
                    host.call(m, 0x436ba0, {info, 0xffffffffU});
                    return;
                }
                std::uint32_t who = 0;
                for (std::uint32_t i = 0; i < 4; ++i)
                    if (player(i) && (r32(m, rec + 4) & (1U << i))) {
                        who = i;
                        if (active(objid, i) && in_terrain(objid, i)) break;
                    }
                if (who == 0 || s32(r32(m, 0x4ea380)) < s32(host.call(m, 0x42b1a0, {1}))) {
                    w8(m, controller + 0x169, 0);
                    w32(m, rec + 8, 0);
                    if (s32(who) > 0) {
                        host.call(m, 0x42d310, {objid, copy_msg()});
                        host.call(m, 0x42da30, {obj, 0, who});
                        host.call(m, 0x127358, {0x49b730});
                        w32(m, 0x4ea380, host.call(m, 0x42b1a0, {1}) + 0xfa);
                    }
                }
            }
        } else if (rec && (!player(slot) || (slot == 0xffffffffU && !player(alt)))) {
            host.call(m, 0x127358, {0x49b780, slot, r32(m, idp)});
            host.call(m, 0x435d80, {info, idp, 0});   // cNPCInfoObject::DisconnectOwner
            w8(m, controller + 0x169, 1);
            w32(m, rec + 4, r32(m, rec + 4) & ~(1U << (slot & 31U)));
        } else if (rec) {
            float t = 0.0F;
            if (active(idp, slot) && !in_terrain(idp, slot)) t = std::bit_cast<float>(r32(m, rec + 8)) + dt;
            w32(m, rec + 8, std::bit_cast<std::uint32_t>(t));
            if (!(t <= 2.0F)) {
                w32(m, rec + 8, 0);
                std::int32_t to = -1;
                for (std::uint32_t j = 0; j < 4; ++j)
                    if (j != slot && player(j) && active(objid, j) && in_terrain(objid, j)) {
                        to = static_cast<std::int32_t>(j);
                        if (r32(m, rec + 4) & (1U << j)) break;
                    }
                if (to >= 0) {
                    if (slot == local_slot(m, host, r8(m, kNetworkGame), r32(m, kWorld))) host.call(m, 0x42d310, {objid, copy_msg()});
                    host.call(m, 0x42da30, {obj, slot, static_cast<std::uint32_t>(to)});
                }
            }
        }
    } catch (...) {
        host.call(m, 0x436ba0, {info, 0xffffffffU});
        throw;
    }
    host.call(m, 0x436ba0, {info, 0xffffffffU});
}

// ---- the health message (vtable 0x004e0ee0; checkpoint 132ln5h14c; NET_INLEVEL.md 4.26) ------------------------
namespace {
constexpr std::uint32_t kHealthMessage = 0x4e0ee0, kHealthType = 0x582750, kHealthSerialType = 0x582748;
}  // namespace

void health_set_003cc990(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t human, std::uint32_t hp, std::uint32_t a2,
                         std::uint32_t stack) {
    w32(m, human + 0x40, std::bit_cast<std::uint32_t>(static_cast<float>(static_cast<std::int32_t>(hp))));
    if (!r8(m, kNetworkGame) || a2) return;
    const auto msg = stack - 0x60 + 0x30;
    host.call(m, 0x3c9e30, {msg, kHealthType});
    w8(m, msg + 0x24, 0);
    w32(m, msg, kHealthMessage);
    w32(m, msg + 0x28, r32(m, human + 0xc));
    w8(m, msg + 0x20, 4);
    w32(m, msg + 0x2c, hp);
    host.call(m, 0x3c9420, {msg, human, 0});
    w32(m, msg, kHealthMessage);
    host.call(m, 0x3c9d60, {msg, 0});
}

std::uint32_t health_message_destroy_003cc670(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg,
                                              std::uint32_t flag) {
    return generator_message_destroy(m, host, msg, flag, kHealthMessage);
}

std::uint32_t health_message_clone_00431960(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg) {
    heap_enter(m, host);
    const auto copy = host.call(m, 0x36b180, {0, 0x30, 0x4bfc10, 0x1a});
    heap_leave(m, host);
    if (copy) {
        w32(m, copy, kMessageBase);
        for (std::uint32_t o = 4; o < 0x20; o += 4) w32(m, copy + o, r32(m, msg + o));
        w8(m, copy + 0x20, r8(m, msg + 0x20));
        w32(m, copy, kHealthMessage);
        w8(m, copy + 0x24, r8(m, msg + 0x24));
        w32(m, copy + 0x28, r32(m, msg + 0x28));
        w32(m, copy + 0x2c, r32(m, msg + 0x2c));
    }
    return copy;
}

std::uint32_t health_message_serialise_00431bc0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg,
                                                std::uint32_t key, std::uint32_t typeptr, std::uint32_t cap,
                                                std::uint32_t buf) {
    if (cap < 0x14 || !buf) return 0xffffffffU;
    message_header_003c9ca0(m, host, msg, key, cap, buf);
    w8(m, buf + 8, r8(m, msg + 0x24));
    w32(m, buf + 0xc, r32(m, msg + 0x28));
    w32(m, buf + 0x10, r32(m, msg + 0x2c));
    if (!typeptr) return 0xffffffffU;
    w32(m, typeptr, r32(m, kHealthSerialType));
    return 0x14;
}

std::uint32_t health_message_receive_00431a70(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t buf,
                                              std::uint32_t stack) {
    const auto sp = stack - 0x30;
    busy_enter(m);
    if (r8(m, kInLevel) && !r8(m, buf + 8)) {
        w32(m, sp + 0x28, r32(m, buf + 0xc));
        if (const auto object = host.call(m, 0x40c540, {sp + 0x28})) host.call(m, 0x3cc990, {object, r32(m, buf + 0x10), 1});
    }
    w8(m, kBusy, 0);
    return 0x14;
}

// ---- cNetActivateAndControlMsg (vtable 0x004e0ea0, MSGGAME_NET_ACTIVATEANDCONTROL_REQUEST 0x00582680; 134lt16) ----
namespace {
constexpr std::uint32_t kActivateControlMessage = 0x4e0ea0, kActivateControlType = 0x582680;
constexpr std::uint32_t kActivateControlSerialType = 0x582688;  // 0042cbb0's NetRegisterMessage(&0x00582688, 2, 0042ccc0)
}  // namespace

std::uint32_t activate_control_message_destroy_0042ca40(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg,
                                                        std::uint32_t flag) {
    return generator_message_destroy(m, host, msg, flag, kActivateControlMessage);
}

std::uint32_t activate_control_message_clone_0042caa0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg) {
    heap_enter(m, host);
    const auto copy = host.call(m, 0x36b180, {0, 0x30, 0x4bfa90, 0x1c});  // "NetActivateAndControlMsg.hh"
    heap_leave(m, host);
    if (copy) {
        w32(m, copy, kMessageBase);
        for (std::uint32_t o = 4; o < 0x20; o += 4) w32(m, copy + o, r32(m, msg + o));
        w8(m, copy + 0x20, r8(m, msg + 0x20));
        w32(m, copy, kActivateControlMessage);
        for (std::uint32_t o = 0x24; o < 0x30; o += 4) w32(m, copy + o, r32(m, msg + o));
    }
    return copy;
}

std::uint32_t activate_control_message_serialise_0042cc40(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg,
                                                          std::uint32_t key, std::uint32_t typeptr, std::uint32_t cap,
                                                          std::uint32_t buf) {
    if (cap < 0xc || !buf) return 0xffffffffU;
    message_header_003c9ca0(m, host, msg, key, cap, buf);
    w32(m, buf + 8, r32(m, msg + 0x2c));
    if (!typeptr) return 0xffffffffU;
    w32(m, typeptr, r32(m, kActivateControlSerialType));
    return 0xc;
}

std::uint32_t activate_control_message_receive_0042ccc0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t buf,
                                                        std::uint32_t stack) {
    const auto sp = stack - 0x90, e = sp + 0x10, e2 = sp + 0x50;
    busy_enter(m);
    if (r8(m, kInLevel)) {
        // The first notice (+2c the packet's +8) is built and destroyed unused, as the original does.
        host.call(m, 0x3c9e30, {e, kActivateControlType});
        w32(m, e, kActivateControlMessage);
        w32(m, e + 0x2c, r32(m, buf + 8));
        const auto node = rb_map_find(m, kNetMap, r32(m, buf + 4));
        if (node != kNetMap + 4) {
            if (const auto object = r32(m, node + 0x10)) {
                const auto v = r32(m, object + 0xc);
                host.call(m, 0x3c9e30, {e2, kActivateControlType});
                w32(m, e2, kActivateControlMessage);
                w32(m, e2 + 0x1c, 0x40);
                w32(m, e2 + 0x2c, v);
                host.call(m, 0x3c9350, {e2, object, 0, 0});
                w32(m, e2, kActivateControlMessage);
                host.call(m, 0x3c9d60, {e2, 0});
            }
        }
        w32(m, e, kActivateControlMessage);
        host.call(m, 0x3c9d60, {e, 0});
    }
    w8(m, kBusy, 0);
    return 0xc;
}
// ---- the network game's start NetPlayGameMsg (vtable 0x004e0ec0; checkpoint 134eq1) --------------------------------
namespace {
constexpr std::uint32_t kPlayGameMessage = 0x4e0ec0, kPlayGameType = 0x582740, kPlayGameSerialType = 0x582738;
constexpr std::uint32_t kPlayGame = 0x572400;
}  // namespace

void play_game_send_00429b30(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t stack) {
    const auto msg = stack - 0x40 + 0x10;
    w8(m, kPlayGame, 1);
    host.call(m, 0x3c9e30, {msg, kPlayGameType});
    w32(m, msg, kPlayGameMessage);
    host.call(m, 0x3fb020, {0, msg, 0xffffffffU, 0xffffffffU});
    w32(m, msg, kPlayGameMessage);
    host.call(m, 0x3c9d60, {msg, 0});
}

std::uint32_t play_game_message_destroy_00429ba0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg,
                                                 std::uint32_t flag) {
    return generator_message_destroy(m, host, msg, flag, kPlayGameMessage);
}

std::uint32_t play_game_message_clone_00431750(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg) {
    heap_enter(m, host);
    const auto copy = host.call(m, 0x36b180, {0, 0x24, 0x4bfbe0, 0x10});  // "NetPlayGameMsg.hh"
    heap_leave(m, host);
    if (copy) {
        w32(m, copy, kMessageBase);
        for (std::uint32_t o = 4; o < 0x20; o += 4) w32(m, copy + o, r32(m, msg + o));
        w8(m, copy + 0x20, r8(m, msg + 0x20));
        w32(m, copy, kPlayGameMessage);
    }
    return copy;
}

std::uint32_t play_game_message_serialise_00431900(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg,
                                                   std::uint32_t key, std::uint32_t typeptr, std::uint32_t cap,
                                                   std::uint32_t buf) {
    if (cap < 8 || !buf) return 0xffffffffU;
    w32(m, msg + 0x1c, 0x40);
    message_header_003c9ca0(m, host, msg, key, cap, buf);
    if (!typeptr) return 0xffffffffU;
    w32(m, typeptr, r32(m, kPlayGameSerialType));
    return 8;
}

std::uint32_t play_game_receive_00431850(LevelLoadMemory& m) {
    if (r8(m, kBusy) == 0) w8(m, kBusy, 1);
    if (r8(m, kInLevel)) w8(m, kPlayGame, 1);
    w8(m, kBusy, 0);
    return 8;
}

bool join_admission_0042b5d0(LevelLoadMemory& m, std::int32_t valid_clients) {
    if (r8(m, kPlayGame) || r8(m, 0x5723f8) || !(valid_clients < s32(r32(m, 0x494180)))) return false;
    const auto ticks = static_cast<std::int32_t>(r32(m, 0x572538));
    const auto t = static_cast<std::uint32_t>(static_cast<std::int64_t>(
        static_cast<double>(ticks) - 0.0625 * static_cast<double>(static_cast<float>(ticks))));
    for (const std::uint32_t a : {0x572428U, 0x57242cU, 0x572430U}) {
        const auto v = r32(m, a);
        if (v < 0x0ffffffeU && v < t) {
            w32(m, a, t + 45000);
            return true;
        }
    }
    return false;
}

bool level_info_pending_0042b4e0(LevelLoadMemory& m) {
    const auto ticks = static_cast<std::int32_t>(r32(m, 0x572538));
    const auto threshold = static_cast<std::uint32_t>(static_cast<std::int64_t>(
        static_cast<double>(ticks) - 0.0625 * static_cast<double>(static_cast<float>(ticks))));
    for (const std::uint32_t a : {0x572428U, 0x57242cU, 0x572430U}) {
        const auto v = r32(m, a);
        if (!(v >= 0x0ffffffeU || v < threshold)) return true;
    }
    return false;
}

// ---- the damage message MSGLIB_DAMAGE_REQUEST (vtable 0x004e08a0; checkpoint 132ln5h14c; NET_INLEVEL.md 4.27) ------
namespace {
constexpr std::uint32_t kDamageMessage = 0x4e08a0, kDamageType = 0x5716f0, kDamageSerialType = 0x5716f8;
}  // namespace

std::uint32_t damage_message_destroy_001880e0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg, std::uint32_t flag) {
    return generator_message_destroy(m, host, msg, flag, kDamageMessage);
}

std::uint32_t damage_message_clone_00407f40(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg) {
    heap_enter(m, host);
    const auto copy = host.call(m, 0x36b180, {0, 0x30, 0x4be9f0, 0x20});
    heap_leave(m, host);
    if (copy) {
        w32(m, copy, kMessageBase);
        for (std::uint32_t o = 4; o < 0x20; o += 4) w32(m, copy + o, r32(m, msg + o));
        w8(m, copy + 0x20, r8(m, msg + 0x20));
        w32(m, copy, kDamageMessage);
        w32(m, copy + 0x24, r32(m, msg + 0x24));
        w32(m, copy + 0x28, r32(m, msg + 0x28));
        w8(m, copy + 0x2c, r8(m, msg + 0x2c));
        w8(m, copy + 0x2d, r8(m, msg + 0x2d));
        w8(m, copy + 0x2e, r8(m, msg + 0x2e));
    }
    return copy;
}

std::uint32_t damage_message_serialise_004083d0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg, std::uint32_t key,
                                                std::uint32_t typeptr, std::uint32_t cap, std::uint32_t buf) {
    if (cap < 0x18 || !buf) return 0xffffffffU;
    message_header_003c9ca0(m, host, msg, key, cap, buf);
    w8(m, buf + 8, r8(m, msg + 0x2e));
    w32(m, buf + 0xc, r32(m, r32(m, msg + 0x28) + 0xc));
    w16(m, buf + 0x10, r8(m, msg + 0x2d));
    w16(m, buf + 0x14, r32(m, msg + 0x24) & 0xffffU);
    w16(m, buf + 0x12, r8(m, msg + 0x2c));
    if (!typeptr) return 0xffffffffU;
    w32(m, typeptr, r32(m, kDamageSerialType));
    return 0x18;
}

std::uint32_t damage_message_receive_004081e0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t buf, std::uint32_t stack) {
    const auto sp = stack - 0x80;
    busy_enter(m);
    if (r8(m, kInLevel)) {
        const auto msg = sp + 0x40;
        host.call(m, 0x3c9e30, {msg, kDamageType});
        w32(m, msg, kDamageMessage);
        w32(m, sp + 0x74, r32(m, buf + 0xc));
        const auto source = host.call(m, 0x40c540, {sp + 0x74});
        w32(m, msg + 0x28, source);
        w8(m, msg + 0x2d, r16(m, buf + 0x10) & 0xffU);
        w32(m, msg + 0x24, r16(m, buf + 0x14));
        w8(m, msg + 0x2c, r16(m, buf + 0x12) & 0xffU);
        std::uint32_t victim = 0;
        if (const auto entry = host.call(m, 0x3fbb10, {r32(m, buf + 4)})) {
            victim = r32(m, entry);
        } else {
            w32(m, sp + 0x78, r32(m, buf + 4));
            victim = host.call(m, 0x40c540, {sp + 0x78});
        }
        if (victim && r32(m, msg + 0x28)) {
            if (r8(m, buf + 8)) {
                host.call(m, 0x3c9350, {msg, victim, 0, 0});
            } else {
                bool player = false;
                if (const auto controller = r32(m, victim + 0x58)) player = host.call(m, r32(m, r32(m, controller) + 0x54), {controller}) != 0;
                if (!(player && r8(m, victim + 0x14) && r32(m, r32(m, msg + 0x28) + 0x38) == 0x80)) {
                    const auto category = static_cast<std::uint32_t>(static_cast<std::int32_t>(static_cast<std::int8_t>(r8(m, msg + 0x2d))));
                    const auto type = static_cast<std::uint32_t>(static_cast<std::int32_t>(static_cast<std::int8_t>(r8(m, msg + 0x2c))));
                    const float amount = static_cast<float>(static_cast<std::int32_t>(r32(m, msg + 0x24)));
                    host.call(m, r32(m, r32(m, victim) + 0x100),
                              {victim, r32(m, msg + 0x28), category, type, 0, 1, 0, std::bit_cast<std::uint32_t>(amount)});
                }
            }
        }
        w32(m, msg, kDamageMessage);
        host.call(m, 0x3c9d60, {msg, 0});
    }
    w8(m, kBusy, 0);
    return 0x18;
}

// ---- the death action message (vtable 0x004e01e0 over the action message 0x004e0840, type 0x0055d480; 132ln5h14c) -
namespace {
constexpr std::uint32_t kDeathActionMessage = 0x4e01e0, kDeathActionSerialType = 0x55a220;
}  // namespace

std::uint32_t death_action_destroy_00184eb0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg, std::uint32_t flag) {
    if (!msg) return msg;
    w32(m, msg, kDeathActionMessage);
    w32(m, msg, kActionMessage);
    host.call(m, 0x3c9d60, {msg, 0});
    if (static_cast<std::int16_t>(flag & 0xffffU) > 0) host.call(m, 0x100740, {msg, 0});  // $a1 still 003c9d60's 0
    return msg;
}

std::uint32_t death_action_clone_003e7370(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg) {
    heap_enter(m, host);
    const auto copy = host.call(m, 0x36b180, {0, 0x30, 0x4bde68, 0x1df});
    heap_leave(m, host);
    if (copy) {
        w32(m, copy, kMessageBase);
        for (std::uint32_t o = 4; o < 0x20; o += 4) w32(m, copy + o, r32(m, msg + o));
        w8(m, copy + 0x20, r8(m, msg + 0x20));
        w32(m, copy, kActionMessage);
        w32(m, copy + 0x24, r32(m, msg + 0x24));
        w8(m, copy + 0x28, r8(m, msg + 0x28));
        w32(m, copy, kDeathActionMessage);
        w32(m, copy + 0x2c, r32(m, msg + 0x2c));
    }
    return copy;
}

std::uint32_t death_action_serialise_003e6270(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg, std::uint32_t key,
                                              std::uint32_t typeptr, std::uint32_t cap, std::uint32_t buf) {
    if (cap < 0x10 || !buf) return 0xffffffffU;
    action_header_003ff330(m, host, msg, key, 0, cap, buf);
    wf(m, buf + 0xc, static_cast<float>(static_cast<std::int32_t>(r32(m, msg + 0x2c))));
    if (!typeptr) return 0xffffffffU;
    w32(m, typeptr, r32(m, kDeathActionSerialType));
    return 0x10;
}

std::uint32_t death_action_receive_003e4f70(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t buf, std::uint32_t stack) {
    const auto sp = stack - 0x60, msg = sp + 0x20;
    busy_enter(m);
    if (r8(m, kInLevel)) {
        message_construct_received_003c9db0(m, host, msg, kActionType, buf);
        w32(m, msg, kActionMessage);
        w32(m, msg + 0x24, r8(m, buf + 8));
        w8(m, msg + 0x28, r8(m, buf + 9));
        w32(m, msg, kDeathActionMessage);
        w32(m, msg + 0x2c, cvt_w_s(std::bit_cast<float>(r32(m, buf + 0xc))));
        if (const auto entry = host.call(m, 0x3fbb10, {r32(m, buf + 4)}))
            host.call(m, 0x3c9350, {msg, r32(m, entry), 0, 0});
        w32(m, msg, kActionMessage);
        host.call(m, 0x3c9d60, {msg, 0});
    }
    w8(m, kBusy, 0);
    return 0x10;
}

// ---- the generator message "Generator Message" (vtable 0x004db600; checkpoint 132ln5h13; NET_INLEVEL.md 4.23) -----
namespace {
constexpr std::uint32_t kGeneratorReleaseMessage = 0x4db600, kGeneratorMessageBase = 0x4db660;
constexpr std::uint32_t kGeneratorBaseType = 0x4a4a70, kGeneratorBaseSerialType = 0x4f56c8;
}  // namespace

std::uint32_t generator_base_message_destroy_00157d90(LevelLoadMemory& m, LevelLoadHost& host,
                                                     std::uint32_t msg, std::uint32_t flag) {
    if (!msg) return msg;
    w32(m,msg,kGeneratorMessageBase);host.call(m,0x3c9d60,{msg,0});
    if(static_cast<std::int16_t>(flag&0xffffU)>0)host.call(m,0x100740,{msg,0});
    return msg;
}

std::uint32_t generator_release_message_destroy_00157d20(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg,
                                                         std::uint32_t flag) {
    if (!msg) return msg;
    w32(m, msg, kGeneratorReleaseMessage);
    w32(m, msg, kGeneratorMessageBase);
    host.call(m, 0x3c9d60, {msg, 0});
    if (static_cast<std::int16_t>(flag & 0xffffU) > 0) host.call(m, 0x100740, {msg, 0});  // $a1 still 003c9d60's 0
    return msg;
}

std::uint32_t generator_release_message_clone_00222410(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg) {
    heap_enter(m, host);
    const auto copy = host.call(m, 0x36b180, {0, 0x2c, 0x4a4c88, 0xe3});
    heap_leave(m, host);
    if (copy) {
        w32(m, copy, kMessageBase);
        for (std::uint32_t o = 4; o < 0x20; o += 4) w32(m, copy + o, r32(m, msg + o));
        w8(m, copy + 0x20, r8(m, msg + 0x20));
        w32(m, copy, kGeneratorMessageBase);
        w32(m, copy + 0x24, r32(m, msg + 0x24));
        w32(m, copy, kGeneratorReleaseMessage);
        w8(m, copy + 0x28, r8(m, msg + 0x28));
    }
    return copy;
}

// Generator_22.c: the three base/notice clones have no release-code byte.
namespace {
std::uint32_t clone_generator_notice(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg,
                                    std::uint32_t vtable, std::uint32_t file, std::uint32_t line) {
    heap_enter(m, host);
    const auto copy = host.call(m, 0x36b180, {0, 0x28, file, line});
    heap_leave(m, host);
    if (copy) {
        w32(m, copy, kMessageBase);
        for (std::uint32_t o = 4; o < 0x20; o += 4) w32(m, copy + o, r32(m, msg + o));
        w8(m, copy + 0x20, r8(m, msg + 0x20));
        w32(m, copy, kGeneratorMessageBase);
        w32(m, copy + 0x24, r32(m, msg + 0x24));
        w32(m, copy, vtable);
    }
    return copy;
}
}  // namespace

std::uint32_t despawned_npc_message_clone_00222530(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg) {
    return clone_generator_notice(m, host, msg, 0x4db620, 0x4a4c98, 207);
}

std::uint32_t spawned_npc_message_clone_00222640(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg) {
    return clone_generator_notice(m, host, msg, 0x4db640, 0x4a4ca8, 191);
}

std::uint32_t generator_base_message_clone_00222750(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg) {
    return clone_generator_notice(m, host, msg, 0x4db660, 0x4a4cb8, 163);
}

std::uint32_t despawned_npc_message_destroy_0021d990(LevelLoadMemory& m, LevelLoadHost& host,
                                                     std::uint32_t msg, std::uint32_t flag) {
    if (!msg) return msg;
    w32(m, msg, 0x4db620);
    w32(m, msg, kGeneratorMessageBase);
    host.call(m, 0x3c9d60, {msg, 0});
    if (static_cast<std::int16_t>(flag & 0xffffU) > 0) host.call(m, 0x100740, {msg, 0});
    return msg;
}

std::uint32_t spawned_npc_message_destroy_0021da00(LevelLoadMemory& m, LevelLoadHost& host,
                                                     std::uint32_t msg, std::uint32_t flag) {
    if (!msg) return msg;
    w32(m, msg, 0x4db640);
    w32(m, msg, kGeneratorMessageBase);
    host.call(m, 0x3c9d60, {msg, 0});
    if (static_cast<std::int16_t>(flag & 0xffffU) > 0) host.call(m, 0x100740, {msg, 0});
    return msg;
}

std::uint32_t generator_release_message_serialise_0021d370(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg,
                                                           std::uint32_t key, std::uint32_t typeptr, std::uint32_t cap,
                                                           std::uint32_t buf) {
    if (cap < 0x14 || !buf) return 0xffffffffU;
    std::uint32_t result = 0xffffffffU;
    message_header_003c9ca0(m, host, msg, key, cap, buf);
    w32(m, buf + 0xc, r32(m, r32(m, msg + 0x24) + 0xc));
    w8(m, buf + 8, 0);
    if (typeptr) {
        result = 0x14;
        w32(m, typeptr, r32(m, kGeneratorBaseSerialType));
    }
    w16(m, buf + 0x10, r8(m, msg + 0x28));
    w8(m, buf + 8, 3);
    return result;
}

namespace {
std::uint32_t serialise_generator_notice(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg,
                                        std::uint32_t key, std::uint32_t typeptr, std::uint32_t cap,
                                        std::uint32_t buf, std::uint8_t kind) {
    if (cap < 0x14 || !buf) return 0xffffffffU;
    message_header_003c9ca0(m, host, msg, key, cap, buf);
    w32(m, buf + 0xc, r32(m, r32(m, msg + 0x24) + 0xc));
    w8(m, buf + 8, 0);
    std::uint32_t result = 0xffffffffU;
    if (typeptr) {
        w32(m, typeptr, r32(m, kGeneratorBaseSerialType));
        result = 0x14;
    }
    if (kind) w8(m, buf + 8, kind);  // only derived Pack writes the tag after the type output
    return result;
}
}  // namespace

std::uint32_t generator_base_message_serialise_0021d580(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg,
    std::uint32_t key, std::uint32_t typeptr, std::uint32_t cap, std::uint32_t buf) {
    return serialise_generator_notice(m, host, msg, key, typeptr, cap, buf, 0);
}

std::uint32_t spawned_npc_message_serialise_0021d4d0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg,
    std::uint32_t key, std::uint32_t typeptr, std::uint32_t cap, std::uint32_t buf) {
    return serialise_generator_notice(m, host, msg, key, typeptr, cap, buf, 1);
}

std::uint32_t despawned_npc_message_serialise_0021d420(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg,
    std::uint32_t key, std::uint32_t typeptr, std::uint32_t cap, std::uint32_t buf) {
    return serialise_generator_notice(m, host, msg, key, typeptr, cap, buf, 2);
}

std::uint32_t generator_base_message_receive_0021d6c0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t buf,
                                                      std::uint32_t stack) {
    const auto sp = stack - 0x120;
    busy_enter(m);
    if (r8(m, kInLevel)) {
        w32(m, sp + 0x118, r32(m, buf + 4));
        const auto node = rb_map_find(m, kNetMap, r32(m, sp + 0x118));  // 001bb080; 0021d360 / 0021d350: the end
        const auto kind = r8(m, buf + 8);
        if (node != kNetMap + 4 && kind <= 3) {
            static constexpr std::uint32_t kSlots[4] = {0xd0, 0xa0, 0x70, 0x40};
            static constexpr std::uint32_t kKeys[4] = {0x10c, 0x108, 0x104, 0x100};
            static constexpr std::uint32_t kVtables[4] = {kGeneratorMessageBase, 0x4db640, 0x4db620,
                                                          kGeneratorReleaseMessage};
            const auto msg = sp + kSlots[kind];
            host.call(m, 0x3c9e30, {msg, kGeneratorBaseType});
            w32(m, msg, kGeneratorMessageBase);
            w32(m, sp + kKeys[kind], r32(m, buf + 0xc));
            w32(m, msg + 0x24, host.call(m, 0x40c540, {sp + kKeys[kind]}));
            w32(m, msg, kVtables[kind]);
            if (kind == 3) w8(m, msg + 0x28, m.read(buf + 0x10, 2));
            host.call(m, 0x3c9350, {msg, r32(m, node + 0x10), 0, 0});
            w32(m, msg, kGeneratorMessageBase);
            host.call(m, 0x3c9d60, {msg, 0});
        }
    }
    w8(m, kBusy, 0);
    return 0x14;
}

// ---- nMSGGAME::cGeneratorDataMessage "GeneratorData Message" (vtable 0x004db5e0; 134x3c, NET_INLEVEL.md 4.30) ----
namespace {
constexpr std::uint32_t kGeneratorDataMessage = 0x4db5e0, kGeneratorDataType = 0x4a4a78;
constexpr std::uint32_t kGeneratorDataSerialType = 0x4f56d0;
}  // namespace

std::uint32_t generator_data_message_destroy_0021c940(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg,
                                                      std::uint32_t flag) {
    if (!msg) return msg;
    w32(m, msg, kGeneratorDataMessage);
    host.call(m, 0x3c9d60, {msg, 0});
    if (static_cast<std::int16_t>(flag & 0xffffU) > 0) host.call(m, 0x100740, {msg, 0});  // $a1 still 003c9d60's 0
    return msg;
}

std::uint32_t generator_data_message_clone_0021c830(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg) {
    heap_enter(m, host);
    const auto copy = host.call(m, 0x36b180, {0, 0x2c, 0x4a4c78, 0xfd});
    heap_leave(m, host);
    if (copy) {
        w32(m, copy, kMessageBase);
        for (std::uint32_t o = 4; o < 0x20; o += 4) w32(m, copy + o, r32(m, msg + o));
        w8(m, copy + 0x20, r8(m, msg + 0x20));
        w32(m, copy, kGeneratorDataMessage);
        w32(m, copy + 0x24, r32(m, msg + 0x24));
        w8(m, copy + 0x28, r8(m, msg + 0x28));
    }
    return copy;
}

std::uint32_t generator_data_message_serialise_0021d110(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t msg,
                                                        std::uint32_t key, std::uint32_t typeptr, std::uint32_t cap,
                                                        std::uint32_t buf) {
    if (cap < 0x10 || !buf) return 0xffffffffU;
    message_header_003c9ca0(m, host, msg, key, cap, buf);
    w32(m, buf + 0xc, r32(m, msg + 0x24));
    w8(m, buf + 8, r8(m, msg + 0x28));
    if (!typeptr) return 0xffffffffU;
    w32(m, typeptr, r32(m, kGeneratorDataSerialType));
    return 0x10;
}

std::uint32_t generator_data_message_receive_0021d240(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t buf,
                                                      std::uint32_t stack) {
    const auto sp = stack - 0x70, msg = sp + 0x30;
    busy_enter(m);
    if (r8(m, kInLevel)) {
        w32(m, sp + 0x68, r32(m, buf + 4));
        const auto node = rb_map_find(m, kNetMap, r32(m, sp + 0x68));  // 001bb080; 0021d360 / 0021d350: the end
        if (node != kNetMap + 4) {
            host.call(m, 0x3c9e30, {msg, kGeneratorDataType});
            w32(m, msg, kGeneratorDataMessage);
            w8(m, msg + 0x28, r8(m, buf + 8));    // lb / sb
            w32(m, msg + 0x24, r32(m, buf + 0xc));
            host.call(m, 0x3c9350, {msg, r32(m, node + 0x10), 0, 0});
            w32(m, msg, kGeneratorDataMessage);
            host.call(m, 0x3c9d60, {msg, 0});
        }
    }
    w8(m, kBusy, 0);
    return 0x10;
}

// ---- an actor's NetMap registration and its NPC info owner (checkpoint 132ln5h12; NET_INLEVEL.md 4.22) ---------
namespace {
constexpr std::uint32_t kNpcInfoObject = 0x55c988;  // NetObj.cc's NPC info object (003fb340 makes it, 00436c00)
}  // namespace

std::uint32_t npc_info_owner_004343e0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t obj, std::uint32_t key,
                                      std::uint32_t stack) {
    const auto keyp = stack - 0x20 + 0x1c;
    w32(m, keyp, key);
    host.call(m, 0x4355d0, {obj});
    const auto found = host.call(m, 0x4361c0, {keyp, 0});
    return found && r8(m, found + 4) != 0xffU ? r8(m, found + 4) : 0xffffffffU;
}

std::uint32_t npc_owned_locally_003fbc40(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t key) {
    const auto local = local_slot(m, host, r8(m, kNetworkGame), r32(m, kWorld));
    return host.call(m, 0x4343e0, {r32(m, kNpcInfoObject), key}) == local ? 1U : 0U;
}

std::uint32_t net_map_client_003fb340(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t key) {
    const auto slot = host.call(m, 0x3fbb10, {key});
    if (!slot) return 0xffffffffU;
    const auto object = r32(m, slot);
    const auto controller = r32(m, object + 0x58);
    if (!controller || r8(m, object + 0x49) != 2) return r32(m, slot + 4);
    const auto type = [&] { return host.call(m, r32(m, r32(m, r32(m, object + 0x58)) + 0x88), {r32(m, object + 0x58)}) & 0xffU; };
    if (type() != 2 && type() != 1) return r32(m, slot + 4);
    if (!r32(m, kNpcInfoObject)) {
        heap_enter(m, host);
        auto made = host.call(m, 0x36b180, {0, 1, 0x4be228, 0x22f});
        heap_leave(m, host);
        if (made) made = host.call(m, 0x436c00, {made});
        w32(m, kNpcInfoObject, made);
    }
    return host.call(m, 0x4343e0, {r32(m, kNpcInfoObject), key});
}

void actor_net_register_001856d0(LevelLoadMemory& m, LevelLoadHost& host, std::uint32_t actor) {
    const auto human = [&] {
        const auto controller = r32(m, actor + 0x58);
        return controller && host.call(m, r32(m, r32(m, controller) + 0x54), {controller}) != 0;
    };
    human();
    w32(m, actor + 0x10, r32(m, actor + 0xc));
    if (human() || host.call(m, 0x3fbc40, {r32(m, actor + 0x10)})) {
        if (r8(m, actor + 0x2d) && r8(m, actor + 0x2c) && !r8(m, actor + 0x2e))
            host.call(m, 0x2d1ff0, {actor + 0xc, r32(m, actor + 0x10)});
    }
    const auto key = r32(m, actor + 0x10);
    host.call(m, 0x3fb650, {key, local_slot(m, host, r8(m, kNetworkGame), r32(m, kWorld)), actor});
}

}  // namespace omega
