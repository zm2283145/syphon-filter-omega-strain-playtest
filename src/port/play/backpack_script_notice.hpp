#pragma once
// 003c9420 and 003fb020 routing for pickup-menu script notices. The
// constructor's +20 flag 2 runs only on the host; flag 5 also runs locally.
#include <cstdint>
#include "combat_play.hpp"
#include "lan_net_core.hpp"
#include "mission_script_host.hpp"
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

inline void replay_backpack_notice_events(CombatPlaySession& session,lan::LanNetCore& net,
    BackpackNoticeQueue& notices,unsigned frame,std::ostream& out) {
    for(const auto& event:net.take_backpack_events()){
        if(event.backpack){
            const auto& m=*event.backpack;
            session.receive_backpack_network(m.type,m.owner,m.backpack,m.target,m.contents);
            out<<"LAN (132fx5): cNetBackpackMsg type "<<int(m.type)<<" owner "<<int(m.owner)
               <<" backpack 0x"<<std::hex<<m.backpack<<" target 0x"<<m.target<<std::dec
               <<" from client "<<m.origin<<" ("<<m.contents.size()<<" packed content bytes) at frame "<<frame<<"\n";
        }else if(event.notice&&event.notice->target_present&&
                 net.backpack_notice_target_current(*event.notice)){
            const auto& n=*event.notice;
            const auto& bps=session.backpacks();
            for(std::size_t i=0;i<bps.size();++i)if(bps[i].registered&&!bps[i].destroyed&&!bps[i].deleted&&
                bps[i].object.word(0xc)==n.target_key){notices.emplace_back(i,n);break;}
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

inline void deliver_received_backpack_notice(MissionScriptHost& scripts,const CombatPlaySession& session,
    const lan::LanNetCore& net,std::size_t index,const lan::LanNetCore::RemoteBackpackScriptNotice& n,
    std::optional<Word> who,unsigned frame,std::ostream& out) {
    const auto& bps=session.backpacks();
    if(index>=bps.size())return;
    const auto& b=bps[index];
    if(!b.registered||b.destroyed||b.deleted||b.object.word(0xc)!=n.target_key||
       !net.backpack_notice_target_current(n))return;
    if(n.who_unhosted)throw std::runtime_error("00282160: live backpack notice Who has no port GOBJ incarnation binding");
    if(!net.backpack_notice_who_current(n))who.reset();
    const auto subject=scripts.capture_human_seen_subject(who);
    const bool handled=n.inner_id==17
        ?scripts.deliver_crate_interact_received(n.target_key,n.a,n.b,subject)
        :scripts.deliver_inventory_received(n.target_key,n.a,n.b,subject);
    if(!handled&&(b.object.word(0x20)!=0||b.object.word(0x24)!=b.address+0x24))
        throw std::runtime_error("received backpack notice: 003caca0 nonempty child list is not ported");
    out<<"LAN generic"<<int(n.inner_id)<<" received backpack 0x"<<std::hex<<n.target_key
       <<" Who 0x"<<n.who_key<<std::dec<<" a "<<n.a<<" b "<<n.b<<" at frame "<<frame
       <<(handled?": script handler":": no script handler")<<"\n";
}
} // namespace omega::play
