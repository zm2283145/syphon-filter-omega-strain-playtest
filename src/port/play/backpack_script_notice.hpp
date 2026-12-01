#pragma once
// 003c9420 and 003fb020 routing for pickup-menu script notices. The
// constructor's +20 flag 2 runs only on the host; flag 5 also runs locally.
#include <cstdint>
#include "combat_play.hpp"
#include "lan_net_core.hpp"
#include "mission_script_host.hpp"
#include "queued_script_filter.hpp"
#include <bit>
#include <ostream>
#include <stdexcept>
#include <utility>
#include <vector>

namespace omega::play {
struct BackpackScriptNoticeRoute {
    bool local{};
    bool send{};
    bool to_host{};
};
using BackpackNoticeQueue=std::vector<std::pair<std::size_t,lan::LanNetCore::RemoteBackpackScriptNotice>>;

template<class Deliver>
void queue_received_backpack_notices(lan::LanNetCore& net,BackpackNoticeQueue& notices,Deliver deliver) {
    auto pending=std::move(notices);notices.clear();
    for(auto& [index,notice]:pending){
        const auto order=notice.queue_order;
        net.queue_world_message(&notices,[index,notice=std::move(notice),deliver]{deliver(index,notice);},order);
    }
}

inline bool backpack_notice_target_live(const CombatBackpack& b) {
    // 003c8de0 admits the retained receiver until its base destructor clears
    // +4. Removal from traversal is not destruction of the receiver.
    return b.address!=0&&!b.deleted&&b.object.word(4)==0xbebaafdeU;
}

inline bool backpack_notice_has_children(const CombatBackpack& b) {
    // 003caca0 starts at sentinel.next (+28), comparing it with +24.
    // The count (+20) and sentinel.prev (+24) do not determine traversal.
    return b.object.word(0x28)!=b.address+0x24;
}

inline std::optional<std::size_t> resolve_backpack_notice_target(const std::vector<CombatBackpack>& backpacks,
    lan::LanNetCore::RemoteBackpackScriptNotice& notice,bool pending_create_current) {
    if(!notice.target_present)return std::nullopt;
    if(notice.target_object){
        for(std::size_t i=0;i<backpacks.size();++i)
            if(backpacks[i].address==notice.target_object)return i;
        return std::nullopt; // Never fall back from a retained address to its old key.
    }
    // A type-0 create earlier in the same callback batch has no combat address
    // until replay. Bind that exact pending incarnation once, then retain it.
    if(pending_create_current)for(std::size_t i=0;i<backpacks.size();++i){
        const auto& b=backpacks[i];
        if(b.registered&&!b.destroyed&&backpack_notice_target_live(b)&&b.object.word(0xc)==notice.target_key){
            notice.target_object=b.address;
            return i;
        }
    }
    return std::nullopt;
}

inline void replay_backpack_notice_events(CombatPlaySession& session,lan::LanNetCore& net,
    BackpackNoticeQueue& notices,unsigned frame,std::ostream& out) {
    for(const auto& event:net.take_backpack_events()){
        if(event.backpack){
            const auto& m=*event.backpack;
            session.receive_backpack_network(m.type,m.owner,m.backpack,m.target,m.contents);
            out<<"LAN (132fx5): cNetBackpackMsg type "<<int(m.type)<<" owner "<<int(m.owner)
               <<" backpack 0x"<<std::hex<<m.backpack<<" target 0x"<<m.target<<std::dec
               <<" from client "<<m.origin<<" ("<<m.contents.size()<<" packed content bytes) at frame "<<frame<<"\n";
        }else if(event.notice){
            auto n=*event.notice;
            if(const auto index=resolve_backpack_notice_target(session.backpacks(),n,net.backpack_notice_target_current(n)))
                notices.emplace_back(*index,std::move(n));
        }
    }
}

template<class ActorOfKey,class Spawns,class Remotes,class Npcs>
std::optional<Word> backpack_notice_who_id(std::uint32_t key,std::uint32_t local_key,Word player,
    ActorOfKey&& actor_of_key,const Spawns& spawns,const Remotes& remotes,const Npcs& npcs) {
    if(key==0xffffffffU)return std::nullopt;
    if(key==local_key)return player;
    if(const auto actor=actor_of_key(key,false)){
        if(const auto sp=spawns.find(static_cast<std::uint32_t>(*actor));sp!=spawns.end())return sp->second.id;
        for(const auto& r:remotes)if(!r.gone&&r.figure&&r.figure->actor==*actor)return r.key;
        for(const auto& npc:npcs)if(npc.actor==*actor)return npc.actor_id;
    }
    return key;
}

constexpr BackpackScriptNoticeRoute route_backpack_script_notice(
    std::uint8_t flags, bool multiplayer, bool host, bool in_level, bool net_target) {
    if (!multiplayer) return {true, false, false};
    if (flags == 2) return {host, !host && in_level && net_target, true};
    if (flags == 5) return {true, in_level && net_target, false};
    return {};
}

inline bool backpack_script_multiplayer(lan::LanNetCore* net) {
    return net&&net->memory().read(dme::kNetworkGame,1)!=0;
}

template<class ActorKey>
void route_pickup_script_notices(const CombatPlayFrame& frame,const CombatPlaySession& session,
    lan::LanNetCore* net,ActorKey&& actor_key,std::vector<CombatCrateMessage>& crates,
    std::vector<CombatInventoryMessage>& inventory) {
    const bool multiplayer=backpack_script_multiplayer(net);
    const bool host=multiplayer&&net->host_console();
    const bool ready=multiplayer&&net->memory().read(dme::kInLevel,1)!=0;
    for(const auto& m:frame.crate_messages){
        const auto target=session.backpacks().at(m.backpack).object.word(0x10);
        const auto route=route_backpack_script_notice(m.flags_20,multiplayer,host,ready,
            std::bit_cast<std::int32_t>(target)>=0);
        if(route.send){
            const auto who=actor_key(m.who.value_or(0));
            if(!who)throw std::runtime_error("002589e0: pickup Who has no live LAN GOBJ key");
            net->send_backpack_script_notice(17,target,who,m.taken,m.given,route.to_host);
        }
        if(route.local)crates.push_back(m);
    }
    for(const auto& m:frame.inventory_messages){
        const auto target=session.backpacks().at(m.backpack).object.word(0x10);
        const auto route=route_backpack_script_notice(2,multiplayer,host,ready,
            std::bit_cast<std::int32_t>(target)>=0);
        if(route.send){
            const auto who=actor_key(0);
            if(!who)throw std::runtime_error("00258600: pickup Who has no live LAN GOBJ key");
            net->send_backpack_script_notice(18,target,who,m.item,m.count,true);
        }
        if(route.local)inventory.push_back(m);
    }
}

// Original Who getters return the receipt-time pointer. A removed remote
// human remains the same script object until its deferred destructor runs.
template<class Retained,class Capture>
RuntimeObjectHandle resolve_backpack_notice_who(const lan::LanNetCore& net,
    const lan::LanNetCore::RemoteBackpackScriptNotice& notice,const Retained& retained,Capture capture) {
    if(notice.who_remote_object)
        if(const auto found=retained.find(notice.who_remote_object);found!=retained.end())return found->second;
    if(!net.backpack_notice_who_current(notice))return {};
    return capture();
}

template<class CaptureSubject>
void deliver_received_backpack_notice(MissionScriptHost& scripts,const CombatPlaySession& session,
    const lan::LanNetCore& net,std::size_t index,const lan::LanNetCore::RemoteBackpackScriptNotice& n,
    CaptureSubject capture_subject,unsigned frame,std::ostream& out) {
    const auto& bps=session.backpacks();
    if(index>=bps.size())return;
    const auto& b=bps[index];
    if(!n.target_object||b.address!=n.target_object||!backpack_notice_target_live(b))return;
    const bool handled=filter_queued_message(&net,[&]{
        if(n.who_unhosted)throw std::runtime_error("00282160: live backpack notice Who has no port GOBJ incarnation binding");
        const auto subject=capture_subject();
        return n.inner_id==17
            ?scripts.deliver_crate_interact_received(b.object.word(0xc),n.a,n.b,subject)
            :scripts.deliver_inventory_received(b.object.word(0xc),n.a,n.b,subject);
    });
    // Script delivery may append backpacks and relocate the vector. The
    // retained index still names this object; reread it before native fallback.
    if(!handled&&backpack_notice_has_children(session.backpacks().at(index)))
        throw std::runtime_error("received backpack notice: 003caca0 nonempty child list is not ported");
    out<<"LAN generic"<<int(n.inner_id)<<" received backpack 0x"<<std::hex<<n.target_key
       <<" Who 0x"<<n.who_key<<std::dec<<" a "<<n.a<<" b "<<n.b<<" at frame "<<frame
       <<(handled?": script handler":": no script handler")<<"\n";
}
} // namespace omega::play
