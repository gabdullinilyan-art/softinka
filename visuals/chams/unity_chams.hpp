#pragma once
#include <windows.h>
namespace so2::unity_chams {
using Draw = void (APIENTRY*)(unsigned,int,unsigned,const void*);
void draw(unsigned mode,int count,unsigned type,const void* indices,Draw original);
void draw_arrays(unsigned mode,int first,int count,Draw original);
void before_draw(Draw original);
void before_fbo_change(unsigned target,unsigned fbo,Draw original);
void before_clear(unsigned mask,Draw original);
void before_clear_buffer(unsigned buffer,Draw original);
void finish_scene(Draw original);
void publish_frame();
void shutdown();
}
