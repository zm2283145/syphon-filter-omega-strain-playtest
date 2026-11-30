#pragma once
#include "game_sound.hpp"
#include "thrown_projectile.hpp"
#include "throw_world.hpp"
#include <stdexcept>

namespace omega {
// 0025ad80: both bounce and detonation use bank 1, the grenade as owner,
// flag +20 = 1, and queued transport 0. AI noise is a separate message.
inline void post_projectile_sound(GameSoundManager& sound,
    const ThrownProjectileEvent& event,std::uint32_t owner){
    using K=ThrownProjectileEvent::Kind;
    if(event.kind==K::bounce_sound||event.kind==K::detonation_sound)
        sound.post(sound.owned_play(sound.request(1,event.name,0,0),owner));
}

// 00197e00 star-release branch: actor-owned bank-1 PLAY, transport 0.
inline void post_star_release_sound(GameSoundManager& sound,std::uint32_t owner){
    sound.post(sound.owned_play(sound.request(1,"G_THROWING_STAR",0,0),owner));
}

inline void post_projectile_sounds(GameSoundManager& sound,const ThrowWorld& world,const ThrowWorldFrame& frame){
    for(const auto& [object,event]:frame.projectile_events){
        using K=ThrownProjectileEvent::Kind;
        if(event.kind!=K::bounce_sound&&event.kind!=K::detonation_sound)continue;
        const auto* projectile=world.sound_projectile_object(object);
        if(!projectile)throw std::runtime_error("0025ad80: projectile sound owner is not retained");
        post_projectile_sound(sound,event,static_cast<std::uint32_t>(projectile->id_c));
    }
}

// Decorate the existing owner services; all non-projectile owners keep their
// previous resolution. Lookup is late-bound because sound setup precedes combat.
template<class Host,class WorldLookup>
void install_projectile_sound_owners(Host& host,WorldLookup lookup){
    host.owner_serial_hook=[previous=std::move(host.owner_serial_hook),lookup](std::uint32_t id){
        const auto* world=lookup();
        if(world&&world->projectile_id_issued(id))return world->sound_projectile(id)?id:0U;
        return previous(id);
    };
    host.owner_view_hook=[previous=std::move(host.owner_view_hook),lookup](std::uint32_t id){
        const auto* world=lookup();
        if(const auto* p=world?world->sound_projectile(id):nullptr){
            // 003cf0e0 + 0025d730/Activate: class 3, enabled, activated,
            // not suppressed. Registry removal does not clear these bytes.
            GameSoundOwnerView v;v.byte_2c=1;v.byte_2d=1;v.byte_2e=0;v.class_49=3;
            v.root_40=p->node[3];return v;
        }
        return previous(id);
    };
}
}
