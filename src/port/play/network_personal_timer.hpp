#pragma once
#include "hud_update.hpp"
#include "localization.hpp"
#include <optional>
#include <stdexcept>
#include <string>

namespace omega {
// 002679f0 resolves the wire index with 003fdb80, then 00267860
// treats that result as a key for 003fdb50 before starting local HUD +6ac.
inline void receive_personal_timer(HudUpdateFields& hud,float seconds,
                                   std::int32_t index,const Localization* localization,
                                   HudTimerWidgets& widgets){
    std::optional<std::string> label;
    if(index>=0){
        if(!localization)throw std::runtime_error("002679f0: personal timer without localization pools");
        const auto key=localization->text(index);
        if(key)if(const auto text=localization->resolve(*key))label=std::string(*text);
    }
    hud_timer_start(hud.timer_6ac,seconds+hud.clock_6dc,label?label->c_str():nullptr,widgets);
}
}
