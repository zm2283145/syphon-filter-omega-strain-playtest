#pragma once
#include "lan_net_core.hpp"
#include <utility>

namespace omega::play {
// Each callback reserved an ordinal when the original QueueMessage would run.
// Materialization can happen later without changing the shared snapshot order.
template<class Deliver,class Prepare>
void queue_received_ai_notices(lan::LanNetCore& net,const void* owner,Deliver deliver,Prepare prepare){
    for(auto& notice:net.take_ai_notices()){
        prepare(notice); // receipt side effects precede every queued script delivery
        const auto order=notice.queue_order;
        net.queue_world_message(owner,[notice=std::move(notice),deliver]{deliver(notice);},order);
    }
}
template<class Deliver>
void queue_received_ai_notices(lan::LanNetCore& net,const void* owner,Deliver deliver){
    queue_received_ai_notices(net,owner,std::move(deliver),[](const auto&){});
}
} // namespace omega::play
