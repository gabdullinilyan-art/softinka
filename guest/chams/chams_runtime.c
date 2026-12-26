#define _GNU_SOURCE
#include "chams_runtime.h"
#include "chams_protocol.h"
#include "chams_profile.h"
#include "../assets/bundle_profile.h"
#include "../common/readable_maps.h"

#include <android/log.h>
#include <arpa/inet.h>
#include <errno.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define CH_TAG "SO2Chams"
#define CH_MAX_REQUEST_AGE_MS UINT64_C(250)
#define CH_IDLE_RESTORE_MS UINT64_C(350)
#define CH_FAR_CLIP_METERS 300.f

typedef struct {
    void *klass, *monitor, *bounds;
    uintptr_t length;
    unsigned char data[];
} ch_array;
typedef struct {
    void *klass, *monitor;
    int32_t length;
    uint16_t chars[];
} ch_string;
typedef struct {
    uintptr_t body_handle, body_native;
    uintptr_t lod_handle, lod_native;
    uint64_t actor_key, seen_sequence;
    uint16_t instance;
    uint8_t owner, skin_changed, renderer_changed, lod_forced;
    bool skin_original, renderer_original;
} ch_renderer_state;

static _Atomic uintptr_t g_selected_base;
static _Atomic int g_worker_started, g_connected;
static _Atomic uint64_t g_last_received_ms;
static uintptr_t g_base, g_lod_type_handle;
static int g_profile_state, g_scene = -1;
static const so2_memory_ranges *g_maps; /* Borrowed on UnityMain only. */
static ch_renderer_state g_renderers[SO2_CHAMS_MAX_TARGETS];
static uintptr_t g_camera_handle, g_camera_native;
static int g_camera_scene = -1;
static int g_camera_game_override;
static float g_camera_original_far, g_camera_applied_far;
static uint64_t g_epoch, g_last_sequence, g_next_log;

static pthread_mutex_t g_mailbox_lock = PTHREAD_MUTEX_INITIALIZER;
static so2_chams_request g_request;
static uint64_t g_request_received_ms;
static so2_chams_response g_response;
static int g_request_pending, g_response_pending;

static uint64_t ch_milliseconds(void) {
    struct timespec stamp;
    if (clock_gettime(CLOCK_MONOTONIC, &stamp)) return 0;
    return (uint64_t)stamp.tv_sec * 1000u + (uint64_t)stamp.tv_nsec / 1000000u;
}
static int ch_readable(uintptr_t p, size_t length) {
    return g_maps && so2_memory_ranges_contains(g_maps, p, length);
}
static int ch_pointer(uintptr_t p) {
    return p >= UINT64_C(0x100000000) &&
        p < UINT64_C(0x0000800000000000) && !(p & 7u);
}
static int ch_read_pointer(uintptr_t p, uintptr_t *out) {
    if (!ch_readable(p, sizeof(*out))) return 0;
    memcpy(out, (const void *)p, sizeof(*out));
    return 1;
}
static int ch_class_named(uintptr_t p, const char *name) {
    uintptr_t klass = 0, text = 0;
    const size_t length = strlen(name) + 1;
    return ch_pointer(p) && length <= 32 &&
        ch_read_pointer(p, &klass) && ch_pointer(klass) &&
        ch_read_pointer(klass + 0x198, &text) && ch_pointer(text) &&
        ch_readable(text, length) &&
        memcmp((const void *)text, name, length) == 0;
}
static int ch_actor_class(uintptr_t actor) {
    uintptr_t klass = 0, candidate = 0, table = 0;
    if (!ch_read_pointer(actor, &klass) || !ch_pointer(klass)) return 0;
    if (ch_read_pointer(g_base + CH_AKE_TYPE_SLOT, &candidate) &&
        candidate == klass) return 1;
    if (ch_read_pointer(g_base + CH_CLASS_TABLE_SLOT, &table) &&
        ch_pointer(table) &&
        ch_read_pointer(table + 8u * CH_AKE_CLASS_INDEX, &candidate) &&
        candidate == klass) return 1;
    return ch_class_named(actor, "ake");
}
static int ch_profile_signature(uintptr_t rva) {
    for (size_t i = 0; i < sizeof(ab_signatures) / sizeof(ab_signatures[0]); ++i)
        if (ab_signatures[i].rva == rva)
            return ch_readable(g_base + rva, 16) &&
                memcmp((const void *)(g_base + rva), ab_signatures[i].bytes, 16) == 0;
    return 0;
}
static int ch_bind(void) {
    if (g_profile_state) return g_profile_state > 0;
    g_base = atomic_load_explicit(&g_selected_base, memory_order_acquire);
    if (!g_base || !g_maps) return 0;
    const uintptr_t required[] = {
        AB_main_thread, AB_unity_version, AB_gc_alloc, AB_gc_target,
        AB_gc_free, AB_alive, AB_camera, AB_camera_type, AB_camera_target,
        AB_behaviour_enabled, AB_scene_active, AB_renderer_enabled,
        AB_skinned_bones, AB_component_transform, AB_position_get,
        AB_string_create, AB_type_get
    };
    for (size_t i = 0; i < sizeof(required) / sizeof(required[0]); ++i)
        if (!ch_profile_signature(required[i])) goto mismatch;
    for (size_t i = 0; i < sizeof(so2_chams_signatures) / sizeof(so2_chams_signatures[0]); ++i) {
        const so2_chams_signature *item = &so2_chams_signatures[i];
        if (!ch_readable(g_base + item->rva, 16) ||
            memcmp((const void *)(g_base + item->rva), item->bytes, 16)) goto mismatch;
    }
    if (!((bool (*)(const void *))(g_base + AB_main_thread))(NULL)) return 0;
    ch_string *version = ((ch_string *(*)(const void *))(g_base + AB_unity_version))(NULL);
    static const char expected[] = "6000.3.13f1";
    if (!version || !ch_readable((uintptr_t)version, sizeof(*version) +
            (sizeof(expected) - 1u) * sizeof(uint16_t)) ||
        version->length != (int32_t)(sizeof(expected) - 1u)) goto mismatch;
    for (size_t i = 0; i < sizeof(expected) - 1u; ++i)
        if (version->chars[i] != (uint16_t)expected[i]) goto mismatch;
    g_profile_state = 1;
    __android_log_print(ANDROID_LOG_INFO, CH_TAG, "Unity player-renderer profile ready");
    return 1;
mismatch:
    g_profile_state = -1;
    __android_log_print(ANDROID_LOG_ERROR, CH_TAG, "Unity profile mismatch; chams disabled");
    return 0;
}
static uintptr_t ch_hold(void *managed) {
    return managed ? ((uintptr_t (*)(void *, int, const void *))(g_base + AB_gc_alloc))
        (managed, 2, NULL) : 0;
}
static void *ch_object(uintptr_t handle) {
    return handle ? ((void *(*)(void *, const void *))(g_base + AB_gc_target))
        (&handle, NULL) : NULL;
}
static void ch_release(uintptr_t *handle) {
    if (*handle) ((void (*)(uintptr_t *, const void *))(g_base + AB_gc_free))
        (handle, NULL);
    *handle = 0;
}
static int ch_alive(void *object) {
    return object && ((bool (*)(void *, const void *))(g_base + AB_alive))
        (object, NULL);
}
static uintptr_t ch_native(void *object) {
    uintptr_t native = 0;
    return object && ch_read_pointer((uintptr_t)object + 0x10, &native) &&
        ch_pointer(native) ? native : 0;
}
/* A strong GC handle keeps this managed wrapper readable across frames. The
 * readable-map snapshot may be unavailable when a disconnected bridge asks
 * UnityMain to restore state. */
static uintptr_t ch_native_held(void *object) {
    uintptr_t native = 0;
    if (object) memcpy(&native, (const char *)object + 0x10, sizeof(native));
    return native;
}
static void ch_restore_camera(void) {
    if (!g_camera_handle) return;
    void *camera = ch_object(g_camera_handle);
    if (ch_alive(camera) && ch_native_held(camera) == g_camera_native) {
        float current = ((float (*)(void *, const void *))(g_base + CH_CAMERA_FAR_GET))
            (camera, NULL);
        if (isfinite(current) && fabsf(current - g_camera_applied_far) < .01f)
            ((void (*)(void *, float, const void *))(g_base + CH_CAMERA_FAR_SET))
                (camera, g_camera_original_far, NULL);
    }
    ch_release(&g_camera_handle);
    g_camera_native = 0;
    g_camera_scene = -1;
}
static void ch_restore_lod(ch_renderer_state *state) {
    if (!state->lod_handle) return;
    void *lod = ch_object(state->lod_handle);
    if (state->lod_forced && ch_alive(lod) &&
        ch_native_held(lod) == state->lod_native)
        ((void (*)(void *, int, const void *))(g_base + CH_LOD_FORCE))
            (lod, -1, NULL); /* Return to Unity automatic LOD selection. */
    ch_release(&state->lod_handle);
    state->lod_native = 0;
    state->lod_forced = 0;
}
static void ch_restore_skin(ch_renderer_state *state) {
    if (!state->body_handle || !state->skin_changed) return;
    void *body = ch_object(state->body_handle);
    if (ch_alive(body) && ch_native_held(body) == state->body_native &&
        ((bool (*)(void *, const void *))(g_base + CH_SKIN_OFFSCREEN_GET))
            (body, NULL))
        ((void (*)(void *, bool, const void *))(g_base + CH_SKIN_OFFSCREEN_SET))
            (body, state->skin_original, NULL);
    state->skin_changed = 0;
}
static void ch_restore_enabled(ch_renderer_state *state) {
    if (!state->body_handle || !state->renderer_changed) return;
    void *body = ch_object(state->body_handle);
    if (ch_alive(body) && ch_native_held(body) == state->body_native &&
        ((bool (*)(void *, const void *))(g_base + AB_renderer_enabled))
            (body, NULL))
        ((void (*)(void *, bool, const void *))(g_base + CH_RENDERER_ENABLED_SET))
            (body, state->renderer_original, NULL);
    state->renderer_changed = 0;
}
static void ch_restore_renderer(ch_renderer_state *state) {
    ch_restore_lod(state);
    ch_restore_skin(state);
    ch_restore_enabled(state);
    ch_release(&state->body_handle);
    memset(state, 0, sizeof(*state));
}
static void ch_restore_all(void) {
    if (!g_base || g_profile_state <= 0) return;
    for (size_t i = 0; i < SO2_CHAMS_MAX_TARGETS; ++i)
        ch_restore_renderer(&g_renderers[i]);
    ch_restore_camera();
}
static int ch_camera(void **camera_out, float eye[3]) {
    void *camera = ((void *(*)(const void *))(g_base + AB_camera))(NULL);
    if (!ch_alive(camera) || !ch_native(camera) ||
        ((int (*)(void *, const void *))(g_base + AB_camera_type))(camera, NULL) != 1 ||
        !((bool (*)(void *, const void *))(g_base + AB_behaviour_enabled))(camera, NULL) ||
        ((void *(*)(void *, const void *))(g_base + AB_camera_target))(camera, NULL))
        return 0;
    void *transform = ((void *(*)(void *, const void *))(g_base + AB_component_transform))
        (camera, NULL);
    uintptr_t native = ch_alive(transform) ? ch_native(transform) : 0;
    if (!native) return 0;
    ((void (*)(void *, float *, const void *))(g_base + AB_position_get))
        ((void *)native, eye, NULL);
    for (int i = 0; i < 3; ++i)
        if (!isfinite(eye[i]) || fabsf(eye[i]) > 100000.f) return 0;
    *camera_out = camera;
    return 1;
}
static void ch_extend_camera(void *camera, int scene, so2_chams_response *response) {
    const uintptr_t native = ch_native(camera);
    if (g_camera_handle && (native != g_camera_native || scene != g_camera_scene)) {
        ch_restore_camera();
        g_camera_game_override = 0;
    }
    const float current = ((float (*)(void *, const void *))(g_base + CH_CAMERA_FAR_GET))
        (camera, NULL);
    response->camera_far_clip = current;
    if (g_camera_handle) {
        if (isfinite(current) && fabsf(current - g_camera_applied_far) < .01f) {
            response->camera_far_clip_applied = 1;
            return;
        }
        /* The game changed this camera while our override was active. Its
         * new value is authoritative; stop writing until the next scene. */
        ch_release(&g_camera_handle);
        g_camera_native = 0;
        g_camera_game_override = 1;
    }
    if (g_camera_game_override) return;
    if (!isfinite(current) || current < 10.f || current > 5000.f ||
        current >= CH_FAR_CLIP_METERS) return;
    if (!g_camera_handle) {
        g_camera_handle = ch_hold(camera);
        if (!g_camera_handle) return;
        g_camera_native = native;
        g_camera_scene = scene;
        g_camera_original_far = current;
        g_camera_applied_far = CH_FAR_CLIP_METERS;
    }
    ((void (*)(void *, float, const void *))(g_base + CH_CAMERA_FAR_SET))
        (camera, CH_FAR_CLIP_METERS, NULL);
    response->camera_far_clip_applied = 1;
    response->camera_far_clip = CH_FAR_CLIP_METERS;
}
static void ch_actor_position(uintptr_t actor, float position[3],
                              so2_chams_result *result) {
    uintptr_t view = 0, transform = 0, klass = 0, native = 0;
    result->position_stage = SO2_CHAMS_POSITION_VIEW;
    if (!ch_read_pointer(actor + 0x68, &view) || !ch_pointer(view)) return;
    result->transform_diagnostics |= SO2_CHAMS_DIAG_EXTRA_OBJECT;
    result->position_stage = SO2_CHAMS_POSITION_TRANSFORM;
    if (!ch_read_pointer(view + 0x28, &transform) || !ch_pointer(transform) ||
        !ch_readable(transform, 0x18)) return;
    result->transform_diagnostics |= SO2_CHAMS_DIAG_POINTER;
    result->position_stage = SO2_CHAMS_POSITION_CLASS;
    if (!ch_read_pointer(transform, &klass) || !ch_pointer(klass) ||
        !ch_readable(klass, sizeof(uintptr_t))) return;
    result->transform_diagnostics |= SO2_CHAMS_DIAG_CLASS_POINTER;
    if (ch_class_named(transform, "Transform"))
        result->transform_diagnostics |= SO2_CHAMS_DIAG_CLASS_NAME;
    /* dwc+0x28 is a typed Transform field. The name read is diagnostic;
     * structural validation matches the host's typed-field reads. */
    result->position_stage = SO2_CHAMS_POSITION_NATIVE;
    if (!ch_read_pointer(transform + 0x10, &native) || !ch_pointer(native)) return;
    result->transform_diagnostics |= SO2_CHAMS_DIAG_NATIVE_POINTER;
    if (!ch_readable(native, sizeof(uintptr_t))) return;
    result->transform_diagnostics |= SO2_CHAMS_DIAG_NATIVE_READABLE;
    result->position_stage = SO2_CHAMS_POSITION_ALIVE;
    if (!ch_alive((void *)transform)) return;
    result->transform_diagnostics |= SO2_CHAMS_DIAG_ALIVE;
    result->position_stage = SO2_CHAMS_POSITION_FINITE;
    ((void (*)(void *, float *, const void *))(g_base + AB_position_get))
        ((void *)native, position, NULL);
    for (int i = 0; i < 3; ++i)
        if (!isfinite(position[i]) || fabsf(position[i]) > 100000.f) {
            position[0] = position[1] = position[2] = NAN;
            return;
        }
    result->transform_diagnostics |= SO2_CHAMS_DIAG_EXTRA_VALID;
    result->position_stage = SO2_CHAMS_POSITION_READY;
}
static int ch_actor_body(const so2_chams_target *target, void **body_out,
                         float position[3], so2_chams_result *result) {
    const uintptr_t actor = (uintptr_t)target->actor_key;
    uintptr_t stats = 0, parts = 0, array = 0, bindings = 0;
    uint8_t owner = 0, kind = 0;
    uint16_t instance = 0, hp = 0;
    uint64_t count = 0;
    position[0] = position[1] = position[2] = NAN;
    result->stage = SO2_CHAMS_STAGE_CLASS;
    if (!ch_actor_class(actor)) return 0;
    result->stage = SO2_CHAMS_STAGE_READ_IDENTITY;
    if (!ch_readable(actor + 0x14, 4) ||
        !ch_read_pointer(actor + 0x70, &stats)) return 0;
    memcpy(&owner, (const void *)(actor + 0x14), 1);
    memcpy(&kind, (const void *)(actor + 0x15), 1);
    memcpy(&instance, (const void *)(actor + 0x16), 2);
    result->stage = SO2_CHAMS_STAGE_IDENTITY;
    if (owner != target->owner || kind != 1 || instance != target->instance)
        return 0;
    result->stage = SO2_CHAMS_STAGE_STATS;
    if (!ch_pointer(stats) || !ch_readable(stats + 0x10, sizeof(hp)))
        return 0;
    memcpy(&hp, (const void *)(stats + 0x10), sizeof(hp));
    result->stage = SO2_CHAMS_STAGE_HEALTH;
    if (!hp) return 0;
    ch_actor_position(actor, position, result);
    /* The actor can remain valid after Unity releases its body model. Keep
     * the position so a distant missing renderer is visible in telemetry. */
    result->stage = SO2_CHAMS_STAGE_PARTS;
    if (!ch_read_pointer(actor + 0x28, &parts) || !ch_pointer(parts) ||
        !ch_read_pointer(parts + 0x20, &array) || !ch_pointer(array) ||
        !ch_readable(array + 0x18, sizeof(count))) return 1;
    memcpy(&count, (const void *)(array + 0x18), sizeof(count));
    if (!count || count > 128 ||
        !ch_readable(array + 0x20, (size_t)count * sizeof(uintptr_t))) return 1;
    if (target->model_key && target->bindings_key) {
        result->stage = SO2_CHAMS_STAGE_MODEL_IN_PARTS;
        for (uint64_t i = 0; i < count; ++i) {
            uintptr_t model = 0;
            memcpy(&model, (const void *)(array + 0x20 + i * 8), sizeof(model));
            if (model == (uintptr_t)target->model_key) {
                bindings = (uintptr_t)target->bindings_key;
                break;
            }
        }
        if (!bindings) return 1;
        uintptr_t actual_bindings = 0, dictionary = 0;
        result->stage = SO2_CHAMS_STAGE_MODEL_BINDINGS;
        if (!ch_read_pointer((uintptr_t)target->model_key + 0x30,
                             &actual_bindings) || actual_bindings != bindings)
            return 1;
        result->stage = SO2_CHAMS_STAGE_BINDINGS_OBJECT;
        if (!ch_read_pointer(bindings + 0x20, &dictionary) ||
            !ch_pointer(dictionary)) return 1;
    } else {
        for (uint64_t i = 0; i < count; ++i) {
            uintptr_t model = 0, candidate = 0, dictionary = 0;
            memcpy(&model, (const void *)(array + 0x20 + i * 8), sizeof(model));
            if (!ch_class_named(model, "jgi") ||
                !ch_read_pointer(model + 0x30, &candidate) ||
                !ch_class_named(candidate, "CharacterBindings") ||
                !ch_read_pointer(candidate + 0x20, &dictionary) ||
                !ch_class_named(dictionary, "BonesDictionary")) continue;
            bindings = candidate;
            break;
        }
        result->stage = SO2_CHAMS_STAGE_BINDINGS;
        if (!bindings) return 1;
    }
    uintptr_t body = 0, native = 0, klass = 0;
    result->stage = SO2_CHAMS_STAGE_BODY_POINTER;
    if (!ch_read_pointer(bindings + 0x38, &body) || !ch_pointer(body) ||
        !ch_readable(body, 0x18)) return 1;
    result->body_diagnostics |= SO2_CHAMS_DIAG_POINTER;
    result->stage = SO2_CHAMS_STAGE_BODY_CLASS;
    if (!ch_read_pointer(body, &klass) || !ch_pointer(klass) ||
        !ch_readable(klass, sizeof(uintptr_t))) return 1;
    result->body_diagnostics |= SO2_CHAMS_DIAG_CLASS_POINTER;
    if (ch_class_named(body, "SkinnedMeshRenderer"))
        result->body_diagnostics |= SO2_CHAMS_DIAG_CLASS_NAME;
    /* CharacterBindings+0x38 is typed SkinnedMeshRenderer in this image.
     * A class-name lookup failure alone must not reject a valid renderer. */
    result->stage = SO2_CHAMS_STAGE_BODY_NATIVE;
    if (!ch_read_pointer(body + 0x10, &native) || !ch_pointer(native)) return 1;
    result->body_diagnostics |= SO2_CHAMS_DIAG_NATIVE_POINTER;
    result->stage = SO2_CHAMS_STAGE_BODY_NATIVE_READABLE;
    if (!ch_readable(native, sizeof(uintptr_t))) return 1;
    result->body_diagnostics |= SO2_CHAMS_DIAG_NATIVE_READABLE;
    result->stage = SO2_CHAMS_STAGE_BODY_ALIVE;
    if (!ch_alive((void *)body)) return 1;
    result->body_diagnostics |= SO2_CHAMS_DIAG_ALIVE;
    void *bones = ((void *(*)(void *, const void *))(g_base + AB_skinned_bones))
        ((void *)body, NULL);
    result->stage = SO2_CHAMS_STAGE_BONES_OBJECT;
    if (!ch_readable((uintptr_t)bones, sizeof(ch_array))) return 1;
    result->body_diagnostics |= SO2_CHAMS_DIAG_EXTRA_OBJECT;
    result->stage = SO2_CHAMS_STAGE_BONES_LENGTH;
    if (((const ch_array *)bones)->length != 69) return 1;
    result->body_diagnostics |= SO2_CHAMS_DIAG_EXTRA_VALID;
    *body_out = (void *)body;
    result->stage = SO2_CHAMS_STAGE_READY;
    return 2;
}
static int ch_lod_type(void) {
    if (g_lod_type_handle) return 1;
    static const char name[] = "UnityEngine.LODGroup, UnityEngine.CoreModule";
    uint16_t chars[sizeof(name) - 1];
    for (size_t i = 0; i < sizeof(chars) / sizeof(chars[0]); ++i)
        chars[i] = (uint16_t)name[i];
    void *managed_name = ((void *(*)(void *, const uint16_t *, int, int, const void *))
        (g_base + AB_string_create))(NULL, chars, 0, (int)(sizeof(name) - 1), NULL);
    if (!managed_name) return 0;
    void *type = ((void *(*)(void *, const void *))(g_base + AB_type_get))
        (managed_name, NULL);
    g_lod_type_handle = ch_hold(type);
    return g_lod_type_handle != 0;
}
static void *ch_lod_group(void *body, int *lod_count) {
    *lod_count = -1;
    if (!ch_lod_type()) return NULL;
    void *type = ch_object(g_lod_type_handle);
    if (!type) return NULL;
    void *lod = ((void *(*)(void *, void *, bool, const void *))
        (g_base + CH_COMPONENT_PARENT))(body, type, false, NULL);
    if (!ch_class_named((uintptr_t)lod, "LODGroup") ||
        !ch_alive(lod) || !ch_native(lod)) return NULL;
    const int count = ((int (*)(void *, const void *))(g_base + CH_LOD_COUNT_GET))
        (lod, NULL);
    if (count < 0 || count > 16) return NULL;
    *lod_count = count;
    return lod;
}
static ch_renderer_state *ch_state_for(const so2_chams_target *target) {
    ch_renderer_state *free_slot = NULL;
    for (size_t i = 0; i < SO2_CHAMS_MAX_TARGETS; ++i) {
        ch_renderer_state *state = &g_renderers[i];
        if (state->body_handle && state->actor_key == target->actor_key &&
            state->owner == target->owner && state->instance == target->instance)
            return state;
        if (!state->body_handle && !free_slot) free_slot = state;
    }
    return free_slot;
}
static void ch_culling_config(uintptr_t actor, so2_chams_result *result) {
    uintptr_t config = 0;
    uint8_t fields[6];
    if (!ch_read_pointer(actor + 0x88, &config) || !ch_pointer(config) ||
        !ch_readable(config + 0x10, sizeof(fields))) return;
    memcpy(fields, (const void *)(config + 0x10), sizeof(fields));
    /* ake.rukz is a typed qdp field. Keep the probe read only, and reject
     * implausible layouts before publishing any culling classification. */
    if (fields[1] > 2 || fields[0] > 1 || fields[2] > 1 ||
        fields[3] > 1 || fields[4] > 1 || fields[5] > 1) return;
    result->culling_mode = fields[1];
    result->culling_flags = SO2_CHAMS_CULLING_VALID |
        (fields[0] ? SO2_CHAMS_CULLING_OXOV : 0) |
        (fields[2] ? SO2_CHAMS_CULLING_NKGH : 0) |
        (fields[3] ? SO2_CHAMS_CULLING_MQPA : 0) |
        (fields[4] ? SO2_CHAMS_CULLING_LWXT : 0) |
        (fields[5] ? SO2_CHAMS_CULLING_LDGM : 0);
}
static void ch_apply_target(const so2_chams_target *target, uint16_t flags,
                            uint64_t sequence, int scene, const float eye[3],
                            so2_chams_result *result) {
    result->actor_key = target->actor_key;
    result->instance = target->instance;
    result->owner = target->owner;
    result->distance_dm = -1;
    result->lod_count = -1;
    result->culling_mode = UINT8_MAX;
    float position[3];
    void *body = NULL;
    const int actor_stage = ch_actor_body(target, &body, position, result);
    if (!actor_stage) return;
    result->state |= SO2_CHAMS_VALID_ACTOR;
    ch_culling_config((uintptr_t)target->actor_key, result);
    if (isfinite(position[0]) && isfinite(position[1]) && isfinite(position[2])) {
        const double dx = (double)position[0] - eye[0];
        const double dy = (double)position[1] - eye[1];
        const double dz = (double)position[2] - eye[2];
        const double distance_dm = sqrt(dx * dx + dy * dy + dz * dz) * 10.0;
        if (isfinite(distance_dm) && distance_dm >= 0 && distance_dm <= 32767)
            result->distance_dm = (int16_t)lround(distance_dm);
    }
    if (actor_stage < 2) return;
    result->state |= SO2_CHAMS_VALID_BODY;
    const bool enabled = ((bool (*)(void *, const void *))(g_base + AB_renderer_enabled))
        (body, NULL);
    const bool offscreen = ((bool (*)(void *, const void *))
        (g_base + CH_SKIN_OFFSCREEN_GET))(body, NULL);
    if (enabled) result->state |= SO2_CHAMS_RENDERER_ENABLED;
    if (offscreen) result->state |= SO2_CHAMS_OFFSCREEN_WAS_ON;
    int lod_count = -1;
    void *lod = ch_lod_group(body, &lod_count);
    const bool lod_enabled = lod &&
        ((bool (*)(void *, const void *))(g_base + CH_LOD_ENABLED_GET))
            (lod, NULL);
    if (lod) {
        result->state |= SO2_CHAMS_LOD_GROUP;
        result->lod_count = (int8_t)lod_count;
    }
    if (lod_enabled) result->state |= SO2_CHAMS_LOD_ENABLED;
    const bool far = result->distance_dm >= 400;
    const bool skin_requested = far && (flags & SO2_CHAMS_SKIN_OFFSCREEN);
    const bool renderer_requested = far && (flags & SO2_CHAMS_FORCE_RENDERER);
    if (!(skin_requested || renderer_requested ||
          (flags & SO2_CHAMS_FORCE_LOD))) return;
    ch_renderer_state *state = ch_state_for(target);
    if (!state) return;
    const uintptr_t native = ch_native(body);
    if (state->body_handle && state->body_native != native)
        ch_restore_renderer(state);
    if (!state->body_handle) {
        state->body_handle = ch_hold(body);
        if (!state->body_handle) return;
        state->body_native = native;
        state->actor_key = target->actor_key;
        state->instance = target->instance;
        state->owner = target->owner;
        state->skin_original = offscreen;
        state->renderer_original = enabled;
    }
    state->seen_sequence = sequence;
    (void)scene;
    if (skin_requested && !offscreen) {
        ((void (*)(void *, bool, const void *))(g_base + CH_SKIN_OFFSCREEN_SET))
            (body, true, NULL);
        state->skin_changed = ((bool (*)(void *, const void *))
            (g_base + CH_SKIN_OFFSCREEN_GET))(body, NULL);
    }
    if (state->skin_changed) result->state |= SO2_CHAMS_OFFSCREEN_APPLIED;
    if (!skin_requested) ch_restore_skin(state);
    if (renderer_requested && !enabled) {
        ((void (*)(void *, bool, const void *))(g_base + CH_RENDERER_ENABLED_SET))
            (body, true, NULL);
        if (((bool (*)(void *, const void *))(g_base + AB_renderer_enabled))
                (body, NULL)) {
            state->renderer_changed = 1;
            result->state |= SO2_CHAMS_RENDERER_ENABLED;
        }
    }
    if (!renderer_requested) ch_restore_enabled(state);
    if (!(flags & SO2_CHAMS_FORCE_LOD) || !lod_enabled || lod_count <= 0)
        ch_restore_lod(state);
    if ((flags & SO2_CHAMS_FORCE_LOD) && lod_enabled && lod_count > 0) {
        const uintptr_t lod_native = ch_native(lod);
        if (state->lod_handle && state->lod_native != lod_native) {
            ch_restore_lod(state);
        }
        if (!state->lod_handle) {
            state->lod_handle = ch_hold(lod);
            state->lod_native = lod_native;
        }
        if (state->lod_handle) {
            ((void (*)(void *, int, const void *))(g_base + CH_LOD_FORCE))
                (lod, 0, NULL);
            state->lod_forced = 1;
            result->state |= SO2_CHAMS_LOD_APPLIED;
        }
    }
}
static int ch_request_valid(const so2_chams_request *request) {
    if (request->magic != SO2_CHAMS_REQUEST_MAGIC ||
        request->version != SO2_CHAMS_VERSION ||
        request->size != sizeof(*request) ||
        !request->epoch || !request->sequence ||
        request->guest_pid != (uint32_t)getpid() ||
        (request->flags & ~(SO2_CHAMS_SKIN_OFFSCREEN |
                            SO2_CHAMS_EXTEND_FAR_CLIP |
                            SO2_CHAMS_FORCE_LOD |
                            SO2_CHAMS_FORCE_RENDERER)) ||
        request->target_count > SO2_CHAMS_MAX_TARGETS) return 0;
    for (unsigned i = 0; i < request->target_count; ++i) {
        const so2_chams_target *target = &request->targets[i];
        if (!ch_pointer((uintptr_t)target->actor_key) ||
            (!!target->model_key != !!target->bindings_key) ||
            (target->model_key && !ch_pointer((uintptr_t)target->model_key)) ||
            (target->bindings_key && !ch_pointer((uintptr_t)target->bindings_key)) ||
            target->owner < 1 || target->owner > 63 ||
            !target->instance || target->reserved) return 0;
        for (unsigned j = 0; j < i; ++j)
            if (request->targets[j].actor_key == target->actor_key) return 0;
    }
    return 1;
}
static int ch_send_all(int fd, const void *data, size_t length) {
    const unsigned char *cursor = data;
    while (length) {
        const ssize_t sent = send(fd, cursor, length, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (sent > 0) { cursor += sent; length -= (size_t)sent; continue; }
        if (sent < 0 && errno == EINTR) continue;
        if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct pollfd item = {fd, POLLOUT, 0};
            if (poll(&item, 1, 100) > 0 && (item.revents & POLLOUT)) continue;
        }
        return 0;
    }
    return 1;
}
static void *ch_worker(void *unused) {
    (void)unused;
    const char *host = getenv("SO2_CHAMS_HOST");
    if (!host || !*host) host = getenv("SO2_SILENT_HOST");
    if (!host || !*host) host = "10.0.2.2";
    struct in_addr host_address;
    if (inet_pton(AF_INET, host, &host_address) != 1) {
        __android_log_print(ANDROID_LOG_ERROR, CH_TAG, "invalid host=%s", host);
        atomic_store(&g_worker_started, 0);
        return NULL;
    }
    for (;;) {
        so2_readable_maps_refresh();
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) { usleep(250000); continue; }
        struct sockaddr_in address;
        memset(&address, 0, sizeof(address));
        address.sin_family = AF_INET;
        address.sin_addr = host_address;
        address.sin_port = htons(SO2_CHAMS_PORT);
        if (connect(fd, (struct sockaddr *)&address, sizeof(address)) != 0) {
            close(fd);
            usleep(250000);
            continue;
        }
        atomic_store(&g_connected, 1);
        __android_log_print(ANDROID_LOG_INFO, CH_TAG,
                            "connected port=%u", SO2_CHAMS_PORT);
        so2_chams_request incoming;
        size_t have = 0;
        for (;;) {
            so2_readable_maps_refresh();
            so2_chams_response outgoing;
            int send_response = 0;
            pthread_mutex_lock(&g_mailbox_lock);
            if (g_response_pending) {
                outgoing = g_response;
                g_response_pending = 0;
                send_response = 1;
            }
            pthread_mutex_unlock(&g_mailbox_lock);
            if (send_response && !ch_send_all(fd, &outgoing, sizeof(outgoing))) break;
            struct pollfd item = {fd, POLLIN, 0};
            const int ready = poll(&item, 1, 15);
            if (ready < 0) { if (errno == EINTR) continue; break; }
            if (!ready) continue;
            if (item.revents & (POLLERR | POLLHUP | POLLNVAL)) break;
            if (!(item.revents & POLLIN)) continue;
            const ssize_t got = recv(fd, (unsigned char *)&incoming + have,
                                     sizeof(incoming) - have, MSG_DONTWAIT);
            if (got < 0 && (errno == EINTR || errno == EAGAIN ||
                            errno == EWOULDBLOCK)) continue;
            if (got <= 0) break;
            have += (size_t)got;
            if (have != sizeof(incoming)) continue;
            have = 0;
            if (!ch_request_valid(&incoming)) continue;
            pthread_mutex_lock(&g_mailbox_lock);
            g_request = incoming;
            g_request_received_ms = ch_milliseconds();
            g_request_pending = 1;
            atomic_store(&g_last_received_ms, g_request_received_ms);
            pthread_mutex_unlock(&g_mailbox_lock);
        }
        close(fd);
        atomic_store(&g_connected, 0);
        pthread_mutex_lock(&g_mailbox_lock);
        g_request_pending = 0;
        g_response_pending = 0;
        pthread_mutex_unlock(&g_mailbox_lock);
        usleep(250000);
    }
}
void so2_chams_set_unity_base(uintptr_t address) {
    atomic_store_explicit(&g_selected_base, address, memory_order_release);
}
void so2_chams_start(void) {
    if (atomic_exchange_explicit(&g_worker_started, 1, memory_order_acq_rel))
        return;
    pthread_t worker;
    if (pthread_create(&worker, NULL, ch_worker, NULL) == 0)
        pthread_detach(worker);
    else
        atomic_store_explicit(&g_worker_started, 0, memory_order_release);
}
void so2_chams_game_tick(void) {
    const uint64_t now = ch_milliseconds();
    const uint64_t received = atomic_load(&g_last_received_ms);
    if (!atomic_load(&g_connected) || !received || now < received ||
        now - received > CH_IDLE_RESTORE_MS) {
        ch_restore_all();
        return;
    }
    if (pthread_mutex_trylock(&g_mailbox_lock)) return;
    const int pending = g_request_pending;
    so2_chams_request request;
    uint64_t request_received_ms = 0;
    if (pending) {
        request = g_request;
        request_received_ms = g_request_received_ms;
        g_request_pending = 0;
    }
    pthread_mutex_unlock(&g_mailbox_lock);
    if (!pending) return;

    so2_chams_response response;
    memset(&response, 0, sizeof(response));
    response.magic = SO2_CHAMS_RESPONSE_MAGIC;
    response.version = SO2_CHAMS_VERSION;
    response.size = sizeof(response);
    response.epoch = request.epoch;
    response.sequence = request.sequence;
    response.guest_pid = (uint32_t)getpid();
    response.flags = request.flags;
    response.target_count = request.target_count;
    for (unsigned i = 0; i < request.target_count; ++i) {
        response.targets[i].actor_key = request.targets[i].actor_key;
        response.targets[i].owner = request.targets[i].owner;
        response.targets[i].instance = request.targets[i].instance;
        response.targets[i].distance_dm = -1;
        response.targets[i].lod_count = -1;
        response.targets[i].culling_mode = UINT8_MAX;
    }
    if (request.epoch != g_epoch || request.sequence <= g_last_sequence) {
        ch_restore_all();
        g_epoch = request.epoch;
        g_last_sequence = 0;
    }
    g_last_sequence = request.sequence;
    const so2_memory_ranges *maps = so2_readable_maps_acquire();
    g_maps = maps;
    if (maps && now >= request_received_ms &&
        now - request_received_ms <= CH_MAX_REQUEST_AGE_MS && ch_bind() &&
        ((bool (*)(const void *))(g_base + AB_main_thread))(NULL)) {
        const int scene = ((int (*)(const void *))(g_base + AB_scene_active))(NULL);
        response.scene = scene;
        if (scene != g_scene) {
            ch_restore_all();
            g_scene = scene;
            g_camera_game_override = 0;
        }
        void *camera = NULL;
        float eye[3] = {NAN, NAN, NAN};
        if (ch_camera(&camera, eye)) {
            response.camera_valid = 1;
            response.camera_far_clip =
                ((float (*)(void *, const void *))(g_base + CH_CAMERA_FAR_GET))
                    (camera, NULL);
            if ((request.flags & SO2_CHAMS_EXTEND_FAR_CLIP) &&
                request.target_count)
                ch_extend_camera(camera, scene, &response);
            else { ch_restore_camera(); g_camera_game_override = 0; }
            /* Release old actors first so the bounded 16-slot table has room
             * when all identities change in one snapshot. */
            for (size_t slot = 0; slot < SO2_CHAMS_MAX_TARGETS; ++slot) {
                ch_renderer_state *state = &g_renderers[slot];
                if (!state->body_handle) continue;
                int present = 0;
                for (unsigned i = 0; i < request.target_count; ++i)
                    if (request.targets[i].actor_key == state->actor_key &&
                        request.targets[i].owner == state->owner &&
                        request.targets[i].instance == state->instance) {
                        present = 1;
                        break;
                    }
                if (!present) ch_restore_renderer(state);
            }
            for (unsigned i = 0; i < request.target_count; ++i)
                ch_apply_target(&request.targets[i], request.flags,
                    request.sequence, scene, eye, &response.targets[i]);
            for (size_t i = 0; i < SO2_CHAMS_MAX_TARGETS; ++i)
                if (g_renderers[i].body_handle &&
                    g_renderers[i].seen_sequence != request.sequence)
                    ch_restore_renderer(&g_renderers[i]);
        } else ch_restore_all();
    } else ch_restore_all();
    if (maps) so2_readable_maps_release();
    g_maps = NULL;
    if (now >= g_next_log) {
        unsigned bodies = 0, enabled = 0, applied = 0, lod = 0, far = 0;
        for (unsigned i = 0; i < response.target_count; ++i) {
            const so2_chams_result *r = &response.targets[i];
            bodies += !!(r->state & SO2_CHAMS_VALID_BODY);
            enabled += !!(r->state & SO2_CHAMS_RENDERER_ENABLED);
            applied += !!(r->state & SO2_CHAMS_OFFSCREEN_APPLIED);
            lod += !!(r->state & SO2_CHAMS_LOD_GROUP);
            far += r->distance_dm > 400;
        }
        __android_log_print(ANDROID_LOG_INFO, CH_TAG,
            "scene=%d camera=%u clip=%.1f targets=%u body=%u enabled=%u offscreen_applied=%u lod=%u far40=%u flags=0x%x",
            response.scene, response.camera_valid, response.camera_far_clip,
            response.target_count, bodies, enabled, applied, lod, far,
            response.flags);
        g_next_log = now + 3000;
    }
    pthread_mutex_lock(&g_mailbox_lock);
    g_response = response;
    g_response_pending = 1;
    pthread_mutex_unlock(&g_mailbox_lock);
}
