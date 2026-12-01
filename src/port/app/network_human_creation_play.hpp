#pragma once

namespace omega::play {
// 002c7044..002c706c: role-3 creation inherits the local human's
// current protection, then activates. This is a creation-time copy,
// not continuous synchronization of the two humans' damage flags.
template<class Actor,class Local,class Activate>
void activate_network_human(Actor& remote,const Local& local,Activate activate){
    remote.set_invulnerable_33a4(local.health().invulnerable_33a4);
    if(!remote.eligible())activate();
}
} // namespace omega::play
