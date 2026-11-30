#pragma once
#include "actor_goggles.hpp"
#include "game_sound_voice.hpp"
namespace omega {
// 00199590: snapshot actor virtual +e4, positional 0020f860, flag 1,
// queued transport 0. No owner is attached to this switch click.
inline void post_goggles_switch_sound(GameSoundManager& sound,const GogglesEvent& event){
    if(event.kind!=GogglesEvent::Kind::switch_sound)return;
    sound.post(sound.positional_play(static_sound_record(static_sound_descriptor(
        static_cast<std::uint32_t>(event.a))),event.position));
}
}
