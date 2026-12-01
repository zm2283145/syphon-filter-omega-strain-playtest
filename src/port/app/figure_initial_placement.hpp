#pragma once
#include "actor_teleport.hpp"
#include <cmath>
#include <optional>

namespace omega::play {
// Constructor placement shared by the figure's first pose and native roots.
// A supplied matrix wins over the legacy position/yaw inputs, without
// applying gameplay teleport effects to a newly constructed character.
inline RootParentTransform figure_initial_placement(const RootVector& position,float yaw,
        const std::optional<std::array<float,16>>& matrix){
    if(matrix){
        ActorTeleportMatrix rows;
        for(std::size_t r=0;r<4;++r)for(std::size_t c=0;c<4;++c)rows[r][c]=(*matrix)[r*4+c];
        return {actor_teleport_rotation(ActorTeleportMode::place,rows,{0,0,0,1}).orientation,rows[3]};
    }
    const float h=yaw*0.5F;
    return {{0.F,0.F,std::sin(h),std::cos(h)},{position[0],position[1],position[2],1.F}};
}
} // namespace omega::play
