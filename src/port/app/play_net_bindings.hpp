#pragma once

// Port-only play glue: the LAN core's network bindings for NPC messages, NI events, particles, PathedGOBJs and
// lifts. Moved out of play_main.cpp (2026-12-03) unchanged in behaviour: each lambda captures the same play objects
// by reference (the play's lan_net pointer itself where the original lambda did), and each lifetime guard is still
// declared at the play's original site.
#include "elevator_gobj.hpp"
#include "lan_net_core.hpp"
#include "ni_event_object.hpp"
#include "npc_ai.hpp"
#include "object_events.hpp"
#include <bit>
#include <cstdint>
#include <exception>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>

namespace omega::play {

// 134lt18: g_IsMultiplayer for 00151d30's path ids 5 / 6, and their cNetNPCMsgs 45 (len 4: every peer) with the
// node's index for the NPC of key +c (the actor ID, as lan_actor_key).
inline void bind_npc_network_messages(NpcAiSystem& npc_system,lan::LanNetCore*& lan_net,std::uint64_t& lan_npc_node_messages){
    npc_system.network_game=lan_net!=nullptr;
    npc_system.network_host=[&lan_net]{return lan_net&&lan_net->host_console();};
    if(lan_net)npc_system.network_node_reached=[&lan_net,&lan_npc_node_messages](std::uint32_t key,std::int32_t node){
        if(!lan_net)throw std::runtime_error("00151d30: cNetNPCMsgs 45 after the network core went away");
        lan_net->send_npc_message(key,0x2d,4,static_cast<std::uint32_t>(node),0,0);
        ++lan_npc_node_messages;};
    // Mode 9's exit through 001488f0 (g_IsMultiplayer, virtual +88 == 1): cNetNPCMsgs 0x32, len 4 (every peer),
    // the target's +c or -1 and the two floats' bits, for the NPC of key +c; the same 002d7290 path on either wire.
    if(lan_net)npc_system.network_follow=[&lan_net](std::uint32_t key,std::int32_t target,float a,float b){
        if(!lan_net)throw std::runtime_error("001488f0: cNetNPCMsgs 0x32 after the network core went away");
        lan_net->send_npc_message(key,0x32,4,static_cast<std::uint32_t>(target),std::bit_cast<std::uint32_t>(a),std::bit_cast<std::uint32_t>(b));};
}

struct NiBindingLifetime{
    lan::LanNetCore* net; const void* owner;
    ~NiBindingLifetime(){if(!net)return;
        try{if(net->load_pump_running())net->stop_load_pump();}catch(const std::exception& e){std::cerr<<"NI teardown: "<<e.what()<<'\n';}
        net->set_ni_camera_receiver({});
        net->set_ni_shuttle_receiver({});
        net->clear_world_messages(owner);
    }
};

inline void bind_ni_receivers(lan::LanNetCore& net,std::unique_ptr<NiEventWorld>& ni_events){
    net.set_ni_shuttle_receiver([&ni_events](std::uint32_t id,std::int32_t mode){
        // 0023f9a0 resolves now; the queued NI entry retains its node, not a later ID lookup.
        if(ni_events)(void)ni_events->receive_net_shuttle(id,mode);
    });
    net.set_ni_camera_receiver([&ni_events](std::uint32_t id,bool remove){
        // 0023f680 resolves the live NI object in the DME callback. An
        // absent registry entry has no effect; NiEventWorld checks kind 5.
        if(ni_events)(void)ni_events->camera_action(id,remove,true);
    });
}

// The play's particle placements (its local PlayParticles): cEnableMsg / cDisableMsg and activation receivers.
template<class Particles>
void bind_particle_receivers(lan::LanNetCore& net,Particles* p){
    net.set_particle_receiver([p](std::uint32_t key,bool on){
        auto* pl=p->placement(key);
        if(!pl)throw std::runtime_error("LAN: a particle message for placement "+std::to_string(key)+" the play did not load");
        const bool before=pl->asset.on();
        pl->asset.net_set_on(on);
        std::cout<<"LAN (134lt6): "<<(on?"cEnableMsg -> particle placement ":"cDisableMsg -> particle placement ")<<key
            <<(on?": 001c5650":": 001c5660")<<" +2c "<<before<<" -> "<<pl->asset.on()<<"\n";
    });
    net.set_particle_activation_receiver([p](std::uint32_t key,bool active){
        auto* pl=p->placement(key);
        if(!pl)throw std::runtime_error("LAN: an activation message for particle placement "+std::to_string(key)+" the play did not load");
        pl->asset.net_set_present(active);
    });
}

// Declared immediately after the play's PathWorld: stop loading callbacks before it unwinds.
struct PathedBindingLifetime {
    lan::LanNetCore* net=nullptr;
    ~PathedBindingLifetime(){
        if(!net)return;
        if(net->load_pump_running()){
            try{net->stop_load_pump();}
            catch(const std::exception& e){std::cerr<<"Pathed binding teardown: "<<e.what()<<'\n';}
        }
        net->set_pathed_lookup({});
    }
};

inline void bind_pathed_lookup(lan::LanNetCore& net,PathWorld& pathed_objects){
    net.set_pathed_lookup([&pathed_objects](std::uint32_t id)->std::optional<lan::LanNetCore::PathedBinding>{
        if(!pathed_objects.find_motion(id))return std::nullopt;
        const auto motion=[&pathed_objects,id]()->PathMotion&{
            auto* p=pathed_objects.find_motion(id);
            if(!p)throw std::runtime_error("PathedGOBJ binding lost its published object");
            return *p;
        };
        lan::LanNetCore::PathedBinding binding;
        binding.current=[motion]{return motion().storage();};
        binding.release_local=[motion]{motion().release_local_storage();};
        binding.attach=[motion](std::optional<PathedStorage> storage){motion().attach_storage(std::move(storage));};
        binding.set_remote=[motion]{motion().network_remote_attached();};
        binding.host_attached=[motion]{motion().network_host_attached();};
        binding.seek=[&pathed_objects,id](std::int32_t target){
            pathed_objects.replicated_target(id,target);
            std::cout<<"LAN (134lt5): NetPathedGobj +8 -> PathedGOBJ "<<id<<": 00212540 stop target "<<target<<"\n";
        };
        return binding;
    });
}

// Declared after the play's ElevatorWorld: unpublish the lifts from the LAN core's lift callbacks before they unwind.
struct ElevatorBindingLifetime {
    lan::LanNetCore* net=nullptr;
    ~ElevatorBindingLifetime(){
        if(!net)return;
        if(net->load_pump_running()){
            try{net->stop_load_pump();}
            catch(const std::exception& e){std::cerr<<"Lift binding teardown: "<<e.what()<<'\n';}
        }
        net->set_elevator_lookup({});
    }
};

// The lift object callbacks (00211de0 / 00212040, 002106f0 / 00210620 / 00210780) resolve their key through
// 0040c540 to these lifts, published once the set is complete; a key that is not a lift is a lookup miss.
inline void bind_elevator_lookup(lan::LanNetCore& net,ElevatorWorld& lift_world){
    net.set_elevator_lookup([&lift_world](std::uint32_t id)->std::optional<lan::LanNetCore::ElevatorBinding>{
        if(!lift_world.find(id))return std::nullopt;
        lan::LanNetCore::ElevatorBinding binding;
        binding.set_menu=[&lift_world,id](std::uint32_t data){lift_world.at(id).set_network_menu(data);};
        binding.clear_info=[&lift_world,id]{lift_world.at(id).clear_network_info();};
        // 00211de0's adoption (research/LIFT_NETWORK_ADOPTION_20261203.md): the lift's +d0 / +128 block, the release
        // of its own one, the info's shared words, 002189e0 and +14 = 0 / +10 = the net ID. The lift's own sends then
        // use +10 (ElevatorGOBJ::network_key).
        binding.current=[&lift_world,id]{return lift_world.at(id).storage();};
        binding.release_local=[&lift_world,id]{lift_world.at(id).release_local_storage();};
        binding.attach=[&lift_world,id](PathedStorage storage){lift_world.at(id).attach_storage(std::move(storage));};
        binding.teleport=[&lift_world,id](std::int32_t index){
            lift_world.at(id).teleport_to(index);
            std::cout<<"LAN: NetElevatorInfo adopted by lift "<<id<<": 002189e0 teleports it to floor "<<index<<"\n";
        };
        binding.set_remote=[&lift_world,id](std::uint32_t net_id){lift_world.at(id).network_remote_attached(net_id);};
        return binding;
    });
}

}  // namespace omega::play
