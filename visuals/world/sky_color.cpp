#include "visuals/world/sky_color.hpp"
#include "visuals/world/sky_depth.hpp"
#include "visuals/world/sky_mask.hpp"
#include "features/features.hpp"
#include "game/nerest_engine.hpp"
#include "core/common.hpp"
#include <GL/gl.h>
#include <unordered_map>
#include <cmath>
#include <algorithm>
#include <cstdint>

namespace so2::sky_color {
static constexpr uint64_t diagnostic_log_interval_ms=10'000;
// Sample a small, rotating slice of draw calls.  Read the final upper pixel
// once per sampled scene, never before/after each draw; rows are candidates,
// not proof of which draw painted that pixel.
static constexpr uint64_t fingerprint_log_interval_ms=5'000;
static constexpr unsigned fingerprint_window_width=16;
static constexpr unsigned fingerprint_window_count=8;
static constexpr unsigned lineage_rows_per_interval=8;
static void* proc(const char* name) {
    void* p=(void*)wglGetProcAddress(name);
    if(!p || p==(void*)1 || p==(void*)2 || p==(void*)3 || p==(void*)-1)
        p=(void*)GetProcAddress(GetModuleHandleA("opengl32.dll"),name);
    return p;
}
struct Api {
#define FN(ret,name,...) using name##_t=ret(APIENTRY*)(__VA_ARGS__); name##_t name=nullptr
    FN(void,GetIntegerv,unsigned,int*);FN(void,GetBooleanv,unsigned,unsigned char*);
    FN(void,GetDoublev,unsigned,double*);FN(unsigned char,IsEnabled,unsigned);
    FN(void,GetFramebufferAttachmentParameteriv,unsigned,unsigned,unsigned,int*);
    FN(unsigned,CreateShader,unsigned);FN(void,ShaderSource,unsigned,int,const char* const*,const int*);
    FN(void,CompileShader,unsigned);FN(void,GetShaderiv,unsigned,unsigned,int*);FN(void,DeleteShader,unsigned);
    FN(unsigned,CreateProgram);FN(void,AttachShader,unsigned,unsigned);FN(void,LinkProgram,unsigned);
    FN(void,GetProgramiv,unsigned,unsigned,int*);FN(void,DeleteProgram,unsigned);FN(void,UseProgram,unsigned);
    FN(int,GetUniformLocation,unsigned,const char*);FN(void,Uniform4f,int,float,float,float,float);
    FN(void,Uniform1f,int,float);FN(void,Uniform1i,int,int);FN(void,CreateVertexArrays,int,unsigned*);
    FN(void,BindVertexArray,unsigned);FN(void,DepthFunc,unsigned);FN(void,DepthMask,unsigned char);
    FN(void,Viewport,int,int,int,int);
    FN(void,DepthRange,double,double);FN(void,Scissor,int,int,int,int);
    FN(void,ReadPixels,int,int,int,int,unsigned,unsigned,void*);
    FN(void,ColorMask,unsigned char,unsigned char,unsigned char,unsigned char);
    FN(void,Enable,unsigned);FN(void,Disable,unsigned);
    FN(void,GetNamedRenderbufferParameteriv,unsigned,unsigned,int*);
    FN(void,CreateTextures,unsigned,int,unsigned*);FN(void,TextureStorage2D,unsigned,int,unsigned,int,int);
    FN(void,TextureParameteri,unsigned,unsigned,int);FN(void,DeleteTextures,int,const unsigned*);
    FN(void,CreateFramebuffers,int,unsigned*);FN(void,NamedFramebufferTexture,unsigned,unsigned,unsigned,int);
    FN(void,NamedFramebufferDrawBuffer,unsigned,unsigned);FN(void,NamedFramebufferReadBuffer,unsigned,unsigned);
    FN(unsigned,CheckNamedFramebufferStatus,unsigned,unsigned);FN(void,DeleteFramebuffers,int,const unsigned*);
    FN(void,BlitNamedFramebuffer,unsigned,unsigned,int,int,int,int,int,int,int,int,unsigned,unsigned);
    FN(void,ActiveTexture,unsigned);FN(void,BindTexture,unsigned,unsigned);
    FN(void,GetIntegeri_v,unsigned,unsigned,int*);FN(void,BindSampler,unsigned,unsigned);
#undef FN
    bool ready=false,failed=false;
    bool load() {
        if(failed)return false;
#define LOAD(name) name=(name##_t)proc("gl" #name);if(!name){failed=true;return false;}
        LOAD(GetIntegerv);LOAD(GetBooleanv);LOAD(GetDoublev);LOAD(IsEnabled);
        LOAD(GetFramebufferAttachmentParameteriv);
        LOAD(CreateShader);LOAD(ShaderSource);LOAD(CompileShader);LOAD(GetShaderiv);LOAD(DeleteShader);
        LOAD(CreateProgram);LOAD(AttachShader);LOAD(LinkProgram);LOAD(GetProgramiv);LOAD(DeleteProgram);LOAD(UseProgram);
        LOAD(GetUniformLocation);LOAD(Uniform4f);LOAD(Uniform1f);LOAD(Uniform1i);LOAD(CreateVertexArrays);
        LOAD(BindVertexArray);LOAD(DepthFunc);LOAD(DepthMask);LOAD(Viewport);
        LOAD(DepthRange);LOAD(Scissor);LOAD(ReadPixels);LOAD(ColorMask);LOAD(Enable);LOAD(Disable);
        LOAD(GetNamedRenderbufferParameteriv);LOAD(CreateTextures);LOAD(TextureStorage2D);
        LOAD(TextureParameteri);LOAD(DeleteTextures);LOAD(CreateFramebuffers);LOAD(NamedFramebufferTexture);
        LOAD(NamedFramebufferDrawBuffer);LOAD(NamedFramebufferReadBuffer);LOAD(CheckNamedFramebufferStatus);
        LOAD(DeleteFramebuffers);LOAD(BlitNamedFramebuffer);LOAD(ActiveTexture);LOAD(BindTexture);
        LOAD(GetIntegeri_v);LOAD(BindSampler);
#undef LOAD
        ready=true;return true;
    }
};
struct DrawFingerprint {
    unsigned draw_index=0,mode=0;
    int count=0,program=0,vao=0,active_texture=0;
    int texture_2d=0,texture_cube=0,texture_array=0;
    int depth_func=0,fbo=0,viewport[4]{};
    unsigned char depth_write=0;
    bool indexed=false,depth_test=false,blend=false,cull=false,scissor=false;
};
struct Context {Api gl;unsigned program=0,color_program=0,vao=0,fbo=0,depth_copy=0,depth_fbo=0;
    unsigned color_copy=0,color_fbo=0;
    int color=-1,depth_uniform=-1,depth_sampler=-1;
    int color_tint=-1,color_reference=-1,color_sampler=-1;
    int depth_width=0,depth_height=0,depth_format=0,color_width=0,color_height=0;
    float clear_depth=1.f,sky_depth=-1.f;bool armed=false;unsigned long long draws=0;
    SkyMaskReference sky_reference{};
    unsigned geometry=0;
    DrawFingerprint fingerprints[fingerprint_window_width]{};
    unsigned fingerprint_draw_index=0,fingerprint_count=0,fingerprint_round=0;
    unsigned fingerprint_last_draws=0;
    bool fingerprint_capture=false;
    uint64_t next_fingerprint_log=0;
    int segment_fbo=0,segment_first_program=0;
    unsigned segment_draws=0,lineage_budget=0,lineage_batch=0;
    uint64_t next_lineage_batch=0;
    uint64_t next_probe=0,next_probe_log=0,next_color_probe=0,next_arm_log=0,next_skip_log=0,next_fallback_log=0;};
static thread_local std::unordered_map<HGLRC,Context> contexts;
static Context* current() {
    auto it=contexts.find(wglGetCurrentContext());return it==contexts.end()?nullptr:&it->second;
}
static unsigned fingerprint_windows(const Context& c) {
    const unsigned count=(c.fingerprint_last_draws+fingerprint_window_width-1)/
        fingerprint_window_width;
    return std::clamp(count,1u,fingerprint_window_count);
}
static void log_segment(Context& c,const char* boundary) {
    if(c.segment_fbo<=0 || !c.segment_draws)return;
    auto& g=c.gl;
    const uint64_t now=GetTickCount64();
    if(now>=c.next_lineage_batch){
        c.next_lineage_batch=now+fingerprint_log_interval_ms;
        c.lineage_budget=lineage_rows_per_interval;
        ++c.lineage_batch;
    }
    if(!c.lineage_budget)return;
    --c.lineage_budget;
    int draw_fbo=0,read_fbo=0,read_buffer=0,pack_buffer=0,samples=0;
    int pack_row_length=0,pack_skip_rows=0,pack_skip_pixels=0,viewport[4]{};
    int last_program=0,active_texture=0,texture_2d=0,texture_cube=0;
    g.GetIntegerv(0x8CA6,&draw_fbo); // GL_DRAW_FRAMEBUFFER_BINDING
    g.GetIntegerv(0x8CAA,&read_fbo); // GL_READ_FRAMEBUFFER_BINDING
    g.GetIntegerv(GL_READ_BUFFER,&read_buffer);
    g.GetIntegerv(GL_VIEWPORT,viewport);
    g.GetIntegerv(0x8B8D,&last_program); // GL_CURRENT_PROGRAM
    g.GetIntegerv(0x84E0,&active_texture); // GL_ACTIVE_TEXTURE
    g.GetIntegerv(GL_TEXTURE_BINDING_2D,&texture_2d);
    g.GetIntegerv(0x8514,&texture_cube); // GL_TEXTURE_BINDING_CUBE_MAP
    g.GetIntegerv(0x88ED,&pack_buffer); // GL_PIXEL_PACK_BUFFER_BINDING
    g.GetIntegerv(0x80A9,&samples); // GL_SAMPLES
    g.GetIntegerv(GL_PACK_ROW_LENGTH,&pack_row_length);
    g.GetIntegerv(GL_PACK_SKIP_ROWS,&pack_skip_rows);
    g.GetIntegerv(GL_PACK_SKIP_PIXELS,&pack_skip_pixels);
    int attachment=0;
    if(read_fbo==draw_fbo && read_buffer>=0x8CE0 && read_buffer<0x8CE0+16)
        g.GetFramebufferAttachmentParameteriv(0x8CA8,read_buffer,0x8CD0,&attachment);
    const bool pixel_valid=draw_fbo==c.segment_fbo && read_fbo==draw_fbo &&
        attachment!=0 && !pack_buffer && !samples && !pack_row_length &&
        !pack_skip_rows && !pack_skip_pixels && viewport[2]>=500 && viewport[3]>=300;
    unsigned char upper_rgb[4]{};
    if(pixel_valid)
        g.ReadPixels(viewport[0]+viewport[2]/2,viewport[1]+viewport[3]*15/16,
                     1,1,GL_RGBA,GL_UNSIGNED_BYTE,upper_rgb);
    LOG("[sky-lineage] batch=%u ms=%llu boundary=%s fbo=%d draws=%u first_program=%d last_program=%d viewport=%dx%d unit=%d tex2d=%d cube=%d upper_rgb=%u,%u,%u valid=%d",
        c.lineage_batch,static_cast<unsigned long long>(now),boundary,c.segment_fbo,
        c.segment_draws,c.segment_first_program,last_program,viewport[2],viewport[3],
        active_texture-0x84C0,texture_2d,texture_cube,
        upper_rgb[0],upper_rgb[1],upper_rgb[2],pixel_valid);
}
static void log_skip(Context& context,const char* reason,int fbo) {
    const uint64_t now=GetTickCount64();
    if(now<context.next_skip_log)return;
    context.next_skip_log=now+diagnostic_log_interval_ms;
    LOG("[sky] skip=%s context=%p fbo=%d tracked=%u geometry=%u depth=%.4f draws=%llu",
        reason,(void*)wglGetCurrentContext(),fbo,context.fbo,context.geometry,
        context.clear_depth,context.draws);
}
static bool shader_depth_cross(const float (&patch)[81],float depth) {
    if(!std::isfinite(depth) || depth<0.f || depth>1.f)return false;
    const int indices[]{40,38,42,36,44,22,58,4,76};
    for(int index:indices)
        if(!std::isfinite(patch[index]) || std::fabs(patch[index]-depth)>0.00001f)
            return false;
    return true;
}
static unsigned compile(Api& g,unsigned kind,const char* src) {
    unsigned s=g.CreateShader(kind);if(!s)return 0;
    g.ShaderSource(s,1,&src,nullptr);g.CompileShader(s);int ok=0;g.GetShaderiv(s,0x8B81,&ok);
    if(!ok){g.DeleteShader(s);return 0;}return s;
}
static void release_depth_copy(Context& context) {
    auto& gl=context.gl;
    if(context.depth_fbo)gl.DeleteFramebuffers(1,&context.depth_fbo);
    if(context.depth_copy)gl.DeleteTextures(1,&context.depth_copy);
    context.depth_fbo=context.depth_copy=0;
}
static void release_color_copy(Context& context) {
    auto& gl=context.gl;
    if(context.color_fbo)gl.DeleteFramebuffers(1,&context.color_fbo);
    if(context.color_copy)gl.DeleteTextures(1,&context.color_copy);
    context.color_fbo=context.color_copy=0;
    context.color_width=context.color_height=0;
}
static bool copy_scene_color(Context& context,int source,const int (&viewport)[4]) {
    auto& gl=context.gl;
    const int width=viewport[0]+viewport[2],height=viewport[1]+viewport[3];
    if(width<=0 || height<=0 || width>8192 || height>8192)return false;
    if(context.color_copy && (context.color_width!=width || context.color_height!=height))
        release_color_copy(context);
    if(!context.color_copy){
        gl.CreateTextures(GL_TEXTURE_2D,1,&context.color_copy);
        gl.CreateFramebuffers(1,&context.color_fbo);
        if(!context.color_copy || !context.color_fbo){release_color_copy(context);return false;}
        gl.TextureStorage2D(context.color_copy,1,0x8058,width,height); // GL_RGBA8
        gl.TextureParameteri(context.color_copy,GL_TEXTURE_MIN_FILTER,GL_NEAREST);
        gl.TextureParameteri(context.color_copy,GL_TEXTURE_MAG_FILTER,GL_NEAREST);
        gl.TextureParameteri(context.color_copy,GL_TEXTURE_WRAP_S,0x812F);
        gl.TextureParameteri(context.color_copy,GL_TEXTURE_WRAP_T,0x812F);
        gl.NamedFramebufferTexture(context.color_fbo,0x8CE0,context.color_copy,0);
        gl.NamedFramebufferDrawBuffer(context.color_fbo,0x8CE0);
        gl.NamedFramebufferReadBuffer(context.color_fbo,0x8CE0);
        if(gl.CheckNamedFramebufferStatus(context.color_fbo,0x8D40)!=0x8CD5){
            release_color_copy(context);return false;
        }
        context.color_width=width;context.color_height=height;
    }
    gl.BlitNamedFramebuffer(source,context.color_fbo,0,0,width,height,
                            0,0,width,height,GL_COLOR_BUFFER_BIT,GL_NEAREST);
    return true;
}
static bool copy_scene_depth(Context& context,int source,const int (&viewport)[4]) {
    auto& gl=context.gl;
    int kind=0,name=0,format=0;
    gl.GetFramebufferAttachmentParameteriv(0x8CA9,0x8D00,0x8CD0,&kind);
    gl.GetFramebufferAttachmentParameteriv(0x8CA9,0x8D00,0x8CD1,&name);
    if(kind!=0x8D41 || name<=0)return false;
    gl.GetNamedRenderbufferParameteriv(name,0x8D44,&format);
    if(format!=0x81A5 && format!=0x81A6 && format!=0x81A7 &&
       format!=0x8CAC && format!=0x88F0 && format!=0x8CAD){
        static int last_format=0;
        if(last_format!=format){LOG("[sky] unsupported depth format=0x%X kind=0x%X",format,kind);last_format=format;}
        return false;
    }
    static int last_supported_format=0;
    if(last_supported_format!=format){LOG("[sky] source depth format=0x%X",format);last_supported_format=format;}
    const int width=viewport[0]+viewport[2],height=viewport[1]+viewport[3];
    if(width<=0 || height<=0 || width>8192 || height>8192)return false;
    if(context.depth_copy && (context.depth_width!=width || context.depth_height!=height ||
                              context.depth_format!=format))release_depth_copy(context);
    if(!context.depth_copy){
        gl.CreateTextures(GL_TEXTURE_2D,1,&context.depth_copy);
        gl.CreateFramebuffers(1,&context.depth_fbo);
        if(!context.depth_copy || !context.depth_fbo){release_depth_copy(context);return false;}
        gl.TextureStorage2D(context.depth_copy,1,format,width,height);
        gl.TextureParameteri(context.depth_copy,GL_TEXTURE_MIN_FILTER,GL_NEAREST);
        gl.TextureParameteri(context.depth_copy,GL_TEXTURE_MAG_FILTER,GL_NEAREST);
        gl.TextureParameteri(context.depth_copy,GL_TEXTURE_WRAP_S,0x812F);
        gl.TextureParameteri(context.depth_copy,GL_TEXTURE_WRAP_T,0x812F);
        gl.TextureParameteri(context.depth_copy,0x884C,GL_NONE);
        gl.NamedFramebufferTexture(context.depth_fbo,
            format==0x88F0 || format==0x8CAD?0x821A:0x8D00,context.depth_copy,0);
        gl.NamedFramebufferDrawBuffer(context.depth_fbo,GL_NONE);
        gl.NamedFramebufferReadBuffer(context.depth_fbo,GL_NONE);
        if(gl.CheckNamedFramebufferStatus(context.depth_fbo,0x8D40)!=0x8CD5){
            release_depth_copy(context);return false;
        }
        context.depth_width=width;context.depth_height=height;context.depth_format=format;
    }
    gl.BlitNamedFramebuffer(source,context.depth_fbo,0,0,width,height,
                            0,0,width,height,GL_DEPTH_BUFFER_BIT,GL_NEAREST);
    return true;
}
static bool prepare(Context& c) {
    if(c.program)return true;
    auto& g=c.gl;if(!g.ready && !g.load())return false;
    const char* vs="#version 330 core\nvoid main(){vec2 v=vec2(gl_VertexID&2,(gl_VertexID<<1)&2);gl_Position=vec4(v*2.0-1.0,0.0,1.0);}";
    const char* fs=R"(#version 330 core
uniform vec4 skyColor;
uniform float skyDepth;
uniform sampler2D sceneDepth;
layout(location=0) out vec4 outColor;
void main() {
    ivec2 pixel=ivec2(gl_FragCoord.xy);
    ivec2 size=textureSize(sceneDepth,0);
    if(any(lessThan(pixel,ivec2(4))) || any(greaterThanEqual(pixel+ivec2(4),size)))discard;
    if(abs(texelFetch(sceneDepth,pixel,0).r-skyDepth)>0.00001)discard;
    for(int offset=2;offset<=4;offset+=2){
        if(abs(texelFetch(sceneDepth,pixel+ivec2(offset,0),0).r-skyDepth)>0.00001 ||
           abs(texelFetch(sceneDepth,pixel-ivec2(offset,0),0).r-skyDepth)>0.00001 ||
           abs(texelFetch(sceneDepth,pixel+ivec2(0,offset),0).r-skyDepth)>0.00001 ||
           abs(texelFetch(sceneDepth,pixel-ivec2(0,offset),0).r-skyDepth)>0.00001)discard;
    }
    gl_FragDepth=skyDepth;outColor=skyColor;
})";
    unsigned v=compile(g,0x8B31,vs),f=compile(g,0x8B30,fs);
    if(!v || !f){if(v)g.DeleteShader(v);if(f)g.DeleteShader(f);g.failed=true;LOG("[sky] shader compilation failed");return false;}
    unsigned p=g.CreateProgram();g.AttachShader(p,v);g.AttachShader(p,f);g.LinkProgram(p);
    g.DeleteShader(v);g.DeleteShader(f);int ok=0;g.GetProgramiv(p,0x8B82,&ok);
    if(!ok){g.DeleteProgram(p);g.failed=true;LOG("[sky] shader link failed");return false;}
    g.CreateVertexArrays(1,&c.vao);if(!c.vao){g.DeleteProgram(p);g.failed=true;return false;}
    c.program=p;c.color=g.GetUniformLocation(p,"skyColor");c.depth_uniform=g.GetUniformLocation(p,"skyDepth");
    c.depth_sampler=g.GetUniformLocation(p,"sceneDepth");
    LOG("[sky] render program ready");return true;
}
static bool prepare_color(Context& c) {
    if(c.color_program)return true;
    auto& g=c.gl;
    const char* vs="#version 330 core\nvoid main(){vec2 v=vec2(gl_VertexID&2,(gl_VertexID<<1)&2);gl_Position=vec4(v*2.0-1.0,0.0,1.0);}";
    const char* fs=R"(#version 330 core
uniform vec4 skyColor;
uniform vec4 skyReference;
uniform sampler2D sceneColor;
layout(location=0) out vec4 outColor;
float chromaCoverage(ivec2 pixel,ivec2 size) {
    if(any(lessThan(pixel,ivec2(0))) || any(greaterThanEqual(pixel,size)))return 0.0;
    vec3 source=texelFetch(sceneColor,pixel,0).rgb;
    float high=max(max(source.r,source.g),source.b);
    float low=min(min(source.r,source.g),source.b);
    float sum=source.r+source.g+source.b;
    if(sum<48.0/255.0)return 0.0;
    vec3 chroma=source/sum;
    // Match the conservative CPU fallback gate: grey-blue walls and warm
    // surfaces can share sky hue but cannot establish a sky-only color mask.
    if(chroma.g<chroma.r+0.05 || chroma.b<chroma.g+0.03 ||
       chroma.b<chroma.r+0.11)return 0.0;
    float hue=distance(chroma,skyReference.rgb);
    return (1.0-smoothstep(0.7*skyReference.a,1.6*skyReference.a,hue))*
           smoothstep(0.015,0.085,(high-low)/sum);
}
bool isCore(ivec2 pixel,ivec2 size) {
    return chromaCoverage(pixel,size)>0.55;
}
void main() {
    ivec2 pixel=ivec2(gl_FragCoord.xy);
    ivec2 size=textureSize(sceneColor,0);
    float heightFraction=float(pixel.y)/float(size.y);
    float coverage=chromaCoverage(pixel,size)*smoothstep(0.44,0.53,heightFraction);
    if(coverage<=0.01)discard;
    bool right=isCore(pixel+ivec2(12,0),size) && isCore(pixel+ivec2(24,0),size);
    bool left=isCore(pixel-ivec2(12,0),size) && isCore(pixel-ivec2(24,0),size);
    bool above=isCore(pixel+ivec2(0,12),size) && isCore(pixel+ivec2(0,24),size);
    if((!right && !left) || !above)discard;
    vec4 source=texelFetch(sceneColor,pixel,0);
    float luminance=dot(source.rgb,vec3(0.2126,0.7152,0.0722));
    vec3 tint=skyColor.rgb*(0.52+0.48*clamp(luminance*1.4,0.0,1.0));
    outColor=vec4(mix(source.rgb,tint,0.9*coverage),source.a);
})";
    unsigned v=compile(g,0x8B31,vs),f=compile(g,0x8B30,fs);
    if(!v || !f){if(v)g.DeleteShader(v);if(f)g.DeleteShader(f);LOG("[sky] color shader compilation failed");return false;}
    unsigned p=g.CreateProgram();g.AttachShader(p,v);g.AttachShader(p,f);g.LinkProgram(p);
    g.DeleteShader(v);g.DeleteShader(f);int ok=0;g.GetProgramiv(p,0x8B82,&ok);
    if(!ok){g.DeleteProgram(p);LOG("[sky] color shader link failed");return false;}
    c.color_program=p;
    c.color_tint=g.GetUniformLocation(p,"skyColor");
    c.color_reference=g.GetUniformLocation(p,"skyReference");
    c.color_sampler=g.GetUniformLocation(p,"sceneColor");
    LOG("[sky] color-mask program ready");return true;
}
struct State {
    int program=0,vao=0,depth_func=0,polygon[2]{},viewport[4]{},scissor_box[4]{};
    double depth_range[2]{};
    unsigned char depth_write=0,mask[4]{};bool depth=false,blend=false,stencil=false,cull=false,scissor=false;
    void capture(Api& g) {
        g.GetIntegerv(0x8B8D,&program);g.GetIntegerv(0x85B5,&vao);g.GetIntegerv(GL_DEPTH_FUNC,&depth_func);
        g.GetIntegerv(0x0B40,polygon);g.GetIntegerv(GL_VIEWPORT,viewport);g.GetIntegerv(GL_SCISSOR_BOX,scissor_box);
        g.GetDoublev(GL_DEPTH_RANGE,depth_range);
        g.GetBooleanv(GL_DEPTH_WRITEMASK,&depth_write);g.GetBooleanv(GL_COLOR_WRITEMASK,mask);
        depth=g.IsEnabled(GL_DEPTH_TEST)!=0;blend=g.IsEnabled(GL_BLEND)!=0;
        stencil=g.IsEnabled(GL_STENCIL_TEST)!=0;cull=g.IsEnabled(GL_CULL_FACE)!=0;scissor=g.IsEnabled(GL_SCISSOR_TEST)!=0;
    }
    void restore(Api& g) const {
        g.UseProgram(program);g.BindVertexArray(vao);g.DepthFunc(depth_func);g.DepthMask(depth_write);
        g.ColorMask(mask[0],mask[1],mask[2],mask[3]);
        g.Viewport(viewport[0],viewport[1],viewport[2],viewport[3]);
        g.Scissor(scissor_box[0],scissor_box[1],scissor_box[2],scissor_box[3]);
        g.DepthRange(depth_range[0],depth_range[1]);
        if(depth)g.Enable(GL_DEPTH_TEST);else g.Disable(GL_DEPTH_TEST);
        if(blend)g.Enable(GL_BLEND);else g.Disable(GL_BLEND);
        if(stencil)g.Enable(GL_STENCIL_TEST);else g.Disable(GL_STENCIL_TEST);
        if(cull)g.Enable(GL_CULL_FACE);else g.Disable(GL_CULL_FACE);
        if(scissor)g.Enable(GL_SCISSOR_TEST);else g.Disable(GL_SCISSOR_TEST);
    }
};
static void draw(Context& c,DrawArrays original) {
    if(!c.armed || !original)return;
    c.armed=false;
    if(!g_cfg.sky_color_enabled || nerest::g_stop)return;
    auto& g=c.gl;int fbo=0,buffer=0,viewport[4]{},attachment=0;
    g.GetIntegerv(0x8CA6,&fbo);g.GetIntegerv(GL_DRAW_BUFFER,&buffer);g.GetIntegerv(GL_VIEWPORT,viewport);
    if(fbo<=0 || unsigned(fbo)!=c.fbo || buffer==GL_NONE || viewport[2]<500 || viewport[3]<300){
        log_skip(c,"target",fbo);return;
    }
    g.GetFramebufferAttachmentParameteriv(0x8CA9,0x8D00,0x8CD0,&attachment);
    if(!attachment){log_skip(c,"depth_attachment",fbo);return;}
    if(!std::isfinite(c.clear_depth) || c.clear_depth<0.f || c.clear_depth>1.f){
        log_skip(c,"clear_depth",fbo);return;
    }
    int max_buffers=0;g.GetIntegerv(0x8824,&max_buffers);
    for(int i=1;i<std::min(max_buffers,16);++i){int other=0;g.GetIntegerv(0x8825+i,&other);if(other!=GL_NONE){
        log_skip(c,"multiple_targets",fbo);return;
    }}
    if(!prepare(c)){log_skip(c,"shader",fbo);return;}
    State state;state.capture(g);
    if(state.polygon[0]==GL_LINE || state.polygon[0]==GL_POINT ||
       state.polygon[1]==GL_LINE || state.polygon[1]==GL_POINT){
        log_skip(c,"wireframe",fbo);return;
    }
    const uint64_t now=GetTickCount64();
    bool color_probe=false,probe_cross=false;
    int probe_x=0,probe_y=0;
    if(now>=c.next_probe){
        c.next_probe=now+1000;c.sky_depth=-1.f;c.sky_reference={};
        int read_fbo=0,pack_buffer=0,samples=0,pack_row_length=0,pack_skip_rows=0,pack_skip_pixels=0;
        g.GetIntegerv(0x8CAA,&read_fbo);g.GetIntegerv(0x88ED,&pack_buffer);
        g.GetIntegerv(0x80A9,&samples);
        g.GetIntegerv(GL_PACK_ROW_LENGTH,&pack_row_length);
        g.GetIntegerv(GL_PACK_SKIP_ROWS,&pack_skip_rows);
        g.GetIntegerv(GL_PACK_SKIP_PIXELS,&pack_skip_pixels);
        float upper[7]{-1.f,-1.f,-1.f,-1.f,-1.f,-1.f,-1.f};
        float lower[3]{-1.f,-1.f,-1.f};
        float upper_center[7]{-1.f,-1.f,-1.f,-1.f,-1.f,-1.f,-1.f};
        unsigned char upper_color[7][4]{};
        bool cross[7]{};
        if(read_fbo==fbo && !pack_buffer && !samples && !pack_row_length && !pack_skip_rows && !pack_skip_pixels){
            const int left=viewport[0],bottom=viewport[1],width=viewport[2],height=viewport[3];
            for(int index=0;index<7;++index){
                const int sample_x=left+width*(index+1)/8;
                float patch[81];
                std::fill(std::begin(patch),std::end(patch),-1.f);
                g.ReadPixels(sample_x-4,bottom+height*15/16-4,9,9,GL_DEPTH_COMPONENT,GL_FLOAT,patch);
                upper[index]=sky_sample_depth(patch);
                upper_center[index]=patch[40];
                cross[index]=shader_depth_cross(patch,upper[index]);
                g.ReadPixels(sample_x,bottom+height*15/16,1,1,
                             GL_RGBA,GL_UNSIGNED_BYTE,upper_color[index]);
            }
            for(int index=0;index<3;++index){
                const int sample_x=left+width*(index+1)/4;
                float patch[81];
                std::fill(std::begin(patch),std::end(patch),-1.f);
                g.ReadPixels(sample_x-4,bottom+height/8-4,9,9,GL_DEPTH_COMPONENT,GL_FLOAT,patch);
                lower[index]=patch_median_depth(patch);
            }
            c.sky_depth=choose_sky_depth_mixed(c.clear_depth,upper,lower);
            c.sky_reference=select_color_fallback_reference(upper_color);
            if(c.sky_depth>=0.f && now>=c.next_color_probe){
                for(int index=0;index<7;++index){
                    if(std::fabs(upper[index]-c.sky_depth)>0.000001f)continue;
                    probe_x=left+width*(index+1)/8;
                    probe_y=bottom+height*15/16;
                    probe_cross=cross[index];
                    color_probe=true;
                    c.next_color_probe=now+diagnostic_log_interval_ms;
                    break;
                }
            }
            if(c.sky_depth<0.f && c.sky_reference.valid && now>=c.next_color_probe){
                for(int index=0;index<7;++index){
                    if(!sky_color_matches(upper_color[index][0],upper_color[index][1],
                                          upper_color[index][2],c.sky_reference))continue;
                    probe_x=left+width*(index+1)/8;
                    probe_y=bottom+height*15/16;
                    color_probe=true;
                    c.next_color_probe=now+diagnostic_log_interval_ms;
                    break;
                }
            }
        }
        if(now>=c.next_probe_log){
            c.next_probe_log=now+diagnostic_log_interval_ms;
            LOG("[sky] probe fbo=%d clear=%.4f upper=%.4f/%.4f/%.4f/%.4f/%.4f/%.4f/%.4f cross=%d/%d/%d/%d/%d/%d/%d lower=%.4f/%.4f/%.4f selected=%.4f read=%d pack=%d skip=%d/%d/%d samples=%d geometry=%u draws=%llu",
                fbo,c.clear_depth,upper[0],upper[1],upper[2],upper[3],upper[4],upper[5],upper[6],
                cross[0],cross[1],cross[2],cross[3],cross[4],cross[5],cross[6],
                lower[0],lower[1],lower[2],c.sky_depth,
                read_fbo,pack_buffer,pack_row_length,pack_skip_rows,pack_skip_pixels,samples,c.geometry,c.draws);
            LOG("[sky] upper centers depth=%.6f/%.6f/%.6f/%.6f/%.6f/%.6f/%.6f rgb=%u,%u,%u/%u,%u,%u/%u,%u,%u/%u,%u,%u/%u,%u,%u/%u,%u,%u/%u,%u,%u",
                upper_center[0],upper_center[1],upper_center[2],upper_center[3],
                upper_center[4],upper_center[5],upper_center[6],
                upper_color[0][0],upper_color[0][1],upper_color[0][2],
                upper_color[1][0],upper_color[1][1],upper_color[1][2],
                upper_color[2][0],upper_color[2][1],upper_color[2][2],
                upper_color[3][0],upper_color[3][1],upper_color[3][2],
                upper_color[4][0],upper_color[4][1],upper_color[4][2],
                upper_color[5][0],upper_color[5][1],upper_color[5][2],
                upper_color[6][0],upper_color[6][1],upper_color[6][2]);
            LOG("[sky] color reference valid=%d rgb=%.3f/%.3f/%.3f tolerance=%.3f",
                c.sky_reference.valid,c.sky_reference.r,c.sky_reference.g,
                c.sky_reference.b,c.sky_reference.tolerance);
        }
    }
    if(c.fingerprint_capture){
        unsigned char upper_rgb[4]{};
        int read_fbo=0,read_buffer=0,pack_buffer=0,pack_row_length=0,
            pack_skip_rows=0,pack_skip_pixels=0,samples=0;
        g.GetIntegerv(0x8CAA,&read_fbo); // GL_READ_FRAMEBUFFER_BINDING
        g.GetIntegerv(GL_READ_BUFFER,&read_buffer);
        g.GetIntegerv(0x88ED,&pack_buffer); // GL_PIXEL_PACK_BUFFER_BINDING
        g.GetIntegerv(GL_PACK_ROW_LENGTH,&pack_row_length);
        g.GetIntegerv(GL_PACK_SKIP_ROWS,&pack_skip_rows);
        g.GetIntegerv(GL_PACK_SKIP_PIXELS,&pack_skip_pixels);
        g.GetIntegerv(0x80A9,&samples); // GL_SAMPLES
        const bool pixel_valid=read_fbo==fbo && read_buffer!=GL_NONE &&
            !pack_buffer && !pack_row_length &&
            !pack_skip_rows && !pack_skip_pixels && !samples;
        if(pixel_valid){
            g.ReadPixels(viewport[0]+viewport[2]/2,viewport[1]+viewport[3]*15/16,
                         1,1,GL_RGBA,GL_UNSIGNED_BYTE,upper_rgb);
        }
        LOG("[sky-fp] frame context=%p fbo=%d viewport=%dx%d clear=%.4f window=%u..%u draws=%u rows=%u upper_rgb=%u,%u,%u valid=%d",
            (void*)wglGetCurrentContext(),fbo,viewport[2],viewport[3],c.clear_depth,
            (c.fingerprint_round%fingerprint_windows(c))*fingerprint_window_width,
            (c.fingerprint_round%fingerprint_windows(c)+1)*fingerprint_window_width-1,
            c.fingerprint_draw_index,c.fingerprint_count,upper_rgb[0],upper_rgb[1],
            upper_rgb[2],pixel_valid);
        for(unsigned index=0;index<c.fingerprint_count;++index){
            const auto& fp=c.fingerprints[index];
            LOG("[sky-fp] draw=%u indexed=%d mode=0x%X count=%d fbo=%d viewport=%d,%d,%d,%d program=%d vao=%d unit=%d tex2d=%d cube=%d array=%d depth=%d write=%d func=0x%X blend=%d cull=%d scissor=%d",
                fp.draw_index,fp.indexed,fp.mode,fp.count,fp.fbo,
                fp.viewport[0],fp.viewport[1],fp.viewport[2],fp.viewport[3],
                fp.program,fp.vao,fp.active_texture,fp.texture_2d,fp.texture_cube,fp.texture_array,
                fp.depth_test,fp.depth_write,fp.depth_func,fp.blend,fp.cull,fp.scissor);
        }
        c.fingerprint_last_draws=c.fingerprint_draw_index;
        c.next_fingerprint_log=now+fingerprint_log_interval_ms;
        ++c.fingerprint_round;
        c.fingerprint_capture=false;
    }
    const bool use_color=c.sky_depth<0.f && c.sky_reference.valid;
    if(c.sky_depth<0.f && !use_color)return;
    if(use_color && !prepare_color(c)){log_skip(c,"color_shader",fbo);return;}
    int active_texture=0,texture=0,sampler=0,texture_units=0,read_fbo=0;
    g.GetIntegerv(0x84E0,&active_texture);
    g.GetIntegerv(0x8872,&texture_units);
    g.GetIntegerv(0x8CAA,&read_fbo);
    if(texture_units<=0 || read_fbo!=fbo)return;
    const int unit=std::min(texture_units-1,31);
    g.ActiveTexture(0x84C0+unit);
    g.GetIntegerv(GL_TEXTURE_BINDING_2D,&texture);
    g.GetIntegeri_v(0x8919,unit,&sampler);
    __try {
        const bool copied=use_color?copy_scene_color(c,fbo,viewport):copy_scene_depth(c,fbo,viewport);
        if(!copied){
            log_skip(c,use_color?"color_copy":"depth_copy",fbo);
        } else {
            unsigned char before[4]{},after[4]{};
            unsigned char wall_before[4]{},wall_after[4]{};
            const int wall_x=viewport[0]+viewport[2]/2,wall_y=viewport[1]+viewport[3]/2;
            if(color_probe)g.ReadPixels(probe_x,probe_y,1,1,GL_RGBA,GL_UNSIGNED_BYTE,before);
            if(color_probe && use_color)g.ReadPixels(wall_x,wall_y,1,1,GL_RGBA,GL_UNSIGNED_BYTE,wall_before);
            g.BindTexture(GL_TEXTURE_2D,use_color?c.color_copy:c.depth_copy);g.BindSampler(unit,0);
            g.UseProgram(use_color?c.color_program:c.program);g.BindVertexArray(c.vao);
            if(use_color){
                g.Uniform4f(c.color_tint,g_cfg.sky_color[0],g_cfg.sky_color[1],g_cfg.sky_color[2],1.f);
                g.Uniform4f(c.color_reference,c.sky_reference.r,c.sky_reference.g,
                            c.sky_reference.b,c.sky_reference.tolerance);
                g.Uniform1i(c.color_sampler,unit);
                g.Disable(GL_DEPTH_TEST);g.DepthMask(GL_FALSE);
            } else {
                g.Uniform4f(c.color,g_cfg.sky_color[0],g_cfg.sky_color[1],g_cfg.sky_color[2],1.f);
                g.Uniform1f(c.depth_uniform,c.sky_depth);
                g.Uniform1i(c.depth_sampler,unit);
                g.Enable(GL_DEPTH_TEST);g.DepthFunc(GL_EQUAL);g.DepthMask(GL_FALSE);
            }
            g.ColorMask(GL_TRUE,GL_TRUE,GL_TRUE,GL_FALSE);
            g.Disable(GL_BLEND);g.Disable(GL_STENCIL_TEST);g.Disable(GL_CULL_FACE);g.Disable(GL_SCISSOR_TEST);
            g.Viewport(viewport[0],viewport[1],viewport[2],viewport[3]);g.DepthRange(0.,1.);
            original(GL_TRIANGLES,0,3);++c.draws;
            if(color_probe){
                g.ReadPixels(probe_x,probe_y,1,1,GL_RGBA,GL_UNSIGNED_BYTE,after);
                if(use_color)g.ReadPixels(wall_x,wall_y,1,1,GL_RGBA,GL_UNSIGNED_BYTE,wall_after);
                LOG("[sky] color probe mode=%s xy=%d/%d depth=%.4f cross=%d before=%u/%u/%u/%u after=%u/%u/%u/%u wall=%u/%u/%u=>%u/%u/%u",
                    use_color?"rgb":"depth",probe_x,probe_y,c.sky_depth,probe_cross,
                    before[0],before[1],before[2],before[3],
                    after[0],after[1],after[2],after[3],
                    wall_before[0],wall_before[1],wall_before[2],
                    wall_after[0],wall_after[1],wall_after[2]);
            }
        }
    } __finally {
        g.BindTexture(GL_TEXTURE_2D,texture);g.BindSampler(unit,sampler);
        g.ActiveTexture(active_texture);state.restore(g);
    }
}
static void arm(float depth,bool from_clear=false) {
    if(!g_cfg.sky_color_enabled || !std::isfinite(depth))return;
    depth=std::clamp(depth,0.f,1.f);
    HGLRC h=wglGetCurrentContext();if(!h)return;
    auto& c=contexts[h];if(!c.gl.ready && !c.gl.load())return;
    int fbo=0;c.gl.GetIntegerv(0x8CA6,&fbo);
    if(from_clear){
        log_segment(c,"depth_clear");
        c.segment_fbo=fbo;
        c.segment_draws=0;
        c.segment_first_program=0;
    } else if(c.segment_fbo==0) {
        c.segment_fbo=fbo;
    }
    const bool preserve_fingerprint=!from_clear && c.fingerprint_capture &&
        c.fbo==(fbo>0?unsigned(fbo):0);
    if(c.fbo!=(fbo>0?unsigned(fbo):0) || c.clear_depth!=depth){c.sky_depth=-1.f;c.next_probe=0;}
    c.fbo=fbo>0?unsigned(fbo):0;c.armed=fbo>0;c.clear_depth=depth;c.geometry=0;
    const uint64_t now=GetTickCount64();
    if(!preserve_fingerprint){
        c.fingerprint_draw_index=0;
        c.fingerprint_count=0;
        c.fingerprint_capture=now>=c.next_fingerprint_log;
    }
    if(now>=c.next_arm_log){
        c.next_arm_log=now+diagnostic_log_interval_ms;
        LOG("[sky] arm context=%p fbo=%d clear=%.4f",(void*)h,fbo,depth);
    }
}
void before_clear(unsigned mask) {
    if(!(mask & GL_DEPTH_BUFFER_BIT))return;
    HGLRC h=wglGetCurrentContext();if(!h || !g_cfg.sky_color_enabled)return;
    auto& c=contexts[h];if(!c.gl.ready && !c.gl.load())return;
    double depth=1.;c.gl.GetDoublev(GL_DEPTH_CLEAR_VALUE,&depth);
    arm(float(depth),true);
}
void before_clear_buffer(unsigned buffer,const float* depth_value) {
    if(buffer!=0x1801 && buffer!=0x84F9)return;
    if(depth_value)arm(*depth_value,true);
    else before_clear(GL_DEPTH_BUFFER_BIT);
}
void note_draw(unsigned mode,int count,bool indexed) {
    if(auto* c=current();c && c->gl.ready){
        if(c->segment_fbo>0){
            if(c->segment_draws==0)
                c->gl.GetIntegerv(0x8B8D,&c->segment_first_program);
            if(c->segment_draws<1'000'000)++c->segment_draws;
        }
        // The old fingerprint began at the first large draw that armed the
        // color pass.  In the current renderer this is late UI, after the
        // scene is already visible.  Start at the first draw of the learned
        // scene FBO, before the fallback arm, without changing sky rendering.
        if(c->fbo>0 && c->segment_fbo==static_cast<int>(c->fbo) &&
           !c->fingerprint_capture && c->segment_draws==1 &&
           GetTickCount64()>=c->next_fingerprint_log){
            c->fingerprint_draw_index=0;
            c->fingerprint_count=0;
            c->fingerprint_capture=true;
        }
    }
    if(auto* c=current();c && c->fingerprint_capture &&
       c->segment_fbo==static_cast<int>(c->fbo)){
        const unsigned draw_index=c->fingerprint_draw_index++;
        const unsigned window_start=(c->fingerprint_round%fingerprint_windows(*c))*
            fingerprint_window_width;
        if(draw_index>=window_start && draw_index<window_start+fingerprint_window_width &&
           c->fingerprint_count<fingerprint_window_width){
            auto& fp=c->fingerprints[c->fingerprint_count];
            fp.draw_index=draw_index;fp.mode=mode;fp.count=count;fp.indexed=indexed;
            c->gl.GetIntegerv(0x8CA6,&fp.fbo); // GL_DRAW_FRAMEBUFFER_BINDING
            if(fp.fbo==static_cast<int>(c->fbo)){
                c->gl.GetIntegerv(0x8B8D,&fp.program); // GL_CURRENT_PROGRAM
                c->gl.GetIntegerv(0x85B5,&fp.vao); // GL_VERTEX_ARRAY_BINDING
                c->gl.GetIntegerv(GL_VIEWPORT,fp.viewport);
                c->gl.GetIntegerv(0x84E0,&fp.active_texture); // GL_ACTIVE_TEXTURE
                fp.active_texture-=0x84C0; // texture unit index
                c->gl.GetIntegerv(GL_TEXTURE_BINDING_2D,&fp.texture_2d);
                c->gl.GetIntegerv(0x8514,&fp.texture_cube); // GL_TEXTURE_BINDING_CUBE_MAP
                c->gl.GetIntegerv(0x8C1D,&fp.texture_array); // GL_TEXTURE_BINDING_2D_ARRAY
                c->gl.GetIntegerv(GL_DEPTH_FUNC,&fp.depth_func);
                c->gl.GetBooleanv(GL_DEPTH_WRITEMASK,&fp.depth_write);
                fp.depth_test=c->gl.IsEnabled(GL_DEPTH_TEST)!=0;
                fp.blend=c->gl.IsEnabled(GL_BLEND)!=0;
                fp.cull=c->gl.IsEnabled(GL_CULL_FACE)!=0;
                fp.scissor=c->gl.IsEnabled(GL_SCISSOR_TEST)!=0;
                ++c->fingerprint_count;
            }
        }
    }
    if(mode!=GL_TRIANGLES || count<36)return;
    auto* context=current();
    if(!context || !context->armed){
        const HGLRC handle=wglGetCurrentContext();if(!handle)return;
        auto& fallback=contexts[handle];if(!fallback.gl.ready && !fallback.gl.load())return;
        double depth=1.;fallback.gl.GetDoublev(GL_DEPTH_CLEAR_VALUE,&depth);
        arm(float(depth));context=current();
        const uint64_t now=GetTickCount64();
        if(context && context->armed && now>=context->next_fallback_log){
            context->next_fallback_log=now+diagnostic_log_interval_ms;
            LOG("[sky] fallback draw context=%p fbo=%u",(void*)handle,context->fbo);
        }
    }
    if(context && context->armed && context->geometry<1000)++context->geometry;
}
void discard() {
    if(auto* c=current();c && c->gl.ready) {
        int fbo=0;c->gl.GetIntegerv(0x8CA6,&fbo);
        if(fbo>0 && fbo==c->segment_fbo){
            log_segment(*c,"color_clear");
            c->segment_draws=0;
            c->segment_first_program=0;
            c->fingerprint_capture=false;
        }
        if(c->armed && fbo>0 && unsigned(fbo)==c->fbo)c->armed=false;
    }
}
void before_fbo_change(unsigned target,unsigned next,DrawArrays original) {
    if(target!=0x8D40 && target!=0x8CA9)return;
    auto* c=current();if(!c || !c->gl.ready)return;
    int bound=0;c->gl.GetIntegerv(0x8CA6,&bound);
    if(bound==static_cast<int>(next))return;
    log_segment(*c,"fbo_change");
    if(c->armed && next!=c->fbo)draw(*c,original);
    c->segment_fbo=static_cast<int>(next);
    c->segment_draws=0;
    c->segment_first_program=0;
    if(c->fingerprint_capture){
        c->fingerprint_capture=false;
        c->next_fingerprint_log=GetTickCount64()+fingerprint_log_interval_ms;
    }
}
void finish(DrawArrays original) {
    if(auto* c=current();c && c->gl.ready){
        log_segment(*c,"finish");
        draw(*c,original);
        c->segment_draws=0;
        c->segment_first_program=0;
        if(c->fingerprint_capture){
            c->fingerprint_capture=false;
            c->next_fingerprint_log=GetTickCount64()+fingerprint_log_interval_ms;
        }
    }
}
void shutdown() {contexts.clear();}
}
