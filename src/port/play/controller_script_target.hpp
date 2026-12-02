#pragma once
#include "mission_script_host.hpp"

namespace omega::play {
// Bind once to the native controller lifetime, not to future lookups of its ID.
// Each queued event captures these services; script handling and native fallback
// must both check the target's lifetime (003c8de0).
template<class Controller>
void bind_controller_script_target(Controller& controller, MissionScriptHost& host,
                                   Word key, bool remote_player) {
    const auto target=host.objects().objects.resolve(key);
    controller.set_controller_message_target([&host,target,remote_player]{
        return typename Controller::ControllerMessageTarget{
            [&host,target]{return host.objects().objects.alive(target);},
            [&host,target,remote_player]{return host.deliver_controller_base_message(target,remote_player);}};
    });
}

template<class Actor,class Controller>
void bind_actor_script_target(Actor& actor,Controller& controller,MissionScriptHost& host,Word key,bool remote_player){
    bind_controller_script_target(controller,host,key,remote_player);
    const auto target=host.capture_actor_hotbox_target(key);
    actor.set_queued_actor_action_filter([&host,target]{
        return host.deliver_actor_message_retained("Message",[target]{return target;});
    });
    actor.set_actor_hotbox_filter([&host,target](const auto& event){
        return host.deliver_actor_hotbox(target,event.payload);
    });
}
}
