#pragma once

// 002307b0 / 00230660 share this identity-frame effect call for both the
// script's local send and the network receiver's quiet replay. The caller
// supplies the object's +e4 captured at the native callback boundary.
#include "../../main/particle/effect_service.hpp"
#include "../net/lan_net_core.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <ostream>
#include <span>
#include <vector>

namespace omega { class ActorWorld; class MissionScriptHost; }
namespace omega::play {

std::optional<lan::LanNetCore::SpecFxTarget> capture_spec_fx_target(
    std::uint32_t key,std::optional<std::size_t> actor,bool actor_token_current,
    ActorWorld& actors,MissionScriptHost* mission,
    const std::function<std::optional<std::array<float,4>>(std::uint32_t)>& object_e4);

bool spawn_network_particle(particle::EffectService& effects,particle::ParticleSystem* system,
                            const particle::EffectTable& table,std::int8_t index,
                            const std::array<float,4>& position);
std::optional<std::size_t> spawn_network_light(particle::EffectService& effects,LevelLights* lights,
                                                const std::array<float,4>& position,float outer,float end);
void apply_local_script_particle(particle::EffectService& effects,particle::ParticleSystem* system,
                                 const particle::EffectTable& table,std::uint32_t object,std::int8_t index,
                                 const std::array<float,4>& position,std::uint64_t& calls,
                                 std::uint64_t& spawned,std::ostream& log);
void apply_local_script_light(particle::EffectService& effects,LevelLights* lights,
                              std::uint32_t object,bool actor,const std::array<float,4>& position,
                              float outer,float end,std::uint64_t& calls,std::uint64_t& lit,std::ostream& log);
// Quiet receipt applies the native leaves and updates the play effect counts.
// It never enters a script sender, so no network echo is possible.
void apply_received_spec_fx(std::span<const lan::LanNetCore::RemoteSpecFx> incoming,
                            particle::EffectService& effects,particle::ParticleSystem* system,
                            const particle::EffectTable& table,LevelLights* lights,
                            std::uint64_t& particles,std::uint64_t& particles_spawned,
                            std::uint64_t& light_calls,std::uint64_t& lights_lit,
                            std::ostream& log,unsigned frame);

} // namespace omega::play
