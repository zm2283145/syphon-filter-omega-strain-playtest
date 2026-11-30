#pragma once
#include <cstdint>
#include <functional>

namespace omega {
// The owning GOBJ and its optional VUM/controller are distinct objects. The
// host must implement actual VUM resource transitions; there is no draw-only
// substitute here. Services are required only when the original reaches them.
struct PathedLifecycleHost {
    std::function<bool()> has_vum;
    std::function<void(std::int32_t)> vum_activate;
    std::function<void(std::int32_t)> vum_deactivate;
    std::function<void(bool)> write_owner_present;
    std::function<bool()> has_controller;
    std::function<void()> controller_activate;
    std::function<void()> controller_deactivate;
    std::function<std::uint8_t()> health_state;
    std::function<void()> remove_target;
    std::function<void(bool)> write_owner_enabled;
};

void pathed_net_activate_00219350(PathedLifecycleHost& host);
void pathed_net_deactivate_002192f0(PathedLifecycleHost& host);
void game_gobj_net_enable_0021bd70(PathedLifecycleHost& host);
void game_gobj_net_disable_0021bd80(PathedLifecycleHost& host);
}
