#pragma once
#include "actor_reload.hpp"
#include "game_sound.hpp"
#include <span>

namespace omega {

// 0013fc70..0013fcd8: bank 1, record +20, inventory owner +88,
// PLAY message flag +20 = 1, queued to g_Game with transport 0.
inline void post_weapon_reload_sounds(GameSoundManager& sound,
    std::span<const WeaponReloadEvent> events,std::uint32_t owner){
    for(const auto& event:events){
        if(event.kind!=WeaponReloadEvent::Kind::sound)continue;
        sound.post(sound.owned_play(sound.request(1,event.name,0,0),owner));
    }
}

}
