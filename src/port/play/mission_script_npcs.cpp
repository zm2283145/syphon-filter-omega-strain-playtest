#include "controller_script_target.hpp"
#include "mission_script_npcs.hpp"
#include "caster_bounds.hpp"
#include "npc_alert.hpp"
#include "npc_script_control.hpp"

#include <array>
#include <bit>
#include <cmath>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>

namespace omega {

namespace {
std::uint32_t npc_radius_word(float radius){
    // 0014ad70..0014adb4 / 002d3c68..002d3ca8: unsigned cvt.w.s,
    // splitting at 2^31. EE conversion truncates in the supported domain.
    // The native result for NaN, negative and >=2^32 is not established.
    if(!std::isfinite(radius)||radius<0.0F||static_cast<double>(radius)>=4294967296.0)
        throw std::runtime_error("NPC radius message: float outside the proven unsigned conversion domain");
    return static_cast<std::uint32_t>(radius);
}
}

ActorWorldScriptNpcs::ActorWorldScriptNpcs(ActorWorld& world, NpcAiSystem& ai_system, std::size_t player_actor)
    : world_(world), system_(ai_system), player_actor_(player_actor) {
    if (player_actor >= world.size() || !world.actor(player_actor).player_controller())
        throw std::runtime_error("Script NPCs: the player actor is not a player-controlled actor of the world");
}

void ActorWorldScriptNpcs::add(Word npc, std::size_t actor, NpcAiController& controller) {
    if (actor >= world_.size() || world_.actor(actor).player_controller())
        throw std::runtime_error("Script NPCs: NPC " + std::to_string(npc) + " is not an AI actor of the world");
    const auto [found, inserted] = npcs_.emplace(npc, Entry{actor, &controller});
    if (!inserted) throw std::runtime_error("Script NPCs: NPC " + std::to_string(npc) + " added twice");
    if (host_) connect_one(npc, found->second);
    if (link_net_)   // 134lt17
        world_.actor(actor).set_network_link_receiver(
            [this, npc](bool enable, std::int32_t client_24) { return receive_link_net(npc, enable, client_24); });
}

void ActorWorldScriptNpcs::remove(Word npc) {
    if (!npcs_.erase(npc)) throw std::runtime_error("Script NPCs: NPC " + std::to_string(npc) + " removed but not added");
}

void ActorWorldScriptNpcs::connect_one(Word npc, const Entry& e) {
    MissionScriptHost& host = *host_;
    const Word id = npc;
    play::bind_controller_script_target(*e.controller,host,id,host.remote_player(id));
    e.controller->set_controller_attachment([&host,id]{host.reattach_npc_script(id);});
    world_.actor(e.actor).set_queued_actor_action_filter([&host,id]{
        return host.deliver_actor_base_message(id,[]{return true;});
    });
    world_.actor(e.actor).set_actor_hotbox_filter([&host,id](const HotboxActorEvent& event){
        return host.deliver_actor_hotbox(id,event.payload);
    });
    world_.actor(e.actor).set_add_checkpoint_filter([&host,id]{
        return host.deliver_actor_message(id,"AddCheckpointMsg",[]{return true;});
    });
    world_.actor(e.actor).set_respawn_filter([&host,id]{
        return host.deliver_actor_message(id,"RespawnMsg",[]{return true;});
    });
    world_.actor(e.actor).set_ai_notification_filter([this, &host, id](const ActorAiNotification& n) {
        // An original-wire player can reuse this figure's record (002c6b70).
        // Its script projection is now cNetPlayer, not the stand-in AI. Base
        // DamageMsg still belongs to the player; AI-only notices do not.
        if (host.remote_player(id) && n.key != actor_damage_message_key) return false;
        // NewAwareness (004ff298) carries the perceived object (+24).
        if (n.key == npc_script_new_awareness)
            return host.deliver_new_awareness(id, n.network_received && !n.object ? std::nullopt : record_of_actor(n.object),
                                              static_cast<std::uint8_t>(n.value), !(n.network_received && !n.object));
        // AIDeadMsg (004ff278): +24 the killer (0: none), +28 the damage type.
        if (n.key == npc_script_death) {
            if (n.object != 0 && unnamed_source(n.object)) return host.deliver_ai_dead_by_unnamed(id, static_cast<std::uint8_t>(n.value));
            return host.deliver_ai_dead(id, n.object != 0, n.object != 0 ? record_of_actor(n.object) : std::nullopt,
                                        static_cast<std::uint8_t>(n.value));
        }
        // DamageMsg (005716f0) from the base damage 003ccb00: +28 the source.
        if (n.key == actor_damage_message_key) {
            if (unnamed_source(n.object)) return host.deliver_damage_from_unnamed(id, n.value, n.type_2c, n.category_2d);
            return host.deliver_damage(id, record_of_actor(n.object), n.value, n.type_2c, n.category_2d);
        }
        // AIUnconsciousMsg (004ff2c0) from type-7 damage: +24 the source.
        if (n.key == actor_unconscious_message_key)
            return host.deliver_ai_unconscious(id, n.object != 0, n.object != 0 ? record_of_actor(n.object) : std::nullopt);
        // AIBodyMovedMsg (004ff2b0): +24 the carrier, +28 PickedUp.
        if (n.key == actor_body_moved_message_key)
            return host.deliver_ai_body_moved(id, n.network_received && !n.object ? std::nullopt : record_of_actor(n.object),
                                              static_cast<std::uint8_t>(n.value), !(n.network_received && !n.object));
        // AIDisguiseTakenMsg (004ff2b8): +24 the taker.
        if (n.key == actor_disguise_taken_message_key)
            return host.deliver_ai_disguise_taken(id, n.network_received && !n.object ? std::nullopt : record_of_actor(n.object),
                                                  !(n.network_received && !n.object));
        // Port-only: a path event at a co-op overlay node (set_port_overlay_first_node).
        if (port_overlay_first_ >= 0 && n.node >= port_overlay_first_) return false;
        if(n.key==npc_script_activated&&n.network_received)
            return host.deliver_ai_notification(id,n.key,n.node,
                                                n.object?record_of_actor(n.object):std::nullopt,n.object!=0);
        return host.deliver_ai_notification(id, n.key, n.node);
    });
    world_.actor(e.actor).set_link_message_filter([&host, id](bool enable) { return host.deliver_link_message(id, enable); });
    world_.actor(e.actor).set_box_trigger_filter([&host, id](const HotboxType3Trigger& t) {
        return host.deliver_box_trigger(id, t.action_24, t.word_28, t.key_30);
    });
    world_.actor(e.actor).set_notify_checkpoint_filter([&host, id] { return host.deliver_notify_checkpoint(id); });
    world_.actor(e.actor).set_trigger_script_filter(
        [&host, id](const HotboxTrigger& t) { return host.deliver_trigger(t.receiver, t.action_24, id, t.word_28); });
    world_.actor(e.actor).set_native_trigger_receiver(
        [this, id](const HotboxTrigger& t) { return interact_trigger_ && interact_trigger_(id, t); });
    world_.actor(e.actor).set_object_code_receiver([this, id](std::uint64_t object, std::int32_t code) {
        if (interact_code_) interact_code_(id, object, code);
    });
    // AIWeaponFiredMsg (004ff2a0) to the AI component: +24 the shot's target (0: none).
    e.controller->set_weapon_fired_filter([this, &host, id](std::uint64_t target, bool thrown, std::int32_t weapon_id, std::int32_t count) {
        if (host.remote_player(id)) return false;
        return host.deliver_ai_weapon_fired(id, target != 0, target != 0 ? record_of_actor(target) : std::nullopt, thrown, weapon_id, count);
    });
    // AIPickupableAwarenessMsg (004ff2a8) to the AI component: +24 the dead pickupable object.
    e.controller->set_pickupable_awareness_filter([this, &host, id](std::uint64_t object) {
        if (host.remote_player(id)) return false;
        return host.deliver_ai_pickupable_awareness(id, record_of_actor(object));
    });
    // cAIModeChangeMsg (004ea3e8) to the AI component: +24 the new mode.
    e.controller->set_mode_change_filter([&host, id](std::uint8_t mode) {
        return !host.remote_player(id) && host.deliver_ai_mode_change(id, mode);
    });
    // AITimeElapsedMsg (004ff280) to the AI component (132fx2).
    e.controller->set_time_elapsed_filter([&host, id] {
        return !host.remote_player(id) && host.deliver_ai_time_elapsed(id);
    });
}

void ActorWorldScriptNpcs::connect(MissionScriptHost& host) {
    host_ = &host;
    host.set_port_overlay_first_node(port_overlay_first_);
    for (const auto& [npc, e] : npcs_) connect_one(npc, e);
    world_.actor(player_actor_).set_queued_actor_action_filter([&host,id=host.objects().player] {
        return host.deliver_actor_base_message(id,[]{return true;});
    });
    world_.actor(player_actor_).set_actor_hotbox_filter([&host,id=host.objects().player](const HotboxActorEvent& event){
        return host.deliver_actor_hotbox(id,event.payload);
    });
    world_.actor(player_actor_).set_add_checkpoint_filter([&host,id=host.objects().player] {
        return host.deliver_actor_message(id,"AddCheckpointMsg",[]{return true;});
    });
    world_.actor(player_actor_).set_respawn_filter([&host,id=host.objects().player] {
        return host.deliver_actor_message(id,"RespawnMsg",[]{return true;});
    });
    // Of the AI notifications, the player actor only receives the DamageMsg
    // of its own base damage (the others come from AI components); 003cc850
    // projects it to the player component.
    world_.actor(player_actor_).set_ai_notification_filter([this, &host](const ActorAiNotification& n) {
        if (n.key != actor_damage_message_key)
            throw std::runtime_error("Script NPCs: an AI notification queued to the player actor");
        if (unnamed_source(n.object)) return host.deliver_damage_from_unnamed(std::nullopt, n.value, n.type_2c, n.category_2d);
        return host.deliver_damage(std::nullopt, record_of_actor(n.object), n.value, n.type_2c, n.category_2d);
    });
}

std::vector<Word> ActorWorldScriptNpcs::link_actor_keys() const {
    std::vector<Word> keys;
    for (const auto& [npc, e] : npcs_) keys.push_back(npc);
    return keys;
}

void ActorWorldScriptNpcs::route_link_message(const HotboxLinkMessage& message) {
    if (!npcs_.count(message.receiver) && other_link_receiver_ && other_link_receiver_(message)) return;
    // 134lt17: the message's +24 (single player: -1, not read).
    std::int32_t client_24 = -1;
    if (link_net_ && !message.load) {
        if (!link_net_->client_24) throw std::runtime_error("Script NPCs: a network game's hotbox link message without 003fb340");
        client_24 = link_net_->client_24(message.occupant);
    }
    world_.actor(entry(message.receiver).actor).queue_link_message(message.enable, client_24);
}

void ActorWorldScriptNpcs::set_link_net(LinkNet net) {
    link_net_ = std::move(net);
    for (const auto& [npc, e] : npcs_) {
        const Word id = npc;
        world_.actor(e.actor).set_network_link_receiver(
            [this, id](bool enable, std::int32_t client_24) { return receive_link_net(id, enable, client_24); });
    }
}

// 134lt17: cHuman_HandleMessage 001b3b60's multiplayer branches for cEnableMsg / cDisableMsg.
SoloActorFrame::LinkMessageEvent::Effect ActorWorldScriptNpcs::receive_link_net(Word npc, bool enable, std::int32_t client_24) {
    using Effect = SoloActorFrame::LinkMessageEvent::Effect;
    if (!link_net_) throw std::logic_error("Script NPCs: receive_link_net without the network link hooks");
    const auto& e = entry(npc);
    auto& actor = world_.actor(e.actor);
    if (client_24 < 0) return Effect::none;   // e->x24 >= 0 fails: nothing (the load loop's DisableMsg)
    std::optional<std::int32_t> slot;
    if (link_net_->host) {
        if (!network_players_) throw std::runtime_error("unhosted(0x003fb8d0): 001b3b60's FindPlayer without the network players");
        if (!link_net_->player_owner) throw std::runtime_error("unhosted(0x003fb340): 001b3b60's FindPlayer without player ownership");
        const auto slots = network_players_();
        for (std::int32_t i = 0; i < 4; ++i)
            if (slots[static_cast<std::size_t>(i)] && link_net_->player_owner(i) == client_24) {
                slot = i;
                break;
            }
    }
    if (enable) {
        actor.set_enabled(true);   // self->ctl->x30->f64(-1), cGOBJ::Enable 0015bf80
        if (!slot || !e.controller->alive_or_eligible(actor)) return Effect::none;   // c->f44(): 00157a40
        if (!link_net_->activate_player) throw std::runtime_error("unhosted(0x00157800): 001b3b60's cNPC_Activate_cGOBJP without the network hook");
        link_net_->activate_player(e.actor, *slot);
        return Effect::net_activate;
    }
    if (!slot) return Effect::none;
    // cNPC_Deactivate_cGOBJP 001573d0: +141 bit 7 returns; a player GOBJ (not generator-like) gives
    // v = ((+c & 0x7f000000) >> 24) - 1 = its slot; then virtual +c4 = cNPC_DeactivateLocal 001577b0.
    if (e.controller->component().flags_141 & 0x80U) return Effect::none;
    if (!link_net_->deactivate_local) throw std::runtime_error("unhosted(0x001577b0): 001573d0's DeactivateLocal without the network hook");
    if (!link_net_->deactivate_local(e.actor, *slot)) return Effect::net_deactivate_local;
    deactivate_anonymous(npc);   // 001577b0: GetEnabled(-1) == 0 -> virtual +c0 = cNPC_DeactivateGlobal 00157510
    return Effect::net_deactivate_global;
}

std::optional<std::size_t> ActorWorldScriptNpcs::lookup_actor_gobj(Word id) const {
    std::optional<std::size_t> actor;
    if(actor_gobj_lookup_)actor=actor_gobj_lookup_(id);
    else if(const auto it=npcs_.find(id);it!=npcs_.end())actor=it->second.actor;
    if(!actor||*actor>=world_.size()||world_.destroyed(*actor)||!world_.traversed(*actor))return std::nullopt;
    return actor;
}

bool ActorWorldScriptNpcs::has_actor_box_trigger_receiver(std::size_t actor) const {
    if(actor>=world_.size()||world_.destroyed(actor)||!world_.traversed(actor)||
       world_.actor(actor).player_controller())return false;
    for(const auto& [id,e]:npcs_)if(e.actor==actor)
        return !e.controller->port_is_remote_controlled()&&!(host_&&host_->remote_player(id));
    return false;
}

void ActorWorldScriptNpcs::route_box_trigger(const HotboxType3Trigger& t) {
    if(const auto actor=lookup_actor_gobj(t.receiver)){
        if(!has_actor_box_trigger_receiver(*actor))
            throw std::runtime_error("00172598: resolved human has no hosted type-3 trigger receiver");
        world_.actor(*actor).queue_box_trigger(t);
        return;
    }
    if(other_trigger_receiver_&&other_trigger_receiver_(t))return;
    if(actor_gobj_lookup_)throw std::runtime_error("00172598: trigger target has no live actor or hosted GOBJ receiver");
    world_.actor(entry(t.receiver).actor).queue_box_trigger(t);
}

void ActorWorldScriptNpcs::connect_hotbox_links(SoloActorSimulation& box_owner, OtherLinkReceiver other) {
    other_link_receiver_ = std::move(other);
    box_owner.set_hotbox_link_sink([this](const HotboxLinkMessage& m) { route_link_message(m); });
    // 00172598's GOBJTriggerEventMsg to a type-3 box's link (MakeNPCInteractable: the NPC actor).
    box_owner.set_hotbox_trigger_sink([this](const HotboxType3Trigger& t) { route_box_trigger(t); });
    for (const auto& m : box_owner.hotbox_load_link_messages()) route_link_message(m);
}

const ActorWorldScriptNpcs::Entry& ActorWorldScriptNpcs::entry(Word npc) const {
    const auto found = npcs_.find(npc);
    if (found == npcs_.end()) throw std::runtime_error("Script NPCs: NPC " + std::to_string(npc) + " is not hosted");
    // 0040bf50 freed it (ActorWorld::destroy): a script reference to it is a read of released memory.
    if (world_.destroyed(found->second.actor))
        throw std::runtime_error("Script NPCs: NPC " + std::to_string(npc) + " was deleted (0040bf50 -> 001b57c0): a native on freed memory is not hosted");
    return found->second;
}

std::size_t ActorWorldScriptNpcs::actor_of(Word npc) const { return entry(npc).actor; }

NpcAiController& ActorWorldScriptNpcs::controller(Word npc) { return *entry(npc).controller; }

NpcAiComponent* ActorWorldScriptNpcs::component(Word npc) {
    const auto found = npcs_.find(npc);
    return found == npcs_.end() ? nullptr : &found->second.controller->component();
}

std::optional<std::array<std::int32_t, 3>> ActorWorldScriptNpcs::remote_node_queries(Word npc) {
    const auto& state = controller(npc).remote_state();
    if (!state) return std::nullopt;
    return std::array<std::int32_t, 3>{state->node_208, state->node_210, state->node_20c};
}

void ActorWorldScriptNpcs::activate(Word npc) {
    world_.activate(entry(npc).actor);
}

bool ActorWorldScriptNpcs::activate_component(Word npc) {
    const auto& e = entry(npc);
    e.controller->activated(world_.actor(e.actor));
    return true;
}

void ActorWorldScriptNpcs::deactivate_anonymous(Word npc) {
    const auto& e = entry(npc);
    e.controller->deactivate_anonymous(world_.actor(e.actor));
    if (deactivate_global_net_) deactivate_global_net_(e.actor);   // 134lt7: 00157510's network part
}

bool ActorWorldScriptNpcs::deactivate(Word npc) {
    const auto& e = entry(npc);
    e.controller->deactivate(world_.actor(e.actor));
    return true;
}

bool ActorWorldScriptNpcs::reset_npc(Word npc) {
    bool handled=false;
    const auto reset=[&]{
        const auto e = entry(npc);
        // 00148600: owner's virtual +7c (00184cd0, +3598) refuses spawns.
        if (e.controller->generator_spawned()) { handled=true; return; }
        if (!reset_) return;
        // The host snapshots constructor inputs before +4c; teardown and
        // reconstruction follow it (00148600), within this same transaction.
        bool deactivated=false;
        const auto rebuilt = reset_(npc, e.actor, [&]{
            if(deactivated)throw std::runtime_error("Script NPCs: reset deactivated twice");
            e.controller->deactivate(world_.actor(e.actor));
            deactivated=true;
        });
        if(!deactivated)throw std::runtime_error("Script NPCs: reset omitted controller deactivation");
        if (!rebuilt.controller || rebuilt.actor != e.actor || world_.actor(rebuilt.actor).player_controller())
            throw std::runtime_error("Script NPCs: the reset host of NPC " + std::to_string(npc) + " built no AI actor in place");
        auto& slot = npcs_.at(npc);
        slot = Entry{rebuilt.actor, rebuilt.controller};
        if (host_) {
            host_->reattach_npc_script(npc); // rebuilt 001b8130 -> controller's fresh +18 holder
            connect_one(npc, slot);
        }
        handled=true;
    };
    if(reset_transaction_)reset_transaction_(reset);
    else reset();
    return handled;
}

void ActorWorldScriptNpcs::replace_controller(Word npc, NpcAiController& controller) {
    auto& slot = npcs_.at(npc);
    if (world_.actor(slot.actor).player_controller())
        throw std::runtime_error("Script NPCs: NPC " + std::to_string(npc) + " was not rebuilt as an AI actor");
    slot.controller = &controller;
    if (host_) connect_one(npc, slot);
}

bool ActorWorldScriptNpcs::deactivate_gobj_001573d0(Word /*npc*/,const Entry& e,std::optional<Word> id,bool npc_target){
    if(e.controller->component().flags_141&0x80U)return true;
    if(!npc_method_multiplayer_){world_.deactivate(e.actor);return true;}
    std::int32_t client=-1;
    if(id){
        if(npc_target){
            if(!deactivate_object_owner_)throw std::runtime_error("001573d0: NPC info owner lookup is unhosted");
            client=deactivate_object_owner_(*id); // 00434440, not NetMap owner
        }else client=static_cast<std::int32_t>((*id&0x7f000000U)>>24)-1;
    }
    if(!deactivate_object_disable_)throw std::runtime_error("001573d0: DeactivateLocal network host absent");
    if(deactivate_object_disable_(e.actor,client)){
        const auto& global=deactivate_global_net_;
        if(!global)throw std::runtime_error("00157510: DeactivateGlobal network host absent");
        e.controller->deactivate_anonymous(world_.actor(e.actor));
        global(e.actor);
    }
    return true;
}
bool ActorWorldScriptNpcs::deactivate_for_object(Word npc,const GobjTarget& target){
    const auto& e=entry(npc);
    // 001573d0 tests +141 bit7 and global multiplayer before reading target.
    if((e.controller->component().flags_141&0x80U)||!npc_method_multiplayer_)
        return deactivate_gobj_001573d0(npc,e,std::nullopt,false);
    std::optional<Word> id;bool npc_target=false;
    switch(target.kind){
    case GobjTarget::Kind::null:break;
    case GobjTarget::Kind::actor:{
        AiObject object;object.kind=AiObject::Kind::actor;object.actor=target.actor;
        id=ai_object_gobj_id(e,object);
        if(target.actor){const auto p=entry(*target.actor).controller->damage_predicates();npc_target=p.virtual_58||p.virtual_5c;}
        break;
    }
    case GobjTarget::Kind::node:id=e.controller->script_node_gobj_id(target.node);break;
    case GobjTarget::Kind::object:id=target.object;break;
    }
    return deactivate_gobj_001573d0(npc,e,id,npc_target);
}

bool ActorWorldScriptNpcs::receive_npc_deactivate_002d63e0(std::size_t actor,std::uint8_t selector,
    std::uint32_t id,std::optional<std::uint64_t> object){
    const Entry* e=nullptr;Word npc=0;
    for(const auto& [record,entry]:npcs_)if(entry.actor==actor){e=&entry;npc=record;break;}
    if(!e||!e->controller->damage_predicates().virtual_58)return false;
    if(selector==0x27){e->controller->deactivate(world_.actor(actor));return true;}
    if(selector!=0x28)return false;
    if(!object)return true; // native lookup miss skips 001573d0
    bool npc_target=false;
    for(const auto& [record,target]:npcs_)if(world_.actor(target.actor).handle()==*object){
        const auto p=target.controller->damage_predicates();npc_target=p.virtual_58||p.virtual_5c;break;
    }
    return deactivate_gobj_001573d0(npc,*e,id,npc_target);
}

bool ActorWorldScriptNpcs::deactivate_actor(Word npc) {
    world_.deactivate(entry(npc).actor);
    return true;
}

void ActorWorldScriptNpcs::activate_by_radius(Word npc, float radius) {
    const auto& e = entry(npc);
    const auto actor = e.actor;
    if(e.controller->port_is_remote_controlled())
        throw std::runtime_error("ActivateByRadius: cNetPlayer stand-in has no NPC radius virtual");
    const bool active=e.controller->damage_predicates().virtual_58;
    if(npc_method_multiplayer_&&!npc_method_send_)
        throw std::runtime_error("ActivateByRadius: unhosted cNetNPCMsgs sender");
    const auto provider=[this, actor]() -> std::optional<float> {
        return actor_closest_player_distance_squared(actor);
    };
    if(npc_method_multiplayer_&&npc_method_session_host_){
        npc_method_send_(actor,0x33,4,npc_radius_word(radius)); // 0014ad30, before state
        e.controller->activate_by_radius(radius,provider);
    }else if(active||!npc_method_multiplayer_){
        e.controller->activate_by_radius(radius,provider);
    }
    if(npc_method_multiplayer_&&!active)
        npc_method_send_(actor,0x33,8,npc_radius_word(radius)); // 002d3c20, after host's base call
}

void ActorWorldScriptNpcs::set_not_gasable(Word npc, bool value) {
    const auto& e=entry(npc);
    e.controller->set_not_gasable(value);
    world_.actor(e.actor).set_human_flag(1,value?1:0);
}
bool ActorWorldScriptNpcs::set_team(Word npc,std::int32_t value){
    const auto& e=entry(npc);
    // 002d3f20 sends before NpcAuth_IsLocal and cAI_SetTeam. Active
    // controllers use the base +a0 directly; remote case 24 is empty.
    if(npc_method_multiplayer_&&e.controller->is_remote()&&!e.controller->port_is_remote_controlled()){
        if(!npc_method_send_)throw std::runtime_error("SetTeam: unhosted cNetNPCMsgs sender");
        npc_method_send_(e.actor,0x24,8,std::bit_cast<std::uint32_t>(value));
        if(!npc_method_session_host_)return true;
    }
    set_npc_team(e.controller->component(),value);
    if(npc_method_multiplayer_&&team_mirror_)team_mirror_(e.actor,value);
    return true;
}
bool ActorWorldScriptNpcs::set_skill(Word npc,float value){
    const auto& e=entry(npc);
    set_npc_skill(e.controller->component(),value);
    if(skill_net_)skill_net_(e.actor,value);
    return true;
}
bool ActorWorldScriptNpcs::owner_method_002d63e0(Word npc,std::uint8_t selector,std::uint32_t a,std::uint32_t b){
    const auto& e=entry(npc);
    const bool remote=e.controller->is_remote();
    if(npc_method_multiplayer_&&remote&&!npc_owner_method_send_&&
       (!npc_method_send_||(selector==0x0c&&b!=0)))
        throw std::runtime_error("cNetNPC owner method: mode-8 sender for its second payload word is absent");
    const auto request=e.controller->script_owner_method_002d63e0(selector,a,b,
        !npc_method_multiplayer_||npc_method_session_host_); // NpcAuth_IsLocal
    if(request&&npc_method_multiplayer_){
        if(npc_owner_method_send_)
            npc_owner_method_send_(e.actor,request->selector,request->routing_flags,request->a,request->b);
        else if(request->b==0&&npc_method_send_)
            npc_method_send_(e.actor,request->selector,request->routing_flags,request->a);
        else throw std::runtime_error("cNetNPC owner method: signed priority send is unhosted");
    }
    return true;
}

bool ActorWorldScriptNpcs::path_method_local(const Entry& e) const{
    if(e.controller->port_is_remote_controlled())
        throw std::runtime_error("cNetPlayer stand-in has no NPC path method");
    return !e.controller->is_remote()||!npc_method_multiplayer_||npc_method_session_host_;
}
void ActorWorldScriptNpcs::path_method_send(const Entry& e,std::uint8_t selector,std::uint32_t a,std::uint32_t b) const{
    if(!npc_method_multiplayer_||!e.controller->is_remote())return;
    if(!npc_owner_method_send_)
        throw std::runtime_error("cNetNPC path method: mode-8 sender is absent");
    npc_owner_method_send_(e.actor,selector,8,a,b);
}

bool ActorWorldScriptNpcs::owner_motion_method(Word npc,std::uint8_t selector,std::uint32_t a,std::uint32_t b){
    if(selector!=0x10&&selector!=0x11&&selector!=0x12&&selector!=0x14&&selector!=0x16)return false;
    const auto& e=entry(npc);
    const bool local=path_method_local(e);
    if(npc_method_multiplayer_&&e.controller->is_remote()&&!npc_owner_method_send_)
        throw std::runtime_error("cNetNPC motion method: mode-8 sender is absent");
    // 002d35a0 SetTravelSpeed only sends; the other remote wrappers call the
    // base method on the session host before sending. Active cNPC has no send.
    if(local&&(!e.controller->is_remote()||selector!=0x12))
        if(!e.controller->apply_base_motion_method_002d63e0(world_.actor(e.actor),selector,a,b))
            throw std::runtime_error("cNPC motion method: unsupported base selector");
    path_method_send(e,selector,a,b);
    return true;
}

bool ActorWorldScriptNpcs::receive_npc_motion_method_002d63e0(std::size_t actor,
    std::uint8_t selector,std::uint32_t a,std::uint32_t b){
    const Entry* found=nullptr;
    for(const auto& [id,e]:npcs_)if(e.actor==actor){found=&e;break;}
    if(!found||!found->controller->damage_predicates().virtual_58)return false;
    return found->controller->apply_base_motion_method_002d63e0(world_.actor(actor),selector,a,b);
}

bool ActorWorldScriptNpcs::request_look_target(Word npc,bool look,std::uint64_t object,Word gobj_id,float duration){
    const auto& e=entry(npc);
    const bool local=path_method_local(e);
    if(local&&!e.controller->facial_hosted())return false;
    if(npc_method_multiplayer_&&e.controller->is_remote()&&!npc_look_method_send_)
        throw std::runtime_error("cNetNPC look method: three-word mode-8 sender is absent");
    const auto selector=static_cast<std::uint8_t>(look?0x0e:0x0f);
    if(local&&!e.controller->apply_base_look_method_002d63e0(selector,object,
        std::bit_cast<std::int32_t>(gobj_id),duration,100))
        throw std::runtime_error("cNPC look method: unsupported base selector");
    if(npc_method_multiplayer_&&e.controller->is_remote())
        npc_look_method_send_(e.actor,selector,8,gobj_id,std::bit_cast<std::uint32_t>(duration),100);
    return true;
}

std::uint32_t ActorWorldScriptNpcs::received_actor_gobj_id(std::uint64_t object,std::uint32_t fallback) const {
    if(actor_gobj_id_){
        if(world_.actor(player_actor_).handle()==object){
            if(const auto live=actor_gobj_id_(player_actor_))return live;
        }else for(const auto& [record,e]:npcs_)if(world_.actor(e.actor).handle()==object){
            if(const auto live=actor_gobj_id_(e.actor))return live;
            break;
        }
    }
    return fallback;
}

bool ActorWorldScriptNpcs::receive_npc_grenade_method_002d63e0(std::size_t actor,std::uint32_t id,
    std::uint32_t scatter_word,std::uint32_t flag,std::optional<std::uint64_t> object){
    const Entry* found=nullptr;
    for(const auto& [record,e]:npcs_)if(e.actor==actor){found=&e;break;}
    if(!found||!found->controller->damage_predicates().virtual_58)return false;
    if(!object)return true; // original lookup miss skips +19c entirely
    npc_set_grenade_target(found->controller->component(),*object,std::bit_cast<std::int32_t>(received_actor_gobj_id(*object,id)),
        static_cast<float>(scatter_word),flag!=0?1U:0U); // numeric unsigned b, NOT float bits
    return true;
}

bool ActorWorldScriptNpcs::receive_npc_look_method_002d63e0(std::size_t actor,std::uint8_t selector,
    std::uint32_t a,std::uint32_t b,std::uint32_t c,std::optional<std::uint64_t> object){
    const Entry* found=nullptr;
    for(const auto& [id,e]:npcs_)if(e.actor==actor){found=&e;break;}
    if(!found||!found->controller->damage_predicates().virtual_58||
       (selector!=0x0e&&selector!=0x0f))return false;
    if(!object)return true; // 0040c540 miss: no +128/+12c call
    return found->controller->apply_base_look_method_002d63e0(selector,*object,
        std::bit_cast<std::int32_t>(received_actor_gobj_id(*object,a)),std::bit_cast<float>(b),std::bit_cast<std::int32_t>(c));
}

bool ActorWorldScriptNpcs::receive_npc_path_method_002d63e0(std::size_t actor,std::uint8_t selector,
    std::uint32_t a,std::uint32_t b,std::optional<std::uint64_t> object){
    const Entry* found=nullptr;
    for(const auto& [id,e]:npcs_)if(e.actor==actor){found=&e;break;}
    if(!found||!found->controller->damage_predicates().virtual_58)return false;
    auto& ctl=*found->controller;
    auto& body=world_.actor(actor);
    switch(selector){
    case 0x01:
        if(b==0xffffffffU)npc_set_mode(ctl.component(),static_cast<std::uint8_t>(a));
        else ctl.script_set_mode_at_node(body,static_cast<std::uint8_t>(a),std::bit_cast<std::int32_t>(b));
        return true;
    case 0x02:ctl.script_resume_ai_mode(body);return true;
    case 0x03:
        if(object)ctl.script_add_awareness(body,*object); // 0040c540 miss: no virtual call
        return true;
    case 0x04:ctl.script_add_awareness_of_players(body);return true;
    case 0x25:{
        if(!object)throw std::runtime_error("0014bd60: received CarryBodyToNode dereferences missing body");
        std::optional<std::size_t> source;
        if(world_.actor(player_actor_).handle()==*object)source=player_actor_;
        else for(const auto& [id,e]:npcs_)if(world_.actor(e.actor).handle()==*object){source=e.actor;break;}
        if(!source)throw std::runtime_error("0014bd60: received body virtual +108/+58 is not hosted as an actor");
        const auto life=world_.actor(*source).life_state();
        const auto node=std::bit_cast<std::int32_t>(b);
        if((life==2||life==3)&&ctl.component().mode_44!=8)
            (void)ctl.script_node_gobj_id(node); // original dereferences node only in this branch
        auto body_id=a;
        if(actor_gobj_id_)if(const auto live=actor_gobj_id_(*source))body_id=live;
        (void)npc_carry_body_to_node(ctl.component(),life,true,node,std::bit_cast<std::int32_t>(body_id));
        return true;
    }
    case 0x2c:{
        // Unlike Add/RemoveAwareness, 002d63e0 passes lookup failure to +104.
        // Its base 0014be20 immediately reads null +c; do not quietly drop it.
        if(!object)throw std::runtime_error("0014be20: received MoveToGobj dereferences missing GOBJ");
        const auto id=received_actor_gobj_id(*object,a);
        (void)ctl.move_to_object(std::bit_cast<std::int32_t>(id));return true;
    }
    case 0x29:if(object)ctl.script_remove_awareness(body,*object);return true;
    case 0x35:ctl.script_resend_awareness(body,object.value_or(0));return true;
    case 0x36:ctl.script_send_new_awareness_of_players();return true;
    case 0x06:(void)ctl.script_move_to_node(std::bit_cast<std::int32_t>(a));return true;
    case 0x2f:ctl.script_restrict_to_node_group(std::bit_cast<std::int32_t>(a));return true;
    case 0x30:ctl.script_add_group_to_path_region(std::bit_cast<std::int32_t>(a));return true;
    case 0x31:ctl.script_remove_group_from_path_region(std::bit_cast<std::int32_t>(a));return true;
    default:return false; // 0x05 has no case in either native switch arm
    }
}

bool ActorWorldScriptNpcs::path_region_method(Word npc,std::uint8_t selector,std::int32_t node){
    if(selector!=0x2f&&selector!=0x30&&selector!=0x31)return false;
    const auto& e=entry(npc);
    const bool local=path_method_local(e);
    if(npc_method_multiplayer_&&e.controller->is_remote()&&!npc_owner_method_send_)
        throw std::runtime_error("cNetNPC path-region method: mode-8 sender is absent");
    if(local){
        if(selector==0x2f)e.controller->script_restrict_to_node_group(node);
        else if(selector==0x30)e.controller->script_add_group_to_path_region(node);
        else e.controller->script_remove_group_from_path_region(node);
    }
    path_method_send(e,selector,static_cast<std::uint32_t>(node));
    return true;
}

std::uint64_t ActorWorldScriptNpcs::actor_handle(std::optional<Word> npc) const {
    return world_.actor(npc ? entry(*npc).actor : player_actor_).handle();
}

bool ActorWorldScriptNpcs::unnamed_source(std::uint64_t handle) const {
    if (!unnamed_source_ || world_.actor(player_actor_).handle() == handle) return false;
    for (const auto& [npc, e] : npcs_)
        if (world_.actor(e.actor).handle() == handle) return false;
    return unnamed_source_(handle);
}

std::optional<Word> ActorWorldScriptNpcs::record_of_actor(std::uint64_t handle) const {
    if (world_.actor(player_actor_).handle() == handle) return std::nullopt;
    for (const auto& [npc, e] : npcs_)
        if (world_.actor(e.actor).handle() == handle) return npc;
    if (other_source_)
        if (const auto record = other_source_(handle)) return *record;
    std::ostringstream message;
    message << "Script NPCs: an object that is neither the player nor a hosted NPC (handle 0x" << std::hex << handle << ")";
    throw std::runtime_error(message.str());
}

bool ActorWorldScriptNpcs::add_awareness(Word npc, std::optional<Word> object,Word gobj_id) {
    const auto& e = entry(npc);
    if(path_method_local(e)&&!e.controller->perception_hosted())return false;
    if(npc_method_multiplayer_&&e.controller->is_remote()&&!npc_owner_method_send_)
        throw std::runtime_error("cNetNPC AddAwareness: mode-8 sender is absent");
    if(path_method_local(e))e.controller->script_add_awareness(world_.actor(e.actor),actor_handle(object));
    path_method_send(e,0x03,gobj_id);
    return true;
}

bool ActorWorldScriptNpcs::add_awareness_node(Word npc, std::int32_t node) {
    const auto& e = entry(npc);
    const auto id=e.controller->script_node_gobj_id(node); // node +c, not +78
    if(path_method_local(e)&&!e.controller->perception_hosted())return false;
    if(npc_method_multiplayer_&&e.controller->is_remote()&&!npc_owner_method_send_)
        throw std::runtime_error("cNetNPC AddAwareness: mode-8 sender is absent");
    if(path_method_local(e))e.controller->script_add_awareness_node(world_.actor(e.actor),node);
    path_method_send(e,0x03,id);
    return true;
}

bool ActorWorldScriptNpcs::add_awareness_object(Word npc, Word object) {
    const auto& e = entry(npc);
    const auto handle = object_handle_ ? object_handle_(object) : std::nullopt;
    if (!handle) throw std::runtime_error("AddAwareness of a GOB the world does not host: " + std::to_string(object));
    if(path_method_local(e)&&!e.controller->perception_hosted())return false;
    if(npc_method_multiplayer_&&e.controller->is_remote()&&!npc_owner_method_send_)
        throw std::runtime_error("cNetNPC AddAwareness: mode-8 sender is absent");
    if(path_method_local(e))e.controller->script_add_awareness(world_.actor(e.actor),*handle);
    path_method_send(e,0x03,object);
    return true;
}

bool ActorWorldScriptNpcs::add_awareness_of_players(Word npc) {
    const auto& e = entry(npc);
    if(path_method_local(e)&&!e.controller->perception_hosted())return false;
    if(npc_method_multiplayer_&&e.controller->is_remote()&&!npc_owner_method_send_)
        throw std::runtime_error("cNetNPC AddAwarenessOfPlayers: mode-8 sender is absent");
    if(path_method_local(e))e.controller->script_add_awareness_of_players(world_.actor(e.actor));
    path_method_send(e,0x04,0);
    return true;
}

bool ActorWorldScriptNpcs::set_target(Word npc, std::optional<Word> object) {
    const auto& e = entry(npc);
    if (!e.controller->perception_hosted()) return false;
    e.controller->script_set_target(world_.actor(e.actor), actor_handle(object));
    return true;
}

bool ActorWorldScriptNpcs::set_target_node(Word npc, std::int32_t node) {
    const auto& e = entry(npc);
    if (!e.controller->perception_hosted()) return false;
    e.controller->script_set_target_node(world_.actor(e.actor), node);
    return true;
}

bool ActorWorldScriptNpcs::set_target_object(Word npc, Word object) {
    const auto& e = entry(npc);
    if (!e.controller->perception_hosted()) return false;
    const auto handle = object_handle_ ? object_handle_(object) : std::nullopt;
    if (!handle) throw std::runtime_error("SetTarget of a GOB the world does not host: " + std::to_string(object));
    e.controller->script_set_target(world_.actor(e.actor), *handle);              // 0014a210: 003cc820 (identity)
    return true;
}

bool ActorWorldScriptNpcs::set_grenade_target(Word npc, const GobjTarget& target) {
    const auto& e = entry(npc);
    if(e.controller->is_remote()&&!e.controller->port_is_remote_controlled()){
        // 00149810 calls +19c with scatter=4.0 and flag=0. 002d3040
        // sends only: target +c, integer-truncated scatter, byte flag.
        if(target.kind==GobjTarget::Kind::null)
            throw std::runtime_error("002d3040: null grenade target dereferenced for GOBJ +c");
        if(npc_method_multiplayer_&&!npc_owner_method_send_)
            throw std::runtime_error("SetGrenadeTarget: owner sender absent");
        if(npc_method_multiplayer_){
            AiObject object;
            switch(target.kind){
            case GobjTarget::Kind::actor:object.kind=AiObject::Kind::actor;object.actor=target.actor;break;
            case GobjTarget::Kind::node:object.kind=AiObject::Kind::node;object.node=target.node;break;
            case GobjTarget::Kind::object:object.kind=AiObject::Kind::object;object.object=target.object;break;
            case GobjTarget::Kind::null:break; // rejected above
            }
            path_method_send(e,0x1e,ai_object_gobj_id(e,object),4);
        }
        return true;
    }
    if (!e.controller->perception_hosted()) return false;
    std::uint64_t handle = 0;
    switch (target.kind) {
    case GobjTarget::Kind::null: break;
    case GobjTarget::Kind::actor: handle = actor_handle(target.actor); break;
    case GobjTarget::Kind::node:
        e.controller->script_set_grenade_target_node(world_.actor(e.actor), target.node);
        return true;
    case GobjTarget::Kind::object: {
        const auto found = object_handle_ ? object_handle_(target.object) : std::nullopt;
        if (!found) throw std::runtime_error("SetGrenadeTarget of a GOB the world does not host: " + std::to_string(target.object));
        handle = *found;
        break;
    }
    }
    e.controller->script_set_grenade_target(world_.actor(e.actor), handle);      // 00149810: 003cc820 (identity)
    return true;
}

bool ActorWorldScriptNpcs::resume_ai_targeting(Word npc) {
    const auto& e = entry(npc);
    if (!e.controller->perception_hosted()) return false;
    e.controller->script_resume_ai_targeting(world_.actor(e.actor));
    return true;
}

bool ActorWorldScriptNpcs::resume_ai_mode(Word npc) {
    const auto& e = entry(npc);
    if(path_method_local(e)&&!e.controller->perception_hosted())return false;
    if(npc_method_multiplayer_&&e.controller->is_remote()&&!npc_owner_method_send_)
        throw std::runtime_error("cNetNPC ResumeAIMode: mode-8 sender is absent");
    if(path_method_local(e))e.controller->script_resume_ai_mode(world_.actor(e.actor));
    path_method_send(e,0x02,0);
    return true;
}
bool ActorWorldScriptNpcs::set_mode(Word npc,std::uint32_t mode){
    const auto& e=entry(npc);
    if(npc_method_multiplayer_&&e.controller->is_remote()&&!npc_owner_method_send_)
        throw std::runtime_error("cNetNPC SetMode: mode-8 sender is absent");
    if(path_method_local(e))npc_set_mode(e.controller->component(),static_cast<std::uint8_t>(mode));
    path_method_send(e,0x01,static_cast<std::uint8_t>(mode),0xffffffffU);
    return true;
}

bool ActorWorldScriptNpcs::look_around(Word npc) {
    return owner_motion_method(npc,0x10,100);
}

bool ActorWorldScriptNpcs::stop_and_look_around(Word npc) {
    const auto& e = entry(npc);
    e.controller->script_stop_and_look_around(world_.actor(e.actor));
    return true;
}

bool ActorWorldScriptNpcs::request_action(Word npc, std::uint8_t action) {
    return owner_motion_method(npc,0x14,action,100);
}

bool ActorWorldScriptNpcs::request_facial(Word npc,std::optional<Word> object,Word gobj_id,float duration) {
    const auto& e=entry(npc);
    if(path_method_local(e)&&!e.controller->facial_hosted())return false;
    const auto actor=object?entry(*object).actor:player_actor_;
    if(actor_gobj_id_)if(const auto live=actor_gobj_id_(actor))gobj_id=live;
    return request_look_target(npc,false,world_.actor(actor).handle(),gobj_id,duration);
}

bool ActorWorldScriptNpcs::request_facial_node(Word npc, std::int32_t node, float duration) {
    const auto& e = entry(npc);
    if(path_method_local(e)&&!e.controller->facial_hosted())return false;
    const auto id=e.controller->script_node_gobj_id(node);
    return request_look_target(npc,false,npc_node_object(node),id,duration);
}

bool ActorWorldScriptNpcs::request_facial_object(Word npc, Word object, float duration) {
    const auto& e=entry(npc);
    if(path_method_local(e)&&!e.controller->facial_hosted())return false;
    const auto handle = object_handle_ ? object_handle_(object) : std::nullopt;
    if (!handle) throw std::runtime_error("RequestFacial of a GOB the world does not host: " + std::to_string(object));
    return request_look_target(npc,false,*handle,object,duration);
}

bool ActorWorldScriptNpcs::request_facial_hotbox(Word npc, Word box, float duration) {
    const auto& e=entry(npc);
    if(path_method_local(e)&&!e.controller->facial_hosted())return false;
    const auto handle = hotbox_handle_ ? hotbox_handle_(box) : std::nullopt;
    if (!handle) return false;
    return request_look_target(npc,false,*handle,box,duration);
}

bool ActorWorldScriptNpcs::request_facial_sound(Word npc, Word sound, float duration) {
    const auto& e=entry(npc);
    if(path_method_local(e)&&!e.controller->facial_hosted())return false;
    const auto handle = sound_handle_ ? sound_handle_(sound) : std::nullopt;
    if (!handle) return false;
    return request_look_target(npc,false,*handle,sound,duration);
}

bool ActorWorldScriptNpcs::request_look_at(Word npc,std::optional<Word> object,Word gobj_id,float duration) {
    const auto& e=entry(npc);
    if(path_method_local(e)&&!e.controller->facial_hosted())return false;
    const auto actor=object?entry(*object).actor:player_actor_;
    if(actor_gobj_id_)if(const auto live=actor_gobj_id_(actor))gobj_id=live;
    return request_look_target(npc,true,world_.actor(actor).handle(),gobj_id,duration);
}

bool ActorWorldScriptNpcs::request_look_at_node(Word npc, std::int32_t node, float duration) {
    const auto& e = entry(npc);
    if(path_method_local(e)&&!e.controller->facial_hosted())return false;
    const auto id=e.controller->script_node_gobj_id(node);
    return request_look_target(npc,true,npc_node_object(node),id,duration);
}

bool ActorWorldScriptNpcs::request_look_at_object(Word npc, Word object, float duration) {
    const auto& e=entry(npc);
    if(path_method_local(e)&&!e.controller->facial_hosted())return false;
    const auto handle = object_handle_ ? object_handle_(object) : std::nullopt;
    if (!handle) throw std::runtime_error("RequestLookAt of a GOB the world does not host: " + std::to_string(object));
    return request_look_target(npc,true,*handle,object,duration);
}

bool ActorWorldScriptNpcs::request_look_at_hotbox(Word npc, Word box, float duration) {
    const auto& e=entry(npc);
    if(path_method_local(e)&&!e.controller->facial_hosted())return false;
    const auto handle = hotbox_handle_ ? hotbox_handle_(box) : std::nullopt;
    if (!handle) return false;
    return request_look_target(npc,true,*handle,box,duration);
}

bool ActorWorldScriptNpcs::request_look_at_sound(Word npc, Word sound, float duration) {
    const auto& e=entry(npc);
    if(path_method_local(e)&&!e.controller->facial_hosted())return false;
    const auto handle = sound_handle_ ? sound_handle_(sound) : std::nullopt;
    if (!handle) return false;
    return request_look_target(npc,true,*handle,sound,duration);
}

bool ActorWorldScriptNpcs::resume_look_at(Word npc) {
    return owner_motion_method(npc,0x11,100);
}

bool ActorWorldScriptNpcs::deactivate_dead(Word npc, bool value) {
    entry(npc).controller->script_deactivate_dead(value);
    return true;
}
bool ActorWorldScriptNpcs::equip_goggles(Word npc, bool on) {
    if (!goggles_) return false;
    goggles_(entry(npc).actor, on);
    return true;
}

std::optional<std::uint8_t> ActorWorldScriptNpcs::move_to_node(Word npc, std::int32_t node) {
    const auto& e=entry(npc);
    if(npc_method_multiplayer_&&e.controller->is_remote()&&!npc_owner_method_send_)
        throw std::runtime_error("cNetNPC MoveToNode: mode-8 sender is absent");
    // 0015c120 validates the script's node even on a non-owning peer.
    (void)e.controller->script_node_gobj_id(node);
    if(path_method_local(e))(void)e.controller->script_move_to_node(node);
    path_method_send(e,0x06,static_cast<std::uint32_t>(node)); // node +78
    return 1;
}

std::optional<std::uint8_t> ActorWorldScriptNpcs::move_to_object(Word npc, Word object) {
    const auto& e=entry(npc);
    if(!object)throw std::runtime_error("0014be20/002d3800: MoveToGobj null target dereferenced for +c");
    auto id=object;
    if(const auto target=npcs_.find(object);target!=npcs_.end()){
        AiObject g;g.kind=AiObject::Kind::actor;g.actor=object;
        id=ai_object_gobj_id(e,g); // actual runtime human ID, or original unnetworked NPC +c
    }
    const bool remote=e.controller->is_remote()&&!e.controller->port_is_remote_controlled();
    if(host_&&object==host_->objects().player){
        if(remote&&npc_method_multiplayer_){
            AiObject g;g.kind=AiObject::Kind::actor;id=ai_object_gobj_id(e,g);
        }else if(actor_gobj_id_)if(const auto live=actor_gobj_id_(player_actor_))id=live;
    }
    if(remote&&npc_method_multiplayer_&&!npc_owner_method_send_)
        throw std::runtime_error("MoveToGobj: owner sender absent");
    // 002d3800: host base first, then mode8 send; wrapper always returns1.
    if(!remote||!npc_method_multiplayer_||npc_method_session_host_)
        (void)e.controller->move_to_object(std::bit_cast<std::int32_t>(id));
    if(remote)path_method_send(e,0x2c,id);
    return 1;
}

bool ActorWorldScriptNpcs::set_mode_at_node(Word npc, std::uint32_t mode, std::int32_t node) {
    const auto& e = entry(npc);
    if(npc_method_multiplayer_&&e.controller->is_remote()&&!npc_owner_method_send_)
        throw std::runtime_error("cNetNPC SetMode: mode-8 sender is absent");
    (void)e.controller->script_node_gobj_id(node);
    if(path_method_local(e))e.controller->script_set_mode_at_node(world_.actor(e.actor),mode,node);
    path_method_send(e,0x01,static_cast<std::uint8_t>(mode),static_cast<std::uint32_t>(node));
    return true;
}

std::optional<std::int32_t> ActorWorldScriptNpcs::hit_points(Word npc) {
    // 00149660: lwc1 +40 of the actor (component +30), cvt.w.s.
    return npc_cvt_w_s(world_.actor(entry(npc).actor).health().health_40);
}

bool ActorWorldScriptNpcs::add_weapon(Word npc, std::int32_t item) {
    auto& c = *entry(npc).controller;
    if (!c.weapons_hosted()) return false;
    c.script_add_weapon(item);
    return true;
}

std::optional<RootVector> ActorWorldScriptNpcs::position_e4(Word npc) {
    const auto found = npcs_.find(npc);
    if (found == npcs_.end()) return std::nullopt;
    return world_.actor(found->second.actor).position_e4();
}

std::optional<MissionScriptNpcs::InteractableInputs> ActorWorldScriptNpcs::interactable_box_inputs(Word npc) {
    const auto found = npcs_.find(npc);
    if (found == npcs_.end()) return std::nullopt;
    const auto& a = world_.actor(found->second.actor);
    const auto b = human_context_bounds(a.skeleton_node_matrices());
    return InteractableInputs{a.component(), RootVector{b.minimum[0], b.minimum[1], b.minimum[2], b.minimum[3]},
                              RootVector{b.maximum[0], b.maximum[1], b.maximum[2], b.maximum[3]}};
}

bool ActorWorldScriptNpcs::draw_weapon(Word npc, std::int32_t item) {
    const auto& e=entry(npc);
    auto& c=*e.controller;
    if(c.is_remote()&&!c.port_is_remote_controlled()){
        // 002d3000 / 002d3b90 are send-only even on the session host.
        if(npc_method_multiplayer_&&!npc_owner_method_send_)
            throw std::runtime_error("cNetNPC weapon method: mode-8 sender is absent");
        path_method_send(e,0x20,std::bit_cast<std::uint32_t>(item));
        return true;
    }
    if (!c.weapons_hosted()) return false;
    c.script_draw_weapon(item);
    return true;
}

bool ActorWorldScriptNpcs::change_weapon(Word npc) {
    const auto& e=entry(npc);
    static_cast<void>(path_method_local(e)); // reject a cNetPlayer stand-in
    auto& c=*e.controller;
    if(c.is_remote()){
        // 002d3000 only sends selector 0x2b to the owner. 002d63e0 has no
        // 0x2b case on either controller role, so no replica inventory moves.
        if(npc_method_multiplayer_&&!npc_owner_method_send_)
            throw std::runtime_error("cNetNPC ChangeWeapon: mode-8 sender is absent");
        path_method_send(e,0x2b,0);
        return true;
    }
    if (!c.weapons_hosted()) return false;
    c.script_change_weapon();
    return true;
}

std::optional<float> ActorWorldScriptNpcs::aim_percent(Word npc) {
    auto& c = *entry(npc).controller;
    if (!c.weapons_hosted()) return std::nullopt;
    return c.script_aim_percent();
}

bool ActorWorldScriptNpcs::kill_local(std::size_t actor) {
    if (!damage_) return false;
    const auto& a = world_.actor(actor);
    // 0014b384..0014b3ac: actor virtual +108; 3 with +33a5 clear returns.
    if (a.life_state() == 3 && !a.health().killed_33a5) return true;
    // 0014b3bc..0014b3e8: f12 = cvt.s.w(cvt.w.s(+40)), a1 = the actor itself.
    damage_(actor, 2, 0xa, static_cast<float>(npc_cvt_w_s(a.health().health_40)));
    return true;
}

bool ActorWorldScriptNpcs::kill(Word npc) {
    const auto& e=entry(npc);
    static_cast<void>(path_method_local(e)); // cNetPlayer has no NPC +168 virtual
    if(e.controller->is_remote()){
        path_method_send(e,0x19,0); // 002d2f60: send only, even on session host
        return true;
    }
    return kill_local(e.actor);
}

void ActorWorldScriptNpcs::set_hit_points_local(std::size_t actor,std::int32_t hp) {
    auto& a = world_.actor(actor);
    // 001495f0: cvt.w.s of +40, blez skips; 003cc990: +40 = cvt.s.w(hp).
    if (npc_cvt_w_s(a.health().health_40) > 0) a.set_health_40(static_cast<float>(hp));
}

bool ActorWorldScriptNpcs::set_hit_points(Word npc, std::int32_t hp) {
    const auto& e=entry(npc);
    static_cast<void>(path_method_local(e)); // cNetPlayer has no NPC +174 virtual
    if(e.controller->is_remote()){
        path_method_send(e,0x38,std::bit_cast<std::uint32_t>(hp)); // 002d3990: send only
        return true;
    }
    set_hit_points_local(e.actor,hp);
    return true;
}

bool ActorWorldScriptNpcs::set_invulnerable(Word npc, bool value) {
    const auto& e = entry(npc);
    auto& actor = world_.actor(e.actor);
    if (e.controller->port_is_remote_controlled())
        throw std::runtime_error("SetInvulnerable: cNetPlayer stand-in has no NPC +1e8 virtual");
    if (npc_state_multiplayer_ && !npc_state_message_sink_)
        throw std::runtime_error("SetInvulnerable: unhosted cNetNPCMsgs 0x2e sender");
    actor.set_invulnerable_33a4(value);   // 0014a810 -> 001b8740, then send unless silent
    if (npc_state_multiplayer_) npc_state_message_sink_(e.actor, 0x2e, value ? 1U : 0U);
    return true;
}

bool ActorWorldScriptNpcs::dont_drop_weapons(Word npc) {
    return entry(npc).controller->script_dont_drop_weapons();
}

bool ActorWorldScriptNpcs::set_on_fire(Word npc) {
    auto& a = world_.actor(entry(npc).actor);
    if (!a.fire_ignite_hosted()) return false;
    a.fire_ignite();   // 0014b350: j 00186360(actor, 1, 0, 0, 0, -1.0)
    return true;
}

bool ActorWorldScriptNpcs::resume_movement(Word npc) {
    return owner_motion_method(npc,0x16);
}

std::optional<std::uint8_t> ActorWorldScriptNpcs::carry_body_to_node(Word npc, Word body, std::int32_t node) {
    const auto& e=entry(npc);
    auto& c=e.controller->component();
    if(!body)throw std::runtime_error("0014bd60/002d36c0: CarryBodyToNode dereferences missing body");
    const bool remote=e.controller->is_remote()&&!e.controller->port_is_remote_controlled();
    const bool local_player=host_&&body==host_->objects().player;
    auto id=body;
    if(npcs_.contains(body)){AiObject target;target.kind=AiObject::Kind::actor;target.actor=body;id=ai_object_gobj_id(e,target);}
    else if(local_player){
        if(remote&&npc_method_multiplayer_){
            AiObject target;target.kind=AiObject::Kind::actor;id=ai_object_gobj_id(e,target);
        }else if(actor_gobj_id_)if(const auto live=actor_gobj_id_(player_actor_))id=live;
    }
    if(remote&&npc_method_multiplayer_&&!npc_owner_method_send_)
        throw std::runtime_error("CarryBodyToNode: owner sender absent");
    if(remote&&npc_method_multiplayer_&&!npc_method_session_host_){
        path_method_send(e,0x25,id,std::bit_cast<std::uint32_t>(node));
        return 1; // 002d36c0 always returns1, independently of body eligibility
    }
    // 0014bd60 accepts a player controller too; only +108 life and a
    // non-null +58 are tested, not the controller's NPC predicates.
    if (!local_player && npcs_.find(body) == npcs_.end())
        throw std::runtime_error("CarryBodyToNode (0014bd60): body " + std::to_string(body) +
                                 " is not a hosted actor; its virtual +108 and +58 are unavailable");
    const auto life = world_.actor(local_player?player_actor_:entry(body).actor).life_state();
    if((life==2||life==3)&&c.mode_44!=8)(void)e.controller->script_node_gobj_id(node);
    const auto result=npc_carry_body_to_node(c,life,true,node,std::bit_cast<std::int32_t>(id));
    if(remote){path_method_send(e,0x25,id,std::bit_cast<std::uint32_t>(node));return 1;}
    return result;
}

bool ActorWorldScriptNpcs::follow(Word npc, std::optional<Word> target, float a, float b) {
    const auto& e = entry(npc);
    const auto id = target ? std::optional<std::int32_t>(static_cast<std::int32_t>(*target)) : std::nullopt;
    if (!follow_net_.send) {
        npc_follow(e.controller->component(), id, a, b);
        return true;
    }
    if (!e.controller->is_remote()) {   // 001488f0: the 0x32 broadcast, then the follow
        follow_net_.send(e.actor, target, a, b, false);
        npc_follow(e.controller->component(), id, a, b);
    } else {   // 002d2d50: the follow on the authority, then 0x32 to the owner
        if (follow_net_.authority) npc_follow(e.controller->component(), id, a, b);
        follow_net_.send(e.actor, target, a, b, true);
    }
    return true;
}

bool ActorWorldScriptNpcs::restrict_to_node_group(Word npc, std::int32_t node) {
    return path_region_method(npc,0x2f,node);
}

bool ActorWorldScriptNpcs::teleport(Word npc, std::int32_t node) {
    const auto& e = entry(npc);
    if(e.controller->port_is_remote_controlled())
        throw std::runtime_error("Teleport: cNetPlayer stand-in has no NPC teleport virtual");
    if(npc_method_multiplayer_&&!npc_method_send_)
        throw std::runtime_error("Teleport: unhosted cNetNPCMsgs sender");
    if(e.controller->damage_predicates().virtual_58||!npc_method_multiplayer_){
        e.controller->script_teleport(world_.actor(e.actor), node); // 0014afe0, local actor/route first
        if(npc_method_multiplayer_)npc_method_send_(e.actor,0x07,4,static_cast<std::uint32_t>(node));
    }else{
        // 002d3690 sends the resolved node ID to the owner and does not move
        // the local replica. The script host already resolved its node arg.
        npc_method_send_(e.actor,0x07,8,static_cast<std::uint32_t>(node));
    }
    return true;
}

bool ActorWorldScriptNpcs::set_unconscious(Word npc) {
    if (!damage_) return false;
    const auto actor = entry(npc).actor;
    // 0014a770: lbu +33a5, bnez returns; f12 = 0.0, a1 = the actor itself, a2 = 1, a3 = 7.
    if (world_.actor(actor).health().killed_33a5) return true;
    damage_(actor, 1, 7, 0.0F);
    return true;
}

bool ActorWorldScriptNpcs::set_pickupable(Word npc, bool value) {
    const auto& e = entry(npc);
    auto& actor = world_.actor(e.actor);
    if (e.controller->port_is_remote_controlled())
        throw std::runtime_error("SetPickupable: cNetPlayer stand-in has no NPC +1d4 virtual");
    if (npc_state_multiplayer_ && !npc_state_message_sink_)
        throw std::runtime_error("SetPickupable: unhosted cNetNPCMsgs 0x21 sender");
    if (npc_state_multiplayer_ && e.controller->is_remote())
        npc_state_message_sink_(e.actor, 0x21, value ? 1U : 0U); // 002d2f90: before base setter
    if (npc_state_multiplayer_ && !e.controller->is_remote()) {
        // 0014a890: send after actor +3468 / controller +141 bit 2, but
        // before the state-2/3 dead/think-list transition. The existing
        // controller helper owns that transition and repeats these writes.
        actor.set_pickupable_3468(value ? 1U : 0U);
        npc_deactivate_dead(e.controller->component(), !value);
        npc_state_message_sink_(e.actor, 0x21, value ? 1U : 0U);
    }
    e.controller->script_set_pickupable(actor, value);
    return true;
}

bool ActorWorldScriptNpcs::set_has_disguise(Word npc, bool value) {
    const auto& e = entry(npc);
    auto& actor = world_.actor(e.actor);
    if (e.controller->port_is_remote_controlled())
        throw std::runtime_error("SetHasDisguise: cNetPlayer stand-in has no NPC +1d8 virtual");
    const bool current = actor.eligible() && actor.disguise_3469() != 0;
    if (npc_state_multiplayer_ && current != value && !npc_state_message_sink_)
        throw std::runtime_error("SetHasDisguise: unhosted cNetNPCMsgs 0x39 sender");
    NpcAiController::script_set_disguise(actor, value ? 1U : 0U);   // 0014ac90: only store when value differs from present-actor state
    if (npc_state_multiplayer_ && current != value)
        npc_state_message_sink_(e.actor, 0x39, value ? 1U : 0U);
    return true;
}

bool ActorWorldScriptNpcs::activate_body_toss(Word object, bool flag) {
    // Only an NPC actor is hosted as the receiver: the player component's
    // receiver stores the byte at +188 (00177840) and other GOBJs have their
    // own handlers.
    if (npcs_.find(object) == npcs_.end())
        throw std::runtime_error("game::ActivateBodyToss (00476740): object " + std::to_string(object) +
                                 " is not an NPC actor; its receiver (the player component's 00177840 or a GOBJ's) is not hosted");
    entry(object).controller->script_activate_body_toss(flag);
    return true;
}

bool ActorWorldScriptNpcs::activate_by_radius_off(Word npc) {
    const auto& e=entry(npc);
    if(e.controller->port_is_remote_controlled())
        throw std::runtime_error("ActivateByRadiusOff: cNetPlayer stand-in has no NPC radius virtual");
    const bool active=e.controller->damage_predicates().virtual_58;
    if(npc_method_multiplayer_&&!npc_method_send_)
        throw std::runtime_error("ActivateByRadiusOff: unhosted cNetNPCMsgs sender");
    if(npc_method_multiplayer_&&npc_method_session_host_){
        npc_method_send_(e.actor,0x34,4,0); // 0014ae30, before state
        e.controller->script_activate_by_radius_off();
    }else if(active||!npc_method_multiplayer_){
        e.controller->script_activate_by_radius_off();
    }
    if(npc_method_multiplayer_&&!active)
        npc_method_send_(e.actor,0x34,8,0); // 002d3bb0
    return true;
}

bool ActorWorldScriptNpcs::receive_npc_method_002d63e0(std::size_t actor,std::uint8_t selector,std::uint32_t word){
    const Entry* found=nullptr;
    for(const auto& [id,e]:npcs_)if(e.actor==actor){found=&e;break;}
    if(!found)return false;
    auto& ctl=*found->controller;
    if(ctl.port_is_remote_controlled())
        throw std::runtime_error("Received NPC method: cNetPlayer stand-in has no NPC virtual slot");
    const bool active=ctl.damage_predicates().virtual_58;
    if(!active&&!ctl.is_remote())
        throw std::runtime_error("Received NPC method: unknown controller role");
    if(npc_method_multiplayer_&&!npc_method_send_&&
       (selector==0x07||selector==0x33||selector==0x34))
        throw std::runtime_error("Received NPC method: unhosted cNetNPCMsgs sender");
    const auto provider=[this,actor]() -> std::optional<float>{return actor_closest_player_distance_squared(actor);};
    switch(selector){
    case 0x1f:
    case 0x20:
        if(!active)return false; // no case in the original remote switch
        if(!ctl.weapons_hosted())throw std::runtime_error("002d63e0: active weapon method has no inventory host");
        if(selector==0x1f)ctl.script_store_weapon();
        else ctl.script_draw_weapon(std::bit_cast<std::int32_t>(word));
        return true; // base virtual, no owner request echo
    case 0x24:
        if(active){
            const auto team=std::bit_cast<std::int32_t>(word);
            set_npc_team(ctl.component(),team);
            if(npc_method_multiplayer_&&team_mirror_)team_mirror_(actor,team);
        }
        return true; // remote switch explicitly does nothing; never echo
    case 0x19:
        return active?kill_local(actor):false; // remote switch has no case
    case 0x38:
        if(!active)return false;
        set_hit_points_local(actor,std::bit_cast<std::int32_t>(word));
        return true;
    case 0x33: {
        const float radius=static_cast<float>(word); // 002d63e0: numeric unsigned word -> float
        // Both switch arms reach a method that sends on the session host:
        // active virtual +1cc or remote direct cNPC_ActivateByRadius.
        if(npc_method_multiplayer_&&npc_method_session_host_)
            npc_method_send_(actor,0x33,4,npc_radius_word(radius));
        if(active)ctl.activate_by_radius(radius,provider);
        else if(!ctl.receive_remote_radius_on_002d63e0(word,provider))
            throw std::runtime_error("Received NPC radius: remote controller lost its role");
        return true;
    }
    case 0x34:
        if(npc_method_multiplayer_&&npc_method_session_host_)
            npc_method_send_(actor,0x34,4,0);
        if(active)ctl.script_activate_by_radius_off();
        else if(!ctl.receive_remote_radius_off_002d63e0())
            throw std::runtime_error("Received NPC radius off: remote controller lost its role");
        return true;
    case 0x07:
        if(active){
            ctl.script_teleport(world_.actor(actor),static_cast<std::int32_t>(word));
            if(npc_method_multiplayer_)npc_method_send_(actor,0x07,4,word);
        }else if(!ctl.receive_remote_teleport_002d3640(static_cast<std::int32_t>(word)))
            throw std::runtime_error("Received NPC teleport: remote controller lost its role");
        return true;
    default:return false;
    }
}

bool ActorWorldScriptNpcs::add_group_to_path_region(Word npc, std::int32_t node) {
    return path_region_method(npc,0x30,node);
}

bool ActorWorldScriptNpcs::remove_group_from_path_region(Word npc, std::int32_t node) {
    return path_region_method(npc,0x31,node);
}

bool ActorWorldScriptNpcs::force_weapon_fire(Word npc, std::int32_t shots, std::int32_t item, float delay) {
    const auto& e = entry(npc);
    if (item >= 0 && !e.controller->weapons_hosted()) return false;
    e.controller->script_force_weapon_fire(world_.actor(e.actor), shots, item, delay);
    return true;
}

std::uint64_t ActorWorldScriptNpcs::ai_object_handle(const Entry& e, const AiObject& object, const char* native) const {
    switch (object.kind) {
    case AiObject::Kind::actor: return actor_handle(object.actor);
    case AiObject::Kind::node: return e.controller->script_node_object(object.node);
    case AiObject::Kind::object: {
        const auto handle = object_handle_ ? object_handle_(object.object) : std::nullopt;
        if (!handle)
            throw std::runtime_error(std::string(native) + " of a GOB the world does not host: " + std::to_string(object.object));
        return *handle;
    }
    }
    throw std::logic_error("AiObject kind");
}

std::uint32_t ActorWorldScriptNpcs::ai_object_gobj_id(const Entry& e,const AiObject& object) const {
    switch(object.kind){
    case AiObject::Kind::actor:{
        const auto actor=object.actor?entry(*object.actor).actor:player_actor_;
        if(actor_gobj_id_)if(const auto id=actor_gobj_id_(actor))return id;
        // add(record ID, actor, controller) retains the original GOBJ +c
        // even before that NPC has a LAN block. Human stand-ins instead
        // have a derived figure ID and must use the live roster identity.
        if(object.actor&&!entry(*object.actor).controller->port_is_remote_controlled())return *object.actor;
        throw std::runtime_error("NPC awareness owner request has no live human GOBJ identity");
    }
    case AiObject::Kind::node:return e.controller->script_node_gobj_id(object.node);
    case AiObject::Kind::object:return object.object;
    }
    throw std::logic_error("AiObject kind");
}
bool ActorWorldScriptNpcs::remove_awareness(Word npc, const AiObject& object) {
    const auto& e = entry(npc);
    const bool remote=e.controller->is_remote()&&!e.controller->port_is_remote_controlled();
    const auto id=npc_method_multiplayer_&&remote?ai_object_gobj_id(e,object):0U;
    if(remote&&npc_method_multiplayer_&&!npc_owner_method_send_)
        throw std::runtime_error("RemoveAwareness: owner sender absent");
    // 002d3da0: host base first, then mode-8 send.
    if(!remote||!npc_method_multiplayer_||npc_method_session_host_){
        if(!e.controller->perception_hosted())return false;
        e.controller->script_remove_awareness(world_.actor(e.actor),ai_object_handle(e,object,"RemoveAwareness"));
    }
    if(remote)path_method_send(e,0x29,id);
    return true;
}

bool ActorWorldScriptNpcs::resend_new_awareness(Word npc, const std::optional<AiObject>& object) {
    const auto& e = entry(npc);
    if(e.controller->is_remote()&&!e.controller->port_is_remote_controlled()){
        if(npc_method_multiplayer_&&!npc_owner_method_send_)
            throw std::runtime_error("ResendNewAwareness: owner sender absent");
        const auto id=object&&npc_method_multiplayer_?ai_object_gobj_id(e,*object):0xffffffffU;
        path_method_send(e,0x35,id); // 002d3d00: send only, including host
        return true;
    }
    if (!e.controller->perception_hosted()) return false;
    const std::uint64_t handle = object ? ai_object_handle(e, *object, "ResendNewAwarenessMessage") : 0;   // 0014a390: a1 = 0
    e.controller->script_resend_awareness(world_.actor(e.actor), handle);
    return true;
}

bool ActorWorldScriptNpcs::clear_target(Word npc) {
    const auto& e = entry(npc);
    if (!e.controller->perception_hosted()) return false;
    e.controller->script_set_target(world_.actor(e.actor), 0);   // 0014a1e0: 0016ddb0(p, 0, 100)
    return true;
}

std::optional<bool> ActorWorldScriptNpcs::in_view_cone(Word npc, const AiObject& object) {
    const auto& e = entry(npc);
    if (!e.controller->perception_hosted()) return std::nullopt;
    return e.controller->script_in_view_cone(world_.actor(e.actor), ai_object_handle(e, object, "InViewCone"));
}

bool ActorWorldScriptNpcs::set_view_cone_radius(Word npc, float radius) {
    entry(npc).controller->script_set_view_cone_radius(radius);
    return true;
}

bool ActorWorldScriptNpcs::set_view_cone_angle(Word npc, float angle) {
    entry(npc).controller->script_set_view_cone_angle(angle);
    return true;
}

bool ActorWorldScriptNpcs::store_weapon(Word npc) {
    const auto& e=entry(npc);
    auto& c=*e.controller;
    if(c.is_remote()&&!c.port_is_remote_controlled()){
        // 002d3000 / 002d3b90 are send-only even on the session host.
        if(npc_method_multiplayer_&&!npc_owner_method_send_)
            throw std::runtime_error("cNetNPC weapon method: mode-8 sender is absent");
        path_method_send(e,0x1f,0);
        return true;
    }
    if (!c.weapons_hosted()) return false;
    c.script_store_weapon();
    return true;
}

bool ActorWorldScriptNpcs::remove_weapon(Word npc, std::int32_t item) {
    auto& c = *entry(npc).controller;
    if (!c.weapons_hosted()) return false;
    c.script_remove_weapon(item);
    return true;
}

bool ActorWorldScriptNpcs::send_new_awareness_of_players(Word npc) {
    const auto& e=entry(npc);
    if(e.controller->is_remote()&&!e.controller->port_is_remote_controlled()){
        if(npc_method_multiplayer_&&!npc_owner_method_send_)
            throw std::runtime_error("SendNewAwarenessOfPlayers: owner sender absent");
        path_method_send(e,0x36,0); // 002d3ce0: send only
        return true;
    }
    e.controller->script_send_new_awareness_of_players();
    return true;
}

bool ActorWorldScriptNpcs::force_holster(Word npc) {
    auto& c = *entry(npc).controller;
    if (!c.weapons_hosted()) return false;
    c.script_force_holster();
    return true;
}

std::optional<std::int32_t> ActorWorldScriptNpcs::active_weapon(Word npc) {
    const auto& c = *entry(npc).controller;
    if (!c.weapons_hosted()) return std::nullopt;
    return c.script_active_weapon();
}

bool ActorWorldScriptNpcs::set_not_taserable(Word npc, bool value) {
    world_.actor(entry(npc).actor).set_stun_immune_346a(value ? 1 : 0);   // 0014a760 -> 00198f90(actor, flag, 0)
    return true;
}

bool ActorWorldScriptNpcs::set_fire_invulnerability(Word npc, bool value) {
    world_.actor(entry(npc).actor).set_fire_immune_33b8(value);   // 0014a7c0: sb a1, +33b8
    return true;
}

bool ActorWorldScriptNpcs::set_footstep_sound_radius(Word npc, float radius) {
    world_.actor(entry(npc).actor).set_running_31f8(radius);   // 00169b70: AI +58 0015b7e0 answers 1; swc1 f20, +31f8
    return true;
}

bool ActorWorldScriptNpcs::stop_movement(Word npc, float duration) {
    const auto& e = entry(npc);
    const bool local=path_method_local(e);
    if(npc_method_multiplayer_&&e.controller->is_remote()&&!npc_owner_method_send_)
        throw std::runtime_error("cNetNPC StopMovement: mode-8 sender is absent");
    if(npc_method_multiplayer_&&e.controller->is_remote()){
        // 002d30e0 casts f12 to signed int, and 002d63e0 reconstructs it as
        // an unsigned numeric float. NaN/out-of-range conversion is unproven.
        if(!std::isfinite(duration)||static_cast<double>(duration)<-2147483648.0||
           static_cast<double>(duration)>=2147483648.0)
            throw std::runtime_error("cNetNPC StopMovement: float outside proven signed conversion domain");
        const auto wire=static_cast<std::uint32_t>(static_cast<std::int32_t>(duration));
        if(local)e.controller->stop_movement(world_.actor(e.actor),100,duration); // wrapper's full local float
        path_method_send(e,0x15,wire,100);
    }else if(local){
        e.controller->stop_movement(world_.actor(e.actor),100,duration);
    }
    return true;
}

bool ActorWorldScriptNpcs::set_travel_speed(Word npc,float value){
    return owner_motion_method(npc,0x12,std::bit_cast<std::uint32_t>(value));
}

std::optional<float> ActorWorldScriptNpcs::set_firing_threshold(Word npc,float value){
    const auto& e=entry(npc);
    if(e.controller->port_is_remote_controlled())
        throw std::runtime_error("cNetPlayer stand-in has no NPC firing-threshold virtual");
    // 002d3170 always sends raw bits and returns its input. It never calls
    // the base method, even on the session host. The active cNPC returns old.
    if(e.controller->is_remote()){
        if(npc_method_multiplayer_&&!npc_owner_method_send_)
            throw std::runtime_error("cNetNPC SetFiringThreshold: mode-8 sender is absent");
        path_method_send(e,0x1a,std::bit_cast<std::uint32_t>(value));
        return value;
    }
    return set_npc_firing_threshold(e.controller->component(),value);
}

RootVector ActorWorldScriptNpcs::eye_position(std::size_t actor) const {
    const auto& a = world_.actor(actor);
    // 00188d80: +2d and +2c set, +2e clear (the traversal eligibility).
    if (a.eligible()) return a.skeleton_node_world_position(npc_eye_node);
    // Not present: the model transform component (+50) translation +40.
    return a.component();
}

float ActorWorldScriptNpcs::actor_closest_player_distance_squared(std::size_t actor) const {
    std::array<std::optional<RootVector>, 4> players{eye_position(player_actor_), std::nullopt, std::nullopt,
                                                     std::nullopt};
    if (network_players_) {   // 134lt14: cNetObj_GetPlayer(i), i = 0..3
        const auto slots = network_players_();
        for (std::size_t i = 0; i < 4; ++i)
            players[i] = slots[i] ? std::optional<RootVector>(eye_position(*slots[i])) : std::nullopt;
    }
    return npc_closest_player_eye_distance_squared(eye_position(actor), players);
}

std::int32_t ActorWorldScriptNpcs::actor_closest_player_slot(std::size_t actor) const {
    if (!network_players_) return 0;   // single player: the player's +c top byte is 1
    const auto slots = network_players_();
    const auto eye = eye_position(actor);
    float best = std::bit_cast<float>(0x4cbebc20U);   // 1e8
    std::optional<std::int32_t> slot;
    for (std::size_t i = 0; i < 4; ++i) {
        if (!slots[i]) continue;
        const auto p = eye_position(*slots[i]);
        const float dx = eye[0] - p[0], dy = eye[1] - p[1], dz = eye[2] - p[2];
        const float d = (dx * dx + dy * dy) + dz * dz;   // vmul.xyz, vmulax.x / vmadday.x / vmaddz.x
        if (d < best) {
            best = d;
            slot = static_cast<std::int32_t>(i);
        }
    }
    if (slot) return *slot;
    for (std::size_t i = 0; i < 4; ++i)   // nGobjManager_GetPlayer: the local player
        if (slots[i] == player_actor_) return static_cast<std::int32_t>(i);
    throw std::runtime_error("Script NPCs: 003ce850 found no player and the local player has no slot");
}

void ActorWorldScriptNpcs::activate_gobj(Word npc, std::optional<Word> gobj) {
    if (!activate_net_) {
        activate(npc);   // 00157800 in single player: +30's +5c(1); the GOBJ is not used
        return;
    }
    activate_net_(entry(npc).actor, gobj);
}

}
