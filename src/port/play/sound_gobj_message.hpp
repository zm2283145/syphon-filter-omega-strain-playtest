#pragma once
#include "game_sound.hpp"
#include "population.hpp"
#include "sound_gobj.hpp"
#include <iostream>
#include <stdexcept>
namespace omega {
// Generic quip commands and category-2 sound records reach the original
// callbacks in packet order. Their separate projections must not reorder them.
template<class Quips,class Sounds,class QuipReceiver,class SoundReceiver>
void deliver_received_sounds(const Quips& quips,const Sounds& sounds,
                             QuipReceiver quip,SoundReceiver sound){
    std::size_t q=0,s=0;
    while(q<quips.size()||s<sounds.size()){
        if(q<quips.size()&&(s==sounds.size()||quips[q].receipt_order<sounds[s].receipt_order))
            quip(quips[q++]);
        else sound(sounds[s++]);
    }
}

// 0020f060 resolves an incoming owner through the general GOBJ registry.
// Authored SND objects retain their own key; actor-key translation is separate.
inline std::uint32_t received_sound_gobj_owner(const SoundGobjWorld* world,std::uint32_t key){
    return world&&key&&world->contains(key)?key:0U;
}

// 0020f060 / 0020f730 use the general object registry, not just actors.
// Predicates cover the non-actor classes the live sound host can resolve.
template<class... Contains>
auto sound_object_lookup(Contains... contains){
    return [=](std::uint32_t key)->std::uint32_t{
        return key && (static_cast<bool>(contains(key)) || ...) ? key : 0U;
    };
}

// Owner serial validity is checked at serialization, as 0020f620/0020ef50 do.
// The play supplies actor-to-network-key translation; authored IDs are stable.
template<class Net,class KeyOf>
void broadcast_game_sound(Net* net,GameSoundHost& host,
                          const GameSoundMessage& message,KeyOf key_of){
    if(!net||message.kind==GameSoundMessage::Kind::pause_20e860)return;
    const auto& r=message.request;
    const bool stop=message.kind==GameSoundMessage::Kind::stop_20ecb0;
    std::uint32_t owner=0;
    if(!stop&&r.owner_20&&host.owner_serial(r.owner_20)==static_cast<std::uint32_t>(r.key_24))
        owner=key_of(r.owner_20);
    net->broadcast_sound(stop,message.kind==GameSoundMessage::Kind::quip_20f2a0,
                         r.type_0,r.name(),r.priority_180,owner,r.subtitle_186);
}

// Existing targeted music route, shared here to keep app integration small.
template<class Net,class Remotes>
void route_player_music(Net* lan_net,const Remotes& lan_remotes,std::uint32_t owner,
                        std::string_view name,bool stop){
    if(!lan_net)throw std::runtime_error("gameSound: player-targeted network music requested outside LAN");
    for(const auto& remote:lan_remotes)
        // 134lt5: the owner is the figure's id or (a script's remote player object, 133lt4) its LAN key.
        if(!remote.gone&&remote.figure&&(remote.figure->actor_id==owner||(remote.key&&remote.key==owner))){
            lan_net->send_player_sound(static_cast<std::uint16_t>(remote.peer),stop,5,name,0,0,stop?1:0);
            std::cout<<"LAN "<<(stop?"StopMusic":"PlayMusic")<<" routed to client "<<remote.peer
                <<" for actor "<<owner<<": "<<name<<"\n";
            return;
        }
    throw std::runtime_error("gameSound: multiplayer music target "+std::to_string(owner)+" is not a present remote player");
}

// SoundGOBJ sites leave the constructor's message flag untouched. In PLAY
// the test is against the non-null function address 001c6700, not its result.
inline constexpr std::uint8_t sound_gobj_message_flag=5;
inline GameSoundMessage sound_gobj_message(GameSoundManager& sound,
    const PopulationSoundObject& record,std::uint32_t owner,bool play){
    // The owned constructors copy descriptor fields, then capture the actual
    // instance argument. Do not resolve the population ID as another owner.
    auto descriptor=sound.request(record.type,record.name,0,0);
    descriptor.subtitle_186=0;
    auto message=play?sound.owned_play(descriptor,owner):sound.owned_stop(descriptor,owner);
    message.flag_20=sound_gobj_message_flag;
    return message;
}
}
