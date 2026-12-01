#pragma once

#include "hud_object.hpp"
#include "mission_script_host.hpp"
#include <algorithm>
#include <bit>
#include <cstdint>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace omega {

// Both callers use 00242fa0's object-tracked, 0.1-second callout, but only
// the outgoing aim view uses "Headshot" and the pilot's ready-frame signal.
class PlayHeadshotHud {
public:
    PlayHeadshotHud(std::optional<HudObject>& hud,std::unique_ptr<MissionScriptHost>& mission,unsigned& frame)
        :hud_(hud),mission_(mission),frame_(frame){}

    std::pair<bool,std::optional<std::string>> set(std::int32_t id,std::string_view key){
        const auto& loc=mission_->objectives().inputs().localization;
        if(!loc)throw std::runtime_error("HUD headshot callout: GetString 003fdb50 needs the localization");
        const auto resolved=loc->resolve(key);
        const auto text=resolved?std::optional<std::string>(std::string(*resolved)):std::nullopt;
        auto& vars=mission_->context();
        const HudLockAlpha alpha{std::bit_cast<float>(std::get<Word>(vars.engine_variable("game::lockAlpha"))),
                                 std::bit_cast<float>(std::get<Word>(vars.engine_variable("game::NVlockAlpha")))};
        const bool fresh=std::none_of(hud_->callouts().begin(),hud_->callouts().end(),
            [&](const HudCalloutRecord& r){return r.key_0==id&&r.slot_8==0;});
        hud_->callout_set(id,text,0,false,false,0.1F,1.0F,&alpha);
        return {fresh,text};
    }

    void incoming(std::int32_t id){
        if(!hud_->callouts_hosted){
            if(first_)std::cout<<"HUD incoming headshot warning at frame "<<frame_
                               <<" (001765b0 -> 00242fa0, not hosted without --gui-overlay): object "<<id<<"\n";
        }else{
            const auto [fresh,text]=set(id,"headshot");
            if(fresh)std::cout<<"HUD incoming headshot warning at frame "<<frame_
                              <<" (001765b0 -> 00242fa0): object "<<id<<", text \""
                              <<(text?*text:std::string("(null)"))<<"\", timer 0.1, colour 1.0\n";
        }
        first_=false;
    }

    void outgoing(std::int32_t id,unsigned& ready_frame){
        ready_frame=frame_;
        if(!hud_->callouts_hosted){
            if(first_outgoing_)std::cout<<"HUD headshot popup at frame "<<frame_
                                       <<" (00242fa0, not hosted without --gui-overlay): object "<<id<<"\n";
        }else{
            const auto [fresh,text]=set(id,"Headshot");
            if(fresh)std::cout<<"HUD headshot popup at frame "<<frame_<<" (00242fa0): object "<<id<<", text \""
                              <<(text?*text:std::string("(null)"))<<"\", timer 0.1, colour 1.0\n";
        }
        first_outgoing_=false;
    }

private:
    std::optional<HudObject>& hud_;
    std::unique_ptr<MissionScriptHost>& mission_;
    unsigned& frame_;
    bool first_{true};
    bool first_outgoing_{true};
};

}
