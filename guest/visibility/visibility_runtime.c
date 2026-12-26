#define _GNU_SOURCE
#include "visibility_runtime.h"
#include "visibility_protocol.h"
#include "../anti_wall/anti_wall_runtime.h"
#include "../assets/bundle_profile.h"
#include "../common/readable_maps.h"

#include <android/log.h>
#include <arpa/inet.h>
#include <errno.h>
#include <math.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define VIS_TAG "SO2Visibility"
#define VIS_LINECAST_RVA UINT64_C(0x9052A84)
#define VIS_TRANSFORM_POSITION_RVA UINT64_C(0x67EF458)
#define VIS_MODEL_GETTER_RVA UINT64_C(0x94A3B2C)
#define VIS_NRK_METHOD_RVA UINT64_C(0x948953C)
#define VIS_COLLIDER_CLOSEST_POINT_RVA UINT64_C(0x904F808)
#define VIS_COLLIDER_BOUNDS_RVA UINT64_C(0x90587AC)
#define VIS_COLLIDER_RAYCAST_RVA UINT64_C(0x905C0AC)
#define VIS_NRK_VTABLE_SLOT UINT64_C(0x1F0)
#define VIS_WORLD_MASK (1 << 14) /* xfc.BulletLayer; excludes FPSArms/Weapon. */
#define VIS_MAX_REQUEST_AGE_MS UINT64_C(250)
#define VIS_MAX_SEGMENT_METERS 1000.0
#define VIS_MAX_MUZZLE_OFFSET_METERS 2.5f
/* The host HitTransform is sampled at 30 Hz. Unity resolves the same muzzle
 * later on its own tick; 10 cm rejected ordinary 11-29 cm movement. The
 * response carries that exact muzzle, and the host/shot hook recheck it. */
#define VIS_MAX_HITBOX_MUZZLE_DELTA_METERS 0.45f
#define VIS_MAX_RAYCASTS_PER_TICK 120u
#define VIS_MAX_AUTO_WALL_RAYCASTS_PER_TICK 48u
#define VIS_MAX_HITBOX_QUERIES_PER_TICK 4u
#define VIS_MAX_WALL_PROOFS_PER_TICK 2u
#define VIS_MAX_HITBOX_EXTENT_METERS 2.0f
#define VIS_MAX_BONE_POINT_OFFSET_METERS 1.0f

/* Shared model importer publishes a recently verified local actor even when
 * the optional character model is not displayed. Both accessors revalidate
 * its owner, instance, HP and mapping before returning it. */
extern uintptr_t so2_model_local_actor(void);
extern uintptr_t so2_model_local_actor_in_ranges(const so2_memory_ranges *ranges);
extern uint32_t so2_model_local_owner(void);

typedef struct { float x, y, z; } vis_vec3;
typedef struct { vis_vec3 center, extents; } vis_bounds;
typedef struct { vis_vec3 origin, direction; } vis_ray;
typedef struct {
    uintptr_t collider;
    vis_vec3 center;
    uint8_t ready;
} vis_wall_candidate;
typedef struct {
    vis_vec3 point, normal;
    uint32_t face_id;
    float distance;
    float uv[2];
    int32_t collider_entity;
} vis_raycast_hit;
_Static_assert(sizeof(vis_vec3) == 12, "Unity Vector3 layout");
_Static_assert(sizeof(vis_bounds) == 24, "Unity Bounds layout");
_Static_assert(sizeof(vis_ray) == 24, "Unity Ray layout");
_Static_assert(sizeof(vis_raycast_hit) == 44, "Unity RaycastHit layout");
typedef struct {
    void *klass, *monitor;
    int32_t length;
    uint16_t chars[];
} vis_managed_string;

typedef bool (*vis_linecast_fn)(vis_vec3, vis_vec3, int, int, const void *);
typedef vis_vec3 (*vis_position_fn)(void *, const void *);
/* AArch64: Bounds returns through x8; Vector3 is an HFA in s0..s2;
 * Ray and RaycastHit are passed by pointer, with max distance in s0. */
typedef vis_bounds (*vis_collider_bounds_fn)(void *, const void *);
typedef vis_vec3 (*vis_collider_closest_fn)(void *, vis_vec3, const void *);
typedef bool (*vis_collider_raycast_fn)(void *, const vis_ray *,
                                        vis_raycast_hit *, float, const void *);
static const unsigned char k_linecast_signature[16] = {
    0xed, 0x33, 0xba, 0x6d, 0xeb, 0x2b, 0x01, 0x6d,
    0xe9, 0x23, 0x02, 0x6d, 0xfe, 0x1b, 0x00, 0xf9
};
static const unsigned char k_transform_position_signature[16] = {
    0xff, 0xc3, 0x00, 0xd1, 0xfe, 0x0b, 0x00, 0xf9,
    0xf4, 0x4f, 0x02, 0xa9, 0x34, 0xec, 0x02, 0xf0
};
static const unsigned char k_nrk_method_signature[16] = {
    0x00, 0xc0, 0x00, 0x91, 0xc0, 0x03, 0x5f, 0xd6,
    0x00, 0x3c, 0x40, 0xf9, 0xc0, 0x03, 0x5f, 0xd6
};
static const unsigned char k_collider_closest_point_signature[16] = {
    0xff, 0x03, 0x01, 0xd1, 0xfe, 0x13, 0x00, 0xf9,
    0xf4, 0x4f, 0x03, 0xa9, 0xd3, 0xa9, 0x01, 0xb0
};
static const unsigned char k_collider_bounds_signature[16] = {
    0xff, 0x03, 0x01, 0xd1, 0xfe, 0x57, 0x02, 0xa9,
    0xf4, 0x4f, 0x03, 0xa9, 0x94, 0xa9, 0x01, 0xb0
};
static const unsigned char k_collider_raycast_signature[16] = {
    0xff, 0x83, 0x01, 0xd1, 0xfe, 0x4f, 0x05, 0xa9,
    0x28, 0x08, 0x40, 0xf9, 0x21, 0x00, 0xc0, 0x3d
};

static _Atomic uintptr_t g_selected_base;
static _Atomic int g_worker_started;
static uintptr_t g_base; /* Unity main-thread only. */
static int g_profile_state; /* 0 unbound, 1 ready, -1 disabled. Main thread. */
static int g_muzzle_profile_state; /* Exact-origin validation is independent. */
static int g_hitbox_profile_state; /* Exact-collider validation is independent. */

static pthread_mutex_t g_mailbox_lock = PTHREAD_MUTEX_INITIALIZER;
static so2_visibility_request g_request;
static uint64_t g_request_received_ms;
static int g_request_pending;
static so2_visibility_response g_response;
static int g_response_pending;
/* Unity signals a ready answer without waiting for the socket worker's
 * periodic POLLIN timeout. The descriptor lives for the worker lifetime. */
static _Atomic int g_response_event_fd = -1;
static unsigned g_query_count;
static unsigned g_wall_query_count;
static unsigned g_muzzle_successes;
static unsigned g_muzzle_fallbacks;
static unsigned g_hitbox_successes;
static unsigned g_hitbox_fallbacks;
static const so2_memory_ranges *g_readable_maps; /* Borrowed on UnityMain. */

static uint64_t vis_milliseconds(void) {
    struct timespec time;
    if (clock_gettime(CLOCK_MONOTONIC, &time) != 0) return 0;
    return (uint64_t)time.tv_sec * 1000u + (uint64_t)time.tv_nsec / 1000000u;
}

static int vis_readable(uintptr_t address, size_t length) {
    return so2_memory_ranges_contains(g_readable_maps, address, length);
}

static int vis_address(uintptr_t address) {
    return address >= UINT64_C(0x100000000) &&
        address < UINT64_C(0x0000800000000000);
}

static int vis_pointer(uintptr_t address) {
    return vis_address(address) && !(address & 7u);
}

static int vis_read_pointer(uintptr_t address, uintptr_t *value) {
    if (!vis_pointer(address) || !vis_readable(address, sizeof(*value)))
        return 0;
    memcpy(value, (const void *)address, sizeof(*value));
    return 1;
}

static int vis_profile_signature(uintptr_t rva) {
    for (size_t i = 0; i < sizeof(ab_signatures) / sizeof(ab_signatures[0]); ++i) {
        if (ab_signatures[i].rva == rva)
            return vis_readable(g_base + rva, 16) &&
                   memcmp((const void *)(g_base + rva), ab_signatures[i].bytes, 16) == 0;
    }
    return 0;
}

static int vis_exact_signature(uintptr_t rva, const unsigned char bytes[16]) {
    return vis_readable(g_base + rva, 16) &&
        memcmp((const void *)(g_base + rva), bytes, 16) == 0;
}

static int vis_bind(void) {
    if (g_profile_state) return g_profile_state > 0;
    g_base = atomic_load_explicit(&g_selected_base, memory_order_acquire);
    if (!g_base) return 0;
    if (!vis_profile_signature(AB_main_thread) ||
        !vis_profile_signature(AB_unity_version) ||
        !vis_exact_signature(VIS_LINECAST_RVA, k_linecast_signature))
        goto mismatch;
    if (!((bool (*)(const void *))(g_base + AB_main_thread))(NULL)) return 0;
    vis_managed_string *version =
        ((vis_managed_string *(*)(const void *))(g_base + AB_unity_version))(NULL);
    static const char expected[] = "6000.3.13f1";
    if (!version) return 0;
    if (version->length != (int32_t)(sizeof(expected) - 1u)) goto mismatch;
    for (size_t i = 0; i < sizeof(expected) - 1u; ++i)
        if (version->chars[i] != (uint16_t)expected[i]) goto mismatch;
    g_profile_state = 1;
    __android_log_print(ANDROID_LOG_INFO, VIS_TAG,
                        "Physics world-layer visibility ready pid=%ld mask=0x%x",
                        (long)getpid(), VIS_WORLD_MASK);
    return 1;
mismatch:
    g_profile_state = -1;
    __android_log_print(ANDROID_LOG_ERROR, VIS_TAG,
                        "Unity Physics profile mismatch; visibility disabled");
    return 0;
}

static int vis_finite_point(const float point[3]) {
    for (int axis = 0; axis < 3; ++axis)
        if (!isfinite(point[axis]) || fabsf(point[axis]) > 100000.0f) return 0;
    return 1;
}

static int vis_copy(uintptr_t address, void *destination, size_t length) {
    if (!vis_readable(address, length)) return 0;
    memcpy(destination, (const void *)address, length);
    return 1;
}

static int vis_class_named(uintptr_t object, const char *expected) {
    uintptr_t klass = 0, name = 0;
    const size_t length = strlen(expected) + 1u;
    if (!vis_pointer(object) || length > 32u ||
        !vis_read_pointer(object, &klass) || !vis_pointer(klass) ||
        !vis_read_pointer(klass + 0x198, &name) || !vis_address(name) ||
        !vis_readable(name, length)) return 0;
    return memcmp((const void *)name, expected, length) == 0;
}

static int vis_collider_class(uintptr_t collider) {
    return vis_class_named(collider, "BoxCollider") ||
        vis_class_named(collider, "CapsuleCollider") ||
        vis_class_named(collider, "SphereCollider") ||
        vis_class_named(collider, "MeshCollider");
}

/* Match the host skeleton reader's model choice. An actor can own several
 * jgi components; only the first one backed by CharacterBindings and its
 * BonesDictionary supplies the skeleton and HitBoxCollider array we query. */
static int vis_skeleton_model(uintptr_t model) {
    uintptr_t klass = 0, getter = 0, bindings = 0;
    uintptr_t wrapper = 0, dictionary = 0;
    static const unsigned char getter_code[8] = {
        0x00, 0x18, 0x40, 0xf9, 0xc0, 0x03, 0x5f, 0xd6
    };
    if (!vis_class_named(model, "jgi") ||
        !vis_read_pointer(model, &klass) ||
        !vis_read_pointer(klass + 0x200, &getter) ||
        (getter != g_base + VIS_MODEL_GETTER_RVA &&
         (!vis_readable(getter, sizeof(getter_code)) ||
          memcmp((const void *)getter, getter_code,
                 sizeof(getter_code)) != 0)) ||
        !vis_read_pointer(model + 0x30, &bindings) ||
        !vis_class_named(bindings, "CharacterBindings") ||
        !vis_read_pointer(bindings + 0x20, &wrapper) ||
        !vis_class_named(wrapper, "BonesDictionary") ||
        !vis_read_pointer(wrapper + 0x10, &dictionary) ||
        !vis_pointer(dictionary))
        return 0;
    return 1;
}

/* Resolve the actor and model in the current Unity tick. Never trust a host
 * pointer just because the address remains mapped after an actor despawns. */
static int vis_actor_model(const so2_visibility_target *target,
                           uintptr_t *model_out) {
    const uintptr_t actor = (uintptr_t)target->actor_key;
    uint8_t owner = 0;
    uint16_t instance = 0;
    uint64_t count = 0, count_after = 0;
    uintptr_t parts = 0, array = 0, parts_after = 0, array_after = 0;
    uintptr_t entries[128] = {0}, entries_after[128] = {0};
    if (!vis_class_named(actor, "ake") ||
        !vis_copy(actor + 0x14, &owner, sizeof(owner)) ||
        !vis_copy(actor + 0x16, &instance, sizeof(instance)) ||
        owner != target->owner || instance != target->instance ||
        !vis_read_pointer(actor + 0x28, &parts) || !vis_pointer(parts) ||
        !vis_read_pointer(parts + 0x20, &array) || !vis_pointer(array) ||
        !vis_copy(array + 0x18, &count, sizeof(count)) ||
        !count || count > 128 ||
        !vis_copy(array + 0x20, entries, (size_t)count * sizeof(entries[0])))
        return 0;
    uintptr_t selected = 0;
    for (uint64_t index = 0; index < count; ++index) {
        if (!vis_skeleton_model(entries[index])) continue;
        selected = entries[index];
        break;
    }
    if (!selected ||
        !vis_copy(actor + 0x14, &owner, sizeof(owner)) ||
        !vis_copy(actor + 0x16, &instance, sizeof(instance)) ||
        owner != target->owner || instance != target->instance ||
        !vis_read_pointer(actor + 0x28, &parts_after) || parts_after != parts ||
        !vis_read_pointer(parts + 0x20, &array_after) || array_after != array ||
        !vis_copy(array + 0x18, &count_after, sizeof(count_after)) ||
        count_after != count ||
        !vis_copy(array + 0x20, entries_after,
                  (size_t)count * sizeof(entries_after[0])) ||
        memcmp(entries, entries_after, (size_t)count * sizeof(entries[0])) != 0)
        return 0;
    *model_out = selected;
    return 1;
}

static int vis_model_bone_collider(uintptr_t model, uint8_t human_bone,
                                    uintptr_t *collider_out) {
    uint64_t count = 0, count_after = 0;
    uintptr_t array = 0, array_after = 0;
    uintptr_t entries[64] = {0}, entries_after[64] = {0};
    if (!vis_class_named(model, "jgi") ||
        !vis_read_pointer(model + 0x18, &array) || !vis_pointer(array) ||
        !vis_copy(array + 0x18, &count, sizeof(count)) ||
        !count || count > 64 ||
        !vis_copy(array + 0x20, entries, (size_t)count * sizeof(entries[0])))
        return 0;
    uintptr_t selected = 0;
    for (uint64_t index = 0; index < count; ++index) {
        int32_t bone = -1;
        uintptr_t collider = 0, native = 0;
        if (!vis_class_named(entries[index], "HitBoxCollider") ||
            !vis_copy(entries[index] + 0x20, &bone, sizeof(bone)) ||
            bone < 0 || bone > 54 ||
            !vis_read_pointer(entries[index] + 0x28, &collider) ||
            !vis_pointer(collider) || !vis_collider_class(collider) ||
            !vis_read_pointer(collider + 0x10, &native) ||
            !vis_pointer(native) || !vis_readable(native, sizeof(uintptr_t)))
            return 0;
        if (bone != (int32_t)human_bone) continue;
        if (selected) return 0; /* Duplicate bone mapping is ambiguous. */
        selected = collider;
    }
    if (!selected ||
        !vis_read_pointer(model + 0x18, &array_after) || array_after != array ||
        !vis_copy(array + 0x18, &count_after, sizeof(count_after)) ||
        count_after != count ||
        !vis_copy(array + 0x20, entries_after,
                  (size_t)count * sizeof(entries_after[0])) ||
        memcmp(entries, entries_after, (size_t)count * sizeof(entries[0])) != 0)
        return 0;
    *collider_out = selected;
    return 1;
}

int so2_visibility_revalidate_hitbox(
    uintptr_t unity_base, const so2_memory_ranges *maps,
    uint64_t actor_key, uint8_t owner, uint16_t instance,
    uint8_t human_bone, uintptr_t expected_collider,
    const float aim_center[3], const float ray_origin[3]) {
    if (!maps || !unity_base || unity_base != g_base ||
        g_hitbox_profile_state != 1 || !actor_key || !owner ||
        human_bone > 54 || !vis_pointer(expected_collider) ||
        !aim_center || !ray_origin ||
        !vis_finite_point(aim_center) ||
        !vis_finite_point(ray_origin) ||
        !((bool (*)(const void *))(g_base + AB_main_thread))(NULL))
        return 0;
    const so2_memory_ranges *previous_maps = g_readable_maps;
    g_readable_maps = maps;
    so2_visibility_target target = {0};
    target.actor_key = actor_key;
    target.owner = owner;
    target.instance = instance;
    uintptr_t model = 0, collider = 0;
    int valid = vis_exact_signature(VIS_COLLIDER_BOUNDS_RVA,
                                     k_collider_bounds_signature) &&
        vis_exact_signature(VIS_COLLIDER_RAYCAST_RVA,
                            k_collider_raycast_signature) &&
        vis_actor_model(&target, &model) &&
        vis_model_bone_collider(model, human_bone, &collider) &&
        collider == expected_collider;
    if (valid) {
        const vis_bounds bounds =
            ((vis_collider_bounds_fn)(g_base + VIS_COLLIDER_BOUNDS_RVA))
                ((void *)collider, NULL);
        const float center[3] = {bounds.center.x, bounds.center.y,
                                 bounds.center.z};
        const float extent[3] = {bounds.extents.x, bounds.extents.y,
                                 bounds.extents.z};
        for (unsigned axis = 0; axis < 3; ++axis) {
            if (!isfinite(extent[axis]) || extent[axis] <= 0.f ||
                extent[axis] > VIS_MAX_HITBOX_EXTENT_METERS)
                valid = 0;
        }
        if (!vis_finite_point(center)) valid = 0;
        const double dx = (double)aim_center[0] - ray_origin[0];
        const double dy = (double)aim_center[1] - ray_origin[1];
        const double dz = (double)aim_center[2] - ray_origin[2];
        const double length = sqrt(dx * dx + dy * dy + dz * dz);
        if (!isfinite(length) || length < 0.1 ||
            length > VIS_MAX_SEGMENT_METERS)
            valid = 0;
        if (valid) {
            const vis_ray ray = {{ray_origin[0], ray_origin[1],
                                  ray_origin[2]},
                                 {(float)(dx / length), (float)(dy / length),
                                  (float)(dz / length)}};
            vis_raycast_hit hit = {0};
            valid = ((vis_collider_raycast_fn)
                     (g_base + VIS_COLLIDER_RAYCAST_RVA))
                        ((void *)collider, &ray, &hit,
                         (float)length + 0.05f, NULL) &&
                    isfinite(hit.distance) && hit.distance >= 0.f &&
                    hit.distance <= (float)length + 0.05f;
        }
    }
    g_readable_maps = previous_maps;
    return valid;
}

static int vis_hitbox_bind(void) {
    if (!g_hitbox_profile_state) {
        g_hitbox_profile_state =
            vis_exact_signature(VIS_COLLIDER_CLOSEST_POINT_RVA,
                                k_collider_closest_point_signature) &&
            vis_exact_signature(VIS_COLLIDER_BOUNDS_RVA,
                                k_collider_bounds_signature) &&
            vis_exact_signature(VIS_COLLIDER_RAYCAST_RVA,
                                k_collider_raycast_signature) ? 1 : -1;
        if (g_hitbox_profile_state < 0)
            __android_log_print(ANDROID_LOG_ERROR, VIS_TAG,
                                "exact hitbox profile mismatch");
    }
    return g_hitbox_profile_state > 0;
}

/* The returned center is inside the selected collider, and the ray from the
 * same muzzle used for world visibility intersects that collider on its way
 * to the center. No approximate skeleton position becomes an exact result. */
static int vis_hitbox_geometry(const so2_visibility_target *target,
                                vis_vec3 muzzle, vis_vec3 *center_out,
                                vis_vec3 *impact_out, uintptr_t *collider_out,
                                unsigned *failure_stage) {
    uintptr_t model = 0, collider = 0;
    *failure_stage = 1;
    if (!vis_hitbox_bind()) return 0;
    *failure_stage = 2;
    if (!vis_actor_model(target, &model)) return 0;
    *failure_stage = 3;
    if (!vis_model_bone_collider(model, target->human_bone, &collider)) return 0;

    const vis_bounds bounds =
        ((vis_collider_bounds_fn)(g_base + VIS_COLLIDER_BOUNDS_RVA))
            ((void *)collider, NULL);
    const float center_xyz[3] = {bounds.center.x, bounds.center.y,
                                  bounds.center.z};
    *failure_stage = 4;
    if (!vis_finite_point(center_xyz)) return 0;
    const float extents[3] = {bounds.extents.x, bounds.extents.y,
                               bounds.extents.z};
    for (unsigned axis = 0; axis < 3; ++axis)
        if (!isfinite(extents[axis]) || extents[axis] <= 0.001f ||
            extents[axis] > VIS_MAX_HITBOX_EXTENT_METERS) return 0;

    const float *hint = target->points[target->hitbox_point_index];
    const double hx = (double)bounds.center.x - hint[0];
    const double hy = (double)bounds.center.y - hint[1];
    const double hz = (double)bounds.center.z - hint[2];
    *failure_stage = 5;
    if (hx * hx + hy * hy + hz * hz >
        (double)VIS_MAX_BONE_POINT_OFFSET_METERS *
        VIS_MAX_BONE_POINT_OFFSET_METERS) return 0;
    *failure_stage = 6;
    const vis_vec3 nearest =
        ((vis_collider_closest_fn)(g_base + VIS_COLLIDER_CLOSEST_POINT_RVA))
            ((void *)collider, bounds.center, NULL);
    const float nearest_xyz[3] = {nearest.x, nearest.y, nearest.z};
    if (!vis_finite_point(nearest_xyz)) return 0;
    const double cx = (double)nearest.x - bounds.center.x;
    const double cy = (double)nearest.y - bounds.center.y;
    const double cz = (double)nearest.z - bounds.center.z;
    if (cx * cx + cy * cy + cz * cz > 0.0001) return 0;

    const double dx = (double)bounds.center.x - muzzle.x;
    const double dy = (double)bounds.center.y - muzzle.y;
    const double dz = (double)bounds.center.z - muzzle.z;
    const double length = sqrt(dx * dx + dy * dy + dz * dz);
    *failure_stage = 7;
    if (!isfinite(length) || length < 0.1 ||
        length > VIS_MAX_SEGMENT_METERS) return 0;
    const vis_ray ray = {muzzle,
        {(float)(dx / length), (float)(dy / length), (float)(dz / length)}};
    vis_raycast_hit hit;
    memset(&hit, 0, sizeof(hit));
    *failure_stage = 8;
    if (!((vis_collider_raycast_fn)(g_base + VIS_COLLIDER_RAYCAST_RVA))
            ((void *)collider, &ray, &hit, (float)length + 0.05f, NULL))
        return 0;
    const float impact_xyz[3] = {hit.point.x, hit.point.y, hit.point.z};
    *failure_stage = 9;
    if (!vis_finite_point(impact_xyz) || !isfinite(hit.distance) ||
        hit.distance < 0.0f || hit.distance > (float)length + 0.05f)
        return 0;
    const double ex = (double)hit.point.x -
        ((double)muzzle.x + (double)ray.direction.x * hit.distance);
    const double ey = (double)hit.point.y -
        ((double)muzzle.y + (double)ray.direction.y * hit.distance);
    const double ez = (double)hit.point.z -
        ((double)muzzle.z + (double)ray.direction.z * hit.distance);
    if (ex * ex + ey * ey + ez * ez > 0.0025) return 0;

    /* Identity and field pointers are rechecked after Unity Physics calls. */
    uintptr_t current_model = 0, current_collider = 0;
    *failure_stage = 10;
    if (!vis_actor_model(target, &current_model) || current_model != model ||
        !vis_model_bone_collider(model, target->human_bone,
                                 &current_collider) || current_collider != collider)
        return 0;
    *failure_stage = 0;
    *center_out = bounds.center;
    *impact_out = hit.point;
    if (collider_out) *collider_out = collider;
    return 1;
}

/* The game's gun ray builder (ufv.odbo, 0x9729404) reads
 * WeaponContext.HitTransform at nrk+0x40, calls Transform.get_position, and
 * places the returned float3 in Ray.origin. This is available before the
 * next shot, unlike the previously observed ray snapshot. */
static int vis_hit_transform(uintptr_t part, uint64_t actor_netid,
                             uintptr_t *transform_out) {
    uintptr_t klass = 0, method = 0, transform = 0, weapon = 0;
    uintptr_t transform_class = 0, native = 0;
    uint64_t context_owner = 0;
    if (!vis_pointer(part) || !vis_readable(part, 0x80) ||
        !vis_read_pointer(part, &klass) || !vis_pointer(klass) ||
        !vis_read_pointer(klass + VIS_NRK_VTABLE_SLOT, &method) ||
        method != g_base + VIS_NRK_METHOD_RVA ||
        !vis_readable(part + 0x30, sizeof(context_owner))) return 0;
    memcpy(&context_owner, (const void *)(part + 0x30), sizeof(context_owner));
    if (context_owner != actor_netid ||
        !vis_read_pointer(part + 0x40, &transform) ||
        !vis_read_pointer(part + 0x78, &weapon) ||
        !vis_pointer(transform) || !vis_pointer(weapon) ||
        !vis_read_pointer(transform, &transform_class) ||
        !vis_pointer(transform_class) ||
        !vis_read_pointer(transform + 0x10, &native) ||
        !vis_pointer(native) || !vis_readable(native, sizeof(uintptr_t)))
        return 0;
    *transform_out = transform;
    return 1;
}

static int vis_find_hit_transform(uintptr_t actor, uintptr_t *transform_out) {
    uint64_t netid = 0, count = 0;
    uintptr_t parts = 0, array = 0;
    if (!vis_pointer(actor) || !vis_readable(actor + 0x10, sizeof(netid)) ||
        !vis_read_pointer(actor + 0x28, &parts) ||
        !vis_pointer(parts) || !vis_read_pointer(parts + 0x20, &array) ||
        !vis_pointer(array) || !vis_readable(array + 0x18, sizeof(count)))
        return 0;
    memcpy(&netid, (const void *)(actor + 0x10), sizeof(netid));
    memcpy(&count, (const void *)(array + 0x18), sizeof(count));
    if (!netid || !count || count > 128 ||
        !vis_readable(array + 0x20, (size_t)count * sizeof(uintptr_t))) return 0;

    /* Re-scan every time: a cached gun can survive a weapon switch while a
     * second gun component is attached. Ambiguity must close auto-fire. */
    uintptr_t selected_transform = 0;
    for (uint64_t index = 0; index < count; ++index) {
        uintptr_t part = 0, transform = 0;
        memcpy(&part, (const void *)(array + 0x20 + index * 8u), 8);
        if (!vis_hit_transform(part, netid, &transform)) continue;
        if (selected_transform) return 0; /* Ambiguous local gun context. */
        selected_transform = transform;
    }
    if (!selected_transform) return 0;
    *transform_out = selected_transform;
    return 1;
}

static int vis_muzzle_origin(const so2_visibility_request *request,
                             vis_vec3 *origin) {
    if (!g_muzzle_profile_state) {
        g_muzzle_profile_state =
            vis_exact_signature(VIS_TRANSFORM_POSITION_RVA,
                                k_transform_position_signature) &&
            vis_exact_signature(VIS_NRK_METHOD_RVA, k_nrk_method_signature)
                ? 1 : -1;
        if (g_muzzle_profile_state < 0)
            __android_log_print(ANDROID_LOG_ERROR, VIS_TAG,
                                "exact shot origin profile mismatch");
    }
    if (g_muzzle_profile_state < 0) return 0;
    if (!request || !origin ||
        so2_model_local_owner() != request->local_owner) return 0;
    const uintptr_t actor = so2_model_local_actor_in_ranges(g_readable_maps);
    uintptr_t hit_transform = 0;
    if (!actor || !vis_find_hit_transform(actor, &hit_transform)) return 0;
    const vis_vec3 position = ((vis_position_fn)(g_base +
        VIS_TRANSFORM_POSITION_RVA))((void *)hit_transform, NULL);
    const float point[3] = {position.x, position.y, position.z};
    if (!vis_finite_point(point)) return 0;
    const double dx = (double)point[0] - request->origin[0];
    const double dy = (double)point[1] - request->origin[1];
    const double dz = (double)point[2] - request->origin[2];
    if (dx * dx + dy * dy + dz * dz >
        (double)VIS_MAX_MUZZLE_OFFSET_METERS * VIS_MAX_MUZZLE_OFFSET_METERS)
        return 0;
    *origin = position;
    return 1;
}

static int vis_request_valid(const so2_visibility_request *packet) {
    if (packet->magic != SO2_VISIBILITY_REQUEST_MAGIC ||
        packet->version != SO2_VISIBILITY_VERSION ||
        packet->size != sizeof(*packet) || !packet->epoch || !packet->sequence ||
        (packet->guest_pid && packet->guest_pid != (uint32_t)getpid()) ||
        packet->local_owner == 0 || packet->local_owner > 63 ||
        packet->target_count > SO2_VISIBILITY_MAX_TARGETS ||
        (packet->reserved & ~SO2_VISIBILITY_REQUIRE_MUZZLE) ||
        packet->auto_wall > 1 ||
        !vis_finite_point(packet->origin)) return 0;
    uint64_t owners = 0;
    for (unsigned i = 0; i < packet->target_count; ++i) {
        const so2_visibility_target *target = &packet->targets[i];
        if (!target->actor_key || !target->owner || target->owner > 63 ||
            target->owner == packet->local_owner ||
            (owners & (UINT64_C(1) << target->owner)) ||
            !target->point_count ||
            target->point_count > SO2_VISIBILITY_MAX_POINTS) return 0;
        if (target->hitbox_point_index == SO2_VISIBILITY_NO_HITBOX) {
            if (target->human_bone != SO2_VISIBILITY_NO_HITBOX ||
                target->instance != 0) return 0;
        } else if (target->hitbox_point_index >= target->point_count ||
                   target->human_bone > 54 ||
                   !vis_pointer((uintptr_t)target->actor_key) ||
                   !(packet->reserved & SO2_VISIBILITY_REQUIRE_MUZZLE)) {
            return 0;
        }
        owners |= UINT64_C(1) << target->owner;
        for (unsigned point = 0; point < target->point_count; ++point)
            if (!vis_finite_point(target->points[point])) return 0;
    }
    return 1;
}

static int vis_send_all(int fd, const void *data, size_t length) {
    const unsigned char *bytes = data;
    while (length) {
        ssize_t sent = send(fd, bytes, length, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (sent > 0) { bytes += sent; length -= (size_t)sent; continue; }
        if (sent < 0 && errno == EINTR) continue;
        if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct pollfd item = { fd, POLLOUT, 0 };
            if (poll(&item, 1, 100) > 0 && (item.revents & POLLOUT)) continue;
        }
        return 0;
    }
    return 1;
}

static void *vis_worker(void *unused) {
    (void)unused;
    const char *host = getenv("SO2_VISIBILITY_HOST");
    if (!host || !*host) host = getenv("SO2_SILENT_HOST");
    if (!host || !*host) host = "10.0.2.2";
    struct in_addr host_address;
    if (inet_pton(AF_INET, host, &host_address) != 1) {
        __android_log_print(ANDROID_LOG_ERROR, VIS_TAG,
                            "invalid visibility host=%s", host);
        atomic_store(&g_worker_started, 0);
        return NULL;
    }
    const int response_event = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (response_event >= 0)
        atomic_store_explicit(&g_response_event_fd, response_event,
                              memory_order_release);
    for (;;) {
        so2_readable_maps_refresh();
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) { usleep(250000); continue; }
        struct sockaddr_in address;
        memset(&address, 0, sizeof(address));
        address.sin_family = AF_INET;
        address.sin_addr = host_address;
        address.sin_port = htons(SO2_VISIBILITY_PORT);
        if (connect(fd, (struct sockaddr *)&address, sizeof(address)) != 0) {
            close(fd);
            usleep(250000);
            continue;
        }
        __android_log_print(ANDROID_LOG_INFO, VIS_TAG,
                            "visibility connected port=%u", SO2_VISIBILITY_PORT);
        pthread_mutex_lock(&g_mailbox_lock);
        g_request_pending = 0;
        g_response_pending = 0;
        pthread_mutex_unlock(&g_mailbox_lock);
        so2_visibility_request incoming;
        size_t have = 0;
        for (;;) {
            so2_readable_maps_refresh();
            so2_visibility_response outgoing;
            int send_response = 0;
            pthread_mutex_lock(&g_mailbox_lock);
            if (g_response_pending) {
                outgoing = g_response;
                g_response_pending = 0;
                send_response = 1;
            }
            pthread_mutex_unlock(&g_mailbox_lock);
            if (send_response && !vis_send_all(fd, &outgoing, sizeof(outgoing))) break;
            struct pollfd items[2] = {{fd, POLLIN, 0},
                                      {response_event, POLLIN, 0}};
            const nfds_t item_count = response_event >= 0 ? 2u : 1u;
            /* The eventfd normally wakes this poll immediately. A bounded
             * timeout also recovers from an unexpected failed notification. */
            int ready = poll(items, item_count, response_event >= 0 ? 100 : 5);
            if (ready < 0) { if (errno == EINTR) continue; break; }
            if (!ready) continue;
            if (response_event >= 0 && (items[1].revents & POLLIN)) {
                eventfd_t signal_count;
                while (eventfd_read(response_event, &signal_count) == 0) {}
                /* Send the just-published response before reading another
                 * request. The host has only one request in flight. */
                continue;
            }
            const struct pollfd item = items[0];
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
            if (!vis_request_valid(&incoming)) continue;
            pthread_mutex_lock(&g_mailbox_lock);
            g_request = incoming;
            g_request_received_ms = vis_milliseconds();
            g_request_pending = 1; /* Replace an unprocessed older snapshot. */
            pthread_mutex_unlock(&g_mailbox_lock);
        }
        close(fd);
        pthread_mutex_lock(&g_mailbox_lock);
        g_request_pending = 0;
        g_response_pending = 0;
        pthread_mutex_unlock(&g_mailbox_lock);
        usleep(250000);
    }
}

void so2_visibility_set_unity_base(uintptr_t address) {
    atomic_store_explicit(&g_selected_base, address, memory_order_release);
}

void so2_visibility_start(void) {
    if (atomic_exchange_explicit(&g_worker_started, 1, memory_order_acq_rel))
        return;
    pthread_t worker;
    if (pthread_create(&worker, NULL, vis_worker, NULL) == 0)
        pthread_detach(worker);
    else
        atomic_store_explicit(&g_worker_started, 0, memory_order_release);
}

void so2_visibility_game_tick(void) {
    so2_visibility_request request;
    uint64_t received_ms;
    if (pthread_mutex_trylock(&g_mailbox_lock) != 0) return;
    const int pending = g_request_pending;
    if (pending) {
        request = g_request;
        received_ms = g_request_received_ms;
        g_request_pending = 0;
    }
    pthread_mutex_unlock(&g_mailbox_lock);
    if (!pending) return;

    so2_visibility_response response;
    memset(&response, 0, sizeof(response));
    response.magic = SO2_VISIBILITY_RESPONSE_MAGIC;
    response.version = SO2_VISIBILITY_VERSION;
    response.size = sizeof(response);
    response.epoch = request.epoch;
    response.sequence = request.sequence;
    response.guest_pid = (uint32_t)getpid();
    response.local_owner = request.local_owner;
    response.target_count = request.target_count;
    response.guest_ms = vis_milliseconds();
    for (unsigned index = 0; index < request.target_count; ++index) {
        response.targets[index].actor_key = request.targets[index].actor_key;
        response.targets[index].owner = request.targets[index].owner;
        response.targets[index].state = SO2_VISIBILITY_UNKNOWN;
        response.targets[index].penetration_state = SO2_VISIBILITY_PEN_UNKNOWN;
        response.targets[index].penetration_reason =
            request.auto_wall ? SO2_VISIBILITY_PEN_DIAG_NO_CAPTURE :
                                SO2_VISIBILITY_PEN_DIAG_NOT_REQUESTED;
        response.targets[index].hitbox_point_index =
            request.targets[index].hitbox_point_index;
        if (request.targets[index].hitbox_point_index !=
            SO2_VISIBILITY_NO_HITBOX)
            response.targets[index].reserved =
                SO2_VISIBILITY_HITBOX_DIAG_GUEST_UNAVAILABLE;
    }

    const int fresh = response.guest_ms && received_ms &&
        response.guest_ms >= received_ms &&
        response.guest_ms - received_ms <= VIS_MAX_REQUEST_AGE_MS;
    const so2_memory_ranges *maps = fresh ? so2_readable_maps_acquire() : NULL;
    const so2_memory_ranges *previous_maps = g_readable_maps;
    if (maps) g_readable_maps = maps;
    if (fresh && maps && vis_bind() &&
        ((bool (*)(const void *))(g_base + AB_main_thread))(NULL)) {
        if (request.auto_wall) so2_anti_wall_prepare(g_base, maps);
        vis_linecast_fn linecast = (vis_linecast_fn)(g_base + VIS_LINECAST_RVA);
        vis_vec3 from = {request.origin[0], request.origin[1],
                         request.origin[2]};
        if (request.reserved & SO2_VISIBILITY_REQUIRE_MUZZLE) {
            if (vis_muzzle_origin(&request, &from)) {
                response.reserved = SO2_VISIBILITY_USED_MUZZLE;
                response.muzzle_origin[0] = from.x;
                response.muzzle_origin[1] = from.y;
                response.muzzle_origin[2] = from.z;
                if (++g_muzzle_successes <= 4 ||
                    (g_muzzle_successes & (g_muzzle_successes - 1u)) == 0u)
                    __android_log_print(ANDROID_LOG_INFO, VIS_TAG,
                                        "exact shot origin ready count=%u",
                                        g_muzzle_successes);
            } else {
                if (++g_muzzle_fallbacks <= 4 ||
                    (g_muzzle_fallbacks & (g_muzzle_fallbacks - 1u)) == 0u)
                    __android_log_print(ANDROID_LOG_WARN, VIS_TAG,
                                        "exact shot origin unavailable count=%u",
                                        g_muzzle_fallbacks);
            }
        }
        const double muzzle_dx = (double)from.x - request.origin[0];
        const double muzzle_dy = (double)from.y - request.origin[1];
        const double muzzle_dz = (double)from.z - request.origin[2];
        const int hitbox_muzzle_aligned =
            (response.reserved & SO2_VISIBILITY_USED_MUZZLE) &&
            muzzle_dx * muzzle_dx + muzzle_dy * muzzle_dy +
                muzzle_dz * muzzle_dz <=
                (double)VIS_MAX_HITBOX_MUZZLE_DELTA_METERS *
                VIS_MAX_HITBOX_MUZZLE_DELTA_METERS;
        /* Auto Wall needs the selected collider answer quickly. Limiting
         * secondary ESP LOS work keeps the reply inside the freshness window
         * when many enemies contribute twenty probe points each. */
        const unsigned raycast_budget = request.auto_wall ?
            VIS_MAX_AUTO_WALL_RAYCASTS_PER_TICK :
            VIS_MAX_RAYCASTS_PER_TICK;
        unsigned raycasts_remaining = raycast_budget;
        unsigned hitbox_queries_remaining = VIS_MAX_HITBOX_QUERIES_PER_TICK;
        vis_wall_candidate wall_candidates[SO2_VISIBILITY_MAX_TARGETS] = {{0}};
        for (unsigned index = 0; index < request.target_count; ++index)
            if (request.targets[index].hitbox_point_index !=
                SO2_VISIBILITY_NO_HITBOX)
                response.targets[index].reserved =
                    SO2_VISIBILITY_HITBOX_DIAG_RAYCAST_BUDGET;
        /* Query targets and their selected bone first so the raycast budget
         * cannot starve the exact point behind unrelated ESP probes. */
        for (unsigned pass = 0; pass < 2 && raycasts_remaining; ++pass) {
            for (unsigned index = 0;
                 index < request.target_count && raycasts_remaining; ++index) {
                const so2_visibility_target *target = &request.targets[index];
                const int selected =
                    target->hitbox_point_index != SO2_VISIBILITY_NO_HITBOX;
                if (selected != (pass == 0)) continue;
                so2_visibility_result *result = &response.targets[index];
                vis_vec3 exact_center = {0}, exact_impact = {0};
                uintptr_t exact_collider = 0;
                int exact_ready = 0;
                if (selected && hitbox_queries_remaining) {
                    --hitbox_queries_remaining;
                    unsigned failure_stage =
                        SO2_VISIBILITY_HITBOX_DIAG_MUZZLE_DRIFT;
                    if (hitbox_muzzle_aligned &&
                        vis_hitbox_geometry(target, from, &exact_center,
                                            &exact_impact, &exact_collider,
                                            &failure_stage)) {
                        exact_ready = 1;
                        result->hitbox_status =
                            SO2_VISIBILITY_HITBOX_GEOMETRY;
                        memcpy(result->hitbox_center, &exact_center,
                               sizeof(result->hitbox_center));
                        memcpy(result->hitbox_impact, &exact_impact,
                               sizeof(result->hitbox_impact));
                    } else {
                        result->reserved = (uint16_t)failure_stage;
                        if (++g_hitbox_fallbacks <= 4 ||
                             (g_hitbox_fallbacks &
                               (g_hitbox_fallbacks - 1u)) == 0u)
                            __android_log_print(ANDROID_LOG_WARN, VIS_TAG,
                                                "exact hitbox unavailable count=%u stage=%u owner=%u bone=%u muzzle_delta_cm=%.1f",
                                                g_hitbox_fallbacks, failure_stage,
                                                (unsigned)target->owner,
                                                (unsigned)target->human_bone,
                                                sqrt(muzzle_dx * muzzle_dx +
                                                     muzzle_dy * muzzle_dy +
                                                     muzzle_dz * muzzle_dz) * 100.0);
                    }
                } else if (selected) {
                    result->reserved =
                        SO2_VISIBILITY_HITBOX_DIAG_QUERY_BUDGET;
                }
                for (unsigned order = 0; order < target->point_count; ++order) {
                    if (!raycasts_remaining) break;
                    unsigned point = order;
                    if (selected) {
                        if (order == 0) point = target->hitbox_point_index;
                        else {
                            point = order - 1u;
                            if (point >= target->hitbox_point_index) ++point;
                        }
                    }
                    const int selected_point = selected &&
                        point == target->hitbox_point_index;
                    /* The shot aims at the interior center, but world LOS
                     * only needs to reach the collider's front intersection.
                     * A wall behind that surface cannot block this hit. */
                    const float *xyz = selected_point && exact_ready ?
                        (const float *)&exact_impact : target->points[point];
                    const double dx = (double)xyz[0] - from.x;
                    const double dy = (double)xyz[1] - from.y;
                    const double dz = (double)xyz[2] - from.z;
                    const double length_sq = dx * dx + dy * dy + dz * dz;
                    if (length_sq < 0.01 ||
                        length_sq > VIS_MAX_SEGMENT_METERS * VIS_MAX_SEGMENT_METERS) {
                        if (selected_point)
                            result->reserved =
                                SO2_VISIBILITY_HITBOX_DIAG_BAD_SEGMENT;
                        continue;
                    }
                    const vis_vec3 to = {xyz[0], xyz[1], xyz[2]};
                    const uint32_t bit = UINT32_C(1) << point;
                    --raycasts_remaining;
                    result->checked_mask |= bit;
                    if (linecast(from, to, VIS_WORLD_MASK, 1, NULL)) {
                        result->blocked_mask |= bit;
                        if (selected_point)
                            result->reserved =
                                SO2_VISIBILITY_HITBOX_DIAG_WORLD_BLOCKED;
                        if (selected_point && exact_ready &&
                            request.auto_wall) {
                            wall_candidates[index].collider = exact_collider;
                            wall_candidates[index].center = exact_center;
                            wall_candidates[index].ready = 1;
                        }
                    } else {
                        result->state = SO2_VISIBILITY_VISIBLE;
                        if (selected_point && exact_ready) {
                            result->hitbox_status =
                                SO2_VISIBILITY_HITBOX_CONFIRMED;
                            result->reserved =
                                SO2_VISIBILITY_HITBOX_DIAG_NONE;
                            result->penetration_reason =
                                SO2_VISIBILITY_PEN_DIAG_NOT_REQUESTED;
                            if (++g_hitbox_successes <= 4 ||
                                (g_hitbox_successes &
                                 (g_hitbox_successes - 1u)) == 0u)
                                __android_log_print(ANDROID_LOG_INFO, VIS_TAG,
                                                    "exact hitbox ready count=%u",
                                                    g_hitbox_successes);
                        }
                    }
                }
                if (result->state != SO2_VISIBILITY_VISIBLE &&
                    result->checked_mask)
                    result->state = SO2_VISIBILITY_INVISIBLE;
            }
        }
        /* Prove the first two blocked selected targets in this same tick.
         * Alternating them added a full request interval for every second
         * target, often exceeding the host's short wall-answer freshness. */
        unsigned wall_proofs = 0;
        if (request.auto_wall && request.target_count) {
            unsigned proofs = 0;
            for (unsigned index = 0;
                 index < request.target_count &&
                     proofs < VIS_MAX_WALL_PROOFS_PER_TICK;
                 ++index) {
                if (!wall_candidates[index].ready) continue;
                ++proofs;
                const so2_visibility_target *target = &request.targets[index];
                so2_visibility_result *result = &response.targets[index];
                so2_anti_wall_input probe = {0};
                probe.epoch = request.epoch;
                probe.sequence = request.sequence;
                probe.local_actor_key = request.local_actor_key;
                probe.weapon_object = request.weapon_object;
                probe.weapon_part = request.weapon_part;
                probe.damage_object = request.damage_object;
                probe.penetration_power = request.penetration_power;
                probe.weapon_instance = request.weapon_instance;
                probe.local_owner = request.local_owner;
                probe.weapon_id = request.weapon_id;
                probe.target_actor_key = target->actor_key;
                probe.target_instance = target->instance;
                probe.target_owner = target->owner;
                probe.human_bone = target->human_bone;
                probe.target_collider = wall_candidates[index].collider;
                memcpy(probe.muzzle, &from, sizeof(probe.muzzle));
                memcpy(probe.center, &wall_candidates[index].center,
                       sizeof(probe.center));
                const so2_anti_wall_result proof =
                    so2_anti_wall_probe(g_base, maps, &probe);
                result->penetration_state = proof.state;
                result->penetration_reason = proof.reason;
                result->damage_mult = proof.damage_mult;
                ++wall_proofs;
            }
        }
        if (request.auto_wall &&
            (++g_wall_query_count <= 4 ||
             (g_wall_query_count & (g_wall_query_count - 1u)) == 0u))
            __android_log_print(ANDROID_LOG_INFO, VIS_TAG,
                                "wall query count=%u rays=%u/%u proofs=%u",
                                g_wall_query_count,
                                raycast_budget - raycasts_remaining,
                                raycast_budget, wall_proofs);
    }
    if (maps) {
        g_readable_maps = previous_maps;
        so2_readable_maps_release();
    }
    if (pthread_mutex_trylock(&g_mailbox_lock) == 0) {
        g_response = response;
        g_response_pending = 1;
        pthread_mutex_unlock(&g_mailbox_lock);
        const int response_event = atomic_load_explicit(
            &g_response_event_fd, memory_order_acquire);
        if (response_event >= 0) (void)eventfd_write(response_event, 1);
    }
    const uint64_t completed_ms = vis_milliseconds();
    if (++g_query_count <= 4 || (g_query_count & (g_query_count - 1u)) == 0u)
        __android_log_print(ANDROID_LOG_INFO, VIS_TAG,
                            "visibility query count=%u targets=%u fresh=%d ready=%d seq=%llu queue_ms=%llu process_ms=%llu",
                            g_query_count, request.target_count, fresh,
                            g_profile_state > 0,
                            (unsigned long long)request.sequence,
                            (unsigned long long)(response.guest_ms >= received_ms ?
                                response.guest_ms - received_ms : 0),
                            (unsigned long long)(completed_ms >= response.guest_ms ?
                                completed_ms - response.guest_ms : 0));
}
