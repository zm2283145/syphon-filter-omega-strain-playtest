#pragma once
#include "population.hpp"
#include "game_sound.hpp"
#include "sound_gobj.hpp"
#include <algorithm>
#include <cstdint>
#include <map>
#include <ostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace omega::play {
// Checkpoint 132el8: a lift's door extra holds the +e4 descriptor 00215b88 builds for it (00215c90:
// 001ca010(d, 0, "O_PASSENG_OPEN" 004a4610, the extra, 0)); every other PathedGOBJ's +e4 is 0 (00219c88).
// 00219070 (0021910c..00219160) and 00216cd8 play it: 0020f990(msg, +e4, the extra), +20 = 1, 003c9420(msg,
// 004ffb50, 1), delivered at once (EE goldens tests/pathed_mode3_goldens.hpp: the sound rows).
inline void pathed_door_extra_sound(const Population& population,GameSoundManager* game_sound,
    std::uint32_t object,const char* at,std::ostream& log){
    bool extra=false;
    for(const auto& o:population.objects)if(o.kind==3)for(const auto& x:o.extra_references)extra|=((x[0]<<16)|x[1])==object;
    if(!extra)return;
    log<<"Pathed object "<<object<<" ("<<at<<"): play 0020f990 +e4 'O_PASSENG_OPEN' (lift door extra) -> 004ffb50\n";
    if(!game_sound)return;
    const auto desc=game_sound->request(0,"O_PASSENG_OPEN",object,0);
    auto m=game_sound->owned_play(desc,object);
    m.flag_20=1;
    game_sound->deliver(m);
}
// 00219070's native effects after it restarts the motion: the +e4 sound, then the class-0xb reference
// triggers (queued: `queue` is the list the next pump delivers).
inline void pathed_native_sound_effects(const Population& population,GameSoundManager* game_sound,
    const SoundGobjWorld* sound_world,const std::map<std::uint32_t,std::vector<std::uint32_t>>& pathed_references,
    std::uint32_t receiver,std::vector<std::uint32_t>& queue,std::ostream& log){
    pathed_door_extra_sound(population,game_sound,receiver,"00219070",log);
    // Checkpoint 132sx12: 00219168..00219230: for each +7c reference in order, its class byte +49 (lbu: a
    // null reference faults); class 0xb (an SND: SoundGOBJ, 00212ee0) gets a GOBJTriggerEventMsg (key
    // 004f5440, vtable 004daf10, +24 / +28 / +2c / +30 = 0) by 003c9420(msg, ref, 0): queued for the next
    // pump, where 00212c80 takes it (no script is bound to an SND: object). GOB records (0021add0: 0xf,
    // 0xe for no_vum), nodes (0xa), NIE: objects (0x10), terrain (1) and boxes (8) are skipped.
    if(!pathed_references.contains(receiver))return;
    for(const auto key:pathed_references.at(receiver)){
        if(sound_world&&sound_world->contains(key)){
            queue.push_back(key);
            log<<"Pathed object "<<receiver<<" (00219070): GOBJTriggerEventMsg -> sound object "<<key<<" (queued)\n";
            continue;
        }
        const bool other_class=std::any_of(population.objects.begin(),population.objects.end(),[key](const PopulationObject& x){return x.id==key;})
            ||std::any_of(population.nodes.begin(),population.nodes.end(),[key](const auto& x){return x.id==key;})
            ||std::any_of(population.event_objects.begin(),population.event_objects.end(),[key](const auto& x){return x.id==key;})
            ||std::any_of(population.terrain.begin(),population.terrain.end(),[key](const auto& x){return x.id==key;})
            ||std::any_of(population.hotboxes.begin(),population.hotboxes.end(),[key](const auto& x){return x.id==key;});
        if(!other_class)throw std::runtime_error("Pathed object "+std::to_string(receiver)+": 00219194 reads the class (+49) of reference "
            +std::to_string(key)+", which the port does not establish (a null or unhosted record)");
    }
}

}
