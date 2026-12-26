#include <winsock2.h>
#include <ws2tcpip.h>

#include "visuals/chams/chams_bridge.hpp"
#include "core/common.hpp"
#include "guest/chams/chams_protocol.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include <thread>

#pragma comment(lib, "ws2_32.lib")

namespace so2::chams_bridge {
namespace {

struct Publication {
    so2_chams_request request{};
    float local_distance_m[SO2_CHAMS_MAX_TARGETS]{};
    std::uint64_t time_ms=0;
};

std::mutex g_publication_mutex;
Publication g_publication;
std::mutex g_status_mutex;
Status g_status;
std::mutex g_lifecycle_mutex;
std::thread g_thread;
std::atomic<bool> g_started{false},g_stop{false};
std::atomic<SOCKET> g_client{INVALID_SOCKET},g_listener{INVALID_SOCKET};
std::atomic<std::uint64_t> g_epoch_serial{0};

std::uint64_t next_epoch() {
    LARGE_INTEGER counter{};
    QueryPerformanceCounter(&counter);
    const auto serial=g_epoch_serial.fetch_add(1,std::memory_order_relaxed)+1;
    auto epoch=static_cast<std::uint64_t>(counter.QuadPart)^
        (GetTickCount64()<<17)^(serial<<47)^
        (static_cast<std::uint64_t>(GetCurrentProcessId())<<32);
    return epoch?epoch:serial;
}
bool send_exact(SOCKET socket,const void* data,std::size_t bytes) {
    const char* cursor=static_cast<const char*>(data);
    while(bytes && !g_stop.load(std::memory_order_acquire)) {
        const int sent=send(socket,cursor,static_cast<int>(bytes),0);
        if(sent<=0)return false;
        cursor+=sent;bytes-=static_cast<std::size_t>(sent);
    }
    return bytes==0;
}
bool recv_exact(SOCKET socket,void* data,std::size_t bytes) {
    char* cursor=static_cast<char*>(data);
    while(bytes && !g_stop.load(std::memory_order_acquire)) {
        const int received=recv(socket,cursor,static_cast<int>(bytes),0);
        if(received<=0)return false;
        cursor+=received;bytes-=static_cast<std::size_t>(received);
    }
    return bytes==0;
}
bool response_valid(const so2_chams_request& request,
                    const so2_chams_response& response) {
    if(response.magic!=SO2_CHAMS_RESPONSE_MAGIC ||
       response.version!=SO2_CHAMS_VERSION ||
       response.size!=sizeof(response) ||
       response.epoch!=request.epoch ||
       response.sequence!=request.sequence ||
       response.guest_pid!=request.guest_pid ||
       response.flags!=request.flags ||
       response.target_count!=request.target_count ||
       response.camera_valid>1 || response.camera_far_clip_applied>1 ||
       response.reserved || !std::isfinite(response.camera_far_clip))return false;
    for(std::size_t i=0;i<request.target_count;++i) {
        const auto& source=request.targets[i];
        const auto& result=response.targets[i];
        if(result.actor_key!=source.actor_key || result.owner!=source.owner ||
           result.instance!=source.instance ||
           result.stage>SO2_CHAMS_STAGE_BONES_LENGTH ||
           result.position_stage>SO2_CHAMS_POSITION_READY ||
           result.distance_dm< -1 ||
           result.lod_count< -1 || result.lod_count>16 ||
           (result.culling_flags & ~std::uint8_t(0x9f)) ||
           ((result.culling_flags & SO2_CHAMS_CULLING_VALID)
               ? result.culling_mode>2
               : result.culling_mode!=UINT8_MAX || result.culling_flags))return false;
    }
    return true;
}
void server() {
    WSADATA data{};
    if(WSAStartup(MAKEWORD(2,2),&data)!=0){
        LOG("[chams-bridge] WSAStartup failed");
        g_started.store(false,std::memory_order_release);
        return;
    }
    SOCKET listener=socket(AF_INET,SOCK_STREAM,IPPROTO_TCP);
    sockaddr_in address{};
    address.sin_family=AF_INET;
    address.sin_port=htons(SO2_CHAMS_PORT);
    address.sin_addr.s_addr=INADDR_ANY;
    int exclusive=1;
    if(listener==INVALID_SOCKET ||
       setsockopt(listener,SOL_SOCKET,SO_EXCLUSIVEADDRUSE,
           reinterpret_cast<const char*>(&exclusive),sizeof(exclusive))!=0 ||
       bind(listener,reinterpret_cast<sockaddr*>(&address),sizeof(address))!=0 ||
       listen(listener,1)!=0) {
        if(listener!=INVALID_SOCKET)closesocket(listener);
        LOG("[chams-bridge] port %u unavailable wsa=%d",SO2_CHAMS_PORT,WSAGetLastError());
        WSACleanup();
        g_started.store(false,std::memory_order_release);
        return;
    }
    u_long nonblocking=1;
    if(ioctlsocket(listener,FIONBIO,&nonblocking)!=0) {
        closesocket(listener);WSACleanup();
        g_started.store(false,std::memory_order_release);
        return;
    }
    g_listener.store(listener,std::memory_order_release);
    LOG("[chams-bridge] listening port=%u far_body=1",SO2_CHAMS_PORT);
    SOCKET client=INVALID_SOCKET;
    std::uint64_t epoch=0,sequence=0,next_send=0,next_log=0;
    auto disconnect=[&] {
        {
            std::lock_guard<std::mutex> lock(g_status_mutex);
            g_status = {};
        }
        if(client!=INVALID_SOCKET) {
            g_client.store(INVALID_SOCKET,std::memory_order_release);
            shutdown(client,SD_BOTH);closesocket(client);
            client=INVALID_SOCKET;
        }
        epoch=sequence=0;
    };
    while(!g_stop.load(std::memory_order_acquire)) {
        if(client==INVALID_SOCKET) {
            const SOCKET accepted=accept(listener,nullptr,nullptr);
            if(accepted==INVALID_SOCKET) {
                if(WSAGetLastError()!=WSAEWOULDBLOCK)break;
                Sleep(20);continue;
            }
            client=accepted;
            u_long blocking=0;
            const DWORD timeout_ms=500;
            int no_delay=1;
            if(ioctlsocket(client,FIONBIO,&blocking)!=0 ||
               setsockopt(client,SOL_SOCKET,SO_RCVTIMEO,
                   reinterpret_cast<const char*>(&timeout_ms),sizeof(timeout_ms))!=0 ||
               setsockopt(client,SOL_SOCKET,SO_SNDTIMEO,
                   reinterpret_cast<const char*>(&timeout_ms),sizeof(timeout_ms))!=0 ||
               setsockopt(client,IPPROTO_TCP,TCP_NODELAY,
                   reinterpret_cast<const char*>(&no_delay),sizeof(no_delay))!=0) {
                disconnect();continue;
            }
            g_client.store(client,std::memory_order_release);
            epoch=next_epoch();sequence=0;next_send=0;
            {
                std::lock_guard<std::mutex> lock(g_status_mutex);
                g_status = {};
                g_status.connected = true;
            }
            LOG("[chams-bridge] guest connected epoch=%llu",
                static_cast<unsigned long long>(epoch));
        }
        const auto now=GetTickCount64();
        if(now<next_send){Sleep(10);continue;}
        next_send=now+100;
        Publication publication;
        {
            std::lock_guard<std::mutex> lock(g_publication_mutex);
            publication=g_publication;
        }
        auto request=publication.request;
        if(!request.guest_pid || !publication.time_ms ||
           now<publication.time_ms || now-publication.time_ms>250) {
            Sleep(20);continue;
        }
        request.epoch=epoch;
        request.sequence=++sequence;
        so2_chams_response response{};
        if(!send_exact(client,&request,sizeof(request)) ||
           !recv_exact(client,&response,sizeof(response)) ||
           !response_valid(request,response)) {
            LOG("[chams-bridge] response failed seq=%llu wsa=%d",
                static_cast<unsigned long long>(sequence),WSAGetLastError());
            disconnect();continue;
        }
        Status observed;
        observed.connected = true;
        observed.response_time_ms = GetTickCount64();
        observed.guest_pid = response.guest_pid;
        observed.flags = response.flags;
        observed.target_count = response.target_count;
        observed.camera_valid = response.camera_valid != 0;
        observed.camera_far_clip_applied = response.camera_far_clip_applied != 0;
        observed.camera_far_clip_m = response.camera_far_clip;
        for(std::size_t i=0;i<response.target_count;++i) {
            const auto& target=response.targets[i];
            observed.body_count += !!(target.state&SO2_CHAMS_VALID_BODY);
            observed.renderer_enabled += !!(target.state&SO2_CHAMS_RENDERER_ENABLED);
            observed.offscreen_applied += !!(target.state&SO2_CHAMS_OFFSCREEN_APPLIED);
            if(target.distance_dm>=400) {
                ++observed.far_guest_count;
                observed.far_body_count += !!(target.state&SO2_CHAMS_VALID_BODY);
                observed.far_renderer_enabled += !!(target.state&SO2_CHAMS_RENDERER_ENABLED);
                observed.far_offscreen_applied += !!(target.state&SO2_CHAMS_OFFSCREEN_APPLIED);
            }
            if(observed.camera_valid && target.distance_dm>=0 &&
               observed.camera_far_clip_m*10.f<target.distance_dm)
                ++observed.far_clip_short_count;
        }
        {
            std::lock_guard<std::mutex> lock(g_status_mutex);
            g_status = observed;
        }
        if(now>=next_log) {
            next_log=now+3000;
            unsigned body=0,enabled=0,offscreen=0,lod=0,lod_enabled=0;
            unsigned far40=0,far40_enabled=0,far40_skin_applied=0;
            unsigned far60=0,far60_body=0,far60_enabled=0,far60_skin_applied=0;
            unsigned far60_offscreen=0,far60_lod_enabled=0,clip_short=0;
            unsigned host_far60=0,host_far60_actor=0,host_far60_body=0;
            unsigned stages[SO2_CHAMS_STAGE_BONES_LENGTH+1]{};
            unsigned position_stages[SO2_CHAMS_POSITION_READY+1]{};
            unsigned culling_modes[4]{},far60_culling_modes[4]{};
            unsigned culling_oxov=0,far60_culling_oxov=0;
            int max_distance_dm=0;
            for(std::size_t i=0;i<response.target_count;++i) {
                const auto& result=response.targets[i];
                const auto mode=(result.culling_flags&SO2_CHAMS_CULLING_VALID)
                    ?result.culling_mode:3u;
                ++stages[result.stage];
                ++position_stages[result.position_stage];
                ++culling_modes[mode];
                culling_oxov+=!!(result.culling_flags&SO2_CHAMS_CULLING_OXOV);
                body+=!!(result.state&SO2_CHAMS_VALID_BODY);
                enabled+=!!(result.state&SO2_CHAMS_RENDERER_ENABLED);
                offscreen+=!!(result.state&SO2_CHAMS_OFFSCREEN_WAS_ON);
                lod+=!!(result.state&SO2_CHAMS_LOD_GROUP);
                lod_enabled+=!!(result.state&SO2_CHAMS_LOD_ENABLED);
                if(result.distance_dm>=400) {
                    ++far40;
                    far40_enabled+=!!(result.state&SO2_CHAMS_RENDERER_ENABLED);
                    far40_skin_applied+=!!(result.state&SO2_CHAMS_OFFSCREEN_APPLIED);
                }
                if(result.distance_dm>600) {
                    ++far60;
                    far60_body+=!!(result.state&SO2_CHAMS_VALID_BODY);
                    far60_enabled+=!!(result.state&SO2_CHAMS_RENDERER_ENABLED);
                    far60_skin_applied+=!!(result.state&SO2_CHAMS_OFFSCREEN_APPLIED);
                    far60_offscreen+=!!(result.state&SO2_CHAMS_OFFSCREEN_WAS_ON);
                    far60_lod_enabled+=!!(result.state&SO2_CHAMS_LOD_ENABLED);
                }
                if(result.distance_dm>max_distance_dm)
                    max_distance_dm=result.distance_dm;
                if(publication.local_distance_m[i]>60.f) {
                    ++host_far60;
                    host_far60_actor+=!!(result.state&SO2_CHAMS_VALID_ACTOR);
                    host_far60_body+=!!(result.state&SO2_CHAMS_VALID_BODY);
                    ++far60_culling_modes[mode];
                    far60_culling_oxov+=!!(result.culling_flags&SO2_CHAMS_CULLING_OXOV);
                    LOG("[chams-bridge] far-target owner=%u host=%.1fm guest=%.1fm stage=%u pos=%u body=0x%02x transform=0x%02x renderer=%u skin_applied=%u qdp_mode=%u qdp_flags=0x%02x",
                        result.owner,publication.local_distance_m[i],result.distance_dm*.1f,
                        result.stage,result.position_stage,result.body_diagnostics,
                        result.transform_diagnostics,
                        !!(result.state&SO2_CHAMS_RENDERER_ENABLED),
                        !!(result.state&SO2_CHAMS_OFFSCREEN_APPLIED),
                        result.culling_mode,result.culling_flags);
                } else {
                    LOG("[chams-bridge] near-target owner=%u host=%.1fm guest=%.1fm stage=%u pos=%u body=0x%02x transform=0x%02x renderer=%u skin_applied=%u qdp_mode=%u qdp_flags=0x%02x",
                        result.owner,publication.local_distance_m[i],result.distance_dm*.1f,
                        result.stage,result.position_stage,result.body_diagnostics,
                        result.transform_diagnostics,
                        !!(result.state&SO2_CHAMS_RENDERER_ENABLED),
                        !!(result.state&SO2_CHAMS_OFFSCREEN_APPLIED),
                        result.culling_mode,result.culling_flags);
                }
                if(response.camera_valid && result.distance_dm>=0 &&
                   response.camera_far_clip*10.f<result.distance_dm)
                    ++clip_short;
            }
            LOG("[chams-bridge] flags=0x%04x scene=%d camera=%u clip=%.1f targets=%u body=%u renderer_enabled=%u offscreen_on=%u lod=%u lod_enabled=%u far40=%u far40_enabled=%u far40_skin_applied=%u far60=%u far60_body=%u far60_enabled=%u far60_skin_applied=%u far60_offscreen=%u far60_lod_enabled=%u host_far60=%u host_far60_actor=%u host_far60_body=%u clip_short=%u max_distance=%.1fm",
                request.flags,
                response.scene,response.camera_valid,response.camera_far_clip,
                response.target_count,body,enabled,offscreen,lod,lod_enabled,
                far40,far40_enabled,far40_skin_applied,
                far60,far60_body,far60_enabled,far60_skin_applied,far60_offscreen,
                far60_lod_enabled,host_far60,host_far60_actor,host_far60_body,
                clip_short,max_distance_dm*.1f);
            LOG("[chams-bridge] stage: unprocessed=%u class=%u read_identity=%u identity=%u stats=%u health=%u parts=%u bindings=%u body=%u bones=%u ready=%u",
                stages[0],stages[1],stages[2],stages[3],stages[4],stages[5],
                stages[6],stages[7],stages[8],stages[9],stages[10]);
            LOG("[chams-bridge] host-model: missing=%u binding_mismatch=%u binding_object=%u",
                stages[11],stages[12],stages[13]);
            LOG("[chams-bridge] renderer-stage: pointer=%u class=%u native=%u native_readable=%u alive=%u bones_object=%u bones_length=%u",
                stages[14],stages[15],stages[16],stages[17],stages[18],
                stages[19],stages[20]);
            LOG("[chams-bridge] position-stage: unprocessed=%u view=%u transform=%u class=%u alive=%u native=%u finite=%u ready=%u",
                position_stages[0],position_stages[1],position_stages[2],
                position_stages[3],position_stages[4],position_stages[5],
                position_stages[6],position_stages[7]);
            LOG("[chams-bridge] qdp: none=%u frustum=%u always=%u missing=%u oxov=%u far60_none=%u far60_frustum=%u far60_always=%u far60_missing=%u far60_oxov=%u",
                culling_modes[0],culling_modes[1],culling_modes[2],culling_modes[3],
                culling_oxov,far60_culling_modes[0],far60_culling_modes[1],
                far60_culling_modes[2],far60_culling_modes[3],far60_culling_oxov);
        }
    }
    disconnect();
    g_listener.store(INVALID_SOCKET,std::memory_order_release);
    closesocket(listener);
    WSACleanup();
    g_started.store(false,std::memory_order_release);
}
} // namespace

void start() {
    std::lock_guard<std::mutex> lock(g_lifecycle_mutex);
    if(g_started.exchange(true,std::memory_order_acq_rel))return;
    g_stop.store(false,std::memory_order_release);
    if(g_thread.joinable())g_thread.join();
    g_thread=std::thread(server);
}
void stop() {
    std::lock_guard<std::mutex> lock(g_lifecycle_mutex);
    g_stop.store(true,std::memory_order_release);
    const SOCKET client=g_client.load(std::memory_order_acquire);
    const SOCKET listener=g_listener.load(std::memory_order_acquire);
    if(client!=INVALID_SOCKET)shutdown(client,SD_BOTH);
    if(listener!=INVALID_SOCKET)shutdown(listener,SD_BOTH);
    if(g_thread.joinable())g_thread.join();
    g_started.store(false,std::memory_order_release);
}
void publish(std::uint32_t guest_pid,const std::vector<Candidate>& targets,
             std::uint16_t flags) {
    Publication next;
    next.time_ms=GetTickCount64();
    next.request.magic=SO2_CHAMS_REQUEST_MAGIC;
    next.request.version=SO2_CHAMS_VERSION;
    next.request.size=sizeof(next.request);
    next.request.guest_pid=guest_pid;
    // The host may request only the measured distant-body fix. Camera and
    // LOD changes remain excluded from this bridge.
    next.request.flags=flags &
        (SO2_CHAMS_SKIN_OFFSCREEN | SO2_CHAMS_FORCE_RENDERER);
    for(const auto& target:targets) {
        if(next.request.target_count>=SO2_CHAMS_MAX_TARGETS)break;
        if(!target.actor_key || !target.instance || target.owner<1 || target.owner>63 ||
           (!!target.model_key != !!target.bindings_key))
            continue;
        auto& output=next.request.targets[next.request.target_count++];
        output.actor_key=target.actor_key;
        output.model_key=target.model_key;
        output.bindings_key=target.bindings_key;
        output.instance=target.instance;
        output.owner=target.owner;
        next.local_distance_m[next.request.target_count-1]=
            std::isfinite(target.local_distance_m)?target.local_distance_m:-1.f;
    }
    std::lock_guard<std::mutex> lock(g_publication_mutex);
    g_publication=next;
}

Status status() {
    std::lock_guard<std::mutex> lock(g_status_mutex);
    return g_status;
}

} // namespace so2::chams_bridge
