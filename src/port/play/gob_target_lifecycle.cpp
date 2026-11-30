#include "gob_target_lifecycle.hpp"
#include "blast_world.hpp"
#include "combat_play.hpp"
#include "mission_script_host.hpp"
#include "zone_activation.hpp"
#include <algorithm>
#include <stdexcept>
#include <string>

namespace omega::play {
namespace {
auto find_gob(const Population& population, std::uint32_t key) {
    return std::find_if(population.objects.begin(), population.objects.end(),
                        [key](const PopulationObject& object) { return object.id == key; });
}
}

void apply_gob_target_zone_requests(std::span<const ZoneRequest> requests, const Population& population,
                                    CombatPlaySession* combat) {
    if (!combat) return;
    for (const auto& request : requests) {
        if (request.activate) continue;
        const auto object = find_gob(population, request.key);
        if (object != population.objects.end() && object->asset == "no_vum")
            combat->unregister_host_object(gob_host_handle(static_cast<std::size_t>(object - population.objects.begin())));
    }
}

void apply_unhandled_gob_link(std::uint32_t key, bool enable, bool load_time, const Population& population,
                              MissionScriptHost& scripts, ZoneTracker* zones, CombatPlaySession* combat) {
    if (load_time && enable)
        throw std::runtime_error("InteractGOBJ " + std::to_string(key) + ": a load-time EnableMsg (00172ae0 sends only DisableMsgs)");
    const bool live = !load_time && zones && zones->present(key) && scripts.object_enabled_2c(key);
    if (enable && !live && zones) zones->set_member_present(key, true);
    if (!enable && live) {
        zones->set_member_present(key, false);
        if (combat) {
            const auto object = find_gob(population, key);
            if (object == population.objects.end())
                throw std::runtime_error("0021abc0: InteractGOBJ " + std::to_string(key) + " has no hosted population identity");
            combat->unregister_host_object(gob_host_handle(static_cast<std::size_t>(object - population.objects.begin())));
        }
    }
    scripts.set_object_enabled_2c(key, enable);
}
}
