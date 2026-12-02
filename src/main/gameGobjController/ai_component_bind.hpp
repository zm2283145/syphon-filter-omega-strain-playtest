#pragma once
#include "spawned_actor_ctor.hpp"
#include <stdexcept>

namespace omega {
// Original 002300d0..002301d4: the AI component binding body. Only virtual
// references exist (the words at 004d940c, 004d991c, 004d9d7c, 004dbaac,
// 004de32c and 004de5bc, i.e. slot +8c of 004d9380, 004d9890 and 004dba20
// among others); 003cce30 calls it with (component, actor). It always
// stores the actor at component +30; for a non-null actor whose +4c equals
// the live word at 0049d010 and whose entity +3264 is nonzero it lazily
// allocates the +18 slot (0xc bytes, system.hh line 0x49, initialised
// 0/0/-1 and stored even when null) and calls 003d9d30 with the reread slot
// and entity. Locks, allocator and 003d9d30 stay explicit services; a
// callback failure leaves earlier writes committed. v0 is not modelled (the
// original leaves 003d9d30's v0 or the caller's; 003cce30 ignores it).
template<class Memory, class Host>
void bind_game_controller(Memory& m, Host& h, std::uint32_t c, std::uint32_t actor) {
    if (!c) throw std::runtime_error("AI component binding: required component is null");
    const auto r8 = [&](std::uint32_t p) { return m.read(p, 1); };
    const auto r32 = [&](std::uint32_t p) { return m.read(p); };
    const auto w32 = [&](std::uint32_t p, std::uint32_t v) { m.write(p, 4, v); };
    const auto call = [&](std::uint32_t address, std::initializer_list<std::uint32_t> args = {}) {
        return h.call(m, address, args);
    };

    w32(c + 0x30, actor);
    if (!actor) return;
    if (r32(actor + 0x4c) != r32(0x49d010)) return;
    if (!r32(actor + 0x3264)) return;
    if (!r32(c + 0x18)) {
        if (r8(0x533880)) call(0x10dc40, {9});
        w32(0x533888, r32(0x533888) + 1);
        const auto p = call(0x36b180, {0, 0xc, 0x49c088, 0x49});
        if (r8(0x533880)) call(0x10dca8, {9});
        w32(0x533888, r32(0x533888) - 1);
        if (p) {
            w32(p, 0);
            w32(p + 4, 0);
            w32(p + 8, 0xffffffff);
        }
        w32(c + 0x18, p);
    }
    const auto entity = r32(actor + 0x3264);
    call(0x3d9d30, {r32(c + 0x18), entity});
}

void run_ai_component_bind(SpawnedActorMemory&, SpawnedActorHost&,
                           std::uint32_t component, std::uint32_t actor);
}
