#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>

namespace omega {

struct GeneratedBodyTarget {
    std::size_t actor{};
    std::uint32_t actor_gobj_id{}; // live actor +c: body message +2c and network key
};

// The script VM resolves a generated GOBJ by its dynamic ID (0040c240),
// while player_2.c 00175630 / player.c 001754f0 copy that actor's +c into
// the body message. A removed or superseded incarnation is not in the
// original traversal lookup, even while its deferred destructor is pending.
template<class SpawnedMap,class Actors>
std::optional<GeneratedBodyTarget> resolve_generated_body_target(
    std::uint32_t script_id,const SpawnedMap& spawned,const Actors& actors) {
    for(const auto& [index,entry]:spawned)
        if(entry.id==script_id&&!entry.flushed&&!entry.id_reused&&
           !actors.destroyed(index)&&actors.traversed(index))
            return GeneratedBodyTarget{index,entry.c};
    return std::nullopt;
}

} // namespace omega
