#pragma once
// cHuman_HandleMessage 001b3b60, the cGameEventMsg branch (key *(004f82f0), 001b4044..001b4154): the receiver of
// the lethal-collision message that cHumanCollisionRoutine_HandleAnyLethalCollisions 001e5a10 sends to the actor
// itself with QueueMessage 003c9420(msg, actor, 1) (flags 5: delivered at once).
//  - actor +14 clear (001b4054): returns 0, nothing else;
//  - kind = the signed byte msg+24 (001b4060): 2 -> virtual +100 (cHuman_ReceiveDamage 00187360) with
//    (actor, src = msg+28, loc 1, type 0xe, t0 = t1 = t2 = 0, f12 = (float)(int)actor+40); 1 -> the same with
//    loc 2, type 2; 0 -> an ActMsg (key 0055d480, vtable 004e0840) +24 = 6, +28 byte = 0 sent to the actor
//    itself with 003c9420(.., 1); any other kind: nothing;
//  - returns 1 for every kind once +14 is set (001b4150).
// Original controls: handoff/game_event_message_branch_20261203 (capture.py, 168 receiver cases).
#include <cmath>
#include <cstdint>
#include <stdexcept>

namespace omega {
struct ActorGameEventDecision {
    enum class Action { none, receive_damage, actor_action };
    bool handled{};                 // the return value (v0)
    Action action{Action::none};
    std::uint8_t category{},type{}; // ReceiveDamage a2 (location) / a3 (type)
    float amount{};                 // f12
    std::int32_t actor_action{};    // the ActMsg's +24
};
// cvt.w.s then cvt.s.w (001b4104 / 001b410c): truncation toward zero. Values whose truncation is outside the
// integer range, or not exact as a float (|v| > 2^24: the EE FPU rounds those toward zero), are not native.
inline float actor_game_event_damage_amount(float health_40){
    if(!std::isfinite(health_40)||!(std::fabs(health_40)<16777217.0F))
        throw std::runtime_error("Actor game event: health +40 outside the natively converted range");
    return static_cast<float>(static_cast<std::int32_t>(health_40));
}
inline ActorGameEventDecision decide_actor_game_event(bool byte_14,float health_40,std::int8_t kind){
    ActorGameEventDecision d;
    if(!byte_14)return d;                                              // 001b4058 -> 001b4930: return 0
    d.handled=true;                                                    // 001b4150: return 1
    if(kind==2){d.action=ActorGameEventDecision::Action::receive_damage;d.category=1;d.type=0xe;}       // 001b4118
    else if(kind==1){d.action=ActorGameEventDecision::Action::receive_damage;d.category=2;d.type=2;}    // 001b40e0
    else if(kind==0){d.action=ActorGameEventDecision::Action::actor_action;d.actor_action=6;}           // 001b4088
    if(d.action==ActorGameEventDecision::Action::receive_damage)d.amount=actor_game_event_damage_amount(health_40);
    return d;
}
}
