// guest_bridge.cpp — TCP-сервер 7777: принимает Packet от гостевого агента
#include "game/guest_bridge.hpp"
#include <winsock2.h>
#include <ws2tcpip.h>
#include <thread>
#include <atomic>
#include <cstring>
#include "core/common.hpp"

#pragma comment(lib, "ws2_32.lib")

namespace gb {

static std::mutex g_mtx;
static std::vector<Player> g_players;
static std::atomic<uint32_t> g_tick{0};
static std::atomic<uint32_t> g_local_team{0};
static std::atomic<bool> g_started{false};
static std::atomic<int64_t> g_last_ms{0};
static std::atomic<uint32_t> g_recv_pkts{0};
static std::atomic<uint32_t> g_bad_pkts{0};

static int64_t now_ms() {
    return (int64_t)GetTickCount64();
}

static void serve_client(SOCKET c) {
    LOG("[gb] агент подключился");
    uint8_t buf[65536];
    size_t have = 0;
    for (;;) {
        int n = recv(c, (char*)buf + have, (int)(sizeof(buf) - have), 0);
        if (n <= 0) break;
        have += (size_t)n;
        size_t off = 0;
        while (have - off >= sizeof(Packet)) {
            Packet* p = (Packet*)(buf + off);
            if (p->magic != 0x50324F53) {
                // рассинхрон — ищем следующий магический байт
                off++;
                g_bad_pkts.fetch_add(1);
                continue;
            }
            off += sizeof(Packet);
            if (p->count > 32) continue;
            std::vector<Player> np;
            uint32_t lteam = 0;
            np.reserve(p->count);
            for (uint32_t i = 0; i < p->count; i++) {
                const NetPlayer& s = p->players[i];
                Player d{};
                d.x = s.x; d.y = s.y; d.z = s.z;
                d.hp_raw = s.maxhp > 0 ? s.hp : -1;
                d.hp = s.maxhp > 0 ? (float)s.hp / (float)s.maxhp : 0.f;
                d.team = s.team;
                d.local = s.local != 0;
                d.self = s.self;
                if (d.local && (s.team == 1 || s.team == 2)) lteam = s.team;
                np.push_back(d);
            }
            {
                std::lock_guard<std::mutex> lk(g_mtx);
                g_players.swap(np);
            }
            g_tick.store(p->tick);
            if (lteam) g_local_team.store(lteam);
            g_last_ms.store(now_ms());
            g_recv_pkts.fetch_add(1);
        }
        if (off) {
            memmove(buf, buf + off, have - off);
            have -= off;
        }
        if (have == sizeof(buf)) have = 0;
    }
    closesocket(c);
    LOG("[gb] агент отключился (пакетов=%u битых=%u)",
        (unsigned)g_recv_pkts.load(), (unsigned)g_bad_pkts.load());
}

static void server_thread() {
    WSADATA wd;
    if (WSAStartup(MAKEWORD(2, 2), &wd) != 0) {
        LOG("[gb] WSAStartup fail");
        return;
    }
    SOCKET ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (ls == INVALID_SOCKET) { LOG("[gb] socket fail"); return; }
    int yes = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, (const char*)&yes, sizeof(yes));
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(7777);
    a.sin_addr.S_un.S_addr = INADDR_ANY;
    if (bind(ls, (sockaddr*)&a, sizeof(a)) != 0) {
        LOG("[gb] bind 7777 fail %d", WSAGetLastError());
        closesocket(ls);
        return;
    }
    if (listen(ls, 2) != 0) { LOG("[gb] listen fail"); closesocket(ls); return; }
    LOG("[gb] сервер на 7777: жду гостевого агента");
    for (;;) {
        SOCKET c = accept(ls, nullptr, nullptr);
        if (c == INVALID_SOCKET) break;
        // один клиент за раз — обрабатываем в этом же потоке
        int nodelay = 1;
        setsockopt(c, IPPROTO_TCP, TCP_NODELAY, (const char*)&nodelay, sizeof(nodelay));
        serve_client(c);
    }
}

void start() {
    if (g_started.exchange(true)) return;
    std::thread(server_thread).detach();
}

bool ready() {
    return now_ms() - g_last_ms.load() < 2000 && g_recv_pkts.load() > 0;
}
uint32_t tick() { return g_tick.load(); }

std::vector<Player> players() {
    std::lock_guard<std::mutex> lk(g_mtx);
    return g_players;
}
uint32_t local_team() { return g_local_team.load(); }

} // namespace gb
