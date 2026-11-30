#include "pathed_lifecycle.hpp"
#include <stdexcept>
#include <string>

namespace omega {
namespace {
template<class F> F& require_service(F& service, const char* address, const char* name) {
    if (!service) throw std::runtime_error(std::string(address) + ": missing Pathed lifecycle service " + name);
    return service;
}
}

void pathed_net_activate_00219350(PathedLifecycleHost& host) {
    if (require_service(host.has_vum, "00219350", "VUM lookup")())
        require_service(host.vum_activate, "00219350", "VUM +5c activation")(1);
    // 003ce810 writes the owner byte before reading its controller pointer.
    require_service(host.write_owner_present, "003ce810", "owner +2d")(true);
    if (require_service(host.has_controller, "003ce810", "controller lookup")())
        require_service(host.controller_activate, "003ce810", "controller +48")();
    // Pathed virtual +c4 is 002152d0: query +108, return state != 3.
    // This wrapper ignores that return; it does not register a target.
    (void)require_service(host.health_state, "002152d0", "health +108")();
}

void pathed_net_deactivate_002192f0(PathedLifecycleHost& host) {
    if (require_service(host.has_vum, "002192f0", "VUM lookup")())
        require_service(host.vum_deactivate, "002192f0", "VUM +60 deactivation")(1);
    require_service(host.write_owner_present, "003ce7d0", "owner +2d")(false);
    if (require_service(host.has_controller, "003ce7d0", "controller lookup")())
        require_service(host.controller_deactivate, "003ce7d0", "controller +4c")();
    require_service(host.remove_target, "0022c720", "target removal")();
}

void game_gobj_net_enable_0021bd70(PathedLifecycleHost& host) {
    require_service(host.write_owner_enabled, "0021bd70", "owner +2c")(true);
}

void game_gobj_net_disable_0021bd80(PathedLifecycleHost& host) {
    require_service(host.write_owner_enabled, "0021bd80", "owner +2c")(false);
}
}
