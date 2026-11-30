#pragma once

namespace omega::play {
// 001830d0: terrain must be present (+2d), enabled (+2c), and ready
// (+2e clear; terrain resources are loaded eagerly by this adapter).
// The existing solo presence exception avoids the unresolved TORONTO2/Fournier
// activation failure. It must not bypass the script-controlled enabled byte.
inline bool terrain_collision_eligible(bool multiplayer, bool present, bool enabled) {
    return enabled && (!multiplayer || present);
}
}
