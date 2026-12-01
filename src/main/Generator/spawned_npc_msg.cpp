#include "spawned_npc_msg.hpp"

#include <stdexcept>

namespace omega {

std::uint32_t spawned_npc_msg_get_npc(SpawnedActorMemory& memory, std::uint32_t arguments,
                                      const SpawnedNpcPredicate& predicate) {
    return generator_message_get_npc(memory,arguments,[&](auto& m,auto target,auto component){
        if(!predicate)throw std::runtime_error("GetNPC 0021d060: the component's virtual +0x54 is not hosted");
        return predicate(m,target,component);
    });
}

}  // namespace omega
