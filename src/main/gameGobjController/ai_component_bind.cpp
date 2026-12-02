#include "ai_component_bind.hpp"

namespace omega {

void run_ai_component_bind(SpawnedActorMemory& m, SpawnedActorHost& h,
                           std::uint32_t c, std::uint32_t actor) {
    bind_game_controller(m, h, c, actor);
}

} // namespace omega
