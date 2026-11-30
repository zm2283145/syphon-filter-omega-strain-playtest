#pragma once

// cNetCreateTankMsg / cNetUpdateTankMsg bodies, after the generic envelope.
// 00284020 -> 00284750 / 00284d80 and 00283ca0. The GOBJ fields are raw +c
// IDs (00282020), with -1 for a null pointer. Resolution belongs to receipt.
#include "tank.hpp"
#include <bit>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <vector>

namespace omega {

struct TankWireCreate {
    std::int32_t id{};
    bool treads{}, turret{}, auto_target{};
    std::array<std::int32_t, 4> tread_ids{}; // left model/wheel, right model/wheel
    std::array<std::int32_t, 3> turret_ids{}; // yaw, pitch, flash (no muzzle)
    std::array<std::uint32_t, 7> turret_float_bits{}; // +18..+2c, +50
    std::int32_t weapon{};
};

struct TankWireUpdate {
    std::uint8_t subtype{};
    std::int32_t object_id{-1};
    std::uint32_t float_bits{};
};

inline std::vector<std::uint8_t> pack_tank_create(const TankWireCreate& value) {
    std::vector<std::uint8_t> out;
    out.reserve(7+(value.treads?16:0)+(value.turret?44:0));
    const auto word=[&](std::uint32_t w){
        for(unsigned shift=0;shift<32;shift+=8)out.push_back(static_cast<std::uint8_t>(w>>shift));
    };
    word(std::bit_cast<std::uint32_t>(value.id));
    out.push_back(value.treads?1:0);out.push_back(value.turret?1:0);
    out.push_back(value.auto_target?1:0);
    if(value.treads)for(const auto id:value.tread_ids)word(std::bit_cast<std::uint32_t>(id));
    if(value.turret){
        for(const auto id:value.turret_ids)word(std::bit_cast<std::uint32_t>(id));
        for(const auto bits:value.turret_float_bits)word(bits);
        word(std::bit_cast<std::uint32_t>(value.weapon));
    }
    return out;
}

inline TankWireCreate unpack_tank_create(std::span<const std::uint8_t> bytes) {
    if(bytes.size()<7)throw std::runtime_error("00283e10: truncated tank create body");
    std::size_t at=0;
    const auto word=[&](){
        if(bytes.size()-at<4)throw std::runtime_error("002842f0: truncated tank create field");
        std::uint32_t v=0;
        for(unsigned shift=0;shift<32;shift+=8)v|=std::uint32_t(bytes[at++])<<shift;
        return v;
    };
    TankWireCreate value;
    value.id=std::bit_cast<std::int32_t>(word());
    value.treads=bytes[at++]!=0;value.turret=bytes[at++]!=0;value.auto_target=bytes[at++]!=0;
    const std::size_t expected=7+(value.treads?16:0)+(value.turret?44:0);
    if(bytes.size()!=expected)throw std::runtime_error("002842f0: invalid tank create body size");
    if(value.treads)for(auto& id:value.tread_ids)id=std::bit_cast<std::int32_t>(word());
    if(value.turret){
        for(auto& id:value.turret_ids)id=std::bit_cast<std::int32_t>(word());
        for(auto& bits:value.turret_float_bits)bits=word();
        value.weapon=std::bit_cast<std::int32_t>(word());
    }
    return value;
}

inline std::array<std::uint8_t,9> pack_tank_update(const TankWireUpdate& value) {
    std::array<std::uint8_t,9> out{};out[0]=value.subtype;
    const auto word=[&](std::size_t base,std::uint32_t w){
        for(unsigned shift=0;shift<32;shift+=8)out[base+shift/8]=static_cast<std::uint8_t>(w>>shift);
    };
    word(1,std::bit_cast<std::uint32_t>(value.object_id));word(5,value.float_bits);
    return out;
}

inline TankWireUpdate unpack_tank_update(std::span<const std::uint8_t> bytes) {
    if(bytes.size()!=9)throw std::runtime_error("00283910: invalid tank update body size");
    const auto word=[&](std::size_t base){
        std::uint32_t v=0;
        for(unsigned shift=0;shift<32;shift+=8)v|=std::uint32_t(bytes[base+shift/8])<<shift;
        return v;
    };
    return {bytes[0],std::bit_cast<std::int32_t>(word(1)),word(5)};
}

inline TankWireCreate tank_wire_create(const Tank& tank) {
    TankWireCreate value;value.id=std::bit_cast<std::int32_t>(tank.id());
    value.treads=tank.left_tread().has_value()&&tank.right_tread().has_value();
    value.turret=tank.turret().has_value();value.auto_target=tank.auto_target_70();
    if(value.treads){
        const auto& l=*tank.left_tread();const auto& r=*tank.right_tread();
        value.tread_ids={std::bit_cast<std::int32_t>(l.model_0),std::bit_cast<std::int32_t>(l.wheel_4),
                         std::bit_cast<std::int32_t>(r.model_0),std::bit_cast<std::int32_t>(r.wheel_4)};
    }
    if(value.turret){
        const auto& t=*tank.turret();value.turret_ids={std::bit_cast<std::int32_t>(t.yaw_0),
            std::bit_cast<std::int32_t>(t.pitch_4),std::bit_cast<std::int32_t>(t.flash_8)};
        value.turret_float_bits={std::bit_cast<std::uint32_t>(t.pitch_lo_18),
            std::bit_cast<std::uint32_t>(t.pitch_hi_1c),std::bit_cast<std::uint32_t>(t.yaw_lo_20),
            std::bit_cast<std::uint32_t>(t.yaw_hi_24),std::bit_cast<std::uint32_t>(t.max_velocity_28),
            std::bit_cast<std::uint32_t>(t.accel_2c),std::bit_cast<std::uint32_t>(t.cone_50)};
        value.weapon=t.weapon_6c;
    }
    return value;
}

} // namespace omega
