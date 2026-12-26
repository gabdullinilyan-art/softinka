#define _GNU_SOURCE
#include "anti_wall_runtime.h"
#include "../visibility/visibility_runtime.h"
#include "../assets/bundle_profile.h"
#include "../silent/adrp_literal.h"

#include <android/log.h>
#include <math.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define AW_TAG "SO2AntiWall"
#define AW_VRSG_RVA UINT64_C(0x973A818)
#define AW_CASTER_CTOR_RVA UINT64_C(0x9737F00)
#define AW_CASTER_CAST_RVA UINT64_C(0x972A534)
#define AW_CONFIG_COST_RVA UINT64_C(0x972A454)
#define AW_GCHANDLE_ALLOC_RVA UINT64_C(0x651292C)
#define AW_GCHANDLE_FREE_RVA UINT64_C(0x6507D0C)
#define AW_GET_ENTITY_ID_RVA UINT64_C(0x67F0658)
#define AW_NRK_METHOD_RVA UINT64_C(0x948953C)
#define AW_QJF_METHOD_RVA UINT64_C(0x972C4B0)
#define AW_GUN_DAMAGE_METHOD_RVA UINT64_C(0x972EF30)
#define AW_GUN_BULLETS_METHOD_RVA UINT64_C(0x972F9F8)
#define AW_CONFIG_INSTALL_RVA UINT64_C(0x9731920)
#define AW_LTC_METHOD_RVA UINT64_C(0x949C9D4)
#define AW_KKN_METHOD_RVA UINT64_C(0x97321E0)
#define AW_JXY_ACCEPT_RVA UINT64_C(0x973A798)
#define AW_ENS_ACCEPT_RVA UINT64_C(0x973B264)
#define AW_ENS_VRSG_RVA UINT64_C(0x9734674)
#define AW_OVP_ACCEPT_RVA UINT64_C(0x9737728)
#define AW_OVP_VRSG_RVA UINT64_C(0x973900C)
#define AW_MAX_CASTS 12u
#define AW_MAX_PROBE_NS UINT64_C(2000000)
#define AW_PROOF_TTL_NS UINT64_C(75000000)
#define AW_POSITIVE_SLOTS 32u

extern uintptr_t so2_model_local_actor_in_ranges(const so2_memory_ranges *);
extern uint32_t so2_model_local_owner(void);

typedef struct { float x, y, z; } aw_vec3;
typedef struct { aw_vec3 origin, direction; } aw_ray;
typedef struct {
    aw_vec3 point, normal;
    uint32_t face_id;
    float distance;
    float uv[2];
    int32_t collider_entity;
} aw_hit;
typedef struct {
    void *configuration;
    aw_ray source_ray;
    float source_distance;
    int32_t stage;
    aw_ray working_ray;
    float working_distance;
    aw_hit initial_hit;
} aw_caster;
typedef struct {
    uint8_t surface;
    uint8_t padding[3];
    aw_hit hit;
    uint8_t was_hit;
    uint8_t padding2[3];
    int32_t stage;
    float thickness;
} aw_cast_result;
_Static_assert(sizeof(aw_ray) == 24, "Ray ABI");
_Static_assert(sizeof(aw_hit) == 44, "RaycastHit ABI");
_Static_assert(offsetof(aw_hit, collider_entity) == 0x28,
               "RaycastHit EntityId ABI");
_Static_assert(sizeof(aw_caster) == 0x70, "SurfaceCaster ABI");
_Static_assert(offsetof(aw_cast_result, hit.collider_entity) == 0x2C,
               "CastResult collider EntityId ABI");
_Static_assert(sizeof(aw_cast_result) == 0x3C, "CastResult ABI");

typedef void (*aw_vrsg_fn)(void *, void *, const void *);
typedef uintptr_t (*aw_gc_alloc_fn)(void *, const void *);
typedef void (*aw_gc_free_fn)(uintptr_t *, const void *);
typedef void (*aw_ctor_fn)(aw_caster *, const aw_ray *, float, void *,
                           const void *);
typedef aw_cast_result (*aw_cast_fn)(aw_caster *, int, const void *);
typedef float (*aw_cost_fn)(void *, uint8_t, float, const void *);
typedef int32_t (*aw_entity_fn)(void *, const void *);
typedef bool (*aw_accept_fn)(void *, void *, const void *);

/* Exact first 16 bytes from the installed ARM64 libunity build. */
static const uint8_t k_vrsg[16] = {
    0xfd,0x7b,0xba,0xa9,0xfc,0x6f,0x01,0xa9,
    0xfa,0x67,0x02,0xa9,0xf8,0x5f,0x03,0xa9
};
static const uint8_t k_ctor[16] = {
    0xff,0x03,0x01,0xd1,0xe8,0x13,0x00,0xfd,
    0xfe,0x17,0x00,0xf9,0xf4,0x4f,0x03,0xa9
};
static const uint8_t k_cast[16] = {
    0xff,0xc3,0x03,0xd1,0xe8,0x5b,0x00,0xfd,
    0xfe,0x5f,0x0c,0xa9,0xf6,0x57,0x0d,0xa9
};
static const uint8_t k_cost[16] = {
    0xe8,0x0f,0x1d,0xfc,0xfe,0x57,0x01,0xa9,
    0xf4,0x4f,0x02,0xa9,0x08,0x40,0x20,0x1e
};
static const uint8_t k_gc_alloc[16] = {
    0xe1,0x03,0x1f,0xaa,0x42,0x00,0x80,0x52,
    0x89,0x19,0x17,0x15,0xfe,0x4f,0xbf,0xa9
};
static const uint8_t k_gc_free[16] = {
    0xfe,0x4f,0xbf,0xa9,0x13,0x00,0x40,0xf9,
    0x53,0x01,0x00,0xb4,0xe1,0x03,0x1f,0xaa
};
static const uint8_t k_entity[16] = {
    0xfe,0x0f,0x1e,0xf8,0xf4,0x4f,0x01,0xa9,
    0x34,0xec,0x02,0xd0,0xf3,0x03,0x00,0xaa
};
static const uint8_t k_ltc[16] = {
    0xfe,0x0f,0x1c,0xf8,0xf8,0x5f,0x01,0xa9,
    0xf6,0x57,0x02,0xa9,0xf4,0x4f,0x03,0xa9
};
static const uint8_t k_kkn[16] = {
    0xfe,0x0f,0x1d,0xf8,0xf6,0x57,0x01,0xa9,
    0xf4,0x4f,0x02,0xa9,0xd5,0x72,0x01,0xd0
};
static const uint8_t k_jxy_accept[16] = {
    0xfe,0x57,0xbe,0xa9,0xf4,0x4f,0x01,0xa9,
    0x94,0x72,0x01,0xd0,0xf5,0x38,0x01,0x90
};
static const uint8_t k_ens_accept[16] = {
    0xfe,0x0f,0x1e,0xf8,0xf4,0x4f,0x01,0xa9,
    0x94,0x72,0x01,0xb0,0xf3,0x03,0x01,0xaa
};
static const uint8_t k_ovp_accept[16] = {
    0xfe,0x57,0xbe,0xa9,0xf4,0x4f,0x01,0xa9,
    0xb4,0x72,0x01,0xb0,0xf5,0x38,0x01,0x90
};

static uintptr_t g_base; /* Unity main thread only. */
static int g_profile;     /* 0 unbound, 1 hooked, -1 mismatched. */
static _Atomic uintptr_t g_original;
static uintptr_t g_handle; /* Strong GCHandle retains jxy and its config. */
static uintptr_t g_handler;
static uintptr_t g_configuration;
static uintptr_t g_actor;
static uint64_t g_actor_netid;
static uintptr_t g_weapon;
static uint16_t g_instance;
static uint8_t g_owner;
static uint8_t g_weapon_id;
static int g_mask;
static _Atomic unsigned g_captures;
typedef struct {
    so2_anti_wall_input input;
    uint64_t created_ns;
} aw_positive_proof;
/* Two candidates can be proved per request. At a 16 ms host interval, 32
 * receipts span far more than the 75 ms shot window without retaining any
 * verdict as authoritative: the actual shot is still ray-cast again. */
static aw_positive_proof g_positive[AW_POSITIVE_SLOTS]; /* Unity main thread only. */
static unsigned g_next_positive;
static int g_cache_writes = 1;

static uint64_t aw_nanoseconds(void) {
    struct timespec stamp;
    if (clock_gettime(CLOCK_MONOTONIC, &stamp)) return 0;
    return (uint64_t)stamp.tv_sec * UINT64_C(1000000000) +
           (uint64_t)stamp.tv_nsec;
}

static int aw_address(uintptr_t address) {
    return address >= UINT64_C(0x100000000) &&
           address < UINT64_C(0x0000800000000000) &&
           !(address & 7u);
}

static int aw_read(const so2_memory_ranges *maps, uintptr_t address,
                   void *out, size_t size) {
    if (!maps || !so2_memory_ranges_contains(maps, address, size)) return 0;
    memcpy(out, (const void *)address, size);
    return 1;
}

static int aw_pointer(const so2_memory_ranges *maps, uintptr_t address,
                      uintptr_t *out) {
    return aw_address(address) &&
           aw_read(maps, address, out, sizeof(*out)) && aw_address(*out);
}

static int aw_named(const so2_memory_ranges *maps, uintptr_t object,
                    const char *expected) {
    uintptr_t klass = 0, name = 0;
    const size_t len = strlen(expected) + 1u;
    return len <= 64u && aw_pointer(maps, object, &klass) &&
           aw_read(maps, klass + 0x198, &name, sizeof(name)) &&
           name >= UINT64_C(0x100000000) &&
           name < UINT64_C(0x0000800000000000) &&
           so2_memory_ranges_contains(maps, name, len) &&
           memcmp((const void *)name, expected, len) == 0;
}

static int aw_method(const so2_memory_ranges *maps, uintptr_t object,
                     uintptr_t slot, uintptr_t rva) {
    uintptr_t klass = 0, method = 0;
    return aw_pointer(maps, object, &klass) &&
           aw_read(maps, klass + slot, &method, sizeof(method)) &&
           method == g_base + rva;
}

static int aw_signature(const so2_memory_ranges *maps, uintptr_t rva,
                        const uint8_t bytes[16]) {
    return so2_memory_ranges_contains(maps, g_base + rva, 16) &&
           memcmp((const void *)(g_base + rva), bytes, 16) == 0;
}

static void aw_clear_capture(void) {
    if (g_handle && g_base)
        ((aw_gc_free_fn)(g_base + AW_GCHANDLE_FREE_RVA))(&g_handle, NULL);
    g_handle = 0;
    g_handler = 0;
    g_configuration = 0;
    g_actor = 0;
    g_actor_netid = 0;
    g_weapon = 0;
    g_instance = 0;
    g_owner = 0;
    g_weapon_id = 0;
    g_mask = 0;
}

static void aw_commit_capture(uintptr_t handler, uintptr_t config,
                              uintptr_t actor, uint64_t netid,
                              uintptr_t weapon, uint16_t instance,
                              uint8_t owner, uint8_t weapon_id,
                              int32_t mask, const char *source) {
    if (g_handler == handler && g_actor == actor && g_weapon == weapon &&
        g_configuration == config && g_actor_netid == netid &&
        g_instance == instance && g_owner == owner &&
        g_weapon_id == weapon_id && g_mask == mask && g_handle)
        return;
    const uintptr_t handle =
        ((aw_gc_alloc_fn)(g_base + AW_GCHANDLE_ALLOC_RVA))
            ((void *)handler, NULL);
    if (!handle) return;
    aw_clear_capture();
    g_handle = handle;
    g_handler = handler;
    g_configuration = config;
    g_actor = actor;
    g_actor_netid = netid;
    g_weapon = weapon;
    g_instance = instance;
    g_owner = owner;
    g_weapon_id = weapon_id;
    g_mask = mask;
    const unsigned count = atomic_fetch_add(&g_captures, 1u) + 1u;
    if (count <= 4 || (count & (count - 1u)) == 0u)
        __android_log_print(ANDROID_LOG_INFO, AW_TAG,
                            "profile captured source=%s count=%u owner=%u weapon=%u mask=0x%x",
                            source, count, owner, weapon_id, mask);
}

static void aw_capture(void *handler, void *context) {
    if (!handler || !context || !g_base ||
        !((bool (*)(const void *))(g_base + AB_main_thread))(NULL))
        return;
    const so2_memory_ranges *maps = so2_readable_maps_acquire();
    if (!maps) return;
    uintptr_t config = 0, weapon = 0, actor = 0;
    uint64_t netid = 0;
    uint8_t owner = 0, weapon_id = 0, actor_owner = 0;
    uint16_t instance = 0;
    int32_t mask = 0;
    const int valid =
        aw_named(maps, (uintptr_t)handler, "jxy") &&
        aw_pointer(maps, (uintptr_t)handler + 0x20, &config) &&
        aw_named(maps, config, "PenetrationConfiguration") &&
        aw_method(maps, config, 0x1F0, AW_CONFIG_INSTALL_RVA) &&
        aw_read(maps, (uintptr_t)handler + 0x28, &mask, sizeof(mask)) &&
        (mask == 0x6000 || mask == 0x14010) &&
        aw_read(maps, (uintptr_t)context + 4u, &owner, sizeof(owner)) &&
        owner && owner == so2_model_local_owner() &&
        aw_pointer(maps, (uintptr_t)context + 0x48, &weapon) &&
        aw_method(maps, weapon, 0x1E0, AW_QJF_METHOD_RVA) &&
        aw_read(maps, weapon + 0x10, &weapon_id, sizeof(weapon_id)) &&
        weapon_id &&
        (actor = so2_model_local_actor_in_ranges(maps)) != 0 &&
        aw_named(maps, actor, "ake") &&
        aw_read(maps, actor + 0x10, &netid, sizeof(netid)) && netid &&
        aw_read(maps, actor + 0x14, &actor_owner, sizeof(actor_owner)) &&
        aw_read(maps, actor + 0x16, &instance, sizeof(instance)) &&
        actor_owner == owner;
    if (valid)
        aw_commit_capture((uintptr_t)handler, config, actor, netid,
                          weapon, instance, owner, weapon_id, mask, "vrsg");
    so2_readable_maps_release();
}

static void aw_hook_vrsg(void *handler, void *context, const void *method) {
    aw_capture(handler, context);
    const uintptr_t original =
        atomic_load_explicit(&g_original, memory_order_acquire);
    if (original) ((aw_vrsg_fn)original)(handler, context, method);
}

static void aw_jump(void *target, const void *destination) {
    const uint32_t load = UINT32_C(0x58000050);
    const uint32_t branch = UINT32_C(0xD61F0200);
    const uintptr_t address = (uintptr_t)destination;
    memcpy(target, &load, 4);
    memcpy((uint8_t *)target + 4, &branch, 4);
    memcpy((uint8_t *)target + 8, &address, 8);
    __builtin___clear_cache((char *)target, (char *)target + 16);
}

void so2_anti_wall_prepare(uintptr_t unity_base,
                           const so2_memory_ranges *maps) {
    if (g_profile || !unity_base || !maps) return;
    g_base = unity_base;
    if (!aw_signature(maps, AW_VRSG_RVA, k_vrsg) ||
        !aw_signature(maps, AW_CASTER_CTOR_RVA, k_ctor) ||
        !aw_signature(maps, AW_CASTER_CAST_RVA, k_cast) ||
        !aw_signature(maps, AW_CONFIG_COST_RVA, k_cost) ||
        !aw_signature(maps, AW_GCHANDLE_ALLOC_RVA, k_gc_alloc) ||
        !aw_signature(maps, AW_GCHANDLE_FREE_RVA, k_gc_free) ||
        !aw_signature(maps, AW_GET_ENTITY_ID_RVA, k_entity) ||
        !aw_signature(maps, AW_LTC_METHOD_RVA, k_ltc) ||
        !aw_signature(maps, AW_KKN_METHOD_RVA, k_kkn) ||
        !aw_signature(maps, AW_JXY_ACCEPT_RVA, k_jxy_accept) ||
        !aw_signature(maps, AW_ENS_ACCEPT_RVA, k_ens_accept) ||
        !aw_signature(maps, AW_OVP_ACCEPT_RVA, k_ovp_accept)) {
        g_profile = -1;
        __android_log_print(ANDROID_LOG_ERROR, AW_TAG,
                            "profile mismatch; wall proof disabled");
        return;
    }
    const size_t page = (size_t)sysconf(_SC_PAGESIZE);
    if (!page || (page & (page - 1u))) return;
    uint8_t *trampoline = mmap(NULL, page, PROT_READ | PROT_WRITE,
                               MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (trampoline == MAP_FAILED) return;
    const uintptr_t target = unity_base + AW_VRSG_RVA;
    if (!so2_emit_plain_trampoline_prefix(trampoline, page, k_vrsg, target) ||
        mprotect(trampoline, page, PROT_READ | PROT_EXEC)) {
        munmap(trampoline, page);
        return;
    }
    atomic_store_explicit(&g_original, (uintptr_t)trampoline,
                          memory_order_release);
    const uintptr_t page_start = target & ~(uintptr_t)(page - 1u);
    if (mprotect((void *)page_start, page,
                 PROT_READ | PROT_WRITE | PROT_EXEC)) {
        atomic_store_explicit(&g_original, 0, memory_order_release);
        munmap(trampoline, page);
        return;
    }
    if (memcmp((const void *)target, k_vrsg, 16) != 0) {
        (void)mprotect((void *)page_start, page, PROT_READ | PROT_EXEC);
        atomic_store_explicit(&g_original, 0, memory_order_release);
        munmap(trampoline, page);
        g_profile = -1;
        return;
    }
    aw_jump((void *)target, (const void *)&aw_hook_vrsg);
    if (mprotect((void *)page_start, page, PROT_READ | PROT_EXEC)) {
        memcpy((void *)target, k_vrsg, 16);
        __builtin___clear_cache((char *)target, (char *)target + 16);
        (void)mprotect((void *)page_start, page, PROT_READ | PROT_EXEC);
        /* A thread may already be forwarding through the trampoline. Keep
         * that page alive even though the entry bytes were restored. */
        g_profile = -1;
        return;
    }
    g_profile = 1;
    __android_log_print(ANDROID_LOG_INFO, AW_TAG,
                        "passive vrsg observer ready");
}

static int aw_weapon_valid(const so2_memory_ranges *maps,
                           const so2_anti_wall_input *in,
                           uint64_t expected_netid) {
    uintptr_t parts = 0, array = 0, weapon = 0, parameters = 0, damage = 0;
    uint64_t netid = 0, count = 0;
    uint8_t owner = 0, id = 0;
    uint16_t instance = 0;
    int32_t power = 0;
    if (!aw_named(maps, (uintptr_t)in->local_actor_key, "ake") ||
        !aw_read(maps, in->local_actor_key + 0x10, &netid, sizeof(netid)) ||
        netid != expected_netid ||
        !aw_read(maps, in->local_actor_key + 0x14, &owner, sizeof(owner)) ||
        !aw_read(maps, in->local_actor_key + 0x16, &instance, sizeof(instance)) ||
        owner != in->local_owner || instance != in->weapon_instance ||
        !aw_pointer(maps, in->local_actor_key + 0x28, &parts) ||
        !aw_pointer(maps, parts + 0x20, &array) ||
        !aw_read(maps, array + 0x18, &count, sizeof(count)) ||
        count == 0 || count > 128)
        return 0;
    int found = 0;
    for (uint64_t i = 0; i < count; ++i) {
        uintptr_t part = 0;
        if (!aw_read(maps, array + 0x20 + i * 8u, &part, sizeof(part)))
            return 0;
        if (part == in->weapon_part) ++found;
    }
    if (found != 1 ||
        !aw_method(maps, in->weapon_part, 0x1F0, AW_NRK_METHOD_RVA) ||
        !aw_read(maps, in->weapon_part + 0x30, &netid, sizeof(netid)) ||
        netid != expected_netid ||
        !aw_pointer(maps, in->weapon_part + 0x78, &weapon) ||
        weapon != in->weapon_object ||
        !aw_method(maps, weapon, 0x1E0, AW_QJF_METHOD_RVA) ||
        !aw_read(maps, weapon + 0x10, &id, sizeof(id)) ||
        id != in->weapon_id ||
        !aw_pointer(maps, weapon + 0x60, &parameters) ||
        !aw_method(maps, parameters, 0x2F0, AW_GUN_DAMAGE_METHOD_RVA) ||
        !aw_method(maps, parameters, 0x380, AW_GUN_BULLETS_METHOD_RVA) ||
        !aw_pointer(maps, parameters + 0x60, &damage) ||
        damage != in->damage_object ||
        !aw_read(maps, damage + 0x2C, &power, sizeof(power)) ||
        power != in->penetration_power || power <= 0 || power > 1000)
        return 0;
    return 1;
}

/* Reproduce zdm.wsuj's ordered fce selection without touching its cache.
 * The ltc->nrk identity binds this DI graph to the requested active weapon.
 * Only the three current-build handlers are admitted; an added handler or
 * ambiguous predicate leaves the caller without a penetration profile. */
static void aw_try_prime(const so2_memory_ranges *maps,
                         const so2_anti_wall_input *in) {
    if (!maps || !in ||
        !((bool (*)(const void *))(g_base + AB_main_thread))(NULL) ||
        so2_model_local_actor_in_ranges(maps) != in->local_actor_key ||
        so2_model_local_owner() != in->local_owner)
        return;
    uintptr_t parts = 0, parts_array = 0, ltc = 0, linked_part = 0;
    uintptr_t kkn = 0, zdm = 0, handlers = 0, handler_array = 0;
    uintptr_t parameters = 0, chosen = 0, config = 0;
    uint64_t netid = 0, part_count = 0, handler_capacity = 0;
    int32_t handler_count = 0, mask = 0;
    if (!aw_named(maps, in->local_actor_key, "ake") ||
        !aw_read(maps, in->local_actor_key + 0x10, &netid, sizeof(netid)) ||
        !netid || !aw_weapon_valid(maps, in, netid) ||
        !aw_pointer(maps, in->local_actor_key + 0x28, &parts) ||
        !aw_pointer(maps, parts + 0x20, &parts_array) ||
        !aw_read(maps, parts_array + 0x18, &part_count,
                 sizeof(part_count)) ||
        !part_count || part_count > 128 ||
        !aw_pointer(maps, in->weapon_object + 0x60, &parameters))
        return;
    for (uint64_t i = 0; i < part_count; ++i) {
        uintptr_t part = 0;
        if (!aw_read(maps, parts_array + 0x20 + i * 8u,
                     &part, sizeof(part)))
            return;
        if (aw_method(maps, part, 0x220, AW_LTC_METHOD_RVA)) {
            if (ltc) return;
            ltc = part;
        }
    }
    if (!ltc || !aw_pointer(maps, ltc + 0x50, &linked_part) ||
        linked_part != in->weapon_part ||
        !aw_pointer(maps, ltc + 0x40, &kkn) ||
        !aw_method(maps, kkn, 0x1E0, AW_KKN_METHOD_RVA) ||
        !aw_pointer(maps, kkn + 0x10, &zdm) ||
        !aw_named(maps, zdm, "zdm") ||
        !aw_pointer(maps, zdm + 0x10, &handlers) ||
        !aw_pointer(maps, handlers + 0x10, &handler_array) ||
        !aw_read(maps, handlers + 0x18, &handler_count,
                 sizeof(handler_count)) ||
        !aw_read(maps, handler_array + 0x18, &handler_capacity,
                 sizeof(handler_capacity)) ||
        handler_count != 3 || handler_capacity < 3 ||
        handler_capacity > 16)
        return;
    unsigned seen = 0, accepted = 0;
    for (int i = 0; i < handler_count; ++i) {
        uintptr_t handler = 0, accept_rva = 0, vrsg_rva = 0;
        unsigned kind = 0;
        const char *name = NULL;
        if (!aw_pointer(maps, handler_array + 0x20 + (size_t)i * 8u,
                        &handler))
            return;
        if (aw_named(maps, handler, "jxy")) {
            kind = 1u;
            name = "jxy";
            accept_rva = AW_JXY_ACCEPT_RVA;
            vrsg_rva = AW_VRSG_RVA;
        } else if (aw_named(maps, handler, "ens")) {
            kind = 2u;
            name = "ens";
            accept_rva = AW_ENS_ACCEPT_RVA;
            vrsg_rva = AW_ENS_VRSG_RVA;
        } else if (aw_named(maps, handler, "ovp")) {
            kind = 4u;
            name = "ovp";
            accept_rva = AW_OVP_ACCEPT_RVA;
            vrsg_rva = AW_OVP_VRSG_RVA;
        } else {
            return;
        }
        if ((seen & kind) || !aw_named(maps, handler, name) ||
            !aw_method(maps, handler, 0x1E0, accept_rva) ||
            !aw_method(maps, handler, 0x1F0, vrsg_rva))
            return;
        seen |= kind;
        if (((aw_accept_fn)(g_base + accept_rva))
                ((void *)handler, (void *)parameters, NULL)) {
            ++accepted;
            if (!chosen) chosen = handler;
        }
    }
    if (seen != 7u || accepted != 1u ||
        !aw_named(maps, chosen, "jxy") ||
        !aw_pointer(maps, chosen + 0x20, &config) ||
        !aw_named(maps, config, "PenetrationConfiguration") ||
        !aw_method(maps, config, 0x1F0, AW_CONFIG_INSTALL_RVA) ||
        !aw_read(maps, chosen + 0x28, &mask, sizeof(mask)) ||
        (mask != 0x6000 && mask != 0x14010))
        return;
    aw_commit_capture(chosen, config, in->local_actor_key, netid,
                      in->weapon_object, in->weapon_instance,
                      in->local_owner, in->weapon_id, mask, "read-only");
}

static int aw_finite3(const float v[3]) {
    for (unsigned i = 0; i < 3; ++i)
        if (!isfinite(v[i]) || fabsf(v[i]) > 100000.f) return 0;
    return 1;
}

static so2_anti_wall_result aw_result(uint8_t state, uint8_t reason,
                                      float multiplier) {
    const so2_anti_wall_result out = {state, reason, multiplier};
    return out;
}

so2_anti_wall_result so2_anti_wall_probe(
    uintptr_t unity_base, const so2_memory_ranges *maps,
    const so2_anti_wall_input *in) {
    if (g_profile != 1 || unity_base != g_base || !maps || !in)
        return aw_result(SO2_VISIBILITY_PEN_UNKNOWN,
                         SO2_VISIBILITY_PEN_DIAG_PROFILE, 0.f);
    if (!in->epoch || !in->sequence || !in->local_owner ||
        !in->weapon_id || !in->target_owner ||
        in->target_owner == in->local_owner ||
        in->human_bone > 54 ||
        !aw_address((uintptr_t)in->local_actor_key) ||
        !aw_address((uintptr_t)in->target_actor_key) ||
        !aw_address((uintptr_t)in->weapon_object) ||
        !aw_address((uintptr_t)in->weapon_part) ||
        !aw_address((uintptr_t)in->damage_object) ||
        !aw_address(in->target_collider) ||
        !aw_finite3(in->muzzle) || !aw_finite3(in->center))
        return aw_result(SO2_VISIBILITY_PEN_UNKNOWN,
                         SO2_VISIBILITY_PEN_DIAG_IDENTITY, 0.f);
    if (!g_handle || g_actor != in->local_actor_key ||
        g_weapon != in->weapon_object ||
        g_weapon_id != in->weapon_id ||
        g_instance != in->weapon_instance ||
        g_owner != in->local_owner)
        aw_try_prime(maps, in);
    if (!g_handle)
        return aw_result(SO2_VISIBILITY_PEN_UNKNOWN,
                         SO2_VISIBILITY_PEN_DIAG_NO_CAPTURE, 0.f);
    if (in->local_actor_key != g_actor ||
        in->weapon_object != g_weapon ||
        in->weapon_id != g_weapon_id ||
        in->weapon_instance != g_instance ||
        in->local_owner != g_owner ||
        so2_model_local_owner() != in->local_owner ||
        so2_model_local_actor_in_ranges(maps) != in->local_actor_key ||
        !aw_named(maps, g_handler, "jxy") ||
        !aw_named(maps, g_configuration, "PenetrationConfiguration") ||
        !aw_method(maps, g_configuration, 0x1F0, AW_CONFIG_INSTALL_RVA) ||
        !aw_weapon_valid(maps, in, g_actor_netid))
        return aw_result(SO2_VISIBILITY_PEN_UNKNOWN,
                         SO2_VISIBILITY_PEN_DIAG_IDENTITY, 0.f);
    uintptr_t config = 0, native = 0, dictionary = 0, internal = 0;
    int32_t mask = 0;
    if (!aw_pointer(maps, g_handler + 0x20, &config) ||
        config != g_configuration ||
        !aw_pointer(maps, config + 0x10, &native) ||
        !so2_memory_ranges_contains(maps, native, sizeof(uintptr_t)) ||
        !aw_pointer(maps, config + 0x18, &dictionary) ||
        !aw_named(maps, dictionary, "PenetrationConfigurationDictionary") ||
        !aw_pointer(maps, dictionary + 0x10, &internal) ||
        !so2_memory_ranges_contains(maps, internal, sizeof(uintptr_t)) ||
        !aw_read(maps, g_handler + 0x28, &mask, sizeof(mask)) ||
        mask != g_mask || (mask != 0x6000 && mask != 0x14010))
        return aw_result(SO2_VISIBILITY_PEN_UNKNOWN,
                         SO2_VISIBILITY_PEN_DIAG_MATERIAL, 0.f);

    const int32_t selected_id =
        ((aw_entity_fn)(g_base + AW_GET_ENTITY_ID_RVA))
            ((void *)in->target_collider, NULL);
    if (!selected_id)
        return aw_result(SO2_VISIBILITY_PEN_UNKNOWN,
                         SO2_VISIBILITY_PEN_DIAG_GEOMETRY, 0.f);
    const double dx = (double)in->center[0] - in->muzzle[0];
    const double dy = (double)in->center[1] - in->muzzle[1];
    const double dz = (double)in->center[2] - in->muzzle[2];
    const double length = sqrt(dx * dx + dy * dy + dz * dz);
    if (!isfinite(length) || length < 0.1 || length > 1000.0)
        return aw_result(SO2_VISIBILITY_PEN_UNKNOWN,
                         SO2_VISIBILITY_PEN_DIAG_GEOMETRY, 0.f);
    const aw_ray ray = {{in->muzzle[0], in->muzzle[1], in->muzzle[2]},
        {(float)(dx / length), (float)(dy / length), (float)(dz / length)}};
    aw_caster caster;
    memset(&caster, 0, sizeof(caster));
    ((aw_ctor_fn)(g_base + AW_CASTER_CTOR_RVA))
        (&caster, &ray, (float)length + 0.05f, (void *)config, NULL);
    if (caster.configuration != (void *)config || caster.stage != 0)
        return aw_result(SO2_VISIBILITY_PEN_UNKNOWN,
                         SO2_VISIBILITY_PEN_DIAG_PROFILE, 0.f);
    const float original = (float)in->penetration_power;
    float remaining = original;
    int saw_wall = 0;
    const uint64_t start_ns = aw_nanoseconds();
    for (unsigned step = 0; step < AW_MAX_CASTS; ++step) {
        const uint64_t now_ns = aw_nanoseconds();
        if (!start_ns || !now_ns || now_ns < start_ns ||
            now_ns - start_ns > AW_MAX_PROBE_NS)
            return aw_result(SO2_VISIBILITY_PEN_UNKNOWN,
                             SO2_VISIBILITY_PEN_DIAG_BUDGET, 0.f);
        const aw_cast_result result =
            ((aw_cast_fn)(g_base + AW_CASTER_CAST_RVA))
                (&caster, mask, NULL);
        const uint64_t after_cast_ns = aw_nanoseconds();
        if (!after_cast_ns || after_cast_ns < start_ns ||
            after_cast_ns - start_ns > AW_MAX_PROBE_NS)
            return aw_result(SO2_VISIBILITY_PEN_UNKNOWN,
                             SO2_VISIBILITY_PEN_DIAG_BUDGET, 0.f);
        if (result.stage < 0 || result.stage > 2 ||
            result.was_hit > 1 || !isfinite(result.thickness) ||
            !isfinite(result.hit.distance) ||
            result.hit.distance < 0.f ||
            result.hit.distance > 1000.1f)
            return aw_result(SO2_VISIBILITY_PEN_UNKNOWN,
                             SO2_VISIBILITY_PEN_DIAG_RAY, 0.f);
        if (result.stage == 0) {
            if (!result.was_hit)
                return aw_result(SO2_VISIBILITY_PEN_UNKNOWN,
                                 SO2_VISIBILITY_PEN_DIAG_RAY, 0.f);
            if (result.hit.collider_entity == selected_id) {
                if (!saw_wall || remaining <= 0.f || remaining > original ||
                    !isfinite(remaining) ||
                    ((aw_entity_fn)(g_base + AW_GET_ENTITY_ID_RVA))
                        ((void *)in->target_collider, NULL) != selected_id ||
                    !aw_weapon_valid(maps, in, g_actor_netid))
                    return aw_result(SO2_VISIBILITY_PEN_UNKNOWN,
                                     SO2_VISIBILITY_PEN_DIAG_IDENTITY, 0.f);
                const float ratio = remaining / original;
                if (!isfinite(ratio) || ratio <= 0.f || ratio > 1.f)
                    return aw_result(SO2_VISIBILITY_PEN_UNKNOWN,
                                     SO2_VISIBILITY_PEN_DIAG_POWER, 0.f);
                if (!so2_visibility_revalidate_hitbox(
                        g_base, maps, in->target_actor_key,
                        in->target_owner, in->target_instance,
                        in->human_bone, in->target_collider,
                        in->center, in->muzzle))
                    return aw_result(SO2_VISIBILITY_PEN_UNKNOWN,
                                     SO2_VISIBILITY_PEN_DIAG_IDENTITY, 0.f);
                if (g_cache_writes) {
                    const uint64_t created_ns = aw_nanoseconds();
                    if (created_ns) {
                        aw_positive_proof *proof =
                            &g_positive[g_next_positive++ % AW_POSITIVE_SLOTS];
                        proof->input = *in;
                        proof->created_ns = created_ns;
                    }
                }
                return aw_result(SO2_VISIBILITY_PEN_PENETRABLE,
                                 SO2_VISIBILITY_PEN_DIAG_NONE, ratio);
            }
            if (result.surface == 0 || result.surface == 13 ||
                result.surface == 15 || result.surface == 23 ||
                result.surface == 24 || result.surface > 26)
                return aw_result(SO2_VISIBILITY_PEN_UNKNOWN,
                                 SO2_VISIBILITY_PEN_DIAG_MATERIAL, 0.f);
            saw_wall = 1;
            if (result.surface <= 3) {
                /* Stage-zero glass/cardboard/grate is charged at zero
                 * thickness by jxy. A multiplier profile can therefore
                 * legitimately cost zero; a small positive lookup verifies
                 * the entry exists before accepting that zero. */
                const float presence =
                    ((aw_cost_fn)(g_base + AW_CONFIG_COST_RVA))
                        ((void *)config, result.surface, 0.01f, NULL);
                const float cost =
                    ((aw_cost_fn)(g_base + AW_CONFIG_COST_RVA))
                        ((void *)config, result.surface, 0.f, NULL);
                if (!isfinite(presence) || presence <= 0.f ||
                    !isfinite(cost) || cost < 0.f)
                    return aw_result(SO2_VISIBILITY_PEN_UNKNOWN,
                                     SO2_VISIBILITY_PEN_DIAG_MATERIAL, 0.f);
                remaining -= cost;
                if (!isfinite(remaining))
                    return aw_result(SO2_VISIBILITY_PEN_UNKNOWN,
                                     SO2_VISIBILITY_PEN_DIAG_POWER, 0.f);
                if (remaining <= 0.f)
                    return aw_result(SO2_VISIBILITY_PEN_SOLID,
                                     SO2_VISIBILITY_PEN_DIAG_POWER, 0.f);
            }
        } else if (result.stage == 2) {
            if (!saw_wall || !result.was_hit || result.surface == 0 ||
                result.surface == 13 || result.thickness <= 0.f ||
                result.thickness > 100.f)
                return aw_result(SO2_VISIBILITY_PEN_UNKNOWN,
                                 SO2_VISIBILITY_PEN_DIAG_RAY, 0.f);
            const float cost =
                ((aw_cost_fn)(g_base + AW_CONFIG_COST_RVA))
                    ((void *)config, result.surface, result.thickness, NULL);
            if (!isfinite(cost) || cost <= 0.f)
                return aw_result(SO2_VISIBILITY_PEN_UNKNOWN,
                                 SO2_VISIBILITY_PEN_DIAG_MATERIAL, 0.f);
            remaining -= cost;
            if (!isfinite(remaining))
                return aw_result(SO2_VISIBILITY_PEN_UNKNOWN,
                                 SO2_VISIBILITY_PEN_DIAG_POWER, 0.f);
            if (remaining <= 0.f)
                return aw_result(SO2_VISIBILITY_PEN_SOLID,
                                 SO2_VISIBILITY_PEN_DIAG_POWER, 0.f);
        }
    }
    return aw_result(SO2_VISIBILITY_PEN_UNKNOWN,
                     SO2_VISIBILITY_PEN_DIAG_BUDGET, 0.f);
}

so2_anti_wall_result so2_anti_wall_recheck_shot(
    uintptr_t unity_base, const so2_memory_ranges *maps,
    uint64_t proof_epoch, uint64_t proof_sequence,
    uint64_t target_actor_key, uint8_t target_owner,
    const float aim_center[3], const void *weapon_context,
    const float ray_origin[3], uint32_t ray_count) {
    if (g_profile != 1 || unity_base != g_base || !maps ||
        !aim_center || !ray_origin || ray_count != 1u ||
        !proof_epoch || !proof_sequence || !target_owner ||
        !aw_address(target_actor_key) ||
        !aw_address((uintptr_t)weapon_context) ||
        !aw_finite3(aim_center) || !aw_finite3(ray_origin) ||
        !((bool (*)(const void *))(g_base + AB_main_thread))(NULL))
        return aw_result(SO2_VISIBILITY_PEN_UNKNOWN,
                         SO2_VISIBILITY_PEN_DIAG_IDENTITY, 0.f);
    const uint64_t now_ns = aw_nanoseconds();
    if (!now_ns)
        return aw_result(SO2_VISIBILITY_PEN_UNKNOWN,
                         SO2_VISIBILITY_PEN_DIAG_BUDGET, 0.f);
    aw_positive_proof cached = {0};
    for (unsigned i = 0; i < AW_POSITIVE_SLOTS; ++i) {
        const aw_positive_proof *proof = &g_positive[i];
        if (proof->created_ns &&
            proof->input.epoch == proof_epoch &&
            proof->input.sequence == proof_sequence &&
            proof->input.target_actor_key == target_actor_key &&
            proof->input.target_owner == target_owner) {
            cached = *proof;
            break;
        }
    }
    if (!cached.created_ns || now_ns < cached.created_ns ||
        now_ns - cached.created_ns > AW_PROOF_TTL_NS)
        return aw_result(SO2_VISIBILITY_PEN_UNKNOWN,
                         SO2_VISIBILITY_PEN_DIAG_NO_CAPTURE, 0.f);
    double point_delta_sq = 0.0;
    for (unsigned axis = 0; axis < 3u; ++axis) {
        const double delta = (double)aim_center[axis] -
                             (double)cached.input.center[axis];
        point_delta_sq += delta * delta;
    }
    if (!isfinite(point_delta_sq) || point_delta_sq > 0.001 * 0.001)
        return aw_result(SO2_VISIBILITY_PEN_UNKNOWN,
                         SO2_VISIBILITY_PEN_DIAG_GEOMETRY, 0.f);
    uint64_t context_netid = 0, actor_netid = 0;
    uint8_t context_owner = 0;
    uintptr_t context_transform = 0, part_transform = 0;
    uintptr_t context_weapon = 0;
    if (!aw_read(maps, (uintptr_t)weapon_context,
                 &context_netid, sizeof(context_netid)) ||
        !aw_read(maps, cached.input.local_actor_key + 0x10,
                 &actor_netid, sizeof(actor_netid)) ||
        !actor_netid || context_netid != actor_netid ||
        !aw_read(maps, (uintptr_t)weapon_context + 4,
                 &context_owner, sizeof(context_owner)) ||
        context_owner != cached.input.local_owner ||
        !aw_pointer(maps, (uintptr_t)weapon_context + 0x10,
                    &context_transform) ||
        !aw_pointer(maps, cached.input.weapon_part + 0x40,
                    &part_transform) ||
        context_transform != part_transform ||
        !aw_pointer(maps, (uintptr_t)weapon_context + 0x48,
                    &context_weapon) ||
        context_weapon != cached.input.weapon_object)
        return aw_result(SO2_VISIBILITY_PEN_UNKNOWN,
                         SO2_VISIBILITY_PEN_DIAG_IDENTITY, 0.f);
    so2_anti_wall_input exact = cached.input;
    memcpy(exact.muzzle, ray_origin, sizeof(exact.muzzle));
    const int previous_cache_writes = g_cache_writes;
    g_cache_writes = 0;
    const so2_anti_wall_result result =
        so2_anti_wall_probe(unity_base, maps, &exact);
    g_cache_writes = previous_cache_writes;
    return result;
}
