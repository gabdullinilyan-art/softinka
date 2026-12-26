#define _GNU_SOURCE
#include "skin_runtime.h"
#include "skin_protocol.h"
#include "glove_protocol.h"
#include "skin_catalog_libmain.h"
#include "../assets/bundle_profile.h"
#include "../assets/model_runtime.h"
extern uintptr_t so2_model_local_actor(void);

#include <android/log.h>
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

#define SKIN_TAG "SO2Skin"
#define SKIN_TTL_MS UINT64_C(2500)
#define SKIN_DISCOVERY_INTERVAL_MS UINT64_C(200)
#define SKIN_MAX_COMPONENTS 128u
#define SKIN_VTABLE_START 0x1A0u
#define SKIN_VTABLE_SLOT(slot) (SKIN_VTABLE_START + (slot) * 16u)

/* Exact RVAs and first 16 bytes of the checked libunity.so (ELF file offset
 * equals RVA - 0x4000). The build verifier independently checks these bytes. */
typedef struct { uintptr_t rva; unsigned char bytes[16]; } skin_signature;
static const skin_signature k_skin_signatures[] = {
    { UINT64_C(0x74CA878), { 0x08, 0x10, 0x40, 0xf9, 0x68, 0x00, 0x00, 0xb4,
                              0x00, 0x09, 0x40, 0xf9, 0xc0, 0x03, 0x5f, 0xd6 } }, /* mfc.levi */
    { UINT64_C(0x98A9180), { 0xff, 0x43, 0x02, 0xd1, 0xfe, 0x2b, 0x00, 0xf9,
                              0xf8, 0x5f, 0x06, 0xa9, 0xf6, 0x57, 0x07, 0xa9 } }, /* beh.plkc */
    { UINT64_C(0x948953C), { 0x00, 0xc0, 0x00, 0x91, 0xc0, 0x03, 0x5f, 0xd6,
                              0x00, 0x3c, 0x40, 0xf9, 0xc0, 0x03, 0x5f, 0xd6 } }, /* nrk.mxmv */
    { UINT64_C(0x94A7554), { 0x00, 0x1c, 0x40, 0xf9, 0xc0, 0x03, 0x5f, 0xd6,
                              0xfe, 0x57, 0xbe, 0xa9, 0xf4, 0x4f, 0x01, 0xa9 } }, /* jgi.fblh */
    { UINT64_C(0xA028F7C), { 0xff, 0x83, 0x01, 0xd1, 0xfe, 0x6f, 0x01, 0xa9,
                              0xfa, 0x67, 0x02, 0xa9, 0xf8, 0x5f, 0x03, 0xa9 } }, /* ybt.fsne */
    { UINT64_C(0xA08D454), { 0x08, 0xa0, 0x40, 0x39, 0x48, 0x00, 0x00, 0x34,
                              0x02, 0x00, 0x00, 0x14, 0x83, 0x00, 0x00, 0x14 } }, /* oyc.plkc */
    { UINT64_C(0xA06F66C), { 0x00, 0x20, 0x43, 0x39, 0xc0, 0x03, 0x5f, 0xd6,
                              0x01, 0x0c, 0x03, 0xf8, 0x7c, 0xd9, 0x0b, 0x17 } }, /* PlayerAnimationData.get_WeaponId */
    { UINT64_C(0xA071AC0), { 0x00, 0xcc, 0x40, 0xb9, 0xc0, 0x03, 0x5f, 0xd6,
                              0xc0, 0x03, 0x5f, 0xd6, 0xc0, 0x03, 0x5f, 0xd6 } }, /* PlayerAnimationData.get_WeaponSkinId */
    { UINT64_C(0x98BFBD8), { 0xff, 0x43, 0x04, 0xd1, 0xe8, 0x63, 0x00, 0xfd,
                              0xfd, 0x7b, 0x0d, 0xa9, 0xf8, 0x5f, 0x0e, 0xa9 } }, /* gby.guhi */
    { UINT64_C(0x98BCB58), { 0xe8, 0x0f, 0x1b, 0xfc, 0xfe, 0x67, 0x01, 0xa9,
                              0xf8, 0x5f, 0x02, 0xa9, 0xf6, 0x57, 0x03, 0xa9 } }, /* gby.gaqb */
    { UINT64_C(0xA037F9C), { 0xfe, 0x57, 0xbe, 0xa9, 0xf4, 0x4f, 0x01, 0xa9,
                              0xd5, 0x2a, 0x01, 0xd0, 0xf3, 0x03, 0x01, 0x2a } }, /* oux.njtd */
    { UINT64_C(0xA027620), { 0xff, 0xc3, 0x01, 0xd1, 0xfe, 0x13, 0x00, 0xf9,
                              0xfa, 0x67, 0x03, 0xa9, 0xf8, 0x5f, 0x04, 0xa9 } }, /* ufd.qkkf */
};

#define SKIN_BEH_PLKC_RVA UINT64_C(0x98A9180)
#define SKIN_NRK_MXMV_RVA UINT64_C(0x948953C)
#define SKIN_JGI_FBLH_RVA UINT64_C(0x94A7554)
#define SKIN_YBT_FSNE_RVA UINT64_C(0xA028F7C)
#define SKIN_OYC_PLKC_RVA UINT64_C(0xA08D454)
#define SKIN_ANIM_WEAPON_ID_RVA UINT64_C(0xA06F66C)
#define SKIN_ANIM_SKIN_ID_RVA UINT64_C(0xA071AC0)
#define SKIN_GBY_GUHI_RVA UINT64_C(0x98BFBD8)
#define SKIN_GBY_GAQB_RVA UINT64_C(0x98BCB58)
#define SKIN_OUX_NJTD_RVA UINT64_C(0xA037F9C)
#define SKIN_UFD_QKKF_RVA UINT64_C(0xA027620)

/* A managed ValueTask occupies x0/x1 on AArch64. Floating arguments travel
 * independently in s0; the C signature preserves the game's original ABI. */
typedef struct { uint64_t lo, hi; } skin_value_task;
typedef skin_value_task (*skin_guhi_fn)(void *, void *, void *, float, void *, const void *);
typedef void *(*skin_fsne_fn)(void *, uint8_t, int32_t, const void *);
typedef int32_t (*skin_animation_skin_id_fn)(void *, const void *);
typedef void (*skin_gaqb_fn)(void *, void *, void *, void *, float, void *, void *, const void *);
typedef void *(*skin_njtd_fn)(void *, int32_t, const void *);
typedef struct {
    uintptr_t actor, beh, nrk, renderer, ybt, renderer_class;
    uint8_t weapon;
} skin_local;

static _Atomic uintptr_t g_selected_base;
static uintptr_t g_base; /* Main thread only. */
static int g_profile_state; /* 0 pending, 1 checked, -1 mismatch. */
static _Atomic int g_worker_started;
static _Atomic int g_connected;
static _Atomic uint64_t g_last_packet_ms;
static pthread_mutex_t g_packet_lock = PTHREAD_MUTEX_INITIALIZER;
static so2_skin_config g_pending_packet;
static uint64_t g_pending_received_ms;
static int g_packet_pending;
static so2_skin_config g_config; /* Main thread only. */
static uint64_t g_next_discovery_ms;
static _Atomic int32_t g_skin_ids[SO2_SKIN_WEAPON_COUNT];
static _Atomic uintptr_t g_local_actor, g_local_renderer, g_local_beh, g_local_nrk, g_local_ybt;
static _Atomic uintptr_t g_local_animation_owner, g_local_animation;
static _Atomic uintptr_t g_valid_knife_actor;
static _Atomic int32_t g_valid_knife_skin;
static _Atomic unsigned g_knife_content_checks;
static _Atomic int g_active;
static _Atomic uintptr_t g_original_guhi;
static _Atomic uintptr_t g_original_animation_skin_id;
static uintptr_t g_hook_class, g_hook_slot; /* Main thread only. */
static _Atomic uintptr_t g_animation_hook_class;
static uintptr_t g_animation_hook_slot; /* Main thread only. */
static _Atomic unsigned g_successes, g_fallbacks;
static _Atomic unsigned g_animation_successes;
static _Atomic uintptr_t g_runtime_base;
static _Atomic int g_read_fallback_logged;

static _Atomic int g_glove_worker_started, g_glove_connected, g_glove_active;
static _Atomic int32_t g_glove_id;
static _Atomic uint64_t g_glove_last_packet_ms;
static pthread_mutex_t g_glove_packet_lock = PTHREAD_MUTEX_INITIALIZER;
static so2_glove_config g_glove_pending_packet, g_glove_config;
static uint64_t g_glove_pending_received_ms, g_glove_next_discovery_ms;
static int g_glove_packet_pending;
static _Atomic uintptr_t g_glove_actor, g_glove_beh, g_glove_renderer;
static _Atomic uintptr_t g_glove_provider, g_glove_oux;
static _Atomic uintptr_t g_original_gaqb;
static uintptr_t g_glove_hook_class, g_glove_hook_slot; /* Main thread only. */
static _Atomic unsigned g_glove_successes, g_glove_fallbacks;

static skin_value_task skin_guhi_hook(void *self, void *original_dlz,
                                     void *video_settings, float pattern,
                                     void *lifetime, const void *method_info);
static int32_t skin_animation_skin_id_hook(void *self, const void *method_info);
static void skin_gaqb_hook(void *self, void *character_pack, void *agent_pack,
                           void *glove_pack, float pattern, void *video_settings,
                           void *lifetime, const void *method_info);

static uint64_t skin_milliseconds(void) {
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return 0;
    return (uint64_t)now.tv_sec * 1000u + (uint64_t)now.tv_nsec / 1000000u;
}

/* Prefer kernel-checked self reads; a mapped-read fallback handles emulator
 * kernels that block this syscall. No game object is retained. */
static int skin_read(uintptr_t address, void *destination, size_t length) {
    if (!address || !destination || !length || address > UINTPTR_MAX - length)
        return 0;
    struct iovec local = { destination, length };
    struct iovec remote = { (void *)address, length };
    errno = 0;
    if (process_vm_readv(getpid(), &local, 1, &remote, 1, 0) == (ssize_t)length)
        return 1;
    if (errno != ENOSYS && errno != EPERM && errno != EACCES) return 0;
    /* Some emulator kernels restrict process_vm_readv even for self. */
    if (!atomic_exchange_explicit(&g_read_fallback_logged, 1, memory_order_acq_rel))
        __android_log_print(ANDROID_LOG_WARN, SKIN_TAG,
                            "self process_vm_readv unavailable; using mapped reads");
    FILE *maps = fopen("/proc/self/maps", "re");
    if (!maps) return 0;
    char line[512], permissions[5];
    unsigned long long begin, end;
    int readable = 0;
    while (fgets(line, sizeof(line), maps)) {
        if (sscanf(line, "%llx-%llx %4s", &begin, &end, permissions) == 3 &&
            permissions[0] == 'r' && address >= begin &&
            address < end && length <= end - address) {
            readable = 1;
            break;
        }
    }
    fclose(maps);
    if (readable) memcpy(destination, (const void *)address, length);
    return readable;
}

static int skin_pointer(uintptr_t address) {
    return address >= UINT64_C(0x100000000) &&
           address < UINT64_C(0x800000000000) && !(address & 7u);
}

static int skin_method(uintptr_t object, unsigned slot, uintptr_t rva,
                       int allow_ours, uintptr_t *klass_out) {
    uintptr_t klass = 0, method = 0;
    if (!skin_pointer(object) || !skin_read(object, &klass, sizeof(klass)) ||
        !skin_pointer(klass) ||
        !skin_read(klass + SKIN_VTABLE_SLOT(slot), &method, sizeof(method)))
        return 0;
    if (klass_out) *klass_out = klass;
    return method == g_base + rva ||
           (allow_ours && slot == 13 && klass == g_hook_class &&
            method == (uintptr_t)&skin_guhi_hook) ||
           (allow_ours && slot == 14 && klass == g_glove_hook_class &&
            method == (uintptr_t)&skin_gaqb_hook);
}

/* -1 is an actual profile mismatch; 0 means Unity is not ready yet. */
static int skin_profile_check(void) {
    for (size_t i = 0; i < sizeof(ab_signatures) / sizeof(ab_signatures[0]); ++i) {
        unsigned char bytes[16];
        if (!skin_read(g_base + ab_signatures[i].rva, bytes, sizeof(bytes)) ||
            memcmp(bytes, ab_signatures[i].bytes, sizeof(bytes)) != 0) return -1;
    }
    for (size_t i = 0; i < sizeof(k_skin_signatures) / sizeof(k_skin_signatures[0]); ++i) {
        unsigned char bytes[16];
        if (!skin_read(g_base + k_skin_signatures[i].rva, bytes, sizeof(bytes)) ||
            memcmp(bytes, k_skin_signatures[i].bytes, sizeof(bytes)) != 0) return -1;
    }
    if (!((bool (*)(const void *))(g_base + AB_main_thread))(NULL)) return 0;
    typedef struct { uintptr_t klass, monitor; int32_t length; uint16_t chars[12]; } skin_string;
    uintptr_t version = (uintptr_t)((void *(*)(const void *))(g_base + AB_unity_version))(NULL);
    skin_string value;
    static const char expected[] = "6000.3.13f1";
    if (!skin_read(version, &value,
                   offsetof(skin_string, chars) + (sizeof(expected) - 1u) * 2u)) return 0;
    if (value.length != (int32_t)(sizeof(expected) - 1u)) return -1;
    for (size_t i = 0; i < sizeof(expected) - 1u; ++i)
        if (value.chars[i] != (uint16_t)expected[i]) return -1;
    return 1;
}

static int skin_page_protection(uintptr_t address, int *protection) {
    FILE *maps = fopen("/proc/self/maps", "re");
    if (!maps) return 0;
    char line[512], permissions[5];
    unsigned long long begin, end;
    int found = 0;
    while (fgets(line, sizeof(line), maps)) {
        if (sscanf(line, "%llx-%llx %4s", &begin, &end, permissions) == 3 &&
            address >= begin && address + sizeof(uintptr_t) <= end) {
            int flags = 0;
            if (permissions[0] == 'r') flags |= PROT_READ;
            if (permissions[1] == 'w') flags |= PROT_WRITE;
            if (permissions[2] == 'x') flags |= PROT_EXEC;
            *protection = flags;
            found = 1;
            break;
        }
    }
    fclose(maps);
    return found;
}

static int skin_swap_slot(uintptr_t slot, uintptr_t from, uintptr_t to) {
    int protection = 0;
    long page_size = sysconf(_SC_PAGESIZE);
    if (page_size <= 0 || (page_size & (page_size - 1)) ||
        (slot & (sizeof(uintptr_t) - 1u)) ||
        !skin_page_protection(slot, &protection) || !(protection & PROT_READ))
        return 0;
    const uintptr_t page = slot & ~((uintptr_t)page_size - 1u);
    if (mprotect((void *)page, (size_t)page_size, protection | PROT_WRITE) != 0)
        return 0;
    uintptr_t expected = from;
    int swapped = __atomic_compare_exchange_n((uintptr_t *)slot, &expected, to,
                                               false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    if (mprotect((void *)page, (size_t)page_size, protection) != 0) {
        if (swapped) {
            expected = to;
            (void)__atomic_compare_exchange_n((uintptr_t *)slot, &expected, from,
                                              false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
        }
        (void)mprotect((void *)page, (size_t)page_size, protection);
        return 0;
    }
    return swapped;
}

static int skin_catalog_has(uint8_t weapon, int32_t skin_id) {
    for (size_t i = 0; i < kSkinCatalogLibmainCount; ++i)
        if (kSkinCatalogLibmain[i].inventory_target_weapon_id == weapon &&
            kSkinCatalogLibmain[i].skin_id == skin_id) return 1;
    return 0;
}

/* The reference knife path rejects content without a mesh map and an
 * animation graph. Keep the original viewmodel when a catalog ID has no
 * corresponding, complete content in the installed game assets. */
static int skin_knife_content_valid(uintptr_t original_dlz, uintptr_t replacement_dlz,
                                    unsigned *checks_out) {
    uintptr_t old_mesh = 0, old_animation = 0, mesh = 0, animation = 0;
    uintptr_t old_mesh_class = 0, old_animation_class = 0;
    uintptr_t mesh_class = 0, animation_class = 0, map = 0, graph = 0;
    uintptr_t old_graph = 0;
    uintptr_t old_map = 0, old_map_class = 0, map_class = 0, graph_class = 0;
    if (checks_out) *checks_out = 0;
    const int complete = skin_read(original_dlz + 0x10, &old_mesh, 8) &&
           skin_read(original_dlz + 0x18, &old_animation, 8) &&
           skin_read(replacement_dlz + 0x10, &mesh, 8) &&
           skin_read(replacement_dlz + 0x18, &animation, 8) &&
           skin_pointer(old_mesh) && skin_pointer(old_animation) &&
           skin_pointer(mesh) && skin_pointer(animation) &&
           skin_read(old_mesh, &old_mesh_class, 8) &&
           skin_read(old_animation, &old_animation_class, 8) &&
           skin_read(mesh, &mesh_class, 8) &&
           skin_read(animation, &animation_class, 8) &&
           skin_pointer(mesh_class) && mesh_class == old_mesh_class &&
           skin_pointer(animation_class) && animation_class == old_animation_class &&
           skin_read(old_mesh + 0x20, &old_map, 8) && skin_pointer(old_map) &&
           skin_read(old_map, &old_map_class, 8) && skin_pointer(old_map_class) &&
           skin_read(mesh + 0x20, &map, 8) && skin_pointer(map) &&
           skin_read(map, &map_class, 8) && map_class == old_map_class &&
           skin_read(old_animation + 0x18, &old_graph, 8) &&
           skin_pointer(old_graph) &&
           skin_read(animation + 0x18, &graph, 8) && skin_pointer(graph) &&
           skin_read(graph, &graph_class, 8) && skin_pointer(graph_class);
    if (!complete) return 0;
    const unsigned checks = 1u | (map != old_map ? 2u : 0u) |
                            (graph != old_graph ? 4u : 0u);
    if (checks_out) *checks_out = checks;
    /* A named knife family needs a different mesh and animation graph from
     * the ordinary Knife. A SkinId which resolves to the same content cannot
     * produce the requested variant, even when fsne returns a valid dlz. */
    return checks == 7u;
}

static void skin_log_knife_content(int32_t skin_id, unsigned checks) {
    const unsigned count = atomic_fetch_add_explicit(&g_knife_content_checks, 1,
                                                      memory_order_relaxed) + 1u;
    if (count <= 4u || (count & (count - 1u)) == 0u)
        __android_log_print(ANDROID_LOG_INFO, SKIN_TAG,
                            "knife content skin=%d complete=%u mesh_changed=%u graph_changed=%u count=%u",
                            skin_id, !!(checks & 1u), !!(checks & 2u),
                            !!(checks & 4u), count);
}

static int skin_animation_slot(uintptr_t animation, uintptr_t *klass_out) {
    uintptr_t klass = 0, weapon_method = 0, skin_id_method = 0;
    const uintptr_t base = atomic_load_explicit(&g_runtime_base, memory_order_acquire);
    if (!base || !skin_pointer(animation) ||
        !skin_read(animation, &klass, sizeof(klass)) || !skin_pointer(klass) ||
        !skin_read(klass + SKIN_VTABLE_SLOT(55), &weapon_method,
                   sizeof(weapon_method)) ||
        weapon_method != base + SKIN_ANIM_WEAPON_ID_RVA ||
        !skin_read(klass + SKIN_VTABLE_SLOT(56), &skin_id_method,
                   sizeof(skin_id_method))) return 0;
    if (klass_out) *klass_out = klass;
    return skin_id_method == base + SKIN_ANIM_SKIN_ID_RVA ||
           (klass == atomic_load_explicit(&g_animation_hook_class, memory_order_acquire) &&
            skin_id_method == (uintptr_t)&skin_animation_skin_id_hook);
}

static int skin_animation_owner_slot(uintptr_t owner) {
    uintptr_t klass = 0, method = 0;
    const uintptr_t base = atomic_load_explicit(&g_runtime_base, memory_order_acquire);
    return base && skin_pointer(owner) &&
           skin_read(owner, &klass, sizeof(klass)) && skin_pointer(klass) &&
           skin_read(klass + SKIN_VTABLE_SLOT(9), &method, sizeof(method)) &&
           method == base + SKIN_OYC_PLKC_RVA;
}

static void skin_log_attempt(_Atomic unsigned *counter, const char *outcome,
                             unsigned weapon, int32_t skin_id) {
    const unsigned count = atomic_fetch_add_explicit(counter, 1, memory_order_relaxed) + 1u;
    if (count <= 4u || (count & (count - 1u)) == 0u)
        __android_log_print(ANDROID_LOG_INFO, SKIN_TAG,
                            "local %s count=%u weapon=%u skin=%d",
                            outcome, count, weapon, skin_id);
}

static skin_value_task skin_guhi_hook(void *self, void *original_dlz,
                                     void *video_settings, float pattern,
                                     void *lifetime, const void *method_info) {
    skin_guhi_fn original = (skin_guhi_fn)atomic_load_explicit(
        &g_original_guhi, memory_order_acquire);
    if (!original) {
        skin_value_task empty = {0, 0};
        return empty; /* Unreachable: original is published before slot replacement. */
    }
    void *selected = original_dlz;
    const uint64_t now = skin_milliseconds();
    const uint64_t received = atomic_load_explicit(&g_last_packet_ms, memory_order_acquire);
    if (atomic_load_explicit(&g_active, memory_order_acquire) &&
        atomic_load_explicit(&g_connected, memory_order_acquire) &&
        received && now >= received && now - received <= SKIN_TTL_MS &&
        (uintptr_t)self == atomic_load_explicit(&g_local_renderer, memory_order_acquire)) {
        const uintptr_t base = atomic_load_explicit(&g_runtime_base, memory_order_acquire);
        /* The model actor accessor and its map cache are main-thread only. */
        if (!base || !((bool (*)(const void *))(base + AB_main_thread))(NULL))
            return original(self, selected, video_settings, pattern, lifetime, method_info);
        const uintptr_t actor = so2_model_local_actor();
        const uintptr_t beh = atomic_load_explicit(&g_local_beh, memory_order_acquire);
        const uintptr_t nrk = atomic_load_explicit(&g_local_nrk, memory_order_acquire);
        const uintptr_t ybt = atomic_load_explicit(&g_local_ybt, memory_order_acquire);
        uintptr_t beh_actor = 0, current_nrk = 0, pdd = 0, current_renderer = 0;
        uintptr_t current_ybt = 0;
        uint8_t cached_weapon = 0;
        if (actor && actor == atomic_load_explicit(&g_local_actor, memory_order_acquire) &&
            skin_read(beh + 0x18, &beh_actor, 8) && beh_actor == actor &&
            skin_read(beh + 0x58, &current_nrk, 8) && current_nrk == nrk &&
            skin_method(nrk, 5, SKIN_NRK_MXMV_RVA, 0, NULL) &&
            skin_read(beh + 0x50, &pdd, 8) &&
            skin_method(pdd, 7, SKIN_JGI_FBLH_RVA, 0, NULL) &&
            skin_read(pdd + 0x38, &current_renderer, 8) &&
            current_renderer == (uintptr_t)self &&
            skin_method((uintptr_t)self, 13, SKIN_GBY_GUHI_RVA, 1, NULL) &&
            skin_read(beh + 0x68, &current_ybt, 8) && current_ybt == ybt &&
            skin_method(ybt, 4, SKIN_YBT_FSNE_RVA, 0, NULL) &&
            skin_read(beh + 0x40, &cached_weapon, 1) &&
            atomic_load_explicit(&g_skin_ids[cached_weapon], memory_order_acquire) > 0) {
            const int32_t skin_id = atomic_load_explicit(
                &g_skin_ids[cached_weapon], memory_order_acquire);
            if (cached_weapon == 70)
                atomic_store_explicit(&g_valid_knife_skin, 0, memory_order_release);
            if (skin_catalog_has(cached_weapon, skin_id) && original_dlz && ybt) {
                uintptr_t original_class = 0, replacement_class = 0;
                if (skin_read((uintptr_t)original_dlz, &original_class,
                              sizeof(original_class)) && skin_pointer(original_class)) {
                    void *replacement = ((skin_fsne_fn)(base + SKIN_YBT_FSNE_RVA))(
                        (void *)ybt, cached_weapon, skin_id, NULL);
                    unsigned knife_checks = 0;
                    if (replacement &&
                        skin_read((uintptr_t)replacement, &replacement_class,
                                  sizeof(replacement_class)) &&
                        replacement_class == original_class &&
                        (cached_weapon != 70 ||
                         skin_knife_content_valid((uintptr_t)original_dlz,
                                                  (uintptr_t)replacement,
                                                  &knife_checks))) {
                        selected = replacement;
                        if (cached_weapon == 70) {
                            skin_log_knife_content(skin_id, knife_checks);
                            atomic_store_explicit(&g_valid_knife_actor, actor,
                                                  memory_order_release);
                            atomic_store_explicit(&g_valid_knife_skin, skin_id,
                                                  memory_order_release);
                        }
                        skin_log_attempt(&g_successes, "skin override", cached_weapon, skin_id);
                    } else {
                        if (cached_weapon == 70)
                            skin_log_knife_content(skin_id, knife_checks);
                        skin_log_attempt(&g_fallbacks, "fallback dlz", cached_weapon, skin_id);
                    }
                }
            }
        }
    }
    return original(self, selected, video_settings, pattern, lifetime, method_info);
}

/* libmain.so+0x103220 overrides the local PlayerAnimationData SkinId getter
 * for knives. The model path alone does not update the animation graph: the
 * game's ybt.hfvs(WeaponId,SkinId) resolves dlz+0x18 independently. */
static int32_t skin_animation_skin_id_hook(void *self, const void *method_info) {
    skin_animation_skin_id_fn original = (skin_animation_skin_id_fn)
        atomic_load_explicit(&g_original_animation_skin_id, memory_order_acquire);
    if (!original) return 0; /* Published before the vtable slot is changed. */
    const uint64_t now = skin_milliseconds();
    const uint64_t received = atomic_load_explicit(&g_last_packet_ms, memory_order_acquire);
    if (!atomic_load_explicit(&g_active, memory_order_acquire) ||
        !atomic_load_explicit(&g_connected, memory_order_acquire) ||
        !received || now < received || now - received > SKIN_TTL_MS ||
        (uintptr_t)self != atomic_load_explicit(&g_local_animation, memory_order_acquire))
        return original(self, method_info);
    const uintptr_t actor = so2_model_local_actor();
    const uintptr_t owner = atomic_load_explicit(&g_local_animation_owner, memory_order_acquire);
    const uintptr_t beh = atomic_load_explicit(&g_local_beh, memory_order_acquire);
    uintptr_t owner_actor = 0, current_animation = 0, beh_actor = 0;
    uint8_t animation_weapon = 0;
    if (!actor || actor != atomic_load_explicit(&g_local_actor, memory_order_acquire) ||
        !skin_animation_owner_slot(owner) ||
        !skin_read(owner + 0x18, &owner_actor, 8) || owner_actor != actor ||
        !skin_read(owner + 0xA0, &current_animation, 8) ||
        current_animation != (uintptr_t)self ||
        !skin_animation_slot((uintptr_t)self, NULL) ||
        !skin_read(beh + 0x18, &beh_actor, 8) || beh_actor != actor ||
        !skin_read((uintptr_t)self + 0xC8, &animation_weapon, 1) ||
        animation_weapon != 70)
        return original(self, method_info);
    const int32_t selected = atomic_load_explicit(&g_skin_ids[70], memory_order_acquire);
    if (selected <= 0 || !skin_catalog_has(70, selected) ||
        selected != atomic_load_explicit(&g_valid_knife_skin, memory_order_acquire) ||
        actor != atomic_load_explicit(&g_valid_knife_actor, memory_order_acquire))
        return original(self, method_info);
    skin_log_attempt(&g_animation_successes, "knife animation override", 70, selected);
    return selected;
}

/* Category 2 of libmain's item table contains exactly these glove IDs. */
static int glove_catalog_has(int32_t id) {
    return (id >= 3000 && id <= 3028) || (id >= 3030 && id <= 3069);
}

static void glove_log_attempt(_Atomic unsigned *counter, const char *outcome,
                              int32_t id) {
    const unsigned count = atomic_fetch_add_explicit(counter, 1, memory_order_relaxed) + 1u;
    if (count <= 4u || (count & (count - 1u)) == 0u)
        __android_log_print(ANDROID_LOG_INFO, SKIN_TAG,
                            "local glove %s count=%u id=%d", outcome, count, id);
}

static void skin_gaqb_hook(void *self, void *character_pack, void *agent_pack,
                           void *glove_pack, float pattern, void *video_settings,
                           void *lifetime, const void *method_info) {
    skin_gaqb_fn original = (skin_gaqb_fn)atomic_load_explicit(
        &g_original_gaqb, memory_order_acquire);
    if (!original) return; /* The pointer is published before slot replacement. */
    void *selected = glove_pack;
    const uint64_t now = skin_milliseconds();
    const uint64_t received = atomic_load_explicit(&g_glove_last_packet_ms,
                                                    memory_order_acquire);
    if (atomic_load_explicit(&g_glove_active, memory_order_acquire) &&
        atomic_load_explicit(&g_glove_connected, memory_order_acquire) &&
        received && now >= received && now - received <= SKIN_TTL_MS &&
        (uintptr_t)self == atomic_load_explicit(&g_glove_renderer, memory_order_acquire)) {
        const uintptr_t base = atomic_load_explicit(&g_runtime_base, memory_order_acquire);
        if (base && ((bool (*)(const void *))(base + AB_main_thread))(NULL)) {
            const uintptr_t actor = so2_model_local_actor();
            const uintptr_t beh = atomic_load_explicit(&g_glove_beh, memory_order_acquire);
            const uintptr_t provider = atomic_load_explicit(&g_glove_provider, memory_order_acquire);
            const uintptr_t oux = atomic_load_explicit(&g_glove_oux, memory_order_acquire);
            uintptr_t owner = 0, pdd = 0, renderer = 0, current_provider = 0;
            uintptr_t current_oux = 0;
            const int32_t id = atomic_load_explicit(&g_glove_id, memory_order_acquire);
            if (glove_catalog_has(id) && actor &&
                actor == atomic_load_explicit(&g_glove_actor, memory_order_acquire) &&
                skin_method(beh, 9, SKIN_BEH_PLKC_RVA, 0, NULL) &&
                skin_read(beh + 0x18, &owner, 8) && owner == actor &&
                skin_read(beh + 0x50, &pdd, 8) &&
                skin_method(pdd, 7, SKIN_JGI_FBLH_RVA, 0, NULL) &&
                skin_read(pdd + 0x38, &renderer, 8) && renderer == (uintptr_t)self &&
                skin_method((uintptr_t)self, 14, SKIN_GBY_GAQB_RVA, 1, NULL) &&
                skin_read(beh + 0x98, &current_provider, 8) &&
                current_provider == provider &&
                skin_method(provider, 4, SKIN_UFD_QKKF_RVA, 0, NULL) &&
                skin_read(provider + 0x10, &current_oux, 8) && current_oux == oux &&
                skin_method(oux, 6, SKIN_OUX_NJTD_RVA, 0, NULL)) {
                void *pack = ((skin_njtd_fn)(base + SKIN_OUX_NJTD_RVA))(
                    (void *)oux, id, NULL);
                uintptr_t klass = 0;
                if (skin_pointer((uintptr_t)pack) &&
                    skin_read((uintptr_t)pack, &klass, sizeof(klass)) &&
                    skin_pointer(klass)) {
                    selected = pack;
                    glove_log_attempt(&g_glove_successes, "override", id);
                } else {
                    glove_log_attempt(&g_glove_fallbacks, "fallback pack", id);
                }
            }
        }
    }
    original(self, character_pack, agent_pack, selected, pattern,
             video_settings, lifetime, method_info);
}

static void glove_clear_gate(void) {
    atomic_store_explicit(&g_glove_active, 0, memory_order_release);
    atomic_store_explicit(&g_glove_actor, 0, memory_order_release);
    atomic_store_explicit(&g_glove_beh, 0, memory_order_release);
    atomic_store_explicit(&g_glove_renderer, 0, memory_order_release);
    atomic_store_explicit(&g_glove_provider, 0, memory_order_release);
    atomic_store_explicit(&g_glove_oux, 0, memory_order_release);
}

static void glove_rollback(void) {
    glove_clear_gate();
    if (!g_glove_hook_slot) return;
    const uintptr_t original = atomic_load_explicit(&g_original_gaqb, memory_order_acquire);
    uintptr_t current = 0;
    if (skin_read(g_glove_hook_slot, &current, sizeof(current)) &&
        current != (uintptr_t)&skin_gaqb_hook) {
        g_glove_hook_slot = g_glove_hook_class = 0;
        return;
    }
    if (original && skin_swap_slot(g_glove_hook_slot,
                                   (uintptr_t)&skin_gaqb_hook, original)) {
        __android_log_print(ANDROID_LOG_INFO, SKIN_TAG, "gby.gaqb glove hook rolled back");
        g_glove_hook_slot = g_glove_hook_class = 0;
    } else {
        __android_log_print(ANDROID_LOG_WARN, SKIN_TAG,
                            "gby.gaqb rollback pending; local glove override disabled");
    }
}

static void skin_clear_gate(void) {
    atomic_store_explicit(&g_active, 0, memory_order_release);
    atomic_store_explicit(&g_local_actor, 0, memory_order_release);
    atomic_store_explicit(&g_local_renderer, 0, memory_order_release);
    atomic_store_explicit(&g_local_beh, 0, memory_order_release);
    atomic_store_explicit(&g_local_nrk, 0, memory_order_release);
    atomic_store_explicit(&g_local_ybt, 0, memory_order_release);
    atomic_store_explicit(&g_local_animation_owner, 0, memory_order_release);
    atomic_store_explicit(&g_local_animation, 0, memory_order_release);
    atomic_store_explicit(&g_valid_knife_actor, 0, memory_order_release);
    atomic_store_explicit(&g_valid_knife_skin, 0, memory_order_release);
}

static void skin_animation_rollback(void) {
    atomic_store_explicit(&g_local_animation, 0, memory_order_release);
    atomic_store_explicit(&g_local_animation_owner, 0, memory_order_release);
    if (!g_animation_hook_slot) return;
    const uintptr_t original = atomic_load_explicit(
        &g_original_animation_skin_id, memory_order_acquire);
    uintptr_t current = 0;
    if (skin_read(g_animation_hook_slot, &current, sizeof(current)) &&
        current != (uintptr_t)&skin_animation_skin_id_hook) {
        g_animation_hook_slot = 0;
        atomic_store_explicit(&g_animation_hook_class, 0, memory_order_release);
        return;
    }
    if (original && skin_swap_slot(g_animation_hook_slot,
                                   (uintptr_t)&skin_animation_skin_id_hook,
                                   original)) {
        __android_log_print(ANDROID_LOG_INFO, SKIN_TAG,
                            "PlayerAnimationData skin getter hook rolled back");
        g_animation_hook_slot = 0;
        atomic_store_explicit(&g_animation_hook_class, 0, memory_order_release);
    } else {
        __android_log_print(ANDROID_LOG_WARN, SKIN_TAG,
                            "PlayerAnimationData rollback pending; knife animation override disabled");
    }
}

static void skin_rollback(void) {
    skin_clear_gate();
    skin_animation_rollback();
    if (!g_hook_slot) return;
    const uintptr_t original = atomic_load_explicit(&g_original_guhi, memory_order_acquire);
    uintptr_t current = 0;
    if (skin_read(g_hook_slot, &current, sizeof(current)) && current != (uintptr_t)&skin_guhi_hook) {
        g_hook_slot = g_hook_class = 0;
        return; /* Another owner already restored or replaced the slot. */
    }
    if (original && skin_swap_slot(g_hook_slot, (uintptr_t)&skin_guhi_hook, original)) {
        __android_log_print(ANDROID_LOG_INFO, SKIN_TAG, "gby.guhi hook rolled back");
        g_hook_slot = g_hook_class = 0;
    } else {
        __android_log_print(ANDROID_LOG_WARN, SKIN_TAG,
                            "gby.guhi rollback pending; local override disabled");
    }
}

/* Called after the Unity dispatcher has stopped and drained its in-flight
 * callbacks. A failed vtable restore keeps the combined rollback incomplete. */
int so2_skin_uninstall(void) {
    glove_rollback();
    skin_rollback();
    return g_hook_slot == 0 && g_animation_hook_slot == 0 &&
           g_glove_hook_slot == 0;
}

static int skin_find_local(skin_local *out) {
    const uintptr_t actor = so2_model_local_actor();
    uintptr_t wmz = 0, array = 0, klass = 0, count = 0;
    if (!skin_pointer(actor) || !skin_read(actor + 0x20, &wmz, 8) ||
        !skin_pointer(wmz) || !skin_read(wmz + 0x10, &array, 8) ||
        !skin_pointer(array) || !skin_read(array + 0x18, &count, 8) ||
        !count || count > SKIN_MAX_COMPONENTS) return 0;
    for (uintptr_t index = 0; index < count; ++index) {
        uintptr_t beh = 0, owner = 0, nrk = 0, pdd = 0, renderer = 0, ybt = 0;
        uint8_t cached = 0;
        if (!skin_read(array + 0x20 + index * 8u, &beh, 8) ||
            !skin_method(beh, 9, SKIN_BEH_PLKC_RVA, 0, NULL) ||
            !skin_read(beh + 0x18, &owner, 8) || owner != actor ||
            !skin_read(beh + 0x58, &nrk, 8) ||
            !skin_method(nrk, 5, SKIN_NRK_MXMV_RVA, 0, NULL) ||
            !skin_read(beh + 0x50, &pdd, 8) ||
            !skin_method(pdd, 7, SKIN_JGI_FBLH_RVA, 0, NULL) ||
            !skin_read(pdd + 0x38, &renderer, 8) ||
            !skin_method(renderer, 13, SKIN_GBY_GUHI_RVA, 1, &klass) ||
            !skin_read(beh + 0x68, &ybt, 8) ||
            !skin_method(ybt, 4, SKIN_YBT_FSNE_RVA, 0, NULL) ||
            !skin_read(beh + 0x40, &cached, 1))
            continue;
        *out = (skin_local){actor, beh, nrk, renderer, ybt, klass, cached};
        return 1;
    }
    return 0;
}

static int skin_find_animation(uintptr_t actor, uintptr_t *owner_out,
                               uintptr_t *animation_out, uintptr_t *class_out) {
    uintptr_t wmz = 0, array = 0, count = 0;
    if (!skin_pointer(actor) || !skin_read(actor + 0x20, &wmz, 8) ||
        !skin_pointer(wmz) || !skin_read(wmz + 0x10, &array, 8) ||
        !skin_pointer(array) || !skin_read(array + 0x18, &count, 8) ||
        !count || count > SKIN_MAX_COMPONENTS) return 0;
    for (uintptr_t index = 0; index < count; ++index) {
        uintptr_t owner = 0, actual_actor = 0, animation = 0, klass = 0;
        uintptr_t provider = 0;
        if (!skin_read(array + 0x20 + index * 8u, &owner, 8) ||
            !skin_animation_owner_slot(owner) ||
            !skin_read(owner + 0x18, &actual_actor, 8) || actual_actor != actor ||
            !skin_read(owner + 0xA0, &animation, 8) ||
            !skin_animation_slot(animation, &klass) ||
            !skin_read(animation + 0xD0, &provider, 8) ||
            !skin_pointer(provider)) continue;
        *owner_out = owner;
        *animation_out = animation;
        *class_out = klass;
        return 1;
    }
    return 0;
}

int so2_skin_local_knife_view(so2_knife_view *out) {
    if (!out || !g_base || g_profile_state != 1 ||
        !((bool (*)(const void *))(g_base + AB_main_thread))(NULL)) return 0;
    memset(out, 0, sizeof(*out));
    skin_local local;
    uintptr_t animation_owner = 0, animation = 0, animation_class = 0;
    uintptr_t viewmodel = 0, native = 0;
    uint8_t animation_weapon = 0, first_person = 0, alternative = 0;
    int32_t state = -1, attack = 0;
    float current_time = 0.f, state_enter_time = 0.f;
    if (!skin_find_local(&local) || local.weapon != 70 ||
        !skin_find_animation(local.actor, &animation_owner, &animation,
                             &animation_class) ||
        !skin_read(local.renderer + 0x20, &viewmodel, sizeof(viewmodel)) ||
        !skin_pointer(viewmodel) ||
        !skin_read(viewmodel + 0x10, &native, sizeof(native)) || !native ||
        !skin_read(animation + 0xC8, &animation_weapon, 1) ||
        animation_weapon != 70 ||
        !skin_read(animation + 0x9C, &first_person, 1) || first_person != 1 ||
        !skin_read(animation + 0x70, &state, sizeof(state)) ||
        !skin_read(animation + 0xD8, &attack, sizeof(attack)) ||
        !skin_read(animation + 0xE8, &alternative, 1) ||
        !skin_read(animation + 0x6C, &current_time, sizeof(current_time)) ||
        !skin_read(animation + 0x74, &state_enter_time, sizeof(state_enter_time)) ||
        state < 0 || state > 5 || !isfinite(current_time) ||
        !isfinite(state_enter_time)) return 0;
    *out = (so2_knife_view){
        local.actor, viewmodel, local.renderer, animation,
        local.weapon, first_person, alternative, state, attack,
        current_time, state_enter_time
    };
    return 1;
}

static int glove_find_local(skin_local *local, uintptr_t *provider_out,
                            uintptr_t *oux_out) {
    uintptr_t provider = 0, oux = 0;
    if (!skin_find_local(local) ||
        !skin_method(local->renderer, 14, SKIN_GBY_GAQB_RVA, 1, NULL) ||
        !skin_read(local->beh + 0x98, &provider, 8) ||
        !skin_method(provider, 4, SKIN_UFD_QKKF_RVA, 0, NULL) ||
        !skin_read(provider + 0x10, &oux, 8) ||
        !skin_method(oux, 6, SKIN_OUX_NJTD_RVA, 0, NULL)) return 0;
    *provider_out = provider;
    *oux_out = oux;
    return 1;
}

static int skin_packet_valid(const so2_skin_config *packet, uint32_t previous) {
    if (packet->magic != SO2_SKIN_MAGIC ||
        packet->version != SO2_SKIN_VERSION ||
        packet->size != sizeof(*packet) ||
        packet->guest_pid != (uint32_t)getpid() ||
        !packet->sequence || (previous &&
        (int32_t)(packet->sequence - previous) <= 0) ||
        packet->enabled > 1 || packet->reserved[0] ||
        packet->reserved[1] || packet->reserved[2]) return 0;
    for (size_t i = 0; i < SO2_SKIN_WEAPON_COUNT; ++i)
        if (packet->skin_ids[i] < SO2_SKIN_UNSET) return 0;
    return 1;
}

static void *skin_worker(void *unused) {
    (void)unused;
    const char *host = getenv("SO2_SKIN_HOST");
    if (!host || !*host) host = getenv("SO2_SILENT_HOST");
    if (!host || !*host) host = "10.0.2.2";
    struct in_addr host_address;
    if (inet_pton(AF_INET, host, &host_address) != 1) {
        __android_log_print(ANDROID_LOG_ERROR, SKIN_TAG, "invalid host %s", host);
        atomic_store(&g_worker_started, 0);
        return NULL;
    }
    for (;;) {
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) { usleep(250000); continue; }
        struct sockaddr_in address = {0};
        address.sin_family = AF_INET;
        address.sin_addr = host_address;
        address.sin_port = htons(SO2_SKIN_PORT);
        if (connect(fd, (struct sockaddr *)&address, sizeof(address)) != 0) {
            close(fd);
            usleep(250000);
            continue;
        }
        pthread_mutex_lock(&g_packet_lock);
        g_packet_pending = 0;
        atomic_store_explicit(&g_last_packet_ms, 0, memory_order_release);
        pthread_mutex_unlock(&g_packet_lock);
        atomic_store_explicit(&g_connected, 1, memory_order_release);
        __android_log_print(ANDROID_LOG_INFO, SKIN_TAG,
                            "config connected port=%d", SO2_SKIN_PORT);
        uint32_t previous = 0;
        so2_skin_config last_accepted;
        int have_last_accepted = 0;
        so2_skin_config incoming;
        size_t have = 0;
        for (;;) {
            struct pollfd item = { fd, POLLIN, 0 };
            int ready = poll(&item, 1, 250);
            if (ready < 0) { if (errno == EINTR) continue; break; }
            if (!ready) continue;
            if (item.revents & (POLLERR | POLLHUP | POLLNVAL)) break;
            if (!(item.revents & POLLIN)) continue;
            ssize_t received = recv(fd, (unsigned char *)&incoming + have,
                                    sizeof(incoming) - have, MSG_DONTWAIT);
            if (received < 0 && (errno == EINTR || errno == EAGAIN ||
                                 errno == EWOULDBLOCK)) continue;
            if (received <= 0) break;
            have += (size_t)received;
            if (have != sizeof(incoming)) continue;
            have = 0;
            if (!skin_packet_valid(&incoming, previous)) {
                __android_log_print(ANDROID_LOG_WARN, SKIN_TAG,
                                    "invalid skin snapshot; disconnecting");
                break;
            }
            if (!have_last_accepted ||
                incoming.enabled != last_accepted.enabled ||
                memcmp(incoming.skin_ids, last_accepted.skin_ids,
                       sizeof(incoming.skin_ids)) != 0)
                atomic_store_explicit(&g_active, 0, memory_order_release);
            previous = incoming.sequence;
            last_accepted = incoming;
            have_last_accepted = 1;
            pthread_mutex_lock(&g_packet_lock);
            g_pending_packet = incoming;
            g_pending_received_ms = skin_milliseconds();
            g_packet_pending = 1;
            pthread_mutex_unlock(&g_packet_lock);
        }
        close(fd);
        atomic_store_explicit(&g_connected, 0, memory_order_release);
        atomic_store_explicit(&g_active, 0, memory_order_release);
        pthread_mutex_lock(&g_packet_lock);
        g_packet_pending = 0;
        atomic_store_explicit(&g_last_packet_ms, 0, memory_order_release);
        pthread_mutex_unlock(&g_packet_lock);
        usleep(250000);
    }
}

static int glove_packet_valid(const so2_glove_config *packet, uint32_t previous) {
    return packet->magic == SO2_GLOVE_MAGIC &&
           packet->version == SO2_GLOVE_VERSION &&
           packet->size == sizeof(*packet) &&
           packet->guest_pid == (uint32_t)getpid() &&
           packet->sequence &&
           (!previous || (int32_t)(packet->sequence - previous) > 0) &&
           packet->enabled <= 1 &&
           !packet->reserved[0] && !packet->reserved[1] && !packet->reserved[2] &&
           (packet->glove_id == SO2_GLOVE_UNSET || packet->glove_id == 0 ||
            glove_catalog_has(packet->glove_id));
}

static void *glove_worker(void *unused) {
    (void)unused;
    const char *host = getenv("SO2_GLOVE_HOST");
    if (!host || !*host) host = getenv("SO2_SKIN_HOST");
    if (!host || !*host) host = getenv("SO2_SILENT_HOST");
    if (!host || !*host) host = "10.0.2.2";
    struct in_addr host_address;
    if (inet_pton(AF_INET, host, &host_address) != 1) {
        __android_log_print(ANDROID_LOG_ERROR, SKIN_TAG, "invalid glove host %s", host);
        atomic_store(&g_glove_worker_started, 0);
        return NULL;
    }
    for (;;) {
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) { usleep(250000); continue; }
        struct sockaddr_in address = {0};
        address.sin_family = AF_INET;
        address.sin_addr = host_address;
        address.sin_port = htons(SO2_GLOVE_PORT);
        if (connect(fd, (struct sockaddr *)&address, sizeof(address)) != 0) {
            close(fd);
            usleep(250000);
            continue;
        }
        pthread_mutex_lock(&g_glove_packet_lock);
        g_glove_packet_pending = 0;
        atomic_store_explicit(&g_glove_last_packet_ms, 0, memory_order_release);
        pthread_mutex_unlock(&g_glove_packet_lock);
        atomic_store_explicit(&g_glove_connected, 1, memory_order_release);
        __android_log_print(ANDROID_LOG_INFO, SKIN_TAG,
                            "glove config connected port=%d", SO2_GLOVE_PORT);
        uint32_t previous = 0;
        so2_glove_config last_accepted;
        int have_last_accepted = 0;
        so2_glove_config incoming;
        size_t have = 0;
        for (;;) {
            struct pollfd item = { fd, POLLIN, 0 };
            int ready = poll(&item, 1, 250);
            if (ready < 0) { if (errno == EINTR) continue; break; }
            if (!ready) continue;
            if (item.revents & (POLLERR | POLLHUP | POLLNVAL)) break;
            if (!(item.revents & POLLIN)) continue;
            ssize_t received = recv(fd, (unsigned char *)&incoming + have,
                                    sizeof(incoming) - have, MSG_DONTWAIT);
            if (received < 0 && (errno == EINTR || errno == EAGAIN ||
                                 errno == EWOULDBLOCK)) continue;
            if (received <= 0) break;
            have += (size_t)received;
            if (have != sizeof(incoming)) continue;
            have = 0;
            if (!glove_packet_valid(&incoming, previous)) {
                __android_log_print(ANDROID_LOG_WARN, SKIN_TAG,
                                    "invalid glove snapshot; disconnecting");
                break;
            }
            if (!have_last_accepted || incoming.enabled != last_accepted.enabled ||
                incoming.glove_id != last_accepted.glove_id)
                atomic_store_explicit(&g_glove_active, 0, memory_order_release);
            previous = incoming.sequence;
            last_accepted = incoming;
            have_last_accepted = 1;
            pthread_mutex_lock(&g_glove_packet_lock);
            g_glove_pending_packet = incoming;
            g_glove_pending_received_ms = skin_milliseconds();
            g_glove_packet_pending = 1;
            pthread_mutex_unlock(&g_glove_packet_lock);
        }
        close(fd);
        atomic_store_explicit(&g_glove_connected, 0, memory_order_release);
        atomic_store_explicit(&g_glove_active, 0, memory_order_release);
        pthread_mutex_lock(&g_glove_packet_lock);
        g_glove_packet_pending = 0;
        atomic_store_explicit(&g_glove_last_packet_ms, 0, memory_order_release);
        pthread_mutex_unlock(&g_glove_packet_lock);
        usleep(250000);
    }
}

static void glove_game_tick(void) {
    pthread_mutex_lock(&g_glove_packet_lock);
    if (g_glove_packet_pending) {
        g_glove_config = g_glove_pending_packet;
        g_glove_packet_pending = 0;
        atomic_store_explicit(&g_glove_id, g_glove_config.glove_id,
                              memory_order_release);
        atomic_store_explicit(&g_glove_last_packet_ms, g_glove_pending_received_ms,
                              memory_order_release);
    }
    pthread_mutex_unlock(&g_glove_packet_lock);
    const uint64_t now = skin_milliseconds();
    const uint64_t received = atomic_load_explicit(&g_glove_last_packet_ms,
                                                    memory_order_acquire);
    if (!g_glove_config.enabled || !glove_catalog_has(g_glove_config.glove_id) ||
        !atomic_load_explicit(&g_glove_connected, memory_order_acquire) ||
        !received || now < received || now - received > SKIN_TTL_MS) {
        glove_rollback();
        return;
    }
    if (now < g_glove_next_discovery_ms) return;
    g_glove_next_discovery_ms = now + SKIN_DISCOVERY_INTERVAL_MS;
    skin_local local;
    uintptr_t provider = 0, oux = 0;
    if (!glove_find_local(&local, &provider, &oux)) {
        glove_rollback();
        return;
    }
    if (g_glove_hook_class && g_glove_hook_class != local.renderer_class)
        glove_rollback();
    if (g_glove_hook_slot) {
        uintptr_t current = 0;
        if (!skin_read(g_glove_hook_slot, &current, sizeof(current)) ||
            current != (uintptr_t)&skin_gaqb_hook) {
            glove_rollback();
            return;
        }
    }
    if (!g_glove_hook_slot) {
        const uintptr_t slot = local.renderer_class + SKIN_VTABLE_SLOT(14);
        atomic_store_explicit(&g_original_gaqb, g_base + SKIN_GBY_GAQB_RVA,
                              memory_order_release);
        if (!skin_swap_slot(slot, g_base + SKIN_GBY_GAQB_RVA,
                            (uintptr_t)&skin_gaqb_hook)) return;
        g_glove_hook_class = local.renderer_class;
        g_glove_hook_slot = slot;
        __android_log_print(ANDROID_LOG_INFO, SKIN_TAG,
                            "local gby.gaqb glove hook installed id=%d",
                            g_glove_config.glove_id);
    }
    atomic_store_explicit(&g_glove_beh, local.beh, memory_order_release);
    atomic_store_explicit(&g_glove_provider, provider, memory_order_release);
    atomic_store_explicit(&g_glove_oux, oux, memory_order_release);
    atomic_store_explicit(&g_glove_actor, local.actor, memory_order_release);
    atomic_store_explicit(&g_glove_renderer, local.renderer, memory_order_release);
    atomic_store_explicit(&g_glove_active, 1, memory_order_release);
}

void so2_skin_set_unity_base(uintptr_t address) {
    atomic_store_explicit(&g_selected_base, address, memory_order_release);
}

void so2_skin_start(void) {
    pthread_t worker;
    if (!atomic_exchange_explicit(&g_worker_started, 1, memory_order_acq_rel)) {
        if (pthread_create(&worker, NULL, skin_worker, NULL) == 0)
            pthread_detach(worker);
        else atomic_store_explicit(&g_worker_started, 0, memory_order_release);
    }
    if (!atomic_exchange_explicit(&g_glove_worker_started, 1, memory_order_acq_rel)) {
        if (pthread_create(&worker, NULL, glove_worker, NULL) == 0)
            pthread_detach(worker);
        else atomic_store_explicit(&g_glove_worker_started, 0, memory_order_release);
    }
}

void so2_skin_game_tick(void) {
    const uintptr_t selected = atomic_load_explicit(&g_selected_base, memory_order_acquire);
    if (selected != g_base) {
        glove_rollback();
        skin_rollback();
        g_base = selected;
        atomic_store_explicit(&g_runtime_base, selected, memory_order_release);
        g_profile_state = 0;
    }
    if (!g_base) return;
    if (!g_profile_state) {
        g_profile_state = skin_profile_check();
        if (g_profile_state)
            __android_log_print(g_profile_state > 0 ? ANDROID_LOG_INFO : ANDROID_LOG_ERROR,
                                SKIN_TAG, "libunity skin profile %s pid=%ld",
                                g_profile_state > 0 ? "matched" : "mismatch",
                                (long)getpid());
    }
    if (!g_profile_state) return;
    if (g_profile_state < 0) { glove_rollback(); skin_rollback(); return; }
    glove_game_tick();
    pthread_mutex_lock(&g_packet_lock);
    if (g_packet_pending) {
        g_config = g_pending_packet;
        g_packet_pending = 0;
        for (size_t i = 0; i < SO2_SKIN_WEAPON_COUNT; ++i)
            atomic_store_explicit(&g_skin_ids[i], g_config.skin_ids[i],
                                  memory_order_release);
        atomic_store_explicit(&g_last_packet_ms, g_pending_received_ms,
                              memory_order_release);
    }
    pthread_mutex_unlock(&g_packet_lock);
    const uint64_t now = skin_milliseconds();
    const uint64_t received = atomic_load_explicit(&g_last_packet_ms, memory_order_acquire);
    if (!g_config.enabled || !atomic_load_explicit(&g_connected, memory_order_acquire) ||
        !received || now < received || now - received > SKIN_TTL_MS) {
        skin_rollback();
        return;
    }
    if (now < g_next_discovery_ms) return;
    g_next_discovery_ms = now + SKIN_DISCOVERY_INTERVAL_MS;
    skin_local local;
    if (!skin_find_local(&local)) { skin_rollback(); return; }
    if (g_hook_class && g_hook_class != local.renderer_class) skin_rollback();
    if (g_hook_slot) {
        uintptr_t current = 0;
        if (!skin_read(g_hook_slot, &current, sizeof(current)) ||
            current != (uintptr_t)&skin_guhi_hook) {
            skin_rollback();
            return;
        }
    }
    if (!g_hook_slot) {
        const uintptr_t slot = local.renderer_class + SKIN_VTABLE_SLOT(13);
        atomic_store_explicit(&g_original_guhi, g_base + SKIN_GBY_GUHI_RVA,
                              memory_order_release);
        if (!skin_swap_slot(slot, g_base + SKIN_GBY_GUHI_RVA,
                            (uintptr_t)&skin_guhi_hook)) return;
        g_hook_class = local.renderer_class;
        g_hook_slot = slot;
        __android_log_print(ANDROID_LOG_INFO, SKIN_TAG,
                            "local gby.guhi vtable hook installed weapon=%u", local.weapon);
    }
    atomic_store_explicit(&g_local_beh, local.beh, memory_order_release);
    atomic_store_explicit(&g_local_nrk, local.nrk, memory_order_release);
    atomic_store_explicit(&g_local_ybt, local.ybt, memory_order_release);
    atomic_store_explicit(&g_local_actor, local.actor, memory_order_release);
    atomic_store_explicit(&g_local_renderer, local.renderer, memory_order_release);
    uintptr_t animation_owner = 0, animation = 0, animation_class = 0;
    if (skin_find_animation(local.actor, &animation_owner,
                            &animation, &animation_class)) {
        if (atomic_load_explicit(&g_animation_hook_class, memory_order_acquire) &&
            atomic_load_explicit(&g_animation_hook_class, memory_order_acquire) != animation_class)
            skin_animation_rollback();
        if (g_animation_hook_slot) {
            uintptr_t current = 0;
            if (!skin_read(g_animation_hook_slot, &current, sizeof(current)) ||
                current != (uintptr_t)&skin_animation_skin_id_hook)
                skin_animation_rollback();
        }
        if (!g_animation_hook_slot) {
            const uintptr_t slot = animation_class + SKIN_VTABLE_SLOT(56);
            atomic_store_explicit(&g_original_animation_skin_id,
                                  g_base + SKIN_ANIM_SKIN_ID_RVA,
                                  memory_order_release);
            if (skin_swap_slot(slot, g_base + SKIN_ANIM_SKIN_ID_RVA,
                               (uintptr_t)&skin_animation_skin_id_hook)) {
                atomic_store_explicit(&g_animation_hook_class, animation_class,
                                      memory_order_release);
                g_animation_hook_slot = slot;
                __android_log_print(ANDROID_LOG_INFO, SKIN_TAG,
                                    "local PlayerAnimationData skin getter hook installed");
            }
        }
        if (g_animation_hook_slot &&
            atomic_load_explicit(&g_animation_hook_class, memory_order_acquire) == animation_class) {
            atomic_store_explicit(&g_local_animation_owner, animation_owner,
                                  memory_order_release);
            atomic_store_explicit(&g_local_animation, animation,
                                  memory_order_release);
        }
    } else {
        skin_animation_rollback();
    }
    atomic_store_explicit(&g_active, 1, memory_order_release);
}
