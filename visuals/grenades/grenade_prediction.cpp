#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include "visuals/grenades/grenade_prediction.hpp"
#include <atomic>
#include <algorithm>
#include <cmath>
#include <mutex>
#include <thread>

namespace so2::grenade_prediction {
namespace {
std::atomic<bool> running{false};
std::thread thread;
std::mutex lock;
SOCKET active = INVALID_SOCKET;
Input wanted;
Snapshot latest;
uint32_t sequence = 0;

bool same_input(const Input& a,const Input& b) {
    if (a.guest_pid!=b.guest_pid || a.weapon_id!=b.weapon_id ||
        a.valid!=b.valid || a.near_throw!=b.near_throw ||
        a.weapon_context!=b.weapon_context ||
        a.weapon_object!=b.weapon_object ||
        a.parameters_object!=b.parameters_object) return false;
    if (!a.valid) return true;
    return std::fabs(a.origin.x-b.origin.x)<.01f &&
        std::fabs(a.origin.y-b.origin.y)<.01f &&
        std::fabs(a.origin.z-b.origin.z)<.01f &&
        std::fabs(a.velocity.x-b.velocity.x)<.05f &&
        std::fabs(a.velocity.y-b.velocity.y)<.05f &&
        std::fabs(a.velocity.z-b.velocity.z)<.05f &&
        std::fabs(a.duration-b.duration)<.01f;
}

bool same_throw(const Input& a,const Input& b) {
    return a.valid && b.valid && a.guest_pid==b.guest_pid &&
        a.weapon_id==b.weapon_id && a.near_throw==b.near_throw &&
        a.weapon_context==b.weapon_context &&
        a.weapon_object==b.weapon_object &&
        a.parameters_object==b.parameters_object;
}

bool transfer(SOCKET socket,void *data,size_t length,bool sending) {
    char *bytes=static_cast<char *>(data);
    while (length && running.load()) {
        const int count=sending ? send(socket,bytes,static_cast<int>(length),0) :
                                   recv(socket,bytes,static_cast<int>(length),0);
        if (count<=0) return false;
        bytes+=count; length-=count;
    }
    return length==0;
}
void serve(SOCKET socket) {
    DWORD timeout=3000;
    setsockopt(socket,SOL_SOCKET,SO_RCVTIMEO,reinterpret_cast<char*>(&timeout),sizeof(timeout));
    setsockopt(socket,SOL_SOCKET,SO_SNDTIMEO,reinterpret_cast<char*>(&timeout),sizeof(timeout));
    {
        std::lock_guard<std::mutex> guard(lock);
        latest.connected=true;
    }
    Input last_sent{};
    bool have_sent=false;
    uint64_t sent_ms=0;
    while (running.load()) {
        Input input;
        {
            std::lock_guard<std::mutex> guard(lock);
            input=wanted;
        }
        if (!input.guest_pid) { Sleep(100); continue; }
        if (have_sent && same_input(input,last_sent) &&
            GetTickCount64()-sent_ms<(input.valid ? 100u : 250u)) {
            Sleep(4); continue;
        }
        so2_grenade_request request{};
        request.magic=SO2_GRENADE_MAGIC;
        request.sequence=++sequence;
        request.guest_pid=input.guest_pid;
        request.weapon_id=input.valid ? input.weapon_id : 0;
        if (input.valid) {
            request.weapon_context=input.weapon_context;
            request.weapon_object=input.weapon_object;
            request.parameters_object=input.parameters_object;
            request.near_throw=input.near_throw ? 1u : 0u;
            request.origin[0]=input.origin.x; request.origin[1]=input.origin.y;
            request.origin[2]=input.origin.z;
            request.velocity[0]=input.velocity.x; request.velocity[1]=input.velocity.y;
            request.velocity[2]=input.velocity.z;
            request.gravity=input.gravity; request.drag=input.drag;
            request.restitution=input.restitution; request.friction=input.friction;
            request.radius=input.radius; request.duration=input.duration;
            request.impact_detonates=input.impact_detonates ? 1u : 0u;
        }
        so2_grenade_response response{};
        if (!transfer(socket,&request,sizeof(request),true) ||
            !transfer(socket,&response,sizeof(response),false) ||
            response.magic!=SO2_GRENADE_MAGIC ||
            response.sequence!=request.sequence ||
            response.guest_pid!=request.guest_pid ||
            response.count>SO2_GRENADE_WIRE_POINTS ||
            response.bounce_count>response.count || response.ready>1 ||
            response.source>SO2_GRENADE_SOURCE_NATIVE) break;
        {
            std::lock_guard<std::mutex> guard(lock);
            latest.ready=response.ready!=0;
            latest.path=response;
            latest.calculated_from=input;
            latest.received_ms=GetTickCount64();
        }
        last_sent=input;
        have_sent=true;
        sent_ms=GetTickCount64();
        Sleep(1);
    }
    std::lock_guard<std::mutex> guard(lock);
    latest={};
}
void server() {
    WSADATA data{};
    if (WSAStartup(MAKEWORD(2,2),&data)) return;
    SOCKET listener=socket(AF_INET,SOCK_STREAM,IPPROTO_TCP);
    sockaddr_in address{};
    address.sin_family=AF_INET;
    address.sin_port=htons(SO2_GRENADE_PORT);
    address.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
    BOOL exclusive=TRUE;
    if (listener==INVALID_SOCKET ||
        setsockopt(listener,SOL_SOCKET,SO_EXCLUSIVEADDRUSE,
                   reinterpret_cast<char*>(&exclusive),sizeof(exclusive)) ||
        bind(listener,reinterpret_cast<sockaddr*>(&address),sizeof(address)) ||
        listen(listener,1)) {
        if (listener!=INVALID_SOCKET) closesocket(listener);
        WSACleanup();
        return;
    }
    while (running.load()) {
        fd_set sockets; FD_ZERO(&sockets); FD_SET(listener,&sockets);
        timeval wait{0,250000};
        int count=select(0,&sockets,nullptr,nullptr,&wait);
        if (count<0) break;
        if (!count) continue;
        SOCKET client=accept(listener,nullptr,nullptr);
        if (client==INVALID_SOCKET) continue;
        {
            std::lock_guard<std::mutex> guard(lock);
            active=client;
        }
        serve(client);
        {
            std::lock_guard<std::mutex> guard(lock);
            if (active==client) { closesocket(client); active=INVALID_SOCKET; }
        }
    }
    closesocket(listener);
    WSACleanup();
}
} // namespace
void start() { if (!running.exchange(true)) thread=std::thread(server); }
void stop() {
    running.store(false);
    {
        std::lock_guard<std::mutex> guard(lock);
        if (active!=INVALID_SOCKET) {
            shutdown(active,SD_BOTH); closesocket(active); active=INVALID_SOCKET;
        }
    }
    if (thread.joinable()) thread.join();
}
void publish(const Input& input) {
    std::lock_guard<std::mutex> guard(lock);
    wanted=input;
}
Snapshot snapshot() {
    std::lock_guard<std::mutex> guard(lock);
    return latest;
}
bool path_matches(const Snapshot& snapshot,const Input& input,uint64_t now) {
    if (!snapshot.connected || !snapshot.ready || !same_throw(snapshot.calculated_from,input) ||
        snapshot.path.guest_pid!=input.guest_pid || snapshot.path.count<2 ||
        snapshot.path.count>SO2_GRENADE_WIRE_POINTS || !snapshot.received_ms ||
        now<snapshot.received_ms || now-snapshot.received_ms>200) return false;
    const auto& from=snapshot.calculated_from;
    const auto distance_squared=[](const Vector3& a,const Vector3& b) {
        const float x=a.x-b.x, y=a.y-b.y, z=a.z-b.z;
        return x*x+y*y+z*z;
    };
    return distance_squared(from.origin,input.origin)<=.05f*.05f &&
        distance_squared(from.velocity,input.velocity)<=.35f*.35f &&
        std::fabs(from.duration-input.duration)<=.02f;
}
} // namespace so2::grenade_prediction
