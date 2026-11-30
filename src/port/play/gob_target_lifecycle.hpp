#pragma once
#include <cstdint>
#include <span>

namespace omega {
class CombatPlaySession;
class MissionScriptHost;
class ZoneTracker;
struct Population;
struct ZoneRequest;

namespace play {
// Only the proven no_vum branch deactivates immediately here. A streamed
// model's last reference can defer virtual +60 to 002240e0; its resource
// owner must dispatch that callback before unregistering the target.
void apply_gob_target_zone_requests(std::span<const ZoneRequest> requests, const Population& population,
                                    CombatPlaySession* combat);
// The existing owner-flag projection after the script filter declines the
// message. Attached VUM resource lifecycle is not implemented by this adapter.
void apply_unhandled_gob_link(std::uint32_t key, bool enable, bool load_time, const Population& population,
                              MissionScriptHost& scripts, ZoneTracker* zones, CombatPlaySession* combat);
}
}
