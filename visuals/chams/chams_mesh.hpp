#pragma once
#include "game/unity_types.hpp"
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace so2::unity_chams {
// Draws can reuse the same triangle index pattern while sourcing different
// skinned vertex buffers or subranges. Keep them distinct in the replay queue.
inline std::uint64_t mesh_source_identity(unsigned vertex_buffer,unsigned index_buffer,
                                          std::size_t vertex_offset,std::size_t index_offset,
                                          int first_vertex,int count) {
    std::uint64_t hash=1469598103934665603ULL;
    const std::uint64_t fields[]={vertex_buffer,index_buffer,vertex_offset,index_offset,
        std::uint64_t(std::uint32_t(first_vertex)),std::uint64_t(std::uint32_t(count))};
    for(const auto field:fields){hash^=field;hash*=1099511628211ULL;}
    return hash;
}
inline std::size_t position_scalar_size(unsigned type) {
    switch(type) {
    case 0x1406: return 4; // GL_FLOAT
    case 0x140B: return 2; // GL_HALF_FLOAT
    default: return 0;
    }
}
inline std::size_t mesh_index_size(unsigned type) {
    switch(type) {
    case 0x1401: return 1; // GL_UNSIGNED_BYTE
    case 0x1403: return 2; // GL_UNSIGNED_SHORT
    case 0x1405: return 4; // GL_UNSIGNED_INT
    default: return 0;
    }
}
inline float mesh_half_float(std::uint16_t value) {
    const std::uint32_t sign=std::uint32_t(value&0x8000)<<16;
    std::uint32_t exponent=(value>>10)&31,mantissa=value&1023,bits=sign;
    if(exponent==31)bits|=0x7f800000u|(mantissa<<13);
    else if(exponent)bits|=((exponent+112)<<23)|(mantissa<<13);
    else if(mantissa) {
        int unbiased=-14;
        while(!(mantissa&1024)){mantissa<<=1;--unbiased;}
        bits|=(std::uint32_t(unbiased+127)<<23)|((mantissa&1023)<<13);
    }
    float result;std::memcpy(&result,&bits,sizeof(result));return result;
}
inline bool decode_mesh_position(const unsigned char* bytes,unsigned type,Vector3& result) {
    float values[3]{};
    if(type==0x1406)std::memcpy(values,bytes,sizeof(values));
    else if(type==0x140B) {
        for(int i=0;i<3;++i) {
            std::uint16_t value;std::memcpy(&value,bytes+i*2,2);
            values[i]=mesh_half_float(value);
        }
    } else return false;
    if(!std::isfinite(values[0]) || !std::isfinite(values[1]) || !std::isfinite(values[2]))return false;
    result={values[0],values[1],values[2]};return true;
}
// Validate before multiplying offsets or requesting a driver readback. Only the
// first three components are read; a fourth component still affects stride.
inline bool mesh_buffer_range(std::size_t size,std::size_t offset,std::size_t first,
                              std::size_t last,std::size_t stride,std::size_t element,
                              std::size_t& begin,std::size_t& length) {
    begin=length=0;
    if(!element || stride<element || first>last || offset>size || element>size-offset)return false;
    if(last>(size-offset-element)/stride)return false;
    begin=offset+first*stride;
    length=(last-first)*stride+element;
    return true;
}
}
