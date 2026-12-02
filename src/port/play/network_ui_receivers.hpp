#pragma once
#include "lan_net_core.hpp"

namespace omega {
// Gameplay consumers capture frame-local hosts. Detach them before those hosts
// leave scope; the NPC receiver has a separate owner and is not changed here.
struct NetworkUiReceiverBinding {
    lan::LanNetCore* net;
    ~NetworkUiReceiverBinding(){
        if(!net)return;
        net->set_end_level_receiver({});
        net->set_agent_update_receiver({});
        net->set_kick_receiver({});
        net->set_personal_timer_receiver({});
        net->set_global_timer_receiver({});
        net->set_client_interact_receiver({});
        net->set_lobby_exit({});
    }
};
}
