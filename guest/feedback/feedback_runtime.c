/* Short-lived Unity objects for guest-side hit feedback.  No Unity API is
 * called from the shooting/damage hooks: they only publish bounded packets. */
#define _GNU_SOURCE
#include "feedback_runtime.h"
#include "feedback_geometry.h"
#include "feedback_digits.h"
#include "../assets/bundle_profile.h"
#include <android/log.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#define FB_QUEUE_CAP 64u
#define FB_OBJECT_CAP 96u
#define FB_TRACER_MS 300u
#define FB_HIT_TRACER_MS 340u
#define FB_MARKER_MS 940u
#define FB_MAX_EVENTS_PER_FRAME 8u
#define FB_FN(rva, type) ((type)(g_base + (rva)))

/* The host ImGui feedback renderer now owns tracers, damage numbers and hit
 * particles. The separate feedback socket queue in silent_arm64.c still sends
 * SHOT/HIT/DAMAGE packets to the host. Keep the Unity backend available for
 * diagnostics without spawning a duplicate set of game objects by default. */
#ifndef SO2_FEEDBACK_UNITY_VISUALS
#define SO2_FEEDBACK_UNITY_VISUALS 0
#endif

enum { FB_UNBOUND, FB_READY, FB_DISABLED };
enum { FB_CUBE = 3 };
enum { FB_VISUAL_TRACER = 1, FB_VISUAL_MARKER = 2 };

typedef void *(*fb_get_fn)(void *, const void *);
typedef void *(*fb_static_get_fn)(const void *);
typedef struct {
    void *klass, *monitor;
    int32_t length;
    uint16_t chars[];
} fb_managed_string;
typedef struct {
    uintptr_t handle;
    uint64_t born_ms, expires;
    unsigned kind, confirmed;
    float origin[3], destination[3];
    float rotation[4], length;
    float local_x, local_y, width, height, depth;
} fb_object;
typedef struct {
    uintptr_t rva;
    unsigned char bytes[16];
} fb_signature;

/* Each RVA and signature comes from this game's Android Unity 6000.3.13f1
 * libunity.so.  Mismatched builds disable the visual backend before use. */
#define FB_CREATE_PRIMITIVE UINT64_C(0x67DEA18)
#define FB_GET_COMPONENT UINT64_C(0x67DF10C)
#define FB_SET_SCALE UINT64_C(0x68025C0)
#define FB_COLLIDER_ENABLED UINT64_C(0x90581E0)

static const fb_signature fb_signatures[] = {
    {FB_CREATE_PRIMITIVE, {0xfe,0x57,0xbe,0xa9,0xf4,0x4f,0x01,0xa9,0xb4,0xec,0x02,0xf0,0xf3,0x03,0x00,0x2a}},
    {FB_GET_COMPONENT, {0xfe,0x0f,0x1d,0xf8,0xf6,0x57,0x01,0xa9,0xf4,0x4f,0x02,0xa9,0xb4,0xec,0x02,0xd0}},
    {FB_SET_SCALE, {0xfe,0x57,0xbe,0xa9,0xf4,0x4f,0x01,0xa9,0xb5,0xeb,0x02,0x90,0xf3,0x03,0x01,0xaa}},
    {FB_COLLIDER_ENABLED, {0xfe,0x57,0xbe,0xa9,0xf4,0x4f,0x01,0xa9,0x94,0xa9,0x01,0xb0,0xf3,0x03,0x01,0x2a}}
};

static _Atomic uintptr_t g_selected_base;
static uintptr_t g_base;
static int g_state;
static int g_profile_checked;
static uint64_t g_bind_started;
static uintptr_t g_collider_type;
static fb_object g_objects[FB_OBJECT_CAP];
static so2_feedback_packet g_queue[FB_QUEUE_CAP];
static unsigned g_head, g_tail;
static pthread_mutex_t g_queue_lock = PTHREAD_MUTEX_INITIALIZER;
static _Atomic unsigned g_shots_queued;
static _Atomic unsigned g_damage_queued;
static unsigned g_shots_drained, g_shots_spawned;
static unsigned g_damage_drained, g_damage_local, g_markers_spawned;
static unsigned g_stale_packets, g_damage_without_point;

static int fb_log_sample(unsigned count) {
    return count <= 4u || (count & (count - 1u)) == 0u;
}

/* Model importer exposes only a fresh, host-validated local OwnerId. */
extern uint32_t so2_model_local_owner(void);

static uint64_t fb_milliseconds(void) {
    struct timespec value;
    if (clock_gettime(CLOCK_MONOTONIC, &value) != 0) return 0;
    return (uint64_t)value.tv_sec * 1000u + (uint64_t)value.tv_nsec / 1000000u;
}

static int fb_finite_point(const float xyz[3]) {
    for (int axis = 0; axis < 3; ++axis)
        if (!isfinite(xyz[axis]) || fabsf(xyz[axis]) > 100000.0f) return 0;
    return 1;
}

void so2_feedback_submit(const so2_feedback_packet *packet) {
    if (!SO2_FEEDBACK_UNITY_VISUALS) return;
    if (!packet || packet->magic != SO2_FEEDBACK_MAGIC ||
        packet->version != SO2_FEEDBACK_VERSION || packet->size != sizeof(*packet) ||
        (packet->kind != SO2_FEEDBACK_SHOT && packet->kind != SO2_FEEDBACK_DAMAGE) ||
        !fb_finite_point(packet->shot) || !fb_finite_point(packet->point)) return;
    /* The callback may be on the gameplay thread; never wait for a frame
     * drain or another callback.  A lost cosmetic packet is preferable. */
    if (pthread_mutex_trylock(&g_queue_lock) != 0) return;
    unsigned next = (g_tail + 1u) % FB_QUEUE_CAP;
    if (next == g_head) g_head = (g_head + 1u) % FB_QUEUE_CAP;
    g_queue[g_tail] = *packet;
    g_tail = next;
    pthread_mutex_unlock(&g_queue_lock);
    _Atomic unsigned *counter = packet->kind == SO2_FEEDBACK_SHOT
        ? &g_shots_queued : &g_damage_queued;
    unsigned count = atomic_fetch_add_explicit(counter, 1u,
                                                memory_order_relaxed) + 1u;
    if (fb_log_sample(count))
        __android_log_print(ANDROID_LOG_INFO, "SO2Feedback",
                            "queued kind=%u count=%u owner=%u damage=%d point=%u",
                            packet->kind, count, packet->producer_owner,
                            packet->damage,
                            !!(packet->flags & SO2_FEEDBACK_HAS_POINT));
}

void so2_feedback_set_unity_base(uintptr_t address) {
    atomic_store(&g_selected_base, address);
}

static int fb_readable(uintptr_t address, size_t length) {
    FILE *maps = fopen("/proc/self/maps", "re");
    if (!maps) return 0;
    char line[512], perms[5];
    unsigned long long begin, end;
    int found = 0;
    while (fgets(line, sizeof(line), maps)) {
        if (sscanf(line, "%llx-%llx %4s", &begin, &end, perms) == 3 &&
            perms[0] == 'r' && address >= begin && address < end &&
            length <= end - address) { found = 1; break; }
    }
    fclose(maps);
    return found;
}

static void *fb_managed(const char *ascii) {
    uint16_t chars[96];
    size_t length = strlen(ascii);
    if (length > sizeof(chars) / sizeof(chars[0])) return NULL;
    for (size_t index = 0; index < length; ++index) {
        if ((unsigned char)ascii[index] > 127) return NULL;
        chars[index] = (uint16_t)(unsigned char)ascii[index];
    }
    return FB_FN(AB_string_create,
        void *(*)(void *, const uint16_t *, int, int, const void *))(
            NULL, chars, 0, (int)length, NULL);
}

static int fb_ascii(void *object, char *buffer, size_t size) {
    const fb_managed_string *value = object;
    if (!value || value->length < 0 || (size_t)value->length >= size) return 0;
    for (int index = 0; index < value->length; ++index) {
        if (!value->chars[index] || value->chars[index] > 127) return 0;
        buffer[index] = (char)value->chars[index];
    }
    buffer[value->length] = 0;
    return 1;
}

static void *fb_type(const char *name) {
    void *string = fb_managed(name);
    return string ? FB_FN(AB_type_get, fb_get_fn)(string, NULL) : NULL;
}

static uintptr_t fb_hold(void *object) {
    return object ? FB_FN(AB_gc_alloc, uintptr_t (*)(void *, int, const void *))(
        object, 2, NULL) : 0;
}

static void *fb_object_target(uintptr_t handle) {
    return handle ? FB_FN(AB_gc_target, fb_get_fn)(&handle, NULL) : NULL;
}

static void fb_release(uintptr_t *handle) {
    if (*handle) FB_FN(AB_gc_free, void (*)(uintptr_t *, const void *))(handle, NULL);
    *handle = 0;
}

static int fb_alive(void *object) {
    return object && FB_FN(AB_alive, bool (*)(void *, const void *))(object, NULL);
}

static int fb_bind(void) {
    if (!g_base) g_base = atomic_load(&g_selected_base);
    if (!g_base) return 0;
    if (!g_bind_started) g_bind_started = fb_milliseconds();
    if (!g_profile_checked) {
        for (size_t index = 0; index < sizeof(ab_signatures) / sizeof(ab_signatures[0]); ++index) {
            uintptr_t address = g_base + ab_signatures[index].rva;
            if (!fb_readable(address, 16) ||
                memcmp((void *)address, ab_signatures[index].bytes, 16)) goto mismatch;
        }
        for (size_t index = 0; index < sizeof(fb_signatures) / sizeof(fb_signatures[0]); ++index) {
            uintptr_t address = g_base + fb_signatures[index].rva;
            if (!fb_readable(address, 16) ||
                memcmp((void *)address, fb_signatures[index].bytes, 16)) goto mismatch;
        }
        g_profile_checked = 1;
    }
    if (!FB_FN(AB_main_thread, bool (*)(const void *))(NULL)) goto retry;
    char version[64];
    if (!fb_ascii(FB_FN(AB_unity_version, fb_static_get_fn)(NULL),
                  version, sizeof(version))) goto retry;
    if (strcmp(version, "6000.3.13f1")) goto mismatch;
    g_collider_type = fb_hold(fb_type("UnityEngine.BoxCollider, UnityEngine.PhysicsModule"));
    if (!g_collider_type) goto retry;
    g_state = FB_READY;
    __android_log_print(ANDROID_LOG_INFO, "SO2Feedback", "Unity visual backend ready");
    return 1;
retry:
    fb_release(&g_collider_type);
    if (fb_milliseconds() - g_bind_started < 5000) return 0;
mismatch:
    g_state = FB_DISABLED;
    __android_log_print(ANDROID_LOG_ERROR, "SO2Feedback", "Unity visual profile mismatch; disabled");
    return 0;
}

static void fb_destroy(uintptr_t *handle) {
    void *object = fb_object_target(*handle);
    if (fb_alive(object))
        FB_FN(AB_destroy, void (*)(void *, const void *))(object, NULL);
    fb_release(handle);
}

static void fb_expire(uint64_t now) {
    for (unsigned index = 0; index < FB_OBJECT_CAP; ++index)
        if (g_objects[index].handle && now >= g_objects[index].expires) {
            fb_destroy(&g_objects[index].handle);
            memset(&g_objects[index], 0, sizeof(g_objects[index]));
        }
}

static int fb_remember(void *game_object, const fb_object *visual) {
    uintptr_t handle = fb_hold(game_object);
    if (!handle) {
        FB_FN(AB_destroy, void (*)(void *, const void *))(game_object, NULL);
        return 0;
    }
    unsigned slot = 0;
    for (unsigned index = 0; index < FB_OBJECT_CAP; ++index) {
        if (!g_objects[index].handle) { slot = index; break; }
        if (g_objects[index].expires < g_objects[slot].expires) slot = index;
    }
    fb_destroy(&g_objects[slot].handle);
    g_objects[slot] = *visual;
    g_objects[slot].handle = handle;
    return 1;
}

static void *fb_component(void *game_object, uintptr_t type_handle) {
    return FB_FN(FB_GET_COMPONENT, void *(*)(void *, void *, const void *))(
        game_object, fb_object_target(type_handle), NULL);
}

static void *fb_cube(void) {
    void *game_object = FB_FN(FB_CREATE_PRIMITIVE,
        void *(*)(int, const void *))(FB_CUBE, NULL);
    if (!fb_alive(game_object)) return NULL;
    void *collider = fb_component(game_object, g_collider_type);
    if (!fb_alive(collider)) {
        FB_FN(AB_destroy, void (*)(void *, const void *))(game_object, NULL);
        return NULL;
    }
    FB_FN(FB_COLLIDER_ENABLED, void (*)(void *, bool, const void *))(
        collider, false, NULL);
    return game_object;
}

static void *fb_native_transform(void *game_object) {
    void *transform = FB_FN(AB_gameobject_transform, fb_get_fn)(game_object, NULL);
    return fb_alive(transform) ? *(void **)((char *)transform + 16) : NULL;
}

static int fb_place(void *game_object, const float xyz[3],
                    const float quaternion[4], const float scale[3]) {
    void *native = fb_native_transform(game_object);
    if (!native) return 0;
    FB_FN(AB_position_rotation_set,
        void (*)(void *, const float *, const float *, const void *))(
            native, xyz, quaternion, NULL);
    FB_FN(FB_SET_SCALE, void (*)(void *, const float *, const void *))(
        native, scale, NULL);
    return 1;
}

static int fb_spawn_tracer(const float a[3], const float b[3],
                           uint64_t now, int confirmed) {
    float position[3], rotation[4], length;
    if (!so2_feedback_segment(a, b, position, rotation, &length)) return 0;
    void *game_object = fb_cube();
    if (!game_object) return 0;
    fb_object visual = {0};
    visual.born_ms = now;
    visual.expires = now + (confirmed ? FB_HIT_TRACER_MS : FB_TRACER_MS);
    visual.kind = FB_VISUAL_TRACER;
    visual.confirmed = !!confirmed;
    visual.length = length;
    memcpy(visual.origin, a, sizeof(visual.origin));
    memcpy(visual.destination, b, sizeof(visual.destination));
    memcpy(visual.rotation, rotation, sizeof(visual.rotation));
    const float diameter = confirmed ? 0.024f : 0.013f;
    const float scale[3] = {diameter, diameter, 0.006f};
    if (!fb_place(game_object, a, rotation, scale)) {
        FB_FN(AB_destroy, void (*)(void *, const void *))(game_object, NULL);
        return 0;
    }
    return fb_remember(game_object, &visual);
}

/* Seven-segment digits use the same checked Unity Cube path as tracers.  The
 * Android player has no usable built-in font on this build: TextMesh setup
 * repeatedly failed and permanently disabled the old damage markers. */
static int fb_camera_rotation(float rotation[4]) {
    void *camera = FB_FN(AB_camera, fb_static_get_fn)(NULL);
    if (!fb_alive(camera)) return 0;
    void *transform = FB_FN(AB_component_transform, fb_get_fn)(camera, NULL);
    if (!fb_alive(transform)) return 0;
    void *native = *(void **)((char *)transform + 16);
    if (!native) return 0;
    FB_FN(AB_rotation_get, void (*)(void *, float *, const void *))(
        native, rotation, NULL);
    float squared = 0.0f;
    for (int axis = 0; axis < 4; ++axis) {
        if (!isfinite(rotation[axis])) return 0;
        squared += rotation[axis] * rotation[axis];
    }
    return squared > 0.5f && squared < 1.5f;
}

static void fb_animate(uint64_t now) {
    float camera_rotation[4] = {0};
    int have_camera_rotation = 0;
    for (unsigned index = 0; index < FB_OBJECT_CAP; ++index) {
        fb_object *visual = &g_objects[index];
        if (!visual->handle) continue;
        void *game_object = fb_object_target(visual->handle);
        if (!fb_alive(game_object)) {
            fb_release(&visual->handle);
            memset(visual, 0, sizeof(*visual));
            continue;
        }
        const uint64_t duration = visual->expires - visual->born_ms;
        const float progress = duration ?
            (float)(now - visual->born_ms) / (float)duration : 1.0f;
        float position[3], scale[3];
        const float *rotation = visual->rotation;
        if (visual->kind == FB_VISUAL_TRACER) {
            float middle, span, width;
            so2_feedback_tracer_window(visual->length, progress,
                                       &middle, &span, &width);
            const float distance = middle / visual->length;
            for (int axis = 0; axis < 3; ++axis)
                position[axis] = visual->origin[axis] +
                    (visual->destination[axis] - visual->origin[axis]) * distance;
            const float diameter = (visual->confirmed ? 0.024f : 0.013f) * width;
            scale[0] = diameter;
            scale[1] = diameter;
            scale[2] = span;
        } else if (visual->kind == FB_VISUAL_MARKER) {
            if (!have_camera_rotation)
                have_camera_rotation = fb_camera_rotation(camera_rotation) ? 1 : -1;
            if (have_camera_rotation > 0) rotation = camera_rotation;
            float rise, pulse, offset[3];
            so2_feedback_marker_motion(progress, &rise, &pulse);
            so2_feedback_rotate_offset(rotation, visual->local_x * pulse,
                                       visual->local_y * pulse, offset);
            for (int axis = 0; axis < 3; ++axis)
                position[axis] = visual->origin[axis] + offset[axis];
            position[1] += rise;
            scale[0] = visual->width * pulse;
            scale[1] = visual->height * pulse;
            scale[2] = visual->depth * pulse;
        } else {
            fb_destroy(&visual->handle);
            memset(visual, 0, sizeof(*visual));
            continue;
        }
        if (!fb_place(game_object, position, rotation, scale)) {
            fb_destroy(&visual->handle);
            memset(visual, 0, sizeof(*visual));
        }
    }
}

static void fb_marker_failure(const char *reason, unsigned created) {
    static unsigned failures;
    ++failures;
    if (fb_log_sample(failures))
        __android_log_print(ANDROID_LOG_WARN, "SO2Feedback",
                            "marker primitive failure count=%u reason=%s segments=%u",
                            failures, reason, created);
}

static int fb_spawn_marker(const so2_feedback_packet *packet, uint64_t now) {
    if (packet->damage <= 0 || packet->damage > 10000) return 0;
    float rotation[4];
    if (!fb_camera_rotation(rotation)) {
        fb_marker_failure("camera", 0);
        return 0;
    }
    char digits[16];
    const int length = snprintf(digits, sizeof(digits), "%d", packet->damage);
    if (length <= 0 || length >= (int)sizeof(digits)) return 0;
    unsigned created = 0;
    const char *failure = NULL;
    for (int index = 0; index < length; ++index) {
        const int digit = digits[index] - '0';
        if (digit < 0 || digit > 9) return 0;
        const float center = ((float)index - 0.5f * (float)(length - 1)) * 0.13f;
        for (int segment = 0; segment < 7; ++segment) {
            if (!(so2_feedback_digit_masks[digit] & (1u << segment))) continue;
            const so2_feedback_digit_stroke *stroke = &so2_feedback_digit_strokes[segment];
            float offset[3];
            so2_feedback_rotate_offset(rotation, center + stroke->x,
                                       stroke->y, offset);
            const float position[3] = {
                packet->point[0] + offset[0],
                packet->point[1] + SO2_FEEDBACK_MARKER_START_RISE + offset[1],
                packet->point[2] + offset[2]
            };
            const float scale[3] = {stroke->width, stroke->height, 0.012f};
            void *object = fb_cube();
            if (!object) { failure = "cube"; goto done; }
            if (!fb_place(object, position, rotation, scale)) {
                FB_FN(AB_destroy, void (*)(void *, const void *))(object, NULL);
                failure = "place";
                goto done;
            }
            fb_object visual = {0};
            visual.born_ms = now;
            visual.expires = now + FB_MARKER_MS;
            visual.kind = FB_VISUAL_MARKER;
            memcpy(visual.origin, packet->point, sizeof(visual.origin));
            memcpy(visual.rotation, rotation, sizeof(visual.rotation));
            visual.local_x = center + stroke->x;
            visual.local_y = stroke->y;
            visual.width = scale[0];
            visual.height = scale[1];
            visual.depth = scale[2];
            if (!fb_remember(object, &visual)) {
                failure = "hold";
                goto done;
            }
            ++created;
        }
    }
done:
    if (failure) fb_marker_failure(failure, created);
    return created > 0;
}

void so2_feedback_game_tick(void) {
    if (!SO2_FEEDBACK_UNITY_VISUALS) return;
    if (g_state == FB_DISABLED) return;
    if (g_state == FB_UNBOUND && !fb_bind()) return;
    if (!FB_FN(AB_main_thread, bool (*)(const void *))(NULL)) return;
    uint64_t now = fb_milliseconds();
    fb_expire(now);
    for (unsigned count = 0; count < FB_MAX_EVENTS_PER_FRAME; ++count) {
        so2_feedback_packet packet;
        int available = 0;
        pthread_mutex_lock(&g_queue_lock);
        if (g_head != g_tail) {
            packet = g_queue[g_head];
            g_head = (g_head + 1u) % FB_QUEUE_CAP;
            available = 1;
        }
        pthread_mutex_unlock(&g_queue_lock);
        if (!available) break;
        if (packet.guest_ms && now > packet.guest_ms && now - packet.guest_ms > 500) {
            if (fb_log_sample(++g_stale_packets))
                __android_log_print(ANDROID_LOG_INFO, "SO2Feedback",
                                    "stale packets=%u age_ms=%llu kind=%u",
                                    g_stale_packets,
                                    (unsigned long long)(now - packet.guest_ms),
                                    packet.kind);
            continue;
        }
        if (packet.kind == SO2_FEEDBACK_SHOT) {
            unsigned drawn = (unsigned)fb_spawn_tracer(packet.shot, packet.point,
                                                       now, 0);
            ++g_shots_drained;
            g_shots_spawned += drawn;
            if (fb_log_sample(g_shots_drained))
                __android_log_print(ANDROID_LOG_INFO, "SO2Feedback",
                                    "shot drained=%u spawned=%u last_spawn=%u",
                                    g_shots_drained, g_shots_spawned, drawn);
        } else if (packet.kind == SO2_FEEDBACK_DAMAGE &&
                   (packet.flags & SO2_FEEDBACK_HAS_POINT)) {
            uint32_t local_owner = so2_model_local_owner();
            ++g_damage_drained;
            unsigned matched = local_owner && packet.producer_owner == local_owner;
            unsigned marked = 0;
            if (matched) {
                ++g_damage_local;
                marked = (unsigned)fb_spawn_marker(&packet, now);
                g_markers_spawned += marked;
                (void)fb_spawn_tracer(packet.shot, packet.point, now, 1);
            }
            if (fb_log_sample(g_damage_drained) || (matched && fb_log_sample(g_damage_local)))
                __android_log_print(ANDROID_LOG_INFO, "SO2Feedback",
                                    "damage drained=%u local=%u marked=%u owner=%u self=%u matched=%u last_mark=%u",
                                    g_damage_drained, g_damage_local,
                                    g_markers_spawned, packet.producer_owner,
                                    local_owner, matched, marked);
        } else if (packet.kind == SO2_FEEDBACK_DAMAGE &&
                   fb_log_sample(++g_damage_without_point)) {
            __android_log_print(ANDROID_LOG_INFO, "SO2Feedback",
                                "damage without point=%u owner=%u",
                                g_damage_without_point, packet.producer_owner);
        }
    }
    fb_animate(now);
}
