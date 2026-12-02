#pragma once
#include <cstdint>

namespace omega::play {
// 003c8de0 -> 003cc850: the queue has already checked lifetime and authority.
// Re-read projection and the raw-address owner binding on both script passes.
template<class Network,class Mission,class Retained>
bool filter_raw_network_message(Network& network,Mission& mission,
                                const Retained& retained,std::uint32_t target){
    return mission.deliver_actor_message_projected("Message",[&]{
        auto& memory=network.memory();
        const bool component=network.call(memory,memory.read(memory.read(target)+0x14),{target})!=target;
        typename Mission::ActorMessageReceiver receiver;
        receiver.component=component;
        if(const auto old=retained.find(target);old!=retained.end()){
            receiver.retained_owner=old->second;
            receiver.remote_player=true;
        }else receiver.network_key=network.is_local_player_object(target)?
            mission.objects().player:memory.read(target+0xc);
        return receiver;
    });
}
}
