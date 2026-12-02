#pragma once

#include "../play/solo_actor_simulation.hpp"
#include "../play/combat_play.hpp"
#include "agent_perks.hpp"
#include "../net/network_message_queue.hpp"
#include "../net/lan_transport.hpp"
#include <algorithm>
#include <bit>
#include <array>
#include <optional>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <vector>
#include <functional>

namespace omega::play {

// A received GOBJ pointer must not fall back to the current owner of its old key.
template<class Map,class Actors>
std::uint64_t retained_network_actor_handle(std::uint32_t address,const Map& by_address,const Actors& actors){
    const auto found=by_address.find(address);
    if(!address||found==by_address.end()||actors.destroyed(found->second))return 0;
    return actors.actor(found->second).handle();
}

// Script player messages also queue locally; peer lookup alone can select an old identity.
template<class World,class Lookup,class Queue>
void queue_script_remote_player_message(World& actors,Lookup lookup,std::uint32_t key,Queue queue){
    auto* slot=lookup(key);
    if(!key||!slot||slot->gone||slot->key!=key||!slot->figure||actors.destroyed(slot->figure->actor))return;
    queue(actors.actor(slot->figure->actor));
}

// 00172400/00171ed0 -> 003c9420: kind 5 broadcasts and queues locally;
// kind 8 goes only to the owner. Receiving an actor copy does not re-emit it.
template<class Actor,class World,class Net,class Lookup,class Owner>
void bind_hotbox_actor_network(Actor& actor,World& actors,Net& net,Lookup lookup,Owner owner){
    const auto owner_only=[](const HotboxActorEvent& e){return e.code==9||e.code==15||e.code==16;};
    const auto flags=[owner_only](const HotboxActorEvent& e){
        return owner_only(e)||(e.code==13&&e.payload==0)?0x40U:0U;
    };
    actor.set_actor_hotbox_network_sink([&net,owner_only,flags](const HotboxActorEvent& e){
        if(owner_only(e))return;
        const auto who=net.local_player_key();
        net.send_hotbox_message(who,e.payload,e.code,e.word_2c,who,lan::kLanAll,flags(e));
    });
    actor.set_remote_hotbox_actor_sink([&actors,&net,lookup,owner,owner_only,flags](std::uint32_t who,const HotboxActorEvent& e){
        const bool only=owner_only(e);
        net.send_hotbox_message(who,e.payload,e.code,e.word_2c,who,only?owner(who):lan::kLanAll,flags(e));
        if(!only)queue_script_remote_player_message(actors,lookup,who,[&](auto& target){target.queue_actor_hotbox(e);});
    });
}

template<class Actor,class World,class Lookup>
bool queue_received_hotbox_actor(Actor& local,World& actors,Lookup lookup,std::uint32_t local_key,
                                 std::uint32_t target,const HotboxActorEvent& event){
    if(target==local_key){local.queue_actor_hotbox(event);return true;}
    bool queued=false;
    queue_script_remote_player_message(actors,lookup,target,[&](auto& actor){actor.queue_actor_hotbox(event);queued=true;});
    return queued;
}

template<class World,class Lookup,class Mission>
void queue_script_remote_checkpoint(World& actors,Lookup lookup,Mission& mission,std::uint32_t key,
                                    std::uint32_t node,const std::string& label){
    queue_script_remote_player_message(actors,lookup,key,[&](auto& actor){
        const auto pose=mission.checkpoint_node(node);
        if(!pose)throw std::runtime_error("Script remote checkpoint on an unhosted node");
        actor.queue_checkpoint(pose->first,pose->second,label);
    });
}

// Shared ordered pending snapshot for the network actor messages whose retail
// send/receive boundaries use 003c9350/003c9420 transport 0. Direct callbacks
// keep their emission-time effects. Nested queued work waits for the next pump.
template<class Event>
class NetworkGameplayPump {
    std::vector<Event> pending_;
    bool pumping_{};
    std::function<void(Event)> shared_queue_;
    void enqueue(Event event){
        if(shared_queue_)shared_queue_(std::move(event));else pending_.push_back(std::move(event));
    }
public:
    void set_shared_queue(std::function<void(Event)> queue){
        if(!pending_.empty()||pumping_)throw std::runtime_error("Replace gameplay queue with pending or active work");
        shared_queue_=std::move(queue);
    }
    template<class Deliver> void submit(Event event,Deliver deliver){
        if(lan::queued_lifecycle_message(event))enqueue(std::move(event));else deliver(event);
    }
    template<class Target> void queue_controller_fire(const Target& target,const NpcAiSend& shot){
        Event event;event.kind=Event::Kind::combat_action;
        auto& a=event.combat_action;a.key=target.key;a.target_token=target.target_token;a.human=target.target_object;
        a.action=shot.action;a.kind=shot.action_kind;a.transport=0;
        a.word_2c=shot.word_2c;a.word_30=shot.word_30;a.word_34=shot.word_34;
        a.byte_38=shot.byte_38;a.point=shot.point;a.power_50=shot.power_50;
        enqueue(std::move(event));
    }
    template<class Deliver> void pump(Deliver deliver){pump(deliver,[](const Event&){return false;});}
    template<class Deliver,class Filter> void pump(Deliver deliver,Filter filter){
        if(pumping_)throw std::runtime_error("Recursive network gameplay pump");
        pumping_=true;
        struct Guard{bool& flag;~Guard(){flag=false;}} guard{pumping_};
        auto active=std::move(pending_);pending_.clear();
        for(const auto& event:active)if(!filter(event))deliver(event);
    }
    std::size_t pending()const{return pending_.size();}
};

// 003c8de0 offers queued messages to virtual +38 only on the session host.
// ActorAction derivatives inherit Message; cRespawnMsg has its own script class.
template<class Event,class Network,class Mission,class Bindings>
bool filter_network_actor_message(const Event& event,Network& network,Mission* mission,const Bindings& bindings){
    using K=typename Event::Kind;
    const auto filter_retained=[&](const auto& target,const char* type,std::optional<std::int32_t> timer_value=std::nullopt){
        if(!network.queued_actor_admitted(target))return true;
        auto& memory=network.memory();
        if(memory.read(0x5721c8,1)&&!memory.read(0x5721c0,1))return false;
        if(!mission)return false;
        return mission->deliver_actor_message_resolved(type,[&]{
            auto [id,component]=network.queued_actor_script_projection(target);
            if(id==network.local_player_key())id=mission->objects().player;
            return std::pair{id,component};
        },timer_value);
    };
    if(event.kind==K::timer_expired)
        return filter_retained(event.timer_expired.recipient,"TimerExpiredMsg",event.timer_expired.value);
    if(event.kind==K::max_npc_count)
        return filter_retained(event.max_npc_count.recipient,"Message");
    if(event.kind==K::inventory_message&&!event.inventory_message.target_token)
        return filter_retained(event.inventory_message,"Message");
    if(event.kind==K::basic_action&&!event.basic_action.target_token)
        return filter_retained(event.basic_action.recipient,"Message");
    if(event.kind==K::typed_action&&!event.typed_action.target_token)
        return filter_retained(event.typed_action.recipient,"Message");
    if(event.kind==K::death&&!event.death.target_token)
        return filter_retained(event.death.recipient,"Message");
    if(event.kind==K::respawn&&!event.respawn.target_token)
        return filter_retained(event.respawn.recipient,"RespawnMsg");
    std::uint32_t key=0;std::uint64_t token=0;
    switch(event.kind){
    case K::move:key=event.move.key;token=event.move.target_token;break;
    case K::respawn:key=event.respawn.target_key;token=event.respawn.target_token;break;
    case K::basic_action:key=event.basic_action.key;token=event.basic_action.target_token;break;
    case K::typed_action:key=event.typed_action.key;token=event.typed_action.target_token;break;
    case K::death:key=event.death.key;token=event.death.target_token;break;
    case K::combat_action:key=event.combat_action.key;token=event.combat_action.target_token;break;
    case K::inventory_message:key=event.inventory_message.key;token=event.inventory_message.target_token;break;
    default:throw std::runtime_error("Script filter for an unclassified network queue event");
    }
    if(!token||bindings.token(key)!=token)return true;
    if(!network.remote_human_script_component(key,token))return true;
    auto& memory=network.memory();
    if(memory.read(0x5721c8,1)&&!memory.read(0x5721c0,1))return false;
    if(!mission)return false;
    return mission->deliver_actor_message(key,event.kind==K::respawn?"RespawnMsg":"Message",[&]{
        const auto component=network.remote_human_script_component(key,token);
        if(!component)throw std::runtime_error("Actor replaced during queued script-message filtering");
        return *component;
    });
}

template<class Event,class Network,class Mission,class Bindings,class Retained>
bool filter_network_actor_message(const Event& event,Network& network,Mission* mission,
    const Bindings& bindings,const Retained& retained){
    const bool basic=event.kind==Event::Kind::basic_action;
    const bool respawn=event.kind==Event::Kind::respawn;
    const bool death=event.kind==Event::Kind::death;
    const bool inventory=event.kind==Event::Kind::inventory_message;
    const bool movement=event.kind==Event::Kind::move;
    const bool combat=event.kind==Event::Kind::combat_action;
    if(!basic&&!respawn&&!death&&!inventory&&!movement&&!combat&&event.kind!=Event::Kind::typed_action)
        return filter_network_actor_message(event,network,mission,bindings);
    decltype(event.basic_action.recipient) raw_target;
    if(movement){
        raw_target.key=event.move.key;raw_target.target_object=event.move.human;
        raw_target.target_token=event.move.target_token;
    }
    if(combat){
        raw_target.key=event.combat_action.key;raw_target.target_object=event.combat_action.human;
        raw_target.target_token=event.combat_action.target_token;
    }
    const auto& target=(movement||combat)?raw_target:inventory?event.inventory_message:basic?event.basic_action.recipient:
        respawn?event.respawn.recipient:death?event.death.recipient:event.typed_action.recipient;
    const auto token=combat?event.combat_action.target_token:movement?event.move.target_token:inventory?event.inventory_message.target_token:basic?event.basic_action.target_token:
        respawn?event.respawn.target_token:death?event.death.target_token:event.typed_action.target_token;
    if(!token&&!combat)return filter_network_actor_message(event,network,mission,bindings);
    if(!network.queued_actor_admitted(target))return true;
    auto& memory=network.memory();
    if(memory.read(0x5721c8,1)&&!memory.read(0x5721c0,1))return false;
    if(!mission)return false;
    return mission->deliver_actor_message_retained(respawn?"RespawnMsg":"Message",[&]{
        const auto [id,component]=network.queued_actor_script_projection(target);
        // Leave retires the play token before the original100ms destructor.
        // That interval still belongs to this raw human, not a rejoined key.
        if(const auto old=retained.find(target.target_object);old!=retained.end())
            return typename Mission::RetainedActorReceiver{old->second,true,component};
        if(!network.remote_human_script_component(id,token))
            throw std::runtime_error("Retained remote actor message has no script owner");
        auto receiver=mission->capture_actor_hotbox_target(id);
        receiver.component=component;
        return receiver;
    });
}

template<class Frontend>
bool network_agent_ammo_perk(Frontend frontend,std::uint8_t client){
    if(auto* app=frontend())if(const auto agent=app->session().agent_for_client(client))
        return agent_has_perk(*agent,AgentPerk::increased_ammo);
    return false; // headless sessions have no AgentData perks
}
template<class Net,class Database,class Frontend>
void install_network_weapon_resolvers(Net& net,const Database& db,Frontend frontend){
    net.set_weapon_slot_resolver([&db](std::int32_t item){return weapon_slot_of_class(db.record(item).weapon_class_30());});
    net.set_weapon_ammo_resolver([&db,frontend](std::int32_t item,std::optional<std::uint8_t> client){
        WeaponInventory inv;WeaponInventoryHost host;std::vector<WeaponInventoryEvent> events;
        host.player=client.has_value();host.increased_ammo=client&&network_agent_ammo_perk(frontend,*client);
        WeaponInventoryOps ops(inv,db,host,events);
        const auto& record=db.record(item);
        const auto spare=static_cast<std::uint32_t>(record.clip_70())*static_cast<std::uint32_t>(ops.clips_for_actor(record.clips_74()));
        return typename Net::WeaponAmmoGrant{record.clip_70(),std::bit_cast<std::int32_t>(spare)};
    });
}
template<class Frontend,class Remotes>
auto network_ammo_perk_resolver(Frontend frontend,const Remotes& remotes){
    return [frontend,&remotes](std::size_t actor)->std::optional<bool>{
        for(const auto& r:remotes)if(!r.gone&&r.figure&&r.figure->actor==actor&&r.peer<4)
            return network_agent_ammo_perk(frontend,static_cast<std::uint8_t>(r.peer));
        return std::nullopt;
    };
}

// 003c8de0 precedes 001b1710: publish effects of queued respawns before the raw network section.
// Keep incoming record blocks intact; these are native actor fields, not replicated input.
template<class Net,class World,class Remotes,class Bindings>
void sync_network_actor_state(Net& net,const World& actors,const Remotes& remotes,const Bindings& bindings){
    net.set_local_logic_gate_3269(actors.actor(0).logic_gate_3269());
    for(const auto& r:remotes)if(!r.gone&&r.key&&r.figure&&!actors.destroyed(r.figure->actor)){
        const auto& actor=actors.actor(r.figure->actor);
        net.set_remote_actor_state(r.key,bindings.token(r.key),actor.health().health_40,
            actor.health().killed_33a5,actor.logic_gate_3269());
    }
}

template<class Actor,class Net,class Bindings,class Mission>
void bind_network_visibility(Actor& actor,Net& net,const Bindings& bindings,std::uint32_t key,std::uint64_t token,Mission mission){
    actor.set_remote_weapon_vis_change_filter([&net,&bindings,key,token,mission](std::int32_t value){
        if(bindings.token(key)!=token||!net.host_console())return false;
        if(net.remote_human_script_component(key,token)!=std::optional<bool>{true})return false;
        auto* host=mission();return host&&host->deliver_weapon_vis_change(value,key);
    });
}

// The actor view includes animation writes made after the last combat update.
// Publish before callbacks and again after their message pump, before character traversal.
// Snapshot setters reject publication over undelivered core receive effects.
template<class Net,class World,class Remotes,class Bindings>
void sync_network_inventory_gates(Net& net,const World& actors,const Remotes& remotes,const Bindings& bindings,CombatPlaySession* combat){
    const auto state=[&](std::size_t actor){
        typename Net::InventorySwitchState out;
        const auto& actions=actors.actor(actor).actions();
        if(const auto& inv=actions.inventory){
            out.busy=inv->byte_ef;out.burst={inv->pending_bc,inv->pending_c0};out.taser_active=inv->owner_control_active;
        }
        out.reloading=actions.attachment_byte_a0.value_or(0)!=0;
        return out;
    };
    const auto snapshot=[&](std::size_t actor){
        auto inventory=combat->combat().inventory(actor);
        read_inventory_view(actors.actor(actor).actions(),inventory);
        return inventory;
    };
    if(combat)net.set_local_inventory_snapshot(snapshot(0));
    else net.set_local_inventory_switch_state(state(0));
    for(const auto& remote:remotes)if(!remote.gone&&remote.key&&remote.figure&&
            !actors.destroyed(remote.figure->actor)&&actors.traversed(remote.figure->actor)){
        if(combat)net.set_remote_inventory_snapshot(remote.key,bindings.token(remote.key),snapshot(remote.figure->actor));
        else net.set_remote_inventory_switch_state(remote.key,bindings.token(remote.key),state(remote.figure->actor));
    }
}

// Retail 003c8de0 finishes before 001b1710/001b2d20 read the actor and inventory.
template<class Net,class World,class Remotes,class Bindings>
void sync_network_frame_state(Net& net,const World& actors,const Remotes& remotes,const Bindings& bindings,CombatPlaySession* combat){
    sync_network_actor_state(net,actors,remotes,bindings);
    sync_network_inventory_gates(net,actors,remotes,bindings,combat);
}

template<class Net,class Input>
auto network_npc_inventory_section(Net& net,std::uint32_t key,Input input,
                                   const SoloActorSimulation& actor,std::size_t index,CombatPlaySession* combat){
    std::optional<WeaponInventory> inventory;
    if(combat){
        inventory=combat->combat().inventory(index);
        read_inventory_view(actor.actions(),*inventory);
        input.inventory=&*inventory;
    }
    return net.npc_section_001b1710(key,input);
}

// 001a92a0 action0/kind13 compares unsigned timestamps at delivery;
// equality is accepted (unlike ignition's strict greater-than).
template<class Actor>
bool network_movement_current(const Actor& actor,std::uint32_t stamp) {
    return stamp >= actor.respawn_stamp();
}

template<class World,class Lookup,class Bindings,class Message>
void deliver_network_respawn(World& actors,Lookup lookup,const Bindings& bindings,const Message& message) {
    auto* slot=lookup(message.target_key);
    if(slot&&!slot->gone&&slot->figure&&bindings.token(message.target_key)==message.target_token)
        actors.actor(slot->figure->actor).receive_network_respawn(message.stamp);
}

template<class World,class Network,class Message,class Lookup>
void deliver_network_local_respawn(World& actors,Network& network,const Message& message,Lookup lookup){
    const auto key=network.queued_actor_native_key(message.recipient);if(!key)return;
    const auto actor=lookup(*key,false,true,message.recipient.target_object);
    if(!actor||actors.destroyed(*actor))return;
    auto& human=actors.actor(*actor);human.receive_network_respawn(message.stamp);
    const auto& health=human.health();
    (void)network.set_queued_respawn_state(message.recipient,message.stamp,health.health_40,health.killed_33a5,human.logic_gate_3269());
}

template<class World,class Bindings,class Lookup,class Combat>
auto network_target_position(World& actors,const Bindings& bindings,Lookup lookup,Combat combat) {
    return [&actors,&bindings,lookup,combat](std::uint32_t key,std::uint64_t token)
        ->std::optional<std::array<float,4>> {
        if(bindings.token(key)!=token)return std::nullopt;
        const auto actor=lookup(key,false);
        auto* session=combat();
        return actor&&session?std::optional<std::array<float,4>>{session->object_eye_c0(actors.actor(*actor).handle())}:std::nullopt;
    };
}

// Live actor/NetMap adapters for 00186360 and 001a92a0 action44. Resolve
// received sources at actor delivery; the actor queue owns the freshness gate.
template<class Network, class World, class KeyOf>
auto make_network_ignition_sender(Network& network, World& actors, KeyOf key_of) {
    return [&network,&actors,key_of](std::size_t actor,std::uint64_t source,std::uint32_t burning) {
        const auto target=key_of(actor);
        if(!target)return;
        std::uint32_t source_key=0xffffffffU;
        if(source)for(std::size_t i=0;i<actors.size();++i)
            if(actors.actor(i).handle()==source){source_key=key_of(i);break;}
        if(source&&(!source_key||source_key==0xffffffffU))
            throw std::runtime_error("00186360: ignition source has no NetMap key");
        network.send_ignition(target,source_key,burning);
    };
}

template<class World,class Bindings,class Message,class Effects,class Lookup>
void deliver_network_ignition(World& actors,const Bindings& bindings,const Message& message,Effects effects,Lookup lookup) {
    if(!message.target_token||bindings.token(message.key)!=message.target_token)return;
    const auto actor=lookup(message.key,false);
    if(!actor||actors.destroyed(*actor)||!actors.traversed(*actor))return;
    if(message.stamp<=actors.actor(*actor).respawn_stamp())return;
    auto* target=effects();
    if(!target)throw std::runtime_error("00186360: received ignition requires combat effects");
    std::uint64_t source=0;
    if(message.words[0]!=0xffffffffU)if(const auto found=lookup(message.words[0],false))
        source=actors.actor(*found).handle();
    target->receive_ignition(*actor,source,message.words[1]);
}

template<class Combat>
auto network_combat_receiver(Combat combat) {
    return [combat](std::size_t actor,const NpcAiSend& action) {
        auto* session=combat();
        if(!session)throw std::runtime_error("ordered combat action requires combat session");
        session->receive_network_actor_action(actor,action);
    };
}

template<class Combat,class Nested>
auto network_combat_receiver(Combat combat,Nested nested) {
    return [combat,nested](std::size_t actor,const NpcAiSend& action) {
        auto* session=combat();
        if(!session)throw std::runtime_error("ordered combat action requires combat session");
        session->receive_network_actor_action(actor,action,nested);
    };
}

template<class Network,class RawActors>
auto capture_network_combat_target(Network& network,const RawActors& raw_actors,std::size_t actor){
    const auto raw=std::find_if(raw_actors.begin(),raw_actors.end(),
        [actor](const auto& entry){return entry.second==actor;});
    if(raw==raw_actors.end())throw std::runtime_error("Queued remote combat action has no raw human");
    typename Network::QueuedActorTarget target;
    target.target_object=raw->first;target.key=network.memory().read(raw->first+0xc);
    target.target_token=network.remote_human_token(target.key);
    return target;
}

template<class World,class Network,class Message,class Combat,class Lookup>
void deliver_network_local_combat_action(World& actors,Network& network,const Message& message,Combat combat,Lookup lookup) {
    typename Network::QueuedActorTarget target;
    target.target_object=message.human;target.key=message.key;target.target_token=message.target_token;
    const auto key=network.queued_actor_native_key(target);if(!key)return;
    const auto actor=lookup(*key,false,true,message.human);
    if(!actor||actors.destroyed(*actor))return;
    NpcAiSend action;action.kind=NpcAiSend::Kind::action;action.transport=0;
    action.action=message.action;action.action_kind=message.kind;
    action.word_2c=message.word_2c;action.word_30=message.word_30;action.word_34=message.word_34;
    action.byte_38=message.byte_38;action.point=message.point;action.power_50=message.power_50;
    combat(*actor,action);
}

template<class World,class Network,class Message,class Lookup,class Combat>
void deliver_network_local_basic_action(World& actors,Network& network,const Message& message,Lookup lookup,Combat combat){
    const auto key=network.queued_actor_native_key(message.recipient);if(!key)return;
    const auto actor=lookup(*key,false,true,message.recipient.target_object);
    if(!actor||actors.destroyed(*actor))return;
    if(message.kind!=0)throw std::runtime_error("Unclassified retained basic action");
    if(message.action==0x3a||message.action==0x3c||message.action==0x3f){
        NpcAiSend action;action.kind=NpcAiSend::Kind::action;action.transport=0;
        action.action=message.action;action.action_kind=0;combat(*actor,action);
    }else actors.actor(*actor).receive_network_basic_action(message.action);
}

template<class World,class Bindings,class Message,class Lookup>
void deliver_network_basic_action(World& actors,const Bindings& bindings,const Message& message,Lookup lookup,
    std::function<void(std::size_t,const NpcAiSend&)> combat={}) {
    if(message.kind==0&&(message.action==0x3a||message.action==0x3c||message.action==0x3f)) {
        if(!message.target_token||bindings.token(message.key)!=message.target_token)return;
        const auto actor=lookup(message.key,false);
        if(!actor||actors.destroyed(*actor)||!actors.traversed(*actor))return;
        if(!combat)throw std::runtime_error("ordered basic combat action has no receiver");
        NpcAiSend action;action.kind=NpcAiSend::Kind::action;action.transport=0;
        action.action=message.action;action.action_kind=0;combat(*actor,action);return;
    }
    if(message.kind!=0)
        throw std::runtime_error("unhosted ordered basic actor action");
    if(!message.target_token||bindings.token(message.key)!=message.target_token)return;
    const auto actor=lookup(message.key,false);
    if(actor&&!actors.destroyed(*actor)&&actors.traversed(*actor))
        actors.actor(*actor).receive_network_basic_action(message.action);
}

template<class World,class Bindings,class Message,class Lookup,class Combat>
void deliver_network_controller_aim(World& actors,const Bindings& bindings,const Message& message,Lookup lookup,Combat combat){
    if(!message.target_token||bindings.token(message.key)!=message.target_token)return;
    const auto actor=lookup(message.key,false);
    auto* session=combat();
    if(!actor||!session||actors.destroyed(*actor)||!actors.traversed(*actor))return;
    const auto target=session->object_by_key(std::bit_cast<std::int32_t>(message.target));
    auto link=session->npc_combat_link(*actor);
    if(!link.inventory)throw std::runtime_error("Controller aim requires live inventory");
    const auto* inventory=link.inventory();
    if(!inventory)throw std::runtime_error("Controller aim has no live inventory");
    // 002d83c0 reads held_item after 001439b0, not before queued selection effects.
    link.aim(target,weapon_active_item(*inventory),message.subtarget,1.0F);
}

// 002d83c0 -> 002d7ed0 -> 002d7d10, at the ordered gameplay boundary.
// Resolve target state here, not from the network replica before preceding deaths/respawns.
template<class World,class Bindings,class Message,class Lookup,class Combat>
void deliver_network_controller_update(World& actors,const Bindings& bindings,const Message& message,Lookup lookup,Combat combat,
    const std::function<void(std::size_t,const NpcAiSend&)>& queue_fire={}){
    if(!message.target_token||bindings.token(message.key)!=message.target_token)return;
    const auto actor=lookup(message.key,false);auto* session=combat();
    if(!actor||!session||actors.destroyed(*actor)||!actors.traversed(*actor))return;
    auto link=session->npc_combat_link(*actor);
    std::uint64_t target=0;std::int32_t target_id=-1;
    if(message.has_block){
        const auto found=session->object_by_key(std::bit_cast<std::int32_t>(message.target));
        if(found){
            const auto view=link.object_view(found);
            if(!view)throw std::runtime_error("002d83c0: target virtual state is not hosted");
            if(view->life_108!=3&&view->root[1]&&view->root[0]&&!view->root[2]){
                target=found;target_id=view->id;
                if(!link.inventory)throw std::runtime_error("Controller update requires live inventory");
                const auto* inventory=link.inventory();
                if(!inventory)throw std::runtime_error("Controller update has no live inventory");
                link.aim(target,weapon_active_item(*inventory),-1,1.0F);
            }
        }
    }
    const auto send=[&](NpcAiSend action){
        // This is the already-delivered handler boundary, not an outbound queue request.
        action.transport=0;session->receive_network_actor_action(*actor,action);
    };
    const auto action=[](std::int32_t code,std::uint8_t kind){
        NpcAiSend a;a.kind=NpcAiSend::Kind::action;a.action=code;a.action_kind=kind;a.transport=1;return a;
    };
    const auto clear=[&]{send(action(0x3f,0));};
    const auto lower=[&](std::uint8_t value){auto a=action(0x39,1);a.word_2c=value;send(a);};
    const auto object=[&](std::int32_t code,std::int32_t id){
        auto a=action(code,11);a.word_30=id;a.word_34=message.subtarget;a.point={0,0,0,0};return a;
    };
    if(!message.has_block||(!target&&!message.point_mode)||!message.has_counters){
        clear();lower(message.lower_invalid);
    }else if(!message.point_mode&&!message.lock){
        clear();lower(message.lower_unlocked);
    }else if(!message.point_mode){
        auto track=action(0x3e,5);track.word_2c=target_id;send(track);
        send(object(0x39,target_id));
    }else{
        clear();auto aim=action(0x39,4);aim.point=message.point;send(aim);
    }
    // Retail emits a recorded shot even when its target no longer resolves.
    if(message.fire){
        auto fire=object(0x3b,message.point_mode?-1:std::bit_cast<std::int32_t>(message.target));
        fire.transport=0;if(queue_fire)queue_fire(*actor,fire);else send(fire);
    }
}

template<class World,class Bindings,class Message,class Lookup,class Combat>
void deliver_network_inventory(World& actors,const Bindings& bindings,const Message& message,Lookup lookup,Combat combat){
    if(!message.target_token||bindings.token(message.key)!=message.target_token)return;
    const auto actor=lookup(message.key,false);
    auto* session=combat();
    if(actor&&session&&!actors.destroyed(*actor))
        (void)session->net_weapon_message(*actor,message.op,message.slot,message.value);
}

template<class World,class Network,class Message,class Lookup,class Combat>
void deliver_network_local_inventory(World& actors,Network& network,const Message& message,Lookup lookup,Combat combat){
    const auto key=network.queued_actor_native_key(message);if(!key)return;
    const auto actor=lookup(*key,false,true,message.target_object);
    auto* session=combat();
    if(!actor||!session||actors.destroyed(*actor))return;
    (void)session->net_weapon_message(*actor,message.op,message.slot,message.value);
    (void)network.set_inventory_delivery_snapshot(message,session->combat().inventory(*actor));
}

template<class Bindings,class Message,class Lookup>
void deliver_network_weapon_selection(const Bindings& bindings,const Message& message,Lookup lookup){
    if(!message.target_token||bindings.token(message.key)!=message.target_token)return;
    auto* slot=lookup(message.key);
    if(!slot||slot->gone||!slot->figure)return;
    if(message.compare_at_delivery&&slot->figure->ai->script_active_weapon()==message.item)return;
    (void)slot->figure->ai->net_hold_item(message.item);
}

// Scalar-message byte-kind payload: quiet stores, no outbound replication.
template<class Actor>
void deliver_network_byte_action(Actor& actor,std::uint32_t action,std::uint8_t value){
    if(action==3)actor.controls().turn_correction_31b3=value!=0;
    else if(action==4)actor.controls().accumulate_31b4=value!=0;
    else if(action==0x43)actor.set_physical_12_13(value);
    else throw std::runtime_error("unhosted network byte action");
}

template<class Mission>
auto network_object_resolver(Mission mission) {
    return [mission](std::uint32_t object)->std::optional<SoloActorSimulation::ResolvedObjectAction> {
        auto* host=mission();
        if(!host)throw std::runtime_error("unhosted(0x0018d2c0): object action without world registry");
        if(!host->objects().objects.resolve(object|0x80000000U).generation)return std::nullopt;
        const auto links=host->interact_links(object);
        if(!links)throw std::runtime_error("unhosted(0x0018d2c0): network object action for non-InteractGOBJ");
        return SoloActorSimulation::ResolvedObjectAction{object,
            ActorObjectActionNode{links->node.position,links->node.yaw},links->world_object};
    };
}

template<class World,class Lookup>
void deliver_network_carry_pickup(World& actors,std::size_t actor,std::uint32_t key,Lookup lookup){
    std::uint64_t body=0;
    if(key!=0xffffffffU)if(const auto found=lookup(key,false))body=actors.actor(*found).handle();
    actors.actor(actor).receive_network_carry_pickup(body,5);
}

// 002c6874..002c68a0: SetHitpoints precedes the virtual health-state gate.
// The code byte is payload (zero is valid), never a dead/alive predicate.
template<class Actor,class Message,class Publish>
bool apply_named_character_health(Actor& actor,const Message& message,Publish publish){
    actor.set_named_character_health(message.health);
    publish(message.health);
    return actor.life_state()==3;
}

// Named creation calls human virtual +20 (001b4f40), not +5c. Its Ready
// guard skips both physical recreation and the network tail on a present actor.
template<class Actor,class Tail>
void activate_named_character(Actor& actor,bool requested,Tail tail){
    if(!requested||actor.eligible())return;
    actor.activate(false);
    tail();
}

// 002c69b8..002c6a54: capture current floor row 1 after queuing the setup,
// then deliver kind-12 navigation stop immediately, before activation/teleport.
template<class Actor,class Queue>
void apply_named_character_dead_setup(Actor& actor,std::uint8_t code,Queue queue){
    queue(code);
    const auto matrix=root_placement_matrix(actor.floor_root_placement());
    actor.receive_navigation_stop({matrix[4],matrix[5],matrix[6],matrix[7]},0,0,2);
}

template<class World,class Network,class Message,class Lookup>
std::optional<std::size_t> deliver_network_local_death(World& actors,Network& network,const Message& message,Lookup lookup){
    const auto key=network.queued_actor_native_key(message.recipient);if(!key)return std::nullopt;
    const auto actor=lookup(*key,false,true,message.recipient.target_object);
    if(!actor||actors.destroyed(*actor))return std::nullopt;
    actors.actor(*actor).receive_network_death(message.code);
    return *actor;
}

template<class World,class Bindings,class Message,class Lookup>
std::optional<std::size_t> deliver_network_death(World& actors,const Bindings& bindings,const Message& message,Lookup lookup) {
    if(!message.target_token||bindings.token(message.key)!=message.target_token)return std::nullopt;
    const auto actor=lookup(message.key,false);
    if(!actor||actors.destroyed(*actor)||!actors.traversed(*actor))return std::nullopt;
    actors.actor(*actor).receive_network_death(message.code);
    return *actor;
}

template<class Owners>
auto network_support_resolver(const Owners& owners){
    return [&owners](std::uint32_t id)->std::optional<std::uint64_t>{
        const auto i=owners.find(id);
        return i==owners.end()?std::nullopt:std::optional<std::uint64_t>{i->second};
    };
}

template<class Actor,class Message>
void deliver_network_motion_params(Actor& actor,const Message& message){
    RootVector direction{};
    for(unsigned k=0;k<4;++k)direction[k]=std::bit_cast<float>(message.words[k+1]);
    actor.receive_navigation_stop(direction,std::bit_cast<float>(message.words[5]),
        std::bit_cast<float>(message.words[6]),static_cast<std::uint8_t>(message.words[7]));
}

template<class Actor,class Message,class Support>
void deliver_network_interact_params(Actor& actor,const Message& message,Support support){
    RootParentTransform placement;
    for(unsigned k=0;k<4;++k){
        placement.orientation[k]=std::bit_cast<float>(message.words[k+5]);
        placement.position[k]=std::bit_cast<float>(message.words[k+9]);
    }
    const auto object=message.words[2]==0xffffffffU?std::optional<std::uint64_t>{}:support(message.words[2]);
    actor.receive_network_interact(message.action,message.words[1],object,placement);
}

template<class Actor,class Message,class Owners>
bool deliver_network_motion_or_interact(Actor& actor,const Message& a,const Owners& owners){
    if(a.vtable==0x4e0120&&a.kind==12&&a.action==0){deliver_network_motion_params(actor,a);return true;}
    if(a.vtable==0x4e00e0&&a.kind==14&&(a.action==0x14||a.action==0x2a||(a.action>=0x1e&&a.action<=0x23))){
        deliver_network_interact_params(actor,a,network_support_resolver(owners));return true;
    }
    return false;
}

template<class World,class Message,class Effects,class Lookup>
void deliver_network_typed_actor(World& actors,std::size_t actor,const Message& message,Effects effects,Lookup lookup,
    SoloActorSimulation::ObjectActionResolver resolve,
    std::function<void(std::size_t,const NpcAiSend&)> combat,
    std::function<std::optional<std::uint64_t>(std::uint32_t)> support) {
    if((message.vtable==0x4e0120&&message.kind==12&&message.action==0)||
       (message.vtable==0x4e00e0&&message.kind==14&&(message.action==0x14||message.action==0x2a||(message.action>=0x1e&&message.action<=0x23)))){
        if(message.kind==12)deliver_network_motion_params(actors.actor(actor),message);
        else{
            if(!support&&message.words[2]!=0xffffffffU)throw std::runtime_error("InteractParams needs support lookup");
            deliver_network_interact_params(actors.actor(actor),message,support);
        }
        return;
    }
    if(message.vtable==0x4e01c0&&message.kind==3&&(message.action==0x45||message.action==0x46)){
        auto* target=effects();
        if(!target)throw std::runtime_error("received sensory action requires combat effects");
        target->receive_sensory_action(actor,message.action,std::bit_cast<float>(message.words[0]));return;
    }
    if(message.vtable==0x4e01e0&&message.kind==2&&message.action==7){
        actors.actor(actor).receive_stunned_action(message.words[0]);
        return;
    }
    if(message.vtable==0x4e01a0&&message.kind==5&&message.action==0x2b){
        deliver_network_carry_pickup(actors,actor,message.words[0],lookup);
        return;
    }
    if(message.vtable==0x4e01c0&&message.kind==1&&(message.action==3||message.action==4||message.action==0x43)){
        deliver_network_byte_action(actors.actor(actor),message.action,static_cast<std::uint8_t>(message.words[0]));
        return;
    }
    if(message.vtable==0x4e0180&&message.action==0x17&&message.kind==6) {
        actors.actor(actor).receive_network_running_jump_request({message.kind,message.words[0],message.words[1]});
        return;
    }
    if(message.vtable==0x4e0180&&message.action==0x44&&message.kind==6) {
        if(message.stamp<=actors.actor(actor).respawn_stamp())return;
        auto* target=effects();
        if(!target)throw std::runtime_error("00186360: received ignition requires combat effects");
        std::uint64_t source=0;
        if(message.words[0]!=0xffffffffU)if(const auto found=lookup(message.words[0],false))
            source=actors.actor(*found).handle();
        target->receive_ignition(actor,source,message.words[1]);
        return;
    }
    if(message.vtable==0x4e0160&&message.kind==7) {
        const SoloActorSimulation::TypedObjectAction packet{message.action,message.kind,message.words[0],
            std::bit_cast<std::int32_t>(message.words[1]),std::bit_cast<float>(message.words[2]),
            static_cast<std::uint8_t>(message.words[3])};
        actors.actor(actor).receive_network_object_action(packet,std::move(resolve));
        return;
    }
    if(message.vtable==0x4e0140&&message.kind==4&&(message.action==0x15||message.action==0x16)){
        RootVector point{};
        for(unsigned k=0;k<4;++k)point[k]=std::bit_cast<float>(message.words[k+1]);
        actors.actor(actor).receive_network_running_jump(message.action,point);return;
    }
    if((message.vtable==0x4e01c0&&message.kind==1&&(message.action==0x39||message.action==0x3d))||
       (message.vtable==0x4e0140&&message.kind==4&&(message.action==0x39||message.action==0x3d))||
       (message.vtable==0x4e01a0&&message.kind==5&&(message.action==0x39||message.action==0x3d||message.action==0x3e))) {
        if(!combat)throw std::runtime_error("ordered typed combat action has no receiver");
        NpcAiSend action;action.kind=NpcAiSend::Kind::action;action.transport=0;
        action.action=message.action;action.action_kind=message.kind;
        if(message.kind==4)for(unsigned k=0;k<4;++k)action.point[k]=std::bit_cast<float>(message.words[k+1]);
        else action.word_2c=std::bit_cast<std::int32_t>(message.words[0]);
        combat(actor,action);return;
    }
    if(message.vtable!=0x4e01e0||message.action!=0x28||message.kind!=2)
        throw std::runtime_error("unhosted ordered typed actor action");
    actors.actor(actor).receive_network_cancel_request(message.kind,message.words[0]);
}

template<class World,class Bindings,class Message,class Effects,class Lookup>
void deliver_network_typed_action(World& actors,const Bindings& bindings,const Message& message,Effects effects,Lookup lookup,
                                  SoloActorSimulation::ObjectActionResolver resolve={},
                                  std::function<void(std::size_t,const NpcAiSend&)> combat={},
                                  std::function<std::optional<std::uint64_t>(std::uint32_t)> support={}) {
    if(!message.target_token||bindings.token(message.key)!=message.target_token)return;
    const auto actor=lookup(message.key,false);
    if(!actor||actors.destroyed(*actor)||!actors.traversed(*actor))return;
    deliver_network_typed_actor(actors,*actor,message,effects,lookup,std::move(resolve),std::move(combat),std::move(support));
}

template<class World,class Network,class Message,class Effects,class Lookup>
void deliver_network_local_typed_action(World& actors,Network& network,const Message& message,Effects effects,Lookup lookup,
    SoloActorSimulation::ObjectActionResolver resolve={},
    std::function<void(std::size_t,const NpcAiSend&)> combat={},
    std::function<std::optional<std::uint64_t>(std::uint32_t)> support={}) {
    const auto key=network.queued_actor_native_key(message.recipient);if(!key)return;
    const auto actor=lookup(*key,false,true,message.recipient.target_object);
    if(!actor||actors.destroyed(*actor))return;
    deliver_network_typed_actor(actors,*actor,message,effects,lookup,std::move(resolve),std::move(combat),std::move(support));
}

template<class World, class Effects, class Lookup>
void queue_network_ignition(World& actors,std::size_t actor,std::uint32_t stamp,
                            std::uint32_t source,std::uint32_t burning,Effects effects,Lookup lookup) {
    actors.actor(actor).queue_received_ignition(stamp,[&actors,actor,source,burning,effects,lookup] {
        auto* target=effects();
        if(!target)throw std::runtime_error("00186360: received ignition requires combat effects");
        std::uint64_t object=0;
        if(source!=0xffffffffU)if(const auto found=lookup(source,false))
            object=actors.actor(*found).handle();
        target->receive_ignition(actor,object,burning);
    });
}

} // namespace omega::play
