#pragma once

#include <cstdint>

namespace omega {

// Matched cNetNPCMsgs_DoNPCMethod 002d63e0. A missing controller does nothing;
// IsNPC/IsActive selects the first switch, while a remote controller (including
// NetPlayer) selects the second. This only classifies native cases, and does
// not imply that the port has implemented a case's gameplay effect.
enum class NpcNetworkControllerRole : std::uint8_t { NoController, Active, Remote };
enum class NpcNetworkMethodStatus : std::uint8_t { NoController, NativeMethod, NoOp };

constexpr NpcNetworkMethodStatus npc_network_method_status(NpcNetworkControllerRole role,
                                                            std::uint32_t command) noexcept {
    if (role == NpcNetworkControllerRole::NoController) return NpcNetworkMethodStatus::NoController;
    // Both original switches use (unsigned char)cmd, even for a wider caller.
    if (role == NpcNetworkControllerRole::Active) {
        switch (static_cast<std::uint8_t>(command)) {
        case 0x01: case 0x02: case 0x03: case 0x04: case 0x06: case 0x07:
        case 0x08: case 0x09: case 0x0a: case 0x0b: case 0x0c: case 0x0d:
        case 0x0e: case 0x0f: case 0x10: case 0x11: case 0x12: case 0x14:
        case 0x15: case 0x16: case 0x18: case 0x19: case 0x1a: case 0x1e:
        case 0x1f: case 0x20: case 0x21: case 0x24: case 0x25: case 0x27:
        case 0x28: case 0x29: case 0x2a: case 0x2c: case 0x2e: case 0x2f:
        case 0x30: case 0x31: case 0x33: case 0x34: case 0x35: case 0x36:
        case 0x37: case 0x38: case 0x39: case 0x3b:
            return NpcNetworkMethodStatus::NativeMethod;
        default: return NpcNetworkMethodStatus::NoOp;
        }
    }
    switch (static_cast<std::uint8_t>(command)) {
    case 0x07: case 0x0e: case 0x18: case 0x21: case 0x2a: case 0x2d:
    case 0x2e: case 0x32: case 0x33: case 0x34: case 0x37: case 0x39:
        return NpcNetworkMethodStatus::NativeMethod;
    case 0x24: case 0x3a:  // Explicit empty cases in the remote switch.
    default: return NpcNetworkMethodStatus::NoOp;
    }
}

}  // namespace omega
