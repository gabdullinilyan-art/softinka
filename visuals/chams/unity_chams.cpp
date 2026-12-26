#include "visuals/chams/unity_chams.hpp"
#include "visuals/chams/chams_target.hpp"
#include "visuals/chams/chams_scene.hpp"
#include "visuals/chams/chams_material.hpp"
#include "visuals/chams/chams_mesh.hpp"
#include "visuals/render/renderer.hpp"
#include "core/common.hpp"
#include "features/features.hpp"
#include "game/nerest_engine.hpp"
#include "visuals/chams/chams_bridge.hpp"
#include "guest/chams/chams_protocol.h"
#include "visuals/camera/camera_projection.hpp"
#include <GL/gl.h>
#include <atomic>
#include <memory>
#include <unordered_map>
#include <string>
#include <vector>
#include <array>
#include <algorithm>
#include <cstring>
#include <cstdio>
#include <limits>
#include <climits>

namespace so2 { extern volatile long g_chams_candidates,g_chams_accepted,g_chams_passes; }
namespace so2::unity_chams {
// The translator exposes Unity's already-skinned vertex buffers and matrix
// uniforms. Programs with GPU skinning inputs are rejected, never approximated.
static void* proc(const char* n) {
    void* p=(void*)wglGetProcAddress(n);
    if(!p || p==(void*)1 || p==(void*)2 || p==(void*)3 || p==(void*)-1)
        p=(void*)GetProcAddress(GetModuleHandleA("opengl32.dll"),n);
    return p;
}
struct Api {
#define FN(ret,name,...) using name##_t=ret(APIENTRY*)(__VA_ARGS__); name##_t name=nullptr
    FN(void,GetIntegerv,unsigned,int*); FN(void,GetBooleanv,unsigned,unsigned char*);
    FN(void,GetDoublev,unsigned,double*); FN(void,Viewport,int,int,int,int); FN(void,DepthRange,double,double);
    FN(void,CullFace,unsigned); FN(void,FrontFace,unsigned); FN(void,Scissor,int,int,int,int);
    FN(void,CreateBuffers,int,unsigned*); FN(void,NamedBufferData,unsigned,ptrdiff_t,const void*,unsigned);
    FN(void,CreateVertexArrays,int,unsigned*); FN(void,BindVertexArray,unsigned);
    FN(void,VertexArrayVertexBuffer,unsigned,unsigned,unsigned,ptrdiff_t,int);
    FN(void,EnableVertexArrayAttrib,unsigned,unsigned); FN(void,VertexArrayAttribFormat,unsigned,unsigned,int,unsigned,unsigned char,unsigned);
    FN(void,VertexArrayAttribBinding,unsigned,unsigned,unsigned); FN(void,VertexArrayElementBuffer,unsigned,unsigned);
    FN(const unsigned char*,GetString,unsigned); FN(unsigned char,IsEnabled,unsigned);
    FN(void,GetProgramiv,unsigned,unsigned,int*); FN(void,GetActiveUniform,unsigned,unsigned,int,int*,int*,unsigned*,char*);
    FN(int,GetUniformLocation,unsigned,const char*); FN(void,GetUniformfv,unsigned,int,float*);
    FN(void,GetActiveAttrib,unsigned,unsigned,int,int*,int*,unsigned*,char*); FN(int,GetAttribLocation,unsigned,const char*);
    FN(void,GetVertexAttribiv,unsigned,unsigned,int*); FN(void,GetVertexAttribPointerv,unsigned,unsigned,void**);
    FN(void,GetNamedBufferParameteri64v,unsigned,unsigned,long long*);
    FN(void,GetNamedBufferSubData,unsigned,ptrdiff_t,ptrdiff_t,void*);
    FN(unsigned,CreateShader,unsigned); FN(void,ShaderSource,unsigned,int,const char* const*,const int*);
    FN(void,CompileShader,unsigned); FN(void,GetShaderiv,unsigned,unsigned,int*);
    FN(void,GetShaderInfoLog,unsigned,int,int*,char*); FN(void,DeleteShader,unsigned);
    FN(unsigned,CreateProgram); FN(void,AttachShader,unsigned,unsigned); FN(void,LinkProgram,unsigned);
    FN(void,GetProgramInfoLog,unsigned,int,int*,char*); FN(void,DeleteProgram,unsigned); FN(void,UseProgram,unsigned);
    FN(void,UniformMatrix4fv,int,int,unsigned char,const float*); FN(void,Uniform4f,int,float,float,float,float);
    FN(void,Uniform3f,int,float,float,float); FN(void,Uniform1i,int,int); FN(void,Uniform1f,int,float);
    FN(void,DepthFunc,unsigned); FN(void,DepthMask,unsigned char); FN(void,ColorMask,unsigned char,unsigned char,unsigned char,unsigned char);
    FN(void,Enable,unsigned); FN(void,Disable,unsigned); FN(void,BlendFuncSeparate,unsigned,unsigned,unsigned,unsigned);
    FN(void,BlendEquationSeparate,unsigned,unsigned);
    FN(void,GetFramebufferAttachmentParameteriv,unsigned,unsigned,unsigned,int*);
#undef FN
    bool ready=false;
    bool load() {
#define LOAD(name) name=(name##_t)proc("gl" #name); if(!name)return false
        LOAD(GetIntegerv);LOAD(GetBooleanv);LOAD(GetDoublev);LOAD(Viewport);LOAD(DepthRange);LOAD(CullFace);LOAD(FrontFace);LOAD(Scissor);
        LOAD(CreateBuffers);LOAD(NamedBufferData);LOAD(CreateVertexArrays);LOAD(BindVertexArray);LOAD(VertexArrayVertexBuffer);
        LOAD(EnableVertexArrayAttrib);LOAD(VertexArrayAttribFormat);LOAD(VertexArrayAttribBinding);LOAD(VertexArrayElementBuffer);
        LOAD(GetString);LOAD(IsEnabled);LOAD(GetProgramiv);
        LOAD(GetActiveUniform);LOAD(GetUniformLocation);LOAD(GetUniformfv);LOAD(GetActiveAttrib);LOAD(GetAttribLocation);
        LOAD(GetVertexAttribiv);LOAD(GetVertexAttribPointerv);LOAD(GetNamedBufferParameteri64v);LOAD(GetNamedBufferSubData);
        LOAD(CreateShader);LOAD(ShaderSource);LOAD(CompileShader);LOAD(GetShaderiv);LOAD(GetShaderInfoLog);LOAD(DeleteShader);
        LOAD(CreateProgram);LOAD(AttachShader);LOAD(LinkProgram);LOAD(GetProgramInfoLog);LOAD(DeleteProgram);LOAD(UseProgram);
        LOAD(UniformMatrix4fv);LOAD(Uniform4f);LOAD(Uniform3f);LOAD(Uniform1i);LOAD(Uniform1f);
        LOAD(DepthFunc);LOAD(DepthMask);LOAD(ColorMask);LOAD(Enable);LOAD(Disable);LOAD(BlendFuncSeparate);LOAD(BlendEquationSeparate);
        LOAD(GetFramebufferAttachmentParameteriv);
#undef LOAD
        // DSA buffer reads avoid touching the game's buffer bindings.
        int major=0,minor=0;const char* version=(const char*)GetString(GL_VERSION);
        if(!version || sscanf_s(version,"%d.%d",&major,&minor)!=2 || major<4 || (major==4 && minor<5))return false;
        ready=true;return true;
    }
};
struct Target {
    Vector3 feet;float head;int team;uint64_t id,seen;uint16_t spawn;
    uint8_t owner;uint32_t guest_pid;
    uint64_t model_key,bindings_key;
};
struct Frame {
    uint64_t ms=0;std::vector<Target> targets;
    Vector3 local_feet{};bool has_local=false;
    bool visible=false,hidden=false;int style=0;float opacity=1.f,front[3]{},back[3]{};
    float wire_thickness=100.f,fill[4]{};bool discard_fill=true;
};
static std::shared_ptr<const Frame> frame;
static std::atomic<unsigned long long> matches{0},unmapped{0},rejected{0},held{0},flushed{0},queued{0},boundary{0},pending_boundary{0},flush_attempts{0},flush_wrong_fbo{0},flush_stale{0},clear_discarded{0},queue_expired{0};
static std::atomic<unsigned long long> array_matches{0},origin_missed{0},mesh_rejected{0},bounds_rejected{0};
static std::atomic<unsigned long long> scene_matches{0},scene_rejected{0},off_camera{0};
static std::atomic<unsigned long long> far_candidates{0},far_matches{0},far_flushed{0};
static std::atomic<unsigned long long> far_main_matches{0},far_off_matches{0};
static std::atomic<unsigned long long> far_target_samples{0},far_frame_samples{0};
static std::atomic<unsigned long long> far_origin_hits{0},far_no_camera{0},far_mesh_rejected{0},far_body_rejected{0};
static std::atomic<unsigned> far_target_peak{0},far_candidate_max_dm{0},far_match_max_dm{0};
static std::atomic<unsigned> last_main_fbo{0},last_far_fbo{0};
static constexpr float far_distance_m=40.f;
static void record_max(std::atomic<unsigned>& counter,unsigned value) {
    unsigned previous=counter.load(std::memory_order_relaxed);
    while(previous<value && !counter.compare_exchange_weak(previous,value,
            std::memory_order_relaxed,std::memory_order_relaxed)) {}
}
void publish_frame() {
    auto f=std::make_shared<Frame>(); f->ms=GetTickCount64();
    f->visible=g_cfg.chams_visible;f->hidden=g_cfg.chams_hidden;
    f->style=std::clamp(g_cfg.chams_material,0,4);f->opacity=std::clamp(g_cfg.chams_strength,0.f,1.f);
    f->wire_thickness=std::clamp(g_cfg.chams_wire_thickness,0.f,800.f);
    f->discard_fill=g_cfg.chams_wire_discard;
    std::copy(g_cfg.chams_fill_color,g_cfg.chams_fill_color+4,f->fill);
    std::copy(g_cfg.chams_visible_color,g_cfg.chams_visible_color+3,f->front);
    std::copy(g_cfg.chams_color,g_cfg.chams_color+3,f->back);
    struct Tracked {Target value;uint64_t seen=0;};
    static std::unordered_map<uint64_t,Tracked> tracked;
    static int last_team=-1;static uint64_t team_ms=0;
    uint64_t published=0;const auto players=nerest::cached_players(&published);
    const auto owner=nerest::g_engine.effective_owner();
    int local_team=nerest::g_engine.my_team()>0?int(nerest::g_engine.my_team()):-1;
    for(const auto& p:players)if(p.local || (owner && p.owner==owner)) {
        local_team=p.team;
        if(p.alive && std::isfinite(p.x+p.y+p.z)) {
            f->local_feet={p.x,p.y,p.z};f->has_local=true;
        }
    }
    if(local_team>=0){last_team=local_team;team_ms=f->ms;}
    else if(f->ms-team_ms<600)local_team=last_team;
    for(const auto& p:players) {
        if(!p.ake_ptr)continue;
        if(p.local || (owner && p.owner==owner) || (p.health_valid && p.hp==0)) {tracked.erase(p.ake_ptr);continue;}
        if(!p.health_valid || !p.alive)continue;
        tracked[p.ake_ptr]={{{p.x,p.y,p.z},p.head_y>p.y?p.head_y:p.y+1.8f,
            p.team,p.ake_ptr,published,p.inst,p.owner,p.guest_pid,
            p.skeleton_root_valid?p.skeleton_diagnostics.model:0,
            p.skeleton_root_valid?p.skeleton_diagnostics.bindings:0},published};
    }
    for(auto it=tracked.begin();it!=tracked.end();) {
        if(f->ms>=it->second.seen && f->ms-it->second.seen>350){it=tracked.erase(it);continue;}
        const auto& t=it->second.value;
        if(!g_cfg.chams_team_check || (local_team>=0 && t.team!=local_team))f->targets.push_back(t);
        ++it;
    }
    if(f->has_local) {
        unsigned distant=0;
        for(const auto& t:f->targets)
            if(len3(t.feet-f->local_feet)>far_distance_m)++distant;
        far_target_samples.fetch_add(distant,std::memory_order_relaxed);
        far_frame_samples.fetch_add(1,std::memory_order_relaxed);
        record_max(far_target_peak,distant);
    }
    std::vector<chams_bridge::Candidate> renderer_targets;
    uint32_t renderer_pid=0;
    if(g_cfg.chams) {
        for(const auto& p:players)if(p.local && p.guest_pid) {
            renderer_pid=p.guest_pid;break;
        }
        if(!renderer_pid)for(const auto& p:players)if(p.guest_pid) {
            renderer_pid=p.guest_pid;break;
        }
        if(renderer_pid) {
            renderer_targets.reserve(std::min(f->targets.size(),size_t(16)));
            for(const auto& t:f->targets) {
                if(t.guest_pid!=renderer_pid || !t.id || !t.spawn ||
                   t.owner<1 || t.owner>63)continue;
                const float distance=f->has_local?len3(t.feet-f->local_feet):-1.f;
                renderer_targets.push_back({t.id,t.model_key,t.bindings_key,
                    t.spawn,t.owner,distance});
                if(renderer_targets.size()==16)break;
            }
        }
    }
    if(renderer_pid)chams_bridge::start();
    chams_bridge::publish(renderer_pid,renderer_targets,
        g_cfg.chams ? SO2_CHAMS_SKIN_OFFSCREEN | SO2_CHAMS_FORCE_RENDERER
                    : SO2_CHAMS_PROBE);
    std::shared_ptr<const Frame> value=std::move(f);std::atomic_store(&frame,std::move(value));
    static uint64_t next=0;if(g_cfg.chams && GetTickCount64()>next) {
        next=GetTickCount64()+3000;
        const auto current=std::atomic_load(&frame);
        LOG("[unity-chams] targets=%zu matches=%llu unsupported=%llu rejected=%llu held=%llu queued=%llu flushed=%llu boundary=%llu pending=%llu attempt=%llu wrong_fbo=%llu stale=%llu color_clear=%llu expired=%llu",current->targets.size(),matches.load(),unmapped.load(),rejected.load(),held.load(),queued.load(),flushed.load(),boundary.load(),pending_boundary.load(),flush_attempts.load(),flush_wrong_fbo.load(),flush_stale.load(),clear_discarded.load(),queue_expired.load());
        LOG("[unity-chams] arrays=%llu origin_missed=%llu mesh_rejected=%llu bounds_rejected=%llu",array_matches.load(),origin_missed.load(),mesh_rejected.load(),bounds_rejected.load());
        LOG("[unity-chams] scene_matches=%llu scene_rejected=%llu off_camera=%llu",scene_matches.load(),scene_rejected.load(),off_camera.load());
        LOG("[unity-chams] far: candidates=%llu matches=%llu main=%llu off=%llu flushed=%llu main_fbo=%u far_fbo=%u",
            far_candidates.load(),far_matches.load(),far_main_matches.load(),far_off_matches.load(),
            far_flushed.load(),last_main_fbo.load(),last_far_fbo.load());
        LOG("[unity-chams] far-source: threshold=%.0fm target_samples=%llu frames=%llu peak_targets=%u origin_hits=%llu no_camera=%llu mesh_rejected=%llu body_rejected=%llu candidate_max=%.1fm match_max=%.1fm",
            far_distance_m,far_target_samples.load(),far_frame_samples.load(),far_target_peak.load(),
            far_origin_hits.load(),far_no_camera.load(),far_mesh_rejected.load(),far_body_rejected.load(),
            far_candidate_max_dm.load()*.1f,far_match_max_dm.load()*.1f);
    }
}
void shutdown() {
    chams_bridge::publish(0,{},0);
    chams_bridge::stop();
    std::atomic_store(&frame,std::shared_ptr<const Frame>{});
}
struct MatrixUniform {int loc[4]{-1,-1,-1,-1};bool mat4=false;};
struct Program {
    bool inspected=false,supported=false;int position=-1,normal=-1;MatrixUniform model,vp;
    unsigned material=0;int u_model=-1,u_vp=-1,u_color=-1,u_eye=-1,u_style=-1,u_bias=-1,u_wire=-1,u_fill=-1,u_discard=-1;uint64_t last_used=0;
};
struct Vertex {Vector3 position,normal;};
struct Mesh {
    std::vector<Vertex> vertices;std::vector<unsigned> indices;Bounds bounds;
    uint64_t topology=1469598103934665603ULL;
};
struct Submission {
    unsigned vao=0,vbo=0,ebo=0;int count=0;uint64_t target=0,topology=0;uint16_t spawn=0;
    Program material;float model[16]{},vp[16]{};Vector3 eye{};bool increasing=true;
    bool far_target=false;
    int viewport[4]{},scissor_box[4]{},cull_mode=GL_BACK,front_face=GL_CCW;
    double range[2]{0.,1.};bool cull=false,scissor=false;
};
struct Scene {
    bool valid=false;
    unsigned fbo=0;uint64_t ms=0;float vp[16]{};Vector3 eye{};
    int viewport[4]{};
};
struct Context {
    Api gl;std::unordered_map<unsigned,Program> programs;
    std::vector<Submission> slots;size_t pending=0;unsigned pending_fbo=0;uint64_t pending_ms=0;
    Scene scene;
    struct Proof {uint64_t good=0;};std::unordered_map<uint64_t,Proof> proofs;
};
static thread_local std::unordered_map<HGLRC,Context> contexts;
static bool matrix_uniform(Api& gl,unsigned program,const char* name,unsigned type,int size,MatrixUniform& out) {
    if(type==0x8B5C && size==1) {out.mat4=true;out.loc[0]=gl.GetUniformLocation(program,name);return out.loc[0]>=0;}
    if(type!=0x8B52 || size!=4)return false;
    std::string base(name);const auto bracket=base.find('[');if(bracket!=std::string::npos)base.resize(bracket);
    for(int i=0;i<4;++i) {const auto element=base+"["+std::to_string(i)+"]";out.loc[i]=gl.GetUniformLocation(program,element.c_str());if(out.loc[i]<0)return false;}
    return true;
}
static void inspect(Api& gl,unsigned id,Program& p) {
    p.inspected=true;int n=0;bool model=false,vp=false,gpu_skin=false;
    gl.GetProgramiv(id,0x8B86,&n);if(n<0 || n>1024)return;
    for(int i=0;i<n;++i) {
        char name[512]{};int size=0;unsigned type=0;gl.GetActiveUniform(id,i,511,nullptr,&size,&type,name);
        if(strstr(name,"ObjectToWorld"))model=matrix_uniform(gl,id,name,type,size,p.model);
        if(strstr(name,"MatrixVP"))vp=matrix_uniform(gl,id,name,type,size,p.vp);
        if(strstr(name,"Bones") || strstr(name,"bones") || strstr(name,"Skin") || strstr(name,"unity_Bone"))gpu_skin=true;
    }
    gl.GetProgramiv(id,0x8B89,&n);if(n<0 || n>32)return;
    for(int i=0;i<n;++i) {
        char name[512]{};int size=0;unsigned type=0;gl.GetActiveAttrib(id,i,511,nullptr,&size,&type,name);
        int loc=gl.GetAttribLocation(id,name);
        if(strstr(name,"POSITION") || strstr(name,"Position"))p.position=loc;
        if(strstr(name,"NORMAL") || strstr(name,"Normal"))p.normal=loc;
        if(strstr(name,"BLEND") || strstr(name,"Blend") || strstr(name,"JOINT"))gpu_skin=true;
    }
    p.supported=model && vp && !gpu_skin && p.position>=0;
    LOG("[unity-chams] program=%u position=%d normal=%d object=%d vp=%d gpu_skin=%d supported=%d",id,p.position,p.normal,(int)model,(int)vp,(int)gpu_skin,(int)p.supported);
}
static bool read_matrix(Api& gl,unsigned program,const MatrixUniform& u,float* m) {
    std::fill(m,m+16,std::numeric_limits<float>::quiet_NaN());
    if(u.mat4)gl.GetUniformfv(program,u.loc[0],m);
    else for(int i=0;i<4;++i)gl.GetUniformfv(program,u.loc[i],m+i*4);
    for(int i=0;i<16;++i)if(!std::isfinite(m[i]))return false;return true;
}
static unsigned shader(Api& gl,unsigned kind,const char* source) {
    unsigned id=gl.CreateShader(kind);if(!id)return 0;
    gl.ShaderSource(id,1,&source,nullptr);gl.CompileShader(id);int ok=0;gl.GetShaderiv(id,0x8B81,&ok);
    if(!ok){char log[1024]{};gl.GetShaderInfoLog(id,1023,nullptr,log);LOG("[unity-chams] shader: %s",log);gl.DeleteShader(id);return 0;}
    return id;
}
static bool build_material(Api& gl,Program& p) {
    unsigned vs=shader(gl,0x8B31,material_vertex),gs=shader(gl,0x8DD9,material_geometry),fs=shader(gl,0x8B30,material_fragment);
    if(!vs || !gs || !fs){if(vs)gl.DeleteShader(vs);if(gs)gl.DeleteShader(gs);if(fs)gl.DeleteShader(fs);return false;}
    unsigned id=gl.CreateProgram();
    if(id){gl.AttachShader(id,vs);gl.AttachShader(id,gs);gl.AttachShader(id,fs);gl.LinkProgram(id);}
    gl.DeleteShader(vs);gl.DeleteShader(gs);gl.DeleteShader(fs);
    if(!id)return false;
    int ok=0;gl.GetProgramiv(id,0x8B82,&ok);
    if(!ok){char log[1024]{};gl.GetProgramInfoLog(id,1023,nullptr,log);LOG("[unity-chams] link: %s",log);gl.DeleteProgram(id);return false;}
    p.material=id;p.u_model=gl.GetUniformLocation(id,"chModel");p.u_vp=gl.GetUniformLocation(id,"chVP");
    p.u_color=gl.GetUniformLocation(id,"chColor");p.u_eye=gl.GetUniformLocation(id,"chEye");p.u_style=gl.GetUniformLocation(id,"chStyle");p.u_bias=gl.GetUniformLocation(id,"chBias");
    p.u_wire=gl.GetUniformLocation(id,"chWireThickness");p.u_fill=gl.GetUniformLocation(id,"chFillColor");
    p.u_discard=gl.GetUniformLocation(id,"chDiscardFill");
    return true;
}
// Copy the selected draw now. Unity rotates and overwrites its skinned buffers;
// deferred draws must never keep references to those buffers or the game VAO.
static bool read_mesh(Api& gl,const Program& p,int count,unsigned type,const void* indices,int first_vertex,const float* model,Mesh& mesh) {
    const bool indexed=first_vertex<0;
    if(count<3 || count>100000 || (indexed && !mesh_index_size(type)))return false;
    int enabled=0,buffer=0,stride=0,components=0,scalar=0,divisor=0,ebo=0;
    gl.GetVertexAttribiv(p.position,0x8622,&enabled);gl.GetVertexAttribiv(p.position,0x889F,&buffer);
    gl.GetVertexAttribiv(p.position,0x8624,&stride);gl.GetVertexAttribiv(p.position,0x8623,&components);
    gl.GetVertexAttribiv(p.position,0x8625,&scalar);gl.GetVertexAttribiv(p.position,0x88FE,&divisor);
    gl.GetIntegerv(0x8895,&ebo);
    const size_t scalar_bytes=position_scalar_size(scalar);
    if(!enabled || buffer<=0 || (indexed && ebo<=0) || !scalar_bytes || (components!=3 && components!=4) || divisor)return false;
    if(stride==0)stride=int(components*scalar_bytes);if(stride<int(3*scalar_bytes) || stride>512)return false;
    void* offset=nullptr;gl.GetVertexAttribPointerv(p.position,0x8645,&offset);
    mesh.topology=mesh_source_identity(unsigned(buffer),unsigned(ebo),
        size_t(offset),indexed?size_t(indices):0u,first_vertex,count);
    long long vertex_bytes=0;gl.GetNamedBufferParameteri64v(buffer,0x8764,&vertex_bytes);
    mesh.indices.resize(count);unsigned min=UINT_MAX,max=0;
    if(indexed) {
        long long index_bytes=0;gl.GetNamedBufferParameteri64v(ebo,0x8764,&index_bytes);
        const size_t index_size=mesh_index_size(type),bytes=size_t(count)*index_size,start=(size_t)indices;
        if(index_bytes<=0 || start>size_t(index_bytes) || bytes>size_t(index_bytes)-start)return false;
        std::vector<unsigned char> ids(bytes);gl.GetNamedBufferSubData(ebo,start,bytes,ids.data());
        for(int i=0;i<count;++i) {
            unsigned index=0;memcpy(&index,ids.data()+size_t(i)*index_size,index_size);
            mesh.indices[i]=index;min=std::min(min,index);max=std::max(max,index);
        }
    } else {
        min=unsigned(first_vertex);
        if(unsigned(count-1)>UINT_MAX-min)return false;
        max=min+unsigned(count-1);
        for(int i=0;i<count;++i)mesh.indices[i]=min+unsigned(i);
    }
    if(max==min || max-min>100000)return false;
    size_t first=0,length=0;
    if(vertex_bytes<=0 || !mesh_buffer_range(size_t(vertex_bytes),(size_t)offset,min,max,stride,3*scalar_bytes,first,length) || length>4000000)return false;
    std::vector<unsigned char> data(length);gl.GetNamedBufferSubData(buffer,first,length,data.data());
    mesh.vertices.resize(size_t(max-min)+1);
    for(auto& i:mesh.indices) {
        i-=min;
        if(!decode_mesh_position(data.data()+size_t(i)*stride,scalar,mesh.vertices[i].position))return false;
        const auto local=mesh.vertices[i].position;
        mesh.bounds.add(transform(model,local));
        mesh.topology=(mesh.topology^i)*1099511628211ULL;
    }
    if(p.normal>=0) {
        int ne=0,nb=0,ns=0,nc=0,nt=0,nd=0;
        gl.GetVertexAttribiv(p.normal,0x8622,&ne);gl.GetVertexAttribiv(p.normal,0x889F,&nb);
        gl.GetVertexAttribiv(p.normal,0x8624,&ns);gl.GetVertexAttribiv(p.normal,0x8623,&nc);
        gl.GetVertexAttribiv(p.normal,0x8625,&nt);gl.GetVertexAttribiv(p.normal,0x88FE,&nd);
        const size_t normal_scalar=position_scalar_size(nt);
        if(ns==0)ns=int(nc*normal_scalar);
        if(ne && nb>0 && normal_scalar && ns>=int(3*normal_scalar) && ns<=512 && nc>=3 && nc<=4 && !nd) {
            void* no=nullptr;long long size=0;gl.GetVertexAttribPointerv(p.normal,0x8645,&no);gl.GetNamedBufferParameteri64v(nb,0x8764,&size);
            size_t begin=0,total=0;
            if(size>0 && mesh_buffer_range(size_t(size),(size_t)no,min,max,ns,3*normal_scalar,begin,total) && total<=4000000) {
                data.resize(total);gl.GetNamedBufferSubData(nb,begin,total,data.data());
                for(size_t i=0;i<mesh.vertices.size();++i) {
                    Vector3 n{};
                    if(decode_mesh_position(data.data()+i*ns,nt,n))mesh.vertices[i].normal=n;
                }
            }
        }
    }
    return true;
}
struct State {
    int program=0,depth=0,src=0,dst=0,srca=0,dsta=0,eq=0,eqa=0,vao=0;
    int viewport[4]{},scissor_box[4]{},cull_mode=0,front_face=0;double range[2]{};
    unsigned char depth_write=2,mask[4]{2,2,2,2};
    bool blend=false,stencil=false,depth_test=false,cull=false,scissor=false;
    bool capture(Api& g) {
        g.GetIntegerv(0x8B8D,&program);g.GetIntegerv(GL_DEPTH_FUNC,&depth);g.GetBooleanv(GL_DEPTH_WRITEMASK,&depth_write);g.GetBooleanv(GL_COLOR_WRITEMASK,mask);
        g.GetIntegerv(0x80C9,&src);g.GetIntegerv(0x80C8,&dst);g.GetIntegerv(0x80CB,&srca);g.GetIntegerv(0x80CA,&dsta);
        g.GetIntegerv(0x8009,&eq);g.GetIntegerv(0x883D,&eqa);blend=g.IsEnabled(GL_BLEND)!=0;stencil=g.IsEnabled(GL_STENCIL_TEST)!=0;
        g.GetIntegerv(0x85B5,&vao);g.GetIntegerv(GL_VIEWPORT,viewport);g.GetDoublev(GL_DEPTH_RANGE,range);
        g.GetIntegerv(GL_SCISSOR_BOX,scissor_box);g.GetIntegerv(GL_CULL_FACE_MODE,&cull_mode);g.GetIntegerv(GL_FRONT_FACE,&front_face);
        depth_test=g.IsEnabled(GL_DEPTH_TEST)!=0;cull=g.IsEnabled(GL_CULL_FACE)!=0;scissor=g.IsEnabled(GL_SCISSOR_TEST)!=0;
        const auto valid_eq=[](int v){return v==0x8006 || v==0x8007 || v==0x8008 || v==0x800A || v==0x800B;};
        return program>=0 && depth>=GL_NEVER && depth<=GL_ALWAYS && depth_write<=1 &&
            mask[0]<=1 && mask[1]<=1 && mask[2]<=1 && mask[3]<=1 && valid_eq(eq) && valid_eq(eqa);
    }
    void restore(Api& g) const {
        g.UseProgram(program);g.BindVertexArray(vao);g.DepthFunc(depth);g.DepthMask(depth_write);g.ColorMask(mask[0],mask[1],mask[2],mask[3]);
        g.Viewport(viewport[0],viewport[1],viewport[2],viewport[3]);g.DepthRange(range[0],range[1]);
        g.Scissor(scissor_box[0],scissor_box[1],scissor_box[2],scissor_box[3]);g.CullFace(cull_mode);g.FrontFace(front_face);
        g.BlendFuncSeparate(src,dst,srca,dsta);g.BlendEquationSeparate(eq,eqa);
        if(blend)g.Enable(GL_BLEND);else g.Disable(GL_BLEND);
        if(stencil)g.Enable(GL_STENCIL_TEST);else g.Disable(GL_STENCIL_TEST);
        if(depth_test)g.Enable(GL_DEPTH_TEST);else g.Disable(GL_DEPTH_TEST);
        if(cull)g.Enable(GL_CULL_FACE);else g.Disable(GL_CULL_FACE);
        if(scissor)g.Enable(GL_SCISSOR_TEST);else g.Disable(GL_SCISSOR_TEST);
    }
};
// SEH finally guarantees restoration even when the driver faults during replay.
static void replay(Api& gl,const Submission& s,const Frame& f,Draw original) {
    State state;if(!state.capture(gl))return;
    const auto& p=s.material;
    __try {
        gl.UseProgram(p.material);gl.BindVertexArray(s.vao);
        gl.UniformMatrix4fv(p.u_model,1,GL_FALSE,s.model);gl.UniformMatrix4fv(p.u_vp,1,GL_FALSE,s.vp);
        gl.Uniform3f(p.u_eye,s.eye.x,s.eye.y,s.eye.z);gl.Uniform1i(p.u_style,f.style);
        gl.Uniform1f(p.u_wire,f.wire_thickness);gl.Uniform1i(p.u_discard,f.discard_fill?1:0);
        gl.Uniform4f(p.u_fill,f.fill[0],f.fill[1],f.fill[2],f.fill[3]);
        // Small camera-directed bias avoids equal-depth precision flicker.
        gl.Uniform1f(p.u_bias,s.increasing?-.00001f:.00001f);
        gl.Viewport(s.viewport[0],s.viewport[1],s.viewport[2],s.viewport[3]);gl.DepthRange(s.range[0],s.range[1]);
        gl.Scissor(s.scissor_box[0],s.scissor_box[1],s.scissor_box[2],s.scissor_box[3]);gl.CullFace(s.cull_mode);gl.FrontFace(s.front_face);
        if(s.cull)gl.Enable(GL_CULL_FACE);else gl.Disable(GL_CULL_FACE);
        if(s.scissor)gl.Enable(GL_SCISSOR_TEST);else gl.Disable(GL_SCISSOR_TEST);
        gl.Enable(GL_DEPTH_TEST);gl.DepthMask(GL_FALSE);gl.ColorMask(GL_TRUE,GL_TRUE,GL_TRUE,GL_FALSE);gl.Disable(GL_STENCIL_TEST);
        gl.Enable(GL_BLEND);gl.BlendEquationSeparate(0x8006,0x8006);gl.BlendFuncSeparate(GL_SRC_ALPHA,GL_ONE_MINUS_SRC_ALPHA,GL_ZERO,GL_ONE);
        for(int pass=0;pass<2;++pass) {
            if((pass==0 && !f.hidden) || (pass==1 && !f.visible))continue;
            const float* color=pass==0?f.back:f.front;
            gl.Uniform4f(p.u_color,color[0],color[1],color[2],f.opacity);
            gl.DepthFunc(pass==0?(s.increasing?GL_GREATER:GL_LESS):(s.increasing?GL_LEQUAL:GL_GEQUAL));
            original(GL_TRIANGLES,s.count,GL_UNSIGNED_INT,nullptr);_InterlockedIncrement(&g_chams_passes);
        }
    } __finally {state.restore(gl);}
}
static Context* current_context() {
    auto it=contexts.find(wglGetCurrentContext());return it==contexts.end()?nullptr:&it->second;
}
static void flush(Context& ctx,Draw original) {
    if(!ctx.pending)return;
    flush_attempts.fetch_add(1);
    const size_t count=ctx.pending;ctx.pending=0;
    int current=0;ctx.gl.GetIntegerv(0x8CA6,&current);
    if(unsigned(current)!=ctx.pending_fbo){flush_wrong_fbo.fetch_add(1);return;}
    const auto f=std::atomic_load(&frame);const uint64_t now=GetTickCount64();
    if(!f || now-f->ms>250 || now-ctx.pending_ms>150){flush_stale.fetch_add(1);return;}
    for(size_t i=0;i<count;++i) {
        const auto& s=ctx.slots[i];
        const bool alive=std::any_of(f->targets.begin(),f->targets.end(),[&](const Target& t){return t.id==s.target && t.spawn==s.spawn;});
        if(!alive)continue;
        replay(ctx.gl,s,*f,original);flushed.fetch_add(1);
        if(s.far_target)far_flushed.fetch_add(1);
    }
}
void before_fbo_change(unsigned target,unsigned fbo,Draw original) {
    boundary.fetch_add(1);
    auto* ctx=current_context();if(!ctx || (target!=0x8D40 && target!=0x8CA9))return;
    if(ctx->pending)pending_boundary.fetch_add(1);
    int current=0;ctx->gl.GetIntegerv(0x8CA6,&current);
    if(fbo!=unsigned(current) && ctx->pending)flush(*ctx,original);
    if(fbo!=unsigned(current) && ctx->scene.fbo==unsigned(current))ctx->scene.valid=false;
}
void before_draw(Draw original) {
    auto* ctx=current_context();if(!ctx || !ctx->pending)return;
    // Fullscreen postprocessing on the same target starts after depth-tested geometry.
    int depth=0;ctx->gl.GetIntegerv(GL_DEPTH_FUNC,&depth);
    if(!ctx->gl.IsEnabled(GL_DEPTH_TEST) || depth==GL_ALWAYS)flush(*ctx,original);
}
void finish_scene(Draw original) {if(auto* ctx=current_context())flush(*ctx,original);}
void before_clear_buffer(unsigned buffer,Draw original) {
    before_clear(clear_buffer_mask(buffer),original);
}
void before_clear(unsigned mask,Draw original) {
    auto* ctx=current_context();if(!ctx || !(mask&(GL_DEPTH_BUFFER_BIT|GL_COLOR_BUFFER_BIT)))return;
    int current=0;ctx->gl.GetIntegerv(0x8CA6,&current);
    // Depth-only clears preserve color but destroy the old occlusion data.
    // A color clear erases the output, so discard that scene instead.
    if(ctx->pending) {
        switch(clear_action(mask,unsigned(current),ctx->pending_fbo)) {
        case ClearAction::flush: flush(*ctx,original);break;
        case ClearAction::discard: clear_discarded.fetch_add(ctx->pending);ctx->pending=0;break;
        case ClearAction::none: break;
        }
    }
    if(ctx->scene.valid && ctx->scene.fbo==unsigned(current))ctx->scene.valid=false;
}
static void enqueue(Context& ctx,const Program& p,const Target& target,const Mesh& mesh,const float* model,const float* vp,Vector3 eye,unsigned fbo,bool far_target) {
    auto& gl=ctx.gl;int depth=0;gl.GetIntegerv(GL_DEPTH_FUNC,&depth);
    if(depth!=GL_LESS && depth!=GL_LEQUAL && depth!=GL_GREATER && depth!=GL_GEQUAL && depth!=GL_EQUAL)return;
    const uint64_t now=GetTickCount64();
    if(ctx.pending && (ctx.pending_fbo!=fbo || now-ctx.pending_ms>150)) {
        queue_expired.fetch_add(ctx.pending);ctx.pending=0;
    }
    size_t index=ctx.pending;
    for(size_t i=0;i<ctx.pending;++i)if(ctx.slots[i].target==target.id && ctx.slots[i].topology==mesh.topology){index=i;break;}
    if(index>=64)return;
    if(index==ctx.slots.size())ctx.slots.emplace_back();
    auto& s=ctx.slots[index];
    if(!s.vao) {
        gl.CreateVertexArrays(1,&s.vao);gl.CreateBuffers(1,&s.vbo);gl.CreateBuffers(1,&s.ebo);
        gl.VertexArrayVertexBuffer(s.vao,0,s.vbo,0,sizeof(Vertex));gl.VertexArrayElementBuffer(s.vao,s.ebo);
        gl.EnableVertexArrayAttrib(s.vao,0);gl.EnableVertexArrayAttrib(s.vao,1);
        gl.VertexArrayAttribFormat(s.vao,0,3,GL_FLOAT,GL_FALSE,0);gl.VertexArrayAttribFormat(s.vao,1,3,GL_FLOAT,GL_FALSE,12);
        gl.VertexArrayAttribBinding(s.vao,0,0);gl.VertexArrayAttribBinding(s.vao,1,0);
    }
    gl.NamedBufferData(s.vbo,mesh.vertices.size()*sizeof(Vertex),mesh.vertices.data(),0x88E0);
    gl.NamedBufferData(s.ebo,mesh.indices.size()*sizeof(unsigned),mesh.indices.data(),0x88E0);
    s.count=int(mesh.indices.size());s.target=target.id;s.spawn=target.spawn;s.topology=mesh.topology;s.material=p;s.far_target=far_target;
    std::copy(model,model+16,s.model);std::copy(vp,vp+16,s.vp);s.eye=eye;
    gl.GetIntegerv(GL_VIEWPORT,s.viewport);gl.GetDoublev(GL_DEPTH_RANGE,s.range);
    gl.GetIntegerv(GL_SCISSOR_BOX,s.scissor_box);gl.GetIntegerv(GL_CULL_FACE_MODE,&s.cull_mode);gl.GetIntegerv(GL_FRONT_FACE,&s.front_face);
    s.cull=gl.IsEnabled(GL_CULL_FACE)!=0;s.scissor=gl.IsEnabled(GL_SCISSOR_TEST)!=0;
    s.increasing=depth==GL_LESS || depth==GL_LEQUAL || (depth==GL_EQUAL && dot(Vector3{vp[2],vp[6],vp[10]},Vector3{vp[3],vp[7],vp[11]})*(s.range[1]-s.range[0])>0.);
    if(!ctx.pending){ctx.pending_fbo=fbo;ctx.pending_ms=now;}
    if(index==ctx.pending)++ctx.pending;
    queued.fetch_add(1);
}
static void capture_scene(Context& ctx,const Frame& f,const float* vp,const camera_projection::CameraFrame& camera,unsigned fbo) {
    if(!f.has_local || !camera_projection::matches_local(camera,f.local_feet,
            nerest::g_engine.camera_setback(),2.5f)) {
        scene_rejected.fetch_add(1);return;
    }
    auto& gl=ctx.gl;auto& scene=ctx.scene;
    if(!scene.valid || scene.fbo!=fbo) {
        scene={};scene.valid=true;scene.fbo=fbo;
    }
    scene.ms=GetTickCount64();std::copy(vp,vp+16,scene.vp);scene.eye=camera.eye;
    gl.GetIntegerv(GL_VIEWPORT,scene.viewport);
    last_main_fbo.store(fbo,std::memory_order_relaxed);
    scene_matches.fetch_add(1);
}
static void capture_draw(unsigned mode,int count,unsigned type,const void* indices,int first_vertex) {
    const auto f=std::atomic_load(&frame);
    if(!f || GetTickCount64()-f->ms>250 || f->targets.empty() || mode!=GL_TRIANGLES || (!f->visible && !f->hidden))return;
    const HGLRC context=wglGetCurrentContext();if(!context)return;
    auto& ctx=contexts[context];auto& gl=ctx.gl;if(!gl.ready && !gl.load())return;
    if(!gl.IsEnabled(GL_DEPTH_TEST))return;
    int program=0,draw_buffer=0,fbo=0,depth_type=0,depth_bits=0;
    gl.GetIntegerv(0x8B8D,&program);gl.GetIntegerv(GL_DRAW_BUFFER,&draw_buffer);gl.GetIntegerv(0x8CA6,&fbo);
    if(program<=0 || draw_buffer==GL_NONE || fbo==0)return;
    gl.GetFramebufferAttachmentParameteriv(0x8CA9,0x8D00,0x8CD0,&depth_type);if(!depth_type)return;
    gl.GetFramebufferAttachmentParameteriv(0x8CA9,0x8D00,0x8216,&depth_bits);if(depth_bits<16)return;
    int max_buffers=0;gl.GetIntegerv(0x8824,&max_buffers);
    for(int i=1;i<std::min(max_buffers,16);++i){int buffer=0;gl.GetIntegerv(0x8825+i,&buffer);if(buffer!=GL_NONE)return;}
    // Bound reflection metadata without disabling existing materials at the cap.
    if(ctx.programs.size()>=256 && ctx.programs.find(program)==ctx.programs.end()) {
        for(auto it=ctx.programs.begin();it!=ctx.programs.end();) {
            if(!it->second.supported)it=ctx.programs.erase(it);else ++it;
        }
        if(ctx.programs.size()>=256)return;
    }
    auto& p=ctx.programs[program];const uint64_t now=GetTickCount64();
    if(!p.inspected || now-p.last_used>2000) {
        p.supported=false;p.position=p.normal=-1;p.model={};p.vp={};
        inspect(gl,program,p);p.last_used=now;
    }
    if(!p.supported){unmapped.fetch_add(1);return;}
    float model[16],vp[16];if(!read_matrix(gl,program,p.model,model) || !read_matrix(gl,program,p.vp,vp))return;
    camera_projection::CameraFrame camera;
    const bool same_scene=ctx.scene.valid && ctx.scene.fbo==unsigned(fbo) &&
        std::memcmp(ctx.scene.vp,vp,sizeof(vp))==0;
    bool camera_ok=same_scene;
    if(same_scene){camera.eye=ctx.scene.eye;ctx.scene.ms=now;}
    else if(camera_projection::inspect(vp,camera)) {
        camera_ok=true;capture_scene(ctx,*f,vp,camera,unsigned(fbo));
    }
    const Target* target=nullptr;float nearest=1e9f,second=1e9f;
    for(const auto& t:f->targets)if(origin_matches(model,t.feet,1.25f+5.f*float(std::min<uint64_t>(now-t.seen,350))*.001f)) {
        const float dx=model[12]-t.feet.x,dz=model[14]-t.feet.z,d=dx*dx+dz*dz;
        if(d<nearest){second=nearest;nearest=d;target=&t;}else second=std::min(second,d);
    }
    if(!target){origin_missed.fetch_add(1);return;}
    const bool far_from_local=f->has_local && len3(target->feet-f->local_feet)>far_distance_m;
    if(far_from_local)far_origin_hits.fetch_add(1);
    if(!camera_ok){if(far_from_local)far_no_camera.fetch_add(1);return;}
    const bool main_camera=ctx.scene.valid && ctx.scene.fbo==unsigned(fbo) &&
        std::memcmp(ctx.scene.vp,vp,sizeof(vp))==0;
    if(!main_camera)off_camera.fetch_add(1);
    const float camera_distance=len3(target->feet-camera.eye);
    const bool far_target=camera_distance>far_distance_m;
    if(far_target) {
        far_candidates.fetch_add(1);
        if(std::isfinite(camera_distance) && camera_distance<10000.f)
            record_max(far_candidate_max_dm,unsigned(camera_distance*10.f));
    }
    _InterlockedIncrement(&g_chams_candidates);
    Mesh mesh;if(!read_mesh(gl,p,count,type,indices,first_vertex,model,mesh)){
        rejected.fetch_add(1);mesh_rejected.fetch_add(1);
        if(far_target)far_mesh_rejected.fetch_add(1);
        return;
    }
    uint64_t key=target->id;
    key^=mesh.topology+0x9e3779b97f4a7c15ULL+(key<<6)+(key>>2);key^=uint64_t(target->spawn)<<32;
    if(ctx.proofs.size()>2048)ctx.proofs.clear();
    auto& proof=ctx.proofs[key];
    const Vector3 mesh_feet{model[12],target->feet.y,model[14]};
    bool body=body_bounds_match(mesh.bounds,mesh_feet,target->head);
    const bool known=proof.good && now-proof.good<1000;
    if(second-nearest<.12f && !known)return;
    if(body)proof.good=now;
    else if(known && body_envelope_matches(mesh.bounds,mesh_feet,target->head)){body=true;proof.good=now;held.fetch_add(1);}
    if(!body){rejected.fetch_add(1);bounds_rejected.fetch_add(1);
        if(far_target)far_body_rejected.fetch_add(1);
        return;
    }
    if(!p.material && !build_material(gl,p)){p.supported=false;return;}
    matches.fetch_add(1);_InterlockedIncrement(&g_chams_accepted);
    if(far_target){
        far_matches.fetch_add(1);last_far_fbo.store(unsigned(fbo),std::memory_order_relaxed);
        (main_camera?far_main_matches:far_off_matches).fetch_add(1);
        if(std::isfinite(camera_distance) && camera_distance<10000.f)
            record_max(far_match_max_dm,unsigned(camera_distance*10.f));
    }
    if(first_vertex>=0)array_matches.fetch_add(1);
    enqueue(ctx,p,*target,mesh,model,vp,camera.eye,fbo,far_target);
}
void draw(unsigned mode,int count,unsigned type,const void* indices,Draw original) {
    if(original)capture_draw(mode,count,type,indices,-1);
}
void draw_arrays(unsigned mode,int first,int count,Draw original) {
    if(original && first>=0)capture_draw(mode,count,0,nullptr,first);
}
}
