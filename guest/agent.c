// agent.c — гостевой агент ESP для Standoff 2 (BlueStacks 5, Android 9 x86_64 + AST)
// Standalone executable: run_root.py starts it through bstk/su after game launch.
// Только ЧТЕНИЕ памяти процесса (никаких вызовов кода игры, никаких хуков):
//   libunity base → typeinfo-слоты (script.json) → Il2CppClass* →
//   скан кучи на инстансы gat → цепочка gat→gzx→yjk→mfc[] → фильтр ake →
//   игроки (позиция/HP/команда/локал) → TCP 10.0.2.2:7777 → хостовый ImGui.
// Лог: /data/local/tmp/agent.log

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <pthread.h>
#include <fcntl.h>
#include <errno.h>
#include <dlfcn.h>
#include <sys/uio.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/types.h>
#include <signal.h>

// ---------- RVA typeinfo-слотов (из script.json текущего билда) ----------
#define TI_AKE   0xC202058ULL
#define TI_DWC   0xC2031A8ULL
#define TI_GAT   0xC203D50ULL
#define TI_JGI   0xC204D68ULL
#define TI_JSX   0xC204FF0ULL
#define TI_MFC   0xC205CE8ULL
#define TI_NJH   0xC2062E0ULL
#define TI_NRK   0xC2064A8ULL
#define TI_QJF   0xC207240ULL
#define TI_YLW   0xC209D38ULL
#define CLASS_NAME 0x198ULL  // current layout, Cheat/game/nerest_engine.hpp
#define KLASS_TABLE 0xC56E940ULL
#define IDX_AKE 0x1C844u
#define IDX_GAT 0x1D0F1u
#define IDX_NJH 0x1E05Cu

// ---------- полевые смещения (dump.cs, не-генерик классы) ----------
// mfc:  +0x10 NetObjectId(u32 id, u8 owner@+4, u8 type@+5, u16 inst@+6)
//       +0x18 ccg world, +0x20 wmz parts, +0x44/45/46 bools
// ake(mfc+0x58): +0x58 ihe, +0x60 float3[] oeky, +0x68 jsx view, +0x70 ylw stats,
//       +0x88 qdp team?, +0x90 byte team
// gat:  +0x30 gzx store
// gzx:  +0x18 yjk<krm> list
// yjk:  +0x10 items array, +0x18 count (проверяем в рантайме)
// массив: +0x18 length(u64 в старом стиле; проверяем), данные +0x20
#define MFC_NETID   0x10
#define MFC_WORLD   0x18
#define MFC_PARTS   0x20
#define MFC_B0      0x44
#define AKE_OEKY    0x60
#define AKE_VIEW    0x68
#define AKE_STATS   0x70
#define AKE_QDP     0x88
#define AKE_TEAM    0x90
#define GAT_STORE   0x30
#define GZX_LIST    0x18
#define YJK_ITEMS   0x10
#define YJK_COUNT   0x18
#define ARR_LEN     0x18
#define ARR_DATA    0x20

typedef struct { float x, y, z; } Vec3;

#pragma pack(push, 1)
typedef struct {
    float x, y, z;
    uint16_t hp, maxhp, armor;
    uint8_t team, local, stats_ok;
    uint8_t pad;
    uint64_t self;
} NetPlayer;

typedef struct {
    uint32_t magic;      // 0x50324F53 'SO2P'
    uint32_t count;
    uint32_t tick;
    int32_t  status;     // состояние агента
    NetPlayer players[32];
} Packet;
#pragma pack(pop)

static FILE* g_log;
static int   g_sock = -1;
static uint64_t g_unity_base;
static uint64_t g_klass_ake, g_klass_gat, g_klass_gzx, g_klass_mfc, g_klass_njh, g_klass_ylw, g_klass_dwc;

#define LOGI(...) do { if (g_log) { fprintf(g_log, __VA_ARGS__); fflush(g_log); } } while (0)

// ---------- безопасное чтение памяти ЦЕЛЕВОГО процесса (игры) ----------
static int g_target_pid;   // pid процесса com.axlebolt.standoff2

static ssize_t sread(void* dst, const void* src, size_t n) {
    struct iovec l = { dst, n };
    struct iovec r = { (void*)src, n };
    return syscall(__NR_process_vm_readv, (long)g_target_pid, &l, 1UL, &r, 1UL, 0UL);
}
static int rd(uint64_t addr, void* dst, size_t n) {
    return sread(dst, (const void*)addr, n) == (ssize_t)n;
}
static uint64_t r64(uint64_t a) { uint64_t v = 0; rd(a, &v, 8); return v; }
static uint32_t r32(uint64_t a) { uint32_t v = 0; rd(a, &v, 4); return v; }
static uint8_t  r8(uint64_t a)  { uint8_t v = 0; rd(a, &v, 1); return v; }

static int heap_ptr(uint64_t p) { return p >= 0x10000 && p < 0x0000800000000000ULL; }

static uint64_t resolve_class(uint64_t base, uint64_t slot, uint32_t index) {
    uint64_t table = r64(base + KLASS_TABLE);
    if (table >= 0x100000000ULL && heap_ptr(table)) {
        uint64_t klass = r64(table + (uint64_t)index * 8);
        if (klass >= 0x100000000ULL && heap_ptr(klass)) return klass;
    }
    return r64(base + slot);
}

// ---------- поиск libunity в /proc/<target>/maps ----------
static uint64_t find_unity_base(void) {
    static int reported;
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/maps", g_target_pid);
    FILE* f = fopen(path, "r");
    if (!f) return 0;
    char line[1024];
    uint64_t best = 0;
    while (fgets(line, sizeof(line), f)) {
        unsigned long long s, e, offset;
        char perms[8];
        if (sscanf(line, "%llx-%llx %7s %llx", &s, &e, perms, &offset) != 4) continue;
        // The ELF header and other PT_LOAD segments occupy separate mappings.
        // There can also be an inactive file image; prefer live class slots.
        if (offset != 0 || perms[0] != 'r' || !strstr(line, "/libunity.so")) continue;
        // ELF-заголовок: arm64 (0xB7) или x86_64 (0x3E) — AST может мапить любой
        uint8_t h[20];
        if (!rd(s, h, 20)) continue;
        if (h[0] != 0x7F || h[1] != 'E' || h[2] != 'L' || h[3] != 'F' || h[4] != 2) continue;
        uint16_t mach = h[18] | (h[19] << 8);
        if (!reported) LOGI("[maps] 0x%llx-0x%llx %s mach=%u\n", s, e, perms, mach);
        if (mach == 0xB7 || mach == 0x3E) {
            const uint64_t slots[] = {TI_NJH, TI_AKE, TI_GAT};
            const uint32_t indices[] = {IDX_NJH, IDX_AKE, IDX_GAT};
            for (size_t i = 0; i < sizeof(slots) / sizeof(slots[0]); i++) {
                uint64_t slot = resolve_class(s, slots[i], indices[i]);
                if (!reported) LOGI("[class] slot_rva=0x%llx raw=0x%llx table=0x%llx resolved=0x%llx name=0x%llx\n",
                    (unsigned long long)slots[i], (unsigned long long)r64(s + slots[i]),
                    (unsigned long long)r64(s + KLASS_TABLE), (unsigned long long)slot,
                    (unsigned long long)r64(slot + CLASS_NAME));
                // Unresolved metadata tokens are 32-bit values, not classes.
                if (slot >= 0x100000000ULL && heap_ptr(slot)) {
                    uint64_t name = r64(slot + CLASS_NAME);
                    char first = 0;
                    if (heap_ptr(name) && rd(name, &first, 1) && first) {
                        best = s;
                        break;
                    }
                }
            }
            if (best) break;
        }
    }
    fclose(f);
    reported = 1;
    return best;
}

// Current game's Il2CppClass layout differs from the stock layout.
static int klass_name_is(uint64_t klass, const char* expect) {
    uint64_t np = r64(klass + CLASS_NAME);
    if (!heap_ptr(np)) return 0;
    char buf[32] = {0};
    if (!rd(np, buf, sizeof(buf) - 1)) return 0;
    return strcmp(buf, expect) == 0;
}

// ---------- скан кучи на значение ----------
typedef struct { uint64_t addr, size, prot; } MapR;
static MapR g_maps[4096];
static int g_nmaps;

static void load_maps(void) {
    g_nmaps = 0;
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/maps", g_target_pid);
    FILE* f = fopen(path, "r");
    if (!f) return;
    char line[1024];
    while (fgets(line, sizeof(line), f) && g_nmaps < 4096) {
        unsigned long long s, e;
        char perms[8];
        if (sscanf(line, "%llx-%llx %7s", &s, &e, perms) != 3) continue;
        if (perms[0] != 'r' || perms[1] != 'w') continue;   // только куча/RW
        if (e - s < 0x1000 || e - s > (512ULL << 20)) continue;
        if (strstr(line, "[stack") || strstr(line, "/dev/") || strstr(line, "/system/") ||
            strstr(line, "/vendor/") || strstr(line, "/data/app")) continue;
        g_maps[g_nmaps].addr = s;
        g_maps[g_nmaps].size = e - s;
        g_maps[g_nmaps].prot = 1;
        g_nmaps++;
    }
    fclose(f);
}

static int find_u64(uint64_t value, uint64_t* out, int max_out, int need_morph) {
    int found = 0;
    static uint64_t buf[0x40000];
    for (int m = 0; m < g_nmaps && found < max_out; m++) {
        uint64_t pos = g_maps[m].addr;
        uint64_t end = g_maps[m].addr + g_maps[m].size;
        while (pos < end && found < max_out) {
            size_t chunk = sizeof(buf);
            if (pos + chunk > end) chunk = (size_t)(end - pos);
            chunk &= ~7ULL;
            if (chunk < 16) break;
            if (sread(buf, (const void*)pos, chunk) != (ssize_t)chunk) {
                pos += chunk ? chunk : 0x1000;
                continue;
            }
            for (size_t i = 0; i + 1 < chunk / 8 && found < max_out; i++) {
                if (buf[i] != value) continue;
                uint64_t at = pos + i * 8;
                if (need_morph) {
                    // монитор-слово за klass: 0 или выровненный указатель
                    uint64_t mon = buf[i + 1];
                    if (mon != 0 && (mon & 7)) continue;
                }
                out[found++] = at;
            }
            pos += chunk;
        }
    }
    return found;
}

// ---------- дамп структуры для отладки ----------
static __attribute__((unused)) void hexdump_to(uint64_t a, int n) {
    uint8_t b[0x60];
    int got = 0;
    if (rd(a, b, n < 0x60 ? n : 0x60)) got = n < 0x60 ? n : 0x60;
    for (int i = 0; i < got; i += 16) {
        LOGI("    +%03x:", i);
        for (int j = 0; j < 16; j++) LOGI(" %02x", b[i + j]);
        LOGI("\n");
    }
}

// ---------- сеть ----------
static void net_connect(void) {
    if (g_sock >= 0) return;
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return;
    struct sockaddr_in a = {0};
    a.sin_family = AF_INET;
    a.sin_port = htons(7777);
    inet_pton(AF_INET, "10.0.2.2", &a.sin_addr);
    // небыстрое соединение — ставим таймаут
    struct timeval tv = {2, 0};
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    if (connect(s, (struct sockaddr*)&a, sizeof(a)) == 0) {
        g_sock = s;
        LOGI("[net] подключён к 10.0.2.2:7777\n");
    } else {
        close(s);
    }
}
static void net_send(void* data, size_t n) {
    if (g_sock < 0) { net_connect(); if (g_sock < 0) return; }
    size_t done = 0;
    while (done < n) {
        ssize_t sent = send(g_sock, (char*)data + done, n - done, MSG_NOSIGNAL);
        if (sent < 0 && errno == EINTR) continue;
        if (sent <= 0) { close(g_sock); g_sock = -1; return; }
        done += (size_t)sent;
    }
}

// ---------- главная логика ----------
static int g_tick;

static void diag_player(uint64_t ake, Packet* pk, NetPlayer* np) {
    (void)pk;
    memset(np, 0, sizeof(*np));
    np->self = ake;
    // NetObjectId
    uint8_t oid[8];
    if (rd(ake + MFC_NETID, oid, 8)) {
        // owner=oid[4], type=oid[5], inst=oid[6..7]
    }
    np->team = r8(ake + AKE_TEAM);
    np->local = (r8(ake + MFC_B0) != 0);
    // позиция: oeky float3[]
    uint64_t arr = r64(ake + AKE_OEKY);
    if (heap_ptr(arr)) {
        uint64_t len = r64(arr + ARR_LEN);
        if (len >= 1 && len <= 64) {
            Vec3 v = {0};
            if (rd(arr + ARR_DATA, &v, 12)) {
                if (v.x == v.x && v.y == v.y && v.z == v.z &&
                    v.x > -10000 && v.x < 10000 && v.y > -1000 && v.y < 10000 &&
                    v.z > -10000 && v.z < 10000 && (v.x || v.y || v.z)) {
                    np->x = v.x; np->y = v.y; np->z = v.z;
                }
            }
        }
    }
    // статы ylw
    uint64_t st = r64(ake + AKE_STATS);
    if (heap_ptr(st)) {
        uint16_t u[6];
        float fl = 0;
        if (rd(st + 0x10, u, 12) && rd(st + 0x20, &fl, 4)) {
            np->stats_ok = 1;
            // HP: эмпирика — float@0x20 или один из ushort; шлём всё, хост разберётся
            np->hp = u[0]; np->maxhp = (uint16_t)(fl > 0 && fl <= 10000 ? fl : 0);
            np->armor = u[1];
        }
    }
}

static int find_players(uint64_t* out_akes, int max) {
    // gat-инстансы: скан кучи на klass==gat, затем валидация цепочки
    static uint64_t cands[256];
    load_maps();
    int n = find_u64(g_klass_gat, cands, 256, 1);
    LOGI("[scan] gat-кандидатов: %d\n", n);
    for (int i = 0; i < n && max > 0; i++) {
        uint64_t gat = cands[i];
        uint64_t gzx = r64(gat + GAT_STORE);
        if (!heap_ptr(gzx)) continue;
        uint64_t gzx_class = r64(gzx);
        if (!g_klass_gzx && klass_name_is(gzx_class, "gzx")) g_klass_gzx = gzx_class;
        if (!g_klass_gzx || gzx_class != g_klass_gzx) continue;
        uint64_t yjk = r64(gzx + GZX_LIST);
        if (!heap_ptr(yjk)) continue;
        uint64_t arr = r64(yjk + YJK_ITEMS);
        if (!heap_ptr(arr)) continue;
        uint64_t len = r64(arr + ARR_LEN);
        uint32_t cnt2 = r32(yjk + YJK_COUNT);
        if (len < 1 || len > 4096) continue;
        LOGI("[scan] gat=0x%llx gzx=0x%llx yjk=0x%llx len=%llu cnt=%u\n",
             (unsigned long long)gat, (unsigned long long)gzx,
             (unsigned long long)yjk, (unsigned long long)len, cnt2);
        int picked = 0;
        for (uint64_t e = 0; e < len && picked < max; e++) {
            uint64_t obj = r64(arr + ARR_DATA + e * 8);
            if (!heap_ptr(obj)) continue;
            if (r64(obj) != g_klass_ake) continue;
            out_akes[picked++] = obj;
        }
        if (picked) return picked;
    }
    return 0;
}

static void* main_thread(void* arg) {
    (void)arg;
    g_log = getenv("SO2_AGENT_STDOUT") ? stdout : fopen("/data/local/tmp/agent.log", "w");
    LOGI("[agent] pid=%d uid=%d target=%d mode=external-reader hooks=0\n",
         getpid(), getuid(), g_target_pid);

    // ждём libunity (игра могла стартовать раньше загрузки либы)
    for (int i = 0; i < 600; i++) {
        if (kill(g_target_pid, 0) != 0 && errno == ESRCH) return NULL;
        g_unity_base = find_unity_base();
        if (g_unity_base) break;
        usleep(500 * 1000);
    }
    if (!g_unity_base) { LOGI("[agent] libunity НЕ найден\n"); return NULL; }
    LOGI("[agent] libunity base=0x%llx\n", (unsigned long long)g_unity_base);

    g_klass_ake = resolve_class(g_unity_base, TI_AKE, IDX_AKE);
    g_klass_gat = resolve_class(g_unity_base, TI_GAT, IDX_GAT);
    g_klass_gzx = 0; // No verified gzx typeinfo slot; validate the live object.
    g_klass_mfc = r64(g_unity_base + TI_MFC);
    g_klass_njh = resolve_class(g_unity_base, TI_NJH, IDX_NJH);
    g_klass_ylw = r64(g_unity_base + TI_YLW);
    g_klass_dwc = r64(g_unity_base + TI_DWC);
    LOGI("[agent] klass: ake=0x%llx gat=0x%llx gzx=0x%llx mfc=0x%llx njh=0x%llx ylw=0x%llx dwc=0x%llx\n",
         (unsigned long long)g_klass_ake, (unsigned long long)g_klass_gat,
         (unsigned long long)g_klass_gzx, (unsigned long long)g_klass_mfc,
         (unsigned long long)g_klass_njh, (unsigned long long)g_klass_ylw,
         (unsigned long long)g_klass_dwc);
    LOGI("[agent] имена: ake=%d gat=%d njh=%d\n",
         klass_name_is(g_klass_ake, "ake"), klass_name_is(g_klass_gat, "gat"),
         klass_name_is(g_klass_njh, "njh"));
    if (!klass_name_is(g_klass_gat, "gat")) {
        LOGI("[agent] class layout mismatch; refusing unvalidated heap scan\n");
        return NULL;
    }

    Packet pk;
    memset(&pk, 0, sizeof(pk));
    pk.magic = 0x50324F53;

    uint64_t akes[32];
    for (;;) {
        if (kill(g_target_pid, 0) != 0 && errno == ESRCH) {
            LOGI("[agent] target exited\n");
            break;
        }
        usleep(100 * 1000);
        int n = find_players(akes, 32);
        g_tick++;
        pk.count = n > 32 ? 32 : (uint32_t)n;
        pk.tick = g_tick;
        pk.status = 2;
        if (g_tick % 50 == 1)
            LOGI("[agent] tick=%d игроков=%d\n", g_tick, n);
        for (int i = 0; i < (int)pk.count; i++) {
            diag_player(akes[i], &pk, &pk.players[i]);
            if (g_tick % 50 == 1)
                LOGI("  ake 0x%llx team=%u loc=%u pos=(%.1f,%.1f,%.1f) hp=%u/%u\n",
                     (unsigned long long)akes[i], pk.players[i].team, pk.players[i].local,
                     pk.players[i].x, pk.players[i].y, pk.players[i].z,
                     pk.players[i].hp, pk.players[i].maxhp);
        }
        net_send(&pk, sizeof(Packet));
    }
    return NULL;
}

// найти pid главного процесса игры (самый тяжёлый из axlebolt-процессов)
static int find_game_pid(void) {
    int best = 0;
    unsigned long long best_rss = 0;
    char name[128];
    for (int p = 100; p < 99999; p += 1) {
        snprintf(name, sizeof(name), "/proc/%d/cmdline", p);
        int fd = open(name, O_RDONLY);
        if (fd < 0) continue;
        char cmd[256] = {0};
        ssize_t n = read(fd, cmd, sizeof(cmd) - 1);
        close(fd);
        if (n <= 0) continue;
        if (strstr(cmd, "com.axlebolt.standoff2") == NULL) continue;
        snprintf(name, sizeof(name), "/proc/%d/statm", p);
        fd = open(name, O_RDONLY);
        if (fd < 0) continue;
        char sm[128] = {0};
        n = read(fd, sm, sizeof(sm) - 1);
        close(fd);
        unsigned long long rss = 0, tmp;
        if (n > 0) {
            // statm: size resident shared ...
            int f = sscanf(sm, "%llu %llu", &tmp, &rss);
            (void)f;
        }
        if (rss > best_rss) { best_rss = rss; best = p; }
    }
    return best;
}

int main(int argc, char** argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    g_target_pid = argc > 1 ? atoi(argv[1]) : 0;
    if (!g_target_pid) {
        g_target_pid = find_game_pid();
    }
    if (!g_target_pid) {
        printf("игра не найдена\n");
        return 1;
    }
    printf("target pid=%d\n", g_target_pid);
    main_thread(NULL);
    return 0;
}
