#pragma once
#include "dme_game.hpp"

namespace omega::lan {
// 002699f0: copy members, not the three padding bytes after kind.
inline std::uint32_t personal_timer_clone_002699f0(LevelLoadMemory& m,LevelLoadHost& host,std::uint32_t msg){
    if(m.read(0x533880,1))host.call(m,0x10dc40,{9});
    m.write(0x533888,4,m.read(0x533888)+1);
    const auto leave=[&]{
        if(m.read(0x533880,1))host.call(m,0x10dca8,{9});
        m.write(0x533888,4,m.read(0x533888)-1);
    };
    std::uint32_t copy;
    try{copy=host.call(m,0x36b180,{0,0x2c,0x4a8508,0x26b});}
    catch(...){leave();throw;}
    leave();
    if(copy){
        m.write(copy,4,0x4dfd80);
        for(std::uint32_t off=4;off<0x20;off+=4)m.write(copy+off,4,m.read(msg+off));
        m.write(copy+0x20,1,m.read(msg+0x20,1));
        m.write(copy,4,0x4dcf10);m.write(copy,4,0x4dcb90);
        m.write(copy+0x24,4,m.read(msg+0x24));m.write(copy+0x28,4,m.read(msg+0x28));
    }
    return copy;
}
inline std::uint32_t personal_timer_destroy_00267980(LevelLoadMemory& m,LevelLoadHost& host,
                                                   std::uint32_t msg,std::uint32_t flag){
    if(msg){
        m.write(msg,4,0x4dcb90);m.write(msg,4,0x4dcf10);
        host.call(m,0x3c9d60,{msg,0});
        if(static_cast<std::int16_t>(flag&0xffffU)>0)host.call(m,0x100740,{msg,0});
    }
    return msg;
}
// 00269880: preserve raw IEEE bits and signed label index on the wire.
inline void personal_timer_write_00269880(LevelLoadMemory& m,std::uint32_t msg){
    for(const auto offset:{0x24U,0x28U}){
        const auto value=m.read(msg+offset);
        for(unsigned byte=0;byte<4;++byte){
            const auto cursor=m.read(0x5061d0);
            m.write(cursor,1,value>>(byte*8));
            m.write(0x5061d0,4,cursor+1);
        }
    }
}
// 002823e0: generic cNetMsg envelope, shared cursor borrowed by virtual Write.
inline std::uint32_t generic_message_pack_002823e0(LevelLoadMemory& m,LevelLoadHost& host,
        std::uint32_t msg,std::uint32_t target,std::uint32_t type,
        std::uint32_t capacity,std::uint32_t buffer){
    if(capacity<0x10c||!buffer)return 0xffffffffU;
    message_header_003c9ca0(m,host,msg,target,capacity,buffer);
    m.write(buffer+0xa,2,host.call(m,m.read(m.read(msg)+0x1c),{msg}));
    const auto saved=m.read(0x5061d0);
    m.write(0x5061d0,4,buffer+0xc);
    try{host.call(m,m.read(m.read(msg)+0x18),{msg});}
    catch(...){m.write(0x5061d0,4,saved);throw;}
    const auto length=m.read(0x5061d0)-(buffer+0xc);
    m.write(0x5061d0,4,saved);
    m.write(buffer+8,2,length);
    if(!type)return 0xffffffffU;
    m.write(type,4,m.read(0x5061c8));
    return length+0xc;
}
}
