#pragma once
#include <windows.h>
namespace so2::sky_color {
using DrawArrays=void(APIENTRY*)(unsigned,int,int);
void before_clear(unsigned mask);
void before_clear_buffer(unsigned buffer,const float* depth_value);
void discard();
void note_draw(unsigned mode,int count,bool indexed);
void before_fbo_change(unsigned target,unsigned next,DrawArrays original);
void finish(DrawArrays original);
void shutdown();
}
