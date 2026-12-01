#pragma once
#include <cstdint>

namespace omega::lan {
// 003caca0: visit every child, including after a handled result. Read next
// after the virtual call so callback edits to the list affect traversal.
template<class Memory,class Invoke>
bool dispatch_system_children(Memory& memory,std::uint32_t object,std::uint32_t message,Invoke invoke){
    const auto end=object+0x24;
    auto node=memory.read(object+0x28);
    bool handled=false;
    while(node!=end){
        const auto child=memory.read(node+8);
        const auto result=invoke(memory.read(memory.read(child)+0xc),child,message);
        handled=((result&0xffU)!=0)||handled;
        node=memory.read(node+4);
    }
    return handled;
}
// Original transport-0 lifecycle projections. Other lifecycle records model
// direct callbacks and must not be deferred or discarded by ClearMessages.
template<class Event>
bool queued_lifecycle_message(const Event& event){
    using K=typename Event::Kind;
    return event.kind==K::move||event.kind==K::respawn||event.kind==K::basic_action||
        event.kind==K::timer_expired||event.kind==K::max_npc_count||event.kind==K::typed_action||event.kind==K::death||event.kind==K::inventory_message||
        (event.kind==K::combat_action&&event.combat_action.transport!=1);
}
}
