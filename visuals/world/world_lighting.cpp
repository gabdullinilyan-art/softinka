#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include "visuals/world/world_lighting.hpp"
#include "guest/world/world_protocol.h"
#include "imgui.h"
#include <atomic>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>

namespace so2::world_lighting {
namespace {
std::atomic<bool> running{false};
std::thread thread;
std::mutex lock;
SOCKET client_socket = INVALID_SOCKET;
Settings wanted;
uint32_t revision = 1;
bool connected = false, ready = false, applied = false;
std::string message = "Ожидание ARM-хелпера";

bool same(const Settings& a, const Settings& b) {
    if (a.enabled != b.enabled) return false;
    const float aa[] = {a.sky,a.equator,a.ground,a.sun,a.reflection,
                        a.tint[0],a.tint[1],a.tint[2]};
    const float bb[] = {b.sky,b.equator,b.ground,b.sun,b.reflection,
                        b.tint[0],b.tint[1],b.tint[2]};
    for (int i=0;i<8;++i) if (std::fabs(aa[i]-bb[i]) > .0005f) return false;
    return true;
}
bool transfer(SOCKET socket, void *data, size_t size, bool sending) {
    char *bytes = static_cast<char *>(data);
    while (size && running.load()) {
        const int chunk = static_cast<int>(std::min(size,size_t(65536)));
        const int count = sending ? send(socket,bytes,chunk,0) : recv(socket,bytes,chunk,0);
        if (count <= 0) return false;
        bytes += count; size -= count;
    }
    return size == 0;
}
void serve(SOCKET socket) {
    DWORD timeout = 3000;
    setsockopt(socket,SOL_SOCKET,SO_RCVTIMEO,reinterpret_cast<char*>(&timeout),sizeof(timeout));
    setsockopt(socket,SOL_SOCKET,SO_SNDTIMEO,reinterpret_cast<char*>(&timeout),sizeof(timeout));
    {
        std::lock_guard<std::mutex> guard(lock);
        connected = true;
        message = "Хелпер подключён; ожидаю кадр Unity";
    }
    while (running.load()) {
        so2_world_request request{};
        request.magic = SO2_WORLD_MAGIC;
        Settings settings;
        {
            std::lock_guard<std::mutex> guard(lock);
            settings = wanted;
            request.sequence = revision;
        }
        request.enabled = settings.enabled ? 1u : 0u;
        request.sky = settings.sky; request.equator = settings.equator;
        request.ground = settings.ground; request.sun = settings.sun;
        request.reflection = settings.reflection;
        std::copy(settings.tint,settings.tint+3,request.tint);
        so2_world_reply reply{};
        if (!transfer(socket,&request,sizeof(request),true) ||
            !transfer(socket,&reply,sizeof(reply),false) ||
            reply.magic != SO2_WORLD_MAGIC || reply.ready > 1 || reply.applied > 1 ||
            !std::memchr(reply.message,0,sizeof(reply.message))) break;
        {
            std::lock_guard<std::mutex> guard(lock);
            ready = reply.sequence == request.sequence && reply.ready != 0;
            applied = ready && reply.applied != 0;
            message = reply.sequence == request.sequence ? reply.message :
                      "Ожидание кадра Unity";
        }
        for (int i=0;i<5 && running.load();++i) Sleep(50);
    }
    std::lock_guard<std::mutex> guard(lock);
    connected = ready = applied = false;
    message = "Ожидание ARM-хелпера";
}
void server() {
    WSADATA data{};
    if (WSAStartup(MAKEWORD(2,2),&data)) return;
    SOCKET listener = socket(AF_INET,SOCK_STREAM,IPPROTO_TCP);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(SO2_WORLD_PORT);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    BOOL exclusive = TRUE;
    if (listener == INVALID_SOCKET ||
        setsockopt(listener,SOL_SOCKET,SO_EXCLUSIVEADDRUSE,
                   reinterpret_cast<char*>(&exclusive),sizeof(exclusive)) ||
        bind(listener,reinterpret_cast<sockaddr*>(&address),sizeof(address)) ||
        listen(listener,1)) {
        if (listener != INVALID_SOCKET) closesocket(listener);
        WSACleanup();
        return;
    }
    while (running.load()) {
        fd_set sockets;
        FD_ZERO(&sockets); FD_SET(listener,&sockets);
        timeval wait{0,250000};
        int count = select(0,&sockets,nullptr,nullptr,&wait);
        if (count < 0) break;
        if (!count) continue;
        SOCKET client = accept(listener,nullptr,nullptr);
        if (client == INVALID_SOCKET) continue;
        {
            std::lock_guard<std::mutex> guard(lock);
            client_socket = client;
        }
        serve(client);
        {
            std::lock_guard<std::mutex> guard(lock);
            if (client_socket == client) {
                closesocket(client);
                client_socket = INVALID_SOCKET;
            }
        }
    }
    closesocket(listener);
    WSACleanup();
}
} // namespace
void start() {
    if (!running.exchange(true)) thread = std::thread(server);
}
void stop() {
    running.store(false);
    {
        std::lock_guard<std::mutex> guard(lock);
        if (client_socket != INVALID_SOCKET) {
            shutdown(client_socket,SD_BOTH);
            closesocket(client_socket);
            client_socket = INVALID_SOCKET;
        }
    }
    if (thread.joinable()) thread.join();
}
void publish(const Settings& settings) {
    std::lock_guard<std::mutex> guard(lock);
    if (!same(wanted,settings)) { wanted = settings; ++revision; }
}
void draw_status() {
    std::lock_guard<std::mutex> guard(lock);
    ImGui::Text("Unity lighting: %s", connected ? (ready ? "connected" : "profile pending") : "waiting for helper");
    if (wanted.enabled && connected && ready)
        ImGui::Text("Ambient/reflection применены: %s", applied ? "да" : "нет");
    ImGui::TextWrapped("%s",message.c_str());
}
void draw_ambient_overlay(const AmbientOverlay& settings,
                          float screen_width, float screen_height) {
    if (!settings.enabled || !std::isfinite(screen_width) ||
        !std::isfinite(screen_height) || screen_width <= 0.f ||
        screen_height <= 0.f || !std::isfinite(settings.intensity) ||
        settings.intensity <= 0.f) return;
    for (float channel : settings.color)
        if (!std::isfinite(channel)) return;

    float alpha = std::clamp(settings.intensity, 0.f, .85f);
    if (settings.pulse && std::isfinite(settings.pulse_speed)) {
        const float speed = std::clamp(settings.pulse_speed, .5f, 5.f);
        const float wave = (std::sin(static_cast<float>(ImGui::GetTime()) * speed) + 1.f) * .5f;
        alpha *= .4f + .6f * wave;
    }
    const auto component = [](float value) {
        return static_cast<int>(std::clamp(value, 0.f, 1.f) * 255.f);
    };
    const ImU32 color = IM_COL32(component(settings.color[0]),
                                 component(settings.color[1]),
                                 component(settings.color[2]),
                                 component(alpha));
    ImGui::GetBackgroundDrawList()->AddRectFilled(
        ImVec2(0.f, 0.f), ImVec2(screen_width, screen_height), color);
}
} // namespace so2::world_lighting
