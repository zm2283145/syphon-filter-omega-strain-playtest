#include "spawned_actor_ai_base.hpp"

namespace omega {

std::uint32_t run_spawned_actor_ai_base(SpawnedActorMemory& m, SpawnedActorHost& h,
                                        std::uint32_t component, std::uint32_t actor) {
    return construct_ai_base(m, h, component, actor);
}

} // namespace omega
