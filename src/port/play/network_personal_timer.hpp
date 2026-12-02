#pragma once
#include "hud_update.hpp"
#include "localization.hpp"
#include <optional>
#include <stdexcept>
#include <string>

namespace omega {
// 002679f0 resolves indexed text before 00267860 checks the controller.
// That text is a key: local targets resolve it, remote targets look up its index.
template<class Route>
void receive_personal_timer(HudUpdateFields& hud,float seconds,std::int32_t index,
                            const Localization* localization,HudTimerWidgets& widgets,Route route){
    std::optional<std::string_view> key;
    if(index>=0){
        if(!localization)throw std::runtime_error("002679f0: personal timer without localization pools");
        key=localization->text(index);
    }
    route([&]{
        std::optional<std::string> label;
        if(key)if(const auto text=localization->resolve(*key))label=std::string(*text);
        hud_timer_start(hud.timer_6ac,seconds+hud.clock_6dc,label?label->c_str():nullptr,widgets);
    },[&]{return key?localization->lookup(*key):-1;});
}
inline void receive_personal_timer(HudUpdateFields& hud,float seconds,std::int32_t index,
                                   const Localization* localization,HudTimerWidgets& widgets){
    receive_personal_timer(hud,seconds,index,localization,widgets,[](auto start,auto){start();});
}
}
