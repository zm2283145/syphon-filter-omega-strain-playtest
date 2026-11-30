#include "network_spec_fx.hpp"
#include "actor_world.hpp"
#include "../../main/scriptUtils/mission_script_host.hpp"

namespace omega::play {
std::optional<lan::LanNetCore::SpecFxTarget> capture_spec_fx_target(
    std::uint32_t key,std::optional<std::size_t> actor,bool actor_token_current,
    ActorWorld& actors,MissionScriptHost* mission,
    const std::function<std::optional<std::array<float,4>>(std::uint32_t)>& object_e4) {
    if(actor){
        if(!actor_token_current||*actor>=actors.size()||actors.destroyed(*actor)||!actors.traversed(*actor))
            return std::nullopt;
        const auto e4=actors.actor(*actor).position_e4();
        return lan::LanNetCore::SpecFxTarget{actors.incarnation(*actor),e4};
    }
    if(!mission||!object_e4)return std::nullopt;
    const auto handle=mission->objects().objects.resolve(key|0x80000000U);
    if(!handle.generation)return std::nullopt;
    const auto e4=object_e4(key);
    if(!e4)return std::nullopt;
    return lan::LanNetCore::SpecFxTarget{handle.generation,*e4};
}
namespace {
std::array<std::array<float,4>,4> identity_at(const std::array<float,4>& p) {
    return {{{1,0,0,0},{0,1,0,0},{0,0,1,0},{p[0],p[1],p[2],p[3]}}};
}
}

bool spawn_network_particle(particle::EffectService& effects,particle::ParticleSystem* system,
                            const particle::EffectTable& table,std::int8_t index,
                            const std::array<float,4>& position) {
    return particle::spawn_table_effect(effects,system,table,index,identity_at(position));
}

std::optional<std::size_t> spawn_network_light(particle::EffectService& effects,LevelLights* lights,
                                                const std::array<float,4>& position,float outer,float end) {
    return particle::spawn_light_effect(effects,lights,identity_at(position),outer,end);
}

void apply_local_script_particle(particle::EffectService& effects,particle::ParticleSystem* system,
                                 const particle::EffectTable& table,std::uint32_t object,std::int8_t index,
                                 const std::array<float,4>& position,std::uint64_t& calls,
                                 std::uint64_t& spawned,std::ostream& log) {
    const bool made=spawn_network_particle(effects,system,table,index,position);
    ++calls;spawned+=made;
    log<<"SpawnParticle (002307b0): effect "<<int(index);
    if(index>=0&&static_cast<std::size_t>(index)<particle::EffectTable::kEntries)
        log<<" ("<<particle::EffectTable::names()[static_cast<std::size_t>(index)]<<")";
    log<<" on "<<object<<" at ("<<position[0]<<", "<<position[1]<<", "<<position[2]<<"): 00232120 -> "
       <<(made?"particle component scheduled":"no component")<<"\n";
}

void apply_local_script_light(particle::EffectService& effects,LevelLights* lights,
                              std::uint32_t object,bool actor,const std::array<float,4>& position,
                              float outer,float end,std::uint64_t& calls,std::uint64_t& lit,std::ostream& log) {
    const auto light=spawn_network_light(effects,lights,position,outer,end);
    ++calls;lit+=light.has_value();
    log<<"SpawnLight (00230660): "<<(actor?"actor ":"object ")<<object<<" at ("<<position[0]<<", "
       <<position[1]<<", "<<position[2]<<"), outer "<<outer<<", over [0, "<<end<<"]: 00231f00 -> ";
    if(light)log<<"point light "<<*light<<" scheduled\n";
    else log<<"no free point light (empty effect)\n";
}

void apply_received_spec_fx(std::span<const lan::LanNetCore::RemoteSpecFx> incoming,
                            particle::EffectService& effects,particle::ParticleSystem* system,
                            const particle::EffectTable& table,LevelLights* lights,
                            std::uint64_t& particles,std::uint64_t& particles_spawned,
                            std::uint64_t& light_calls,std::uint64_t& lights_lit,
                            std::ostream& log,unsigned frame) {
    for(const auto& fx:incoming){
        const bool particle=fx.kind==lan::LanNetCore::RemoteSpecFx::Kind::particle;
        const bool applied=particle
            ?spawn_network_particle(effects,system,table,fx.particle,fx.position)
            :spawn_network_light(effects,lights,fx.position,fx.outer,fx.end).has_value();
        if(particle){++particles;particles_spawned+=applied;}
        else{++light_calls;lights_lit+=applied;}
        log<<"LAN: cNetSpawn"<<(particle?"Particle":"Light")<<"Msg object 0x"<<std::hex
           <<fx.object_key<<std::dec<<" generation "<<fx.object_generation
           <<" applied "<<applied<<" at frame "<<frame<<"\n";
    }
}
} // namespace omega::play
