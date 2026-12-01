#pragma once

#include "network_ignition_play.hpp"
#include "../play/solo_actor_simulation.hpp"
#include "world_los.hpp"
#include <array>
#include <cmath>
#include <iostream>

namespace omega::play {
// Replay 001a92a0's remote locomotion after earlier lifecycle messages.
template<class World,class Lookup,class Bindings,class Move>
void deliver_network_movement(World& actors,Lookup lookup,const Bindings& bindings,const Move& mv,unsigned frame) {
    auto* slot=lookup(mv.key);
    if(!slot||slot->gone||slot->key!=mv.key||
       bindings.token(mv.key)!=mv.target_token)return;
    auto& f=*slot->figure;
    auto& remote=actors.actor(f.actor);
    if(!omega::play::network_movement_current(remote,mv.stamp))return;
    const RootVector p{mv.position[0],mv.position[1],mv.position[2],1.0F};
    const auto q=remote.floor_root_placement().position;
    const char* how="walks";
    if(mv.clock-slot->los_3580>=150){
        const bool free=remote.physical().history.current.value==0&&(remote.actions().active_actions&0x30U)==0;
        if(free&&(q[0]!=p[0]||q[1]!=p[1]||q[2]!=p[2])){
            const auto& w=actors.actor(0).world();
            const RootVector d{p[0]-q[0],p[1]-q[1],p[2]-q[2],0.0F};
            const auto blocked=[&](float z){
                return trace_world_los(w,{RootVector{q[0],q[1],q[2]+z,1.0F},d,0,4,{remote.handle(),0}}).has_value();
            };
            const bool high=blocked(4.5F),low=blocked(2.5F);
            if(high||low){
                const ActorTeleportMatrix rows{RootVector{1,0,0,0},RootVector{0,1,0,0},RootVector{0,0,1,0},p};
                how=remote.teleport(ActorTeleportMode::place,rows).applied?"placed (its line blocked)":"placed (its line blocked), NOT applied";
            }
        }
        slot->los_3580=mv.clock;
    }
    remote.receive_navigation_request(p,mv.heading,1.0F);
    remote.receive_remote_human_floor_plane({mv.floor_plane[0],mv.floor_plane[1],mv.floor_plane[2],mv.floor_plane[3]});
    const bool moved=!slot->last||std::hypot(p[0]-(*slot->last)[0],p[1]-(*slot->last)[1])>0.5F;
    if(moved||how[0]=='p'){
        slot->last=std::array<float,3>{p[0],p[1],p[2]};
        std::cout<<"LAN (132ln5h3): 001a92a0: remote human key "<<std::hex<<mv.key<<std::dec<<" locomotion (stamp "<<mv.stamp
                 <<") at frame "<<frame<<": to ("<<p[0]<<", "<<p[1]<<", "<<p[2]<<") heading "<<mv.heading*57.29578F
                 <<" deg; the figure "<<how<<" (at ("<<q[0]<<", "<<q[1]<<", "<<q[2]<<"))\n";
    }

}
} // namespace omega::play
