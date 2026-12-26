#define _GNU_SOURCE
#include "bundle_runtime.h"
#include "bundle_protocol.h"
#include "bundle_profile.h"
#ifdef SO2_FOG_RUNTIME
#include "fog_settings.h"
#endif
#include <arpa/inet.h>
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#if !defined(SO2_MODEL_RUNTIME) && !defined(SO2_FOG_RUNTIME) && !defined(SO2_SKY_RUNTIME) && !defined(SO2_KNIFE_RUNTIME)
#include <android/log.h>
#endif

#define FN(name, type) ((type)(base + AB_##name))
typedef void *(*get_fn)(void *, const void *);
typedef void *(*static_get_fn)(const void *);
typedef struct { void *klass, *monitor, *bounds; uintptr_t length; unsigned char data[]; } managed_array;
typedef struct { void *klass, *monitor; int32_t length; uint16_t chars[]; } managed_string;
static uintptr_t base;
static _Atomic uintptr_t selected_base;
#ifdef SO2_MODEL_RUNTIME
static _Atomic uintptr_t model_actor;
static _Atomic uintptr_t model_body_model, model_bindings, model_binding_actor;
static _Atomic uintptr_t model_body_view;
static _Atomic unsigned model_owner, model_instance;
static _Atomic uint64_t model_actor_updated;
static int model_visible;
static int model_camera_hidden;
static int model_waiting_for_rig;
static int model_wait_stage, model_rig_failure, model_reported_rig_failure;
typedef struct {
    uintptr_t handle;
    void *native;
    int was_enabled;
    int suppressed;
} model_renderer_state;
static model_renderer_state model_renderers[3];
static uintptr_t model_renderer_actor, model_renderer_model;
static unsigned model_renderer_owner, model_renderer_instance;
static uint64_t model_next_renderer_scan;
static uintptr_t model_skinned_type, model_custom_renderer;
static uintptr_t model_custom_bones, model_custom_root;
static uintptr_t model_rig_actor;
static void *model_rig_body_native, *model_rig_custom_native;
static uintptr_t model_rig_retry_actor;
static void *model_rig_retry_body_native, *model_rig_retry_instance_native;
static uint64_t model_next_rig_retry;
#endif
static _Atomic uint64_t last_frame;
static uintptr_t gameobject_type;
static uintptr_t bundle_handle, instance_handle, request_handle, next_bundle;
static unsigned phase, follow_camera;
static uint32_t current_sequence;
static uint64_t phase_started;
static char cache_dir[768], pending_file[1024], active_file[1024];
static so2_bundle_request current;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static so2_bundle_request queued;
static char queued_file[1024];
static int has_queue;
static _Atomic int started, ready, busy;
#ifdef SO2_FOG_RUNTIME
static _Atomic int fog_disconnect_requested;
static int fog_cleanup_pending;
typedef struct {
    int saved, scene, enabled, mode;
    float start, end, density, color[4];
    float applied_start, applied_end, applied_density, applied_color[4];
} fog_render_state;
static fog_render_state fog_render;
static uintptr_t fog_renderer_type, fog_material_handle;
static void *fog_material_native;
static int fog_tint_property_id, fog_material_controlled;
static float fog_original_tint[4];
#endif
#ifdef SO2_SKY_RUNTIME
static _Atomic int sky_disconnect_requested;
static int sky_cleanup_pending;
static uintptr_t sky_camera_handle, sky_original_handle;
static void *sky_camera_native, *sky_material_native;
static int sky_original_flags, sky_scene, sky_applied, sky_overridden;
static uint64_t sky_next_probe;
#endif
static so2_bundle_reply status = {SO2_BUNDLE_MAGIC, 0, SO2_BUNDLE_WAITING, 0,
    "Waiting for Unity main-thread callback"};

static uint64_t milliseconds(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000 + (unsigned)t.tv_nsec / 1000000;
}
static void report(uint32_t state, const char *message) {
    pthread_mutex_lock(&lock);
    status.sequence = current_sequence;
    status.state = state;
    status.loaded = instance_handle != 0;
    snprintf(status.message, sizeof(status.message), "%s", message);
    pthread_mutex_unlock(&lock);
}
static uintptr_t hold(void *object) {
    return object ? FN(gc_alloc, uintptr_t (*)(void *, int, const void *))(object, 2, NULL) : 0;
}
static void *object(uintptr_t handle) {
    return handle ? FN(gc_target, get_fn)(&handle, NULL) : NULL;
}
static void release(uintptr_t *handle) {
    if (*handle) FN(gc_free, void (*)(uintptr_t *, const void *))(handle, NULL);
    *handle = 0;
}
static int alive(void *p) {
    return p && FN(alive, bool (*)(void *, const void *))(p, NULL);
}
static void *managed(const char *utf8) {
    uint16_t text[2048];
    size_t n = 0;
    const unsigned char *s = (const unsigned char *)utf8;
    while (*s && n + 2 < sizeof(text) / sizeof(text[0])) {
        uint32_t cp = *s++;
        int extra = 0;
        if (cp >= 0xf0 && cp <= 0xf4) { cp &= 7; extra = 3; }
        else if (cp >= 0xe0 && cp <= 0xef) { cp &= 15; extra = 2; }
        else if (cp >= 0xc2 && cp <= 0xdf) { cp &= 31; extra = 1; }
        else if (cp >= 0x80) return NULL;
        int count = extra;
        while (extra--) {
            if ((*s & 0xc0) != 0x80) return NULL;
            cp = (cp << 6) | (*s++ & 63);
        }
        if ((count == 1 && cp < 0x80) || (count == 2 && cp < 0x800) ||
            (count == 3 && cp < 0x10000) || cp > 0x10ffff ||
            (cp >= 0xd800 && cp <= 0xdfff)) return NULL;
        if (cp >= 0x10000) { cp -= 0x10000; text[n++] = (uint16_t)(0xd800 + (cp >> 10)); text[n++] = (uint16_t)(0xdc00 + (cp & 1023)); }
        else text[n++] = (uint16_t)cp;
    }
    if (*s) return NULL;
    /* String.CreateString is an instance wrapper; its unused this is x0. */
    return FN(string_create, void *(*)(void *, const uint16_t *, int, int, const void *))(NULL, text, 0, (int)n, NULL);
}
static int ascii_string(void *p, char *out, size_t size) {
    const managed_string *s = p;
    if (!s || s->length < 0 || (size_t)s->length >= size) return 0;
    for (int i = 0; i < s->length; ++i) {
        if (!s->chars[i] || s->chars[i] > 127) return 0;
        out[i] = (char)s->chars[i];
    }
    out[s->length] = 0;
    return 1;
}
static void *type(const char *name) {
    void *s = managed(name);
    return s ? FN(type_get, get_fn)(s, NULL) : NULL;
}
static int readable(uintptr_t address, size_t length) {
    FILE *f = fopen("/proc/self/maps", "re");
    if (!f) return 0;
    char line[512], perms[5];
    unsigned long long a, b;
    int found = 0;
    while (fgets(line, sizeof(line), f)) {
        if (sscanf(line, "%llx-%llx %4s", &a, &b, perms) == 3 && perms[0] == 'r' &&
            address >= a && address < b && length <= b - address) { found = 1; break; }
    }
    fclose(f);
    return found;
}
#ifdef SO2_MODEL_RUNTIME
typedef struct { uintptr_t begin, end; } model_memory_range;
/* Unity/BlueStacks can create thousands of VMAs; a truncated cache once made
 * fresh Transform[] allocations look invalid while the older actor was valid. */
static model_memory_range model_ranges[16384];
static size_t model_range_count;
static uint64_t model_ranges_at;
static int model_ranges_truncated;
static void model_refresh_ranges(void) {
    FILE *f = fopen("/proc/self/maps", "re");
    model_range_count = 0;
    model_ranges_truncated = 0;
    model_ranges_at = milliseconds();
    if (!f) { model_ranges_truncated = 1; return; }
    char line[512], perms[5];
    unsigned long long begin, end;
    while (fgets(line, sizeof(line), f)) {
        if (sscanf(line, "%llx-%llx %4s", &begin, &end, perms) == 3 &&
            perms[0] == 'r' && end > begin) {
            if (model_range_count < sizeof(model_ranges) / sizeof(model_ranges[0]))
                model_ranges[model_range_count++] =
                    (model_memory_range){(uintptr_t)begin, (uintptr_t)end};
            else model_ranges_truncated = 1;
        }
    }
    fclose(f);
}
static int model_readable(uintptr_t address, size_t length) {
    if (!address || !length || length > UINTPTR_MAX - address) return 0;
    uint64_t now = milliseconds();
    if (!model_ranges_at || now - model_ranges_at > 250) model_refresh_ranges();
    size_t lo = 0, hi = model_range_count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (address < model_ranges[mid].begin) hi = mid;
        else if (address >= model_ranges[mid].end) lo = mid + 1;
        else return length <= model_ranges[mid].end - address;
    }
    /* Only an overflowed cache needs a slower full scan. Ordinary misses
     * never reopen /proc/maps on every frame. */
    return model_ranges_truncated ? readable(address, length) : 0;
}
#endif
static int bind_profile(void) {
    uintptr_t selected = atomic_load(&selected_base);
    if (selected) {
        for (size_t i = 0; i < sizeof(ab_signatures) / sizeof(ab_signatures[0]); ++i) {
            uintptr_t p = selected + ab_signatures[i].rva;
            if (!readable(p, 16) || memcmp((void *)p, ab_signatures[i].bytes, 16)) return 0;
        }
        base = selected;
        return FN(main_thread, bool (*)(const void *))(NULL);
    }
    FILE *f = fopen("/proc/self/maps", "re");
    if (!f) return 0;
    uintptr_t candidates[16];
    size_t count = 0;
    char line[1024];
    while (fgets(line, sizeof(line), f) && count < 16) {
        unsigned long long start, end, offset;
        if (!strstr(line, "/libunity.so") || sscanf(line, "%llx-%llx %*s %llx", &start, &end, &offset) != 3 || offset != 0) continue;
        candidates[count++] = (uintptr_t)start;
    }
    fclose(f);
    for (size_t c = 0; c < count; ++c) {
        int matches = 1;
        for (size_t i = 0; i < sizeof(ab_signatures) / sizeof(ab_signatures[0]); ++i) {
            uintptr_t p = candidates[c] + ab_signatures[i].rva;
            if (!readable(p, 16) || memcmp((void *)p, ab_signatures[i].bytes, 16)) { matches = 0; break; }
        }
        if (matches) {
            base = candidates[c];
            if (FN(main_thread, bool (*)(const void *))(NULL)) return 1;
        }
    }
    base = 0;
    return 0;
}

#if !defined(SO2_MODEL_RUNTIME) && !defined(SO2_FOG_RUNTIME) && !defined(SO2_SKY_RUNTIME) && !defined(SO2_KNIFE_RUNTIME)
/* A scene/camera transition schedules one bounded, read-only Unity inventory.
 * The returned Renderer[] is rooted while it is sampled over several frames.
 * Names are checked before requesting a Renderer's sharedMaterials array. */
#define SKY_RENDERER_SAMPLE_CAP 768u
#define SKY_RENDERERS_PER_TICK 32u
#define SKY_CAMERA_LOG_CAP 12u
#define SKY_CANDIDATE_LOG_CAP 24u
static uintptr_t sky_renderer_type, sky_camera_type, sky_renderers;
static size_t sky_renderer_count, sky_renderer_samples, sky_renderer_next;
static unsigned sky_candidate_count, sky_candidate_logged, sky_priority_logged;

static int sky_array_count(void *pointer, size_t *count) {
    const uintptr_t p = (uintptr_t)pointer;
    if (!readable(p, sizeof(managed_array))) return 0;
    const managed_array *a = pointer;
    if (a->length > 65536 || a->length > (SIZE_MAX - sizeof(*a)) / sizeof(void *)) return 0;
    if (!readable(p, sizeof(*a) + (size_t)a->length * sizeof(void *))) return 0;
    *count = (size_t)a->length;
    return 1;
}

static void *sky_array_item(const managed_array *a, size_t i) {
    void *item = NULL;
    memcpy(&item, a->data + i * sizeof(item), sizeof(item));
    return item;
}

static void sky_object_name(void *p, char out[128]) {
    if (!alive(p) || !ascii_string(FN(object_name, get_fn)(p, NULL), out, 128))
        snprintf(out, 128, "<unavailable>");
}

static int sky_name_priority(const char *name) {
    static const char *terms[] = {
        "sky", "atmos", "horizon", "dome", "cloud", "sun", "weather", "background", "fog"
    };
    for (size_t t = 0; t < sizeof(terms) / sizeof(terms[0]); ++t) {
        const size_t n = strlen(terms[t]);
        for (const char *p = name; *p; ++p) {
            size_t k = 0;
            while (k < n && p[k] &&
                   ((p[k] >= 'A' && p[k] <= 'Z' ? p[k] + 32 : p[k]) == terms[t][k])) ++k;
            if (k == n) return t < 4 ? 2 : 1;
        }
    }
    return 0;
}

static void sky_log_material(const char *owner, void *material, size_t slot) {
    if (!alive(material)) return;
    char material_name[128], shader_name[128];
    sky_object_name(material, material_name);
    void *shader = FN(material_shader, get_fn)(material, NULL);
    sky_object_name(shader, shader_name);
    __android_log_print(ANDROID_LOG_INFO, "SO2SkyInv",
                        "renderer=%s slot=%zu material=%s shader=%s material_native=%p shader_native=%p",
                        owner, slot, material_name, shader_name,
                        *(void **)((char *)material + 0x10),
                        alive(shader) ? *(void **)((char *)shader + 0x10) : NULL);
}

static void sky_dump_cameras(void *main_camera_native) {
    if (!sky_camera_type) sky_camera_type = hold(type("UnityEngine.Camera, UnityEngine.CoreModule"));
    if (!sky_camera_type) {
        __android_log_print(ANDROID_LOG_WARN, "SO2SkyInv", "Camera type unresolved");
        return;
    }
    void *found = FN(objects_by_type, void *(*)(void *, int, const void *))(
        object(sky_camera_type), 0, NULL);
    uintptr_t handle = hold(found);
    size_t count = 0;
    managed_array *a = object(handle);
    if (!sky_array_count(a, &count)) {
        __android_log_print(ANDROID_LOG_WARN, "SO2SkyInv", "Camera array invalid");
        release(&handle);
        return;
    }
    __android_log_print(ANDROID_LOG_INFO, "SO2SkyInv", "cameras=%zu shown=%zu",
                        count, count < SKY_CAMERA_LOG_CAP ? count : (size_t)SKY_CAMERA_LOG_CAP);
    for (size_t i = 0; i < count && i < SKY_CAMERA_LOG_CAP; ++i) {
        void *camera = sky_array_item(a, i);
        if (!alive(camera)) continue;
        char name[128];
        sky_object_name(camera, name);
        void *target = FN(camera_target, get_fn)(camera, NULL);
        __android_log_print(ANDROID_LOG_INFO, "SO2SkyInv",
                            "camera[%zu]=%s native=%p main=%d flags=%d type=%d enabled=%d depth=%.3f target=%p",
                            i, name, *(void **)((char *)camera + 0x10),
                            *(void **)((char *)camera + 0x10) == main_camera_native,
                            FN(camera_clear_flags, int (*)(void *, const void *))(camera, NULL),
                            FN(camera_type, int (*)(void *, const void *))(camera, NULL),
                            FN(behaviour_enabled, bool (*)(void *, const void *))(camera, NULL),
                            (double)FN(camera_depth, float (*)(void *, const void *))(camera, NULL),
                            alive(target) ? *(void **)((char *)target + 0x10) : NULL);
    }
    release(&handle);
}

static void sky_begin_inventory(int scene, void *skybox, void *main_camera_native) {
    release(&sky_renderers);
    sky_renderer_count = sky_renderer_samples = sky_renderer_next = 0;
    sky_candidate_count = sky_candidate_logged = sky_priority_logged = 0;
    if (alive(skybox)) sky_log_material("RenderSettings.skybox", skybox, 0);
    else __android_log_print(ANDROID_LOG_INFO, "SO2SkyInv", "RenderSettings.skybox=null");
    sky_dump_cameras(main_camera_native);

    if (!sky_renderer_type)
        sky_renderer_type = hold(type("UnityEngine.Renderer, UnityEngine.CoreModule"));
    if (!sky_renderer_type) {
        __android_log_print(ANDROID_LOG_WARN, "SO2SkyInv", "Renderer type unresolved");
        return;
    }
    void *found = FN(objects_by_type, void *(*)(void *, int, const void *))(
        object(sky_renderer_type), 0, NULL);
    sky_renderers = hold(found);
    managed_array *a = object(sky_renderers);
    if (!sky_array_count(a, &sky_renderer_count)) {
        __android_log_print(ANDROID_LOG_WARN, "SO2SkyInv", "Renderer array invalid scene=%d", scene);
        release(&sky_renderers);
        return;
    }
    sky_renderer_samples = sky_renderer_count < SKY_RENDERER_SAMPLE_CAP ?
        sky_renderer_count : SKY_RENDERER_SAMPLE_CAP;
    __android_log_print(ANDROID_LOG_INFO, "SO2SkyInv",
                        "scene=%d renderers=%zu sampled=%zu truncated=%d",
                        scene, sky_renderer_count, sky_renderer_samples,
                        sky_renderer_count > SKY_RENDERER_SAMPLE_CAP);
    if (!sky_renderer_samples) release(&sky_renderers);
}

static void sky_inventory_tick(void) {
    if (!sky_renderers || sky_renderer_next >= sky_renderer_samples) return;
    managed_array *a = object(sky_renderers);
    /* The array was bounds-checked when captured and is rooted by sky_renderers;
     * managed arrays cannot resize. Avoid reparsing /proc/self/maps each frame. */
    if (!a || a->length != sky_renderer_count) {
        __android_log_print(ANDROID_LOG_WARN, "SO2SkyInv", "Renderer array unavailable during scan");
        release(&sky_renderers);
        return;
    }
    const size_t end = sky_renderer_next + SKY_RENDERERS_PER_TICK < sky_renderer_samples ?
        sky_renderer_next + SKY_RENDERERS_PER_TICK : sky_renderer_samples;
    for (; sky_renderer_next < end; ++sky_renderer_next) {
        const size_t index = sky_renderer_next * sky_renderer_count / sky_renderer_samples;
        void *renderer = sky_array_item(a, index);
        if (!alive(renderer)) continue;
        void *go = FN(component_gameobject, get_fn)(renderer, NULL);
        if (!alive(go)) continue;
        char name[128];
        sky_object_name(go, name);
        int priority = sky_name_priority(name);
        if (!priority) continue;
        ++sky_candidate_count;
        if (priority == 2 && sky_priority_logged >= 16) continue;
        if (priority == 1 && sky_candidate_logged - sky_priority_logged >= 8) continue;
        if (sky_candidate_logged >= SKY_CANDIDATE_LOG_CAP) continue;
        ++sky_candidate_logged;
        if (priority == 2) ++sky_priority_logged;
        void *materials = FN(renderer_shared_materials, get_fn)(renderer, NULL);
        uintptr_t handle = hold(materials);
        managed_array *m = object(handle);
        size_t material_count = 0;
        if (sky_array_count(m, &material_count)) {
            const size_t slots = material_count < 4 ? material_count : 4;
            __android_log_print(ANDROID_LOG_INFO, "SO2SkyInv",
                                "candidate=%s renderer_native=%p materials=%zu shown=%zu",
                                name, *(void **)((char *)renderer + 0x10), material_count, slots);
            for (size_t slot = 0; slot < slots; ++slot)
                sky_log_material(name, sky_array_item(m, slot), slot);
        } else {
            __android_log_print(ANDROID_LOG_WARN, "SO2SkyInv",
                                "candidate=%s material_array_invalid", name);
        }
        release(&handle);
    }
    if (sky_renderer_next >= sky_renderer_samples) {
        __android_log_print(ANDROID_LOG_INFO, "SO2SkyInv",
                            "scan_done renderers=%zu sampled=%zu candidates=%u logged=%u",
                            sky_renderer_count, sky_renderer_samples,
                            sky_candidate_count, sky_candidate_logged);
        release(&sky_renderers);
    }
}

/* Camera/scene state is observed once a second; the inventory itself is
 * captured only when that identity changes. No render state is modified. */
static void sky_probe(void) {
    static uint64_t next_probe;
    static void *last_camera, *last_skybox;
    static void *inventoried_camera;
    static int last_flags, last_scene, have_snapshot, have_null_camera_snapshot;
    static int inventoried_scene;
    const uint64_t now = milliseconds();
    if (now < next_probe) return;
    next_probe = now + 1000;

    void *camera = FN(camera, static_get_fn)(NULL);
    if (!alive(camera)) {
        if (!have_null_camera_snapshot || have_snapshot)
            __android_log_print(ANDROID_LOG_INFO, "SO2SkyDiag",
                                "camera=null clearFlags=unknown skybox=unknown");
        have_snapshot = 0;
        have_null_camera_snapshot = 1;
        release(&sky_renderers);
        inventoried_camera = NULL;
        return;
    }
    have_null_camera_snapshot = 0;
    /* UnityEngine.Object.m_CachedPtr is at +0x10 in this checked dump.  Use
     * native identity so a new managed wrapper does not create log spam. */
    void *camera_native = *(void **)((char *)camera + 0x10);
    int flags = FN(camera_clear_flags, int (*)(void *, const void *))(camera, NULL);
    void *skybox = FN(render_skybox, static_get_fn)(NULL);
    void *skybox_native = alive(skybox) ? *(void **)((char *)skybox + 0x10) : NULL;
    int scene = FN(scene_active, int (*)(const void *))(NULL);
    int skybox_changed = skybox_native != last_skybox;
    if (!have_snapshot || camera_native != last_camera ||
        skybox_native != last_skybox || flags != last_flags || scene != last_scene) {
        __android_log_print(ANDROID_LOG_INFO, "SO2SkyDiag",
                            "scene=%d camera=%p clearFlags=%d skybox=%p",
                            scene, camera_native, flags, skybox_native);
        last_camera = camera_native;
        last_skybox = skybox_native;
        last_flags = flags;
        last_scene = scene;
        have_snapshot = 1;
        if (inventoried_camera != camera_native || inventoried_scene != scene) {
            inventoried_camera = camera_native;
            inventoried_scene = scene;
            sky_begin_inventory(scene, skybox, camera_native);
        } else if (skybox_changed) {
            if (skybox_native) sky_log_material("RenderSettings.skybox", skybox, 0);
            else __android_log_print(ANDROID_LOG_INFO, "SO2SkyInv",
                                     "RenderSettings.skybox=null");
        }
    }
}
#endif

#ifdef SO2_FOG_RUNTIME
static void fog_read_color(float color[4]) {
    FN(render_fog_color_get, void (*)(float *, const void *))(color, NULL);
}

static void fog_write_color(const float color[4]) {
    FN(render_fog_color_set, void (*)(const float *, const void *))(color, NULL);
}

static void fog_forget_if_scene_changed(void) {
    if (fog_render.saved &&
        FN(scene_active, int (*)(const void *))(NULL) != fog_render.scene)
        memset(&fog_render, 0, sizeof(fog_render));
}

static int fog_capture(void) {
    fog_forget_if_scene_changed();
    if (fog_render.saved) return 1;
    fog_render_state next = {0};
    next.scene = FN(scene_active, int (*)(const void *))(NULL);
    next.enabled = FN(render_fog_get, bool (*)(const void *))(NULL);
    next.mode = FN(render_fog_mode_get, int (*)(const void *))(NULL);
    next.start = FN(render_fog_start_get, float (*)(const void *))(NULL);
    next.end = FN(render_fog_end_get, float (*)(const void *))(NULL);
    next.density = FN(render_fog_density_get, float (*)(const void *))(NULL);
    fog_read_color(next.color);
    if (!isfinite(next.start) || !isfinite(next.end) ||
        !isfinite(next.density)) return 0;
    for (size_t i = 0; i < 4; ++i)
        if (!isfinite(next.color[i])) return 0;
    next.saved = 1;
    fog_render = next;
    return 1;
}

static int fog_matches_applied(void) {
    if (!fog_render.saved ||
        !FN(render_fog_get, bool (*)(const void *))(NULL) ||
        FN(render_fog_mode_get, int (*)(const void *))(NULL) != 3 ||
        fabsf(FN(render_fog_start_get, float (*)(const void *))(NULL) -
              fog_render.applied_start) > .02f ||
        fabsf(FN(render_fog_end_get, float (*)(const void *))(NULL) -
              fog_render.applied_end) > .02f ||
        fabsf(FN(render_fog_density_get, float (*)(const void *))(NULL) -
              fog_render.applied_density) > .0002f) return 0;
    float color[4];
    fog_read_color(color);
    for (size_t i = 0; i < 4; ++i)
        if (!isfinite(color[i]) ||
            fabsf(color[i] - fog_render.applied_color[i]) > .005f) return 0;
    return 1;
}

static void fog_restore(void) {
    fog_forget_if_scene_changed();
    if (!fog_render.saved) return;
    /* Keep game-owned weather transitions: restore only when all render state
     * still matches the values written by this fog instance. */
    if (fog_matches_applied()) {
        FN(render_fog_start_set, void (*)(float, const void *))(fog_render.start, NULL);
        FN(render_fog_end_set, void (*)(float, const void *))(fog_render.end, NULL);
        FN(render_fog_density_set, void (*)(float, const void *))(fog_render.density, NULL);
        fog_write_color(fog_render.color);
        FN(render_fog_mode_set, void (*)(int, const void *))(fog_render.mode, NULL);
        FN(render_fog_set, void (*)(bool, const void *))(fog_render.enabled != 0, NULL);
    }
    memset(&fog_render, 0, sizeof(fog_render));
}

static void fog_clear_material(void) {
    void *material = object(fog_material_handle);
    if (alive(material) &&
        *(void **)((char *)material + 0x10) == fog_material_native) {
        FN(material_color_set,
           void (*)(void *, int, const float *, const void *))(
            fog_material_native, fog_tint_property_id, fog_original_tint, NULL);
        /* Renderer.material creates an instance-owned copy. Unity destroys
         * both it and the prefab on this main-thread frame. */
        FN(destroy, void (*)(void *, const void *))(material, NULL);
    }
    release(&fog_material_handle);
    fog_material_native = NULL;
    fog_material_controlled = 0;
    memset(fog_original_tint, 0, sizeof(fog_original_tint));
}

static int fog_adjust_wisp_alpha(void *instance, float intensity) {
    void *material = object(fog_material_handle);
    if (fog_material_handle &&
        (!alive(material) ||
         *(void **)((char *)material + 0x10) != fog_material_native))
        fog_clear_material();
    if (!fog_material_handle) {
        if (!fog_renderer_type)
            fog_renderer_type = hold(type(
                "UnityEngine.ParticleSystemRenderer, UnityEngine.ParticleSystemModule"));
        void *renderer_type = object(fog_renderer_type);
        if (!renderer_type) return 0;
        void *renderer = FN(gameobject_child_component,
            void *(*)(void *, void *, bool, const void *))(
                instance, renderer_type, true, NULL);
        if (!alive(renderer)) return 0;
        material = FN(renderer_material, get_fn)(renderer, NULL);
        if (!alive(material)) return 0;
        if (!fog_tint_property_id) {
            void *name = managed("_TintColor");
            if (!name) return 0;
            fog_tint_property_id = FN(shader_property_id,
                int (*)(void *, const void *))(name, NULL);
        }
        if (!fog_tint_property_id ||
            !FN(material_has_property,
                bool (*)(void *, int, const void *))(
                    material, fog_tint_property_id, NULL)) return 0;
        fog_material_handle = hold(material);
        if (!fog_material_handle) return 0;
        fog_material_native = *(void **)((char *)material + 0x10);
        if (!fog_material_native) {
            release(&fog_material_handle);
            return 0;
        }
        FN(material_color_get,
           void (*)(void *, int, float *, const void *))(
            fog_material_native, fog_tint_property_id, fog_original_tint, NULL);
        for (size_t i = 0; i < 4; ++i)
            if (!isfinite(fog_original_tint[i]) ||
                fog_original_tint[i] < 0.f || fog_original_tint[i] > 2.f) {
                release(&fog_material_handle);
                fog_material_native = NULL;
                return 0;
            }
    }
    float tint[4];
    memcpy(tint, fog_original_tint, sizeof(tint));
    tint[3] *= .05f + .95f * intensity;
    FN(material_color_set,
       void (*)(void *, int, const float *, const void *))(
        fog_material_native, fog_tint_property_id, tint, NULL);
    fog_material_controlled = 1;
    return 1;
}

static int fog_apply_settings(float intensity, float distance) {
    void *instance = object(instance_handle);
    if (phase || !alive(instance)) return 0;
    if (intensity <= .0005f) {
        fog_restore();
        FN(gameobject_set_active, void (*)(void *, bool, const void *))(
            instance, false, NULL);
        return 1;
    }
    if (!fog_capture()) return 0;
    fog_render.applied_start = distance * (.75f - .55f * intensity);
    fog_render.applied_end = distance;
    fog_render.applied_density = (.010f + .040f * intensity) * (24.f / distance);
    const float tint[4] = {.68f, .74f, .79f, 1.f};
    const float mix = intensity * .75f;
    for (size_t i = 0; i < 3; ++i)
        fog_render.applied_color[i] =
            fog_render.color[i] * (1.f - mix) + tint[i] * mix;
    fog_render.applied_color[3] = 1.f;
    FN(render_fog_mode_set, void (*)(int, const void *))(3, NULL);
    FN(render_fog_start_set, void (*)(float, const void *))(
        fog_render.applied_start, NULL);
    FN(render_fog_end_set, void (*)(float, const void *))(
        fog_render.applied_end, NULL);
    FN(render_fog_density_set, void (*)(float, const void *))(
        fog_render.applied_density, NULL);
    fog_write_color(fog_render.applied_color);
    FN(render_fog_set, void (*)(bool, const void *))(true, NULL);
    FN(gameobject_set_active, void (*)(void *, bool, const void *))(
        instance, true, NULL);
    (void)fog_adjust_wisp_alpha(instance, intensity);
    return 1;
}
#endif

#ifdef SO2_SKY_RUNTIME
/* This importer owns only RenderSettings.skybox and Camera.clearFlags.  It
 * never edits a renderer or samples frame pixels, so similarly coloured
 * world geometry cannot be recoloured by the sky feature. */
static void sky_restore(void) {
    if (sky_applied) {
        void *camera = object(sky_camera_handle);
        if (alive(camera) &&
            *(void **)((char *)camera + 0x10) == sky_camera_native &&
            FN(camera_clear_flags, int (*)(void *, const void *))(camera, NULL) == 1)
            FN(camera_set_clear_flags, void (*)(void *, int, const void *))(
                camera, sky_original_flags, NULL);
        void *current_sky = FN(render_skybox, static_get_fn)(NULL);
        void *current_native = alive(current_sky) ?
            *(void **)((char *)current_sky + 0x10) : NULL;
        if (current_native && current_native == sky_material_native) {
            void *original = object(sky_original_handle);
            FN(render_skybox_set, void (*)(void *, const void *))(
                alive(original) ? original : NULL, NULL);
        }
    }
    release(&sky_camera_handle);
    release(&sky_original_handle);
    sky_camera_native = sky_material_native = NULL;
    sky_original_flags = sky_scene = sky_applied = sky_overridden = 0;
    sky_next_probe = 0;
}

static void sky_update(void) {
    if (!instance_handle || milliseconds() < sky_next_probe) return;
    sky_next_probe = milliseconds() + 500;
    void *material = object(instance_handle);
    if (!alive(material)) return;
    void *camera = FN(camera, static_get_fn)(NULL);
    int scene = FN(scene_active, int (*)(const void *))(NULL);
    void *native = alive(camera) ? *(void **)((char *)camera + 0x10) : NULL;
    if (sky_camera_handle && (scene != sky_scene || native != sky_camera_native))
        sky_restore();
    if (!native) { report(SO2_BUNDLE_ACTIVE, "Sky material loaded; main camera unavailable"); return; }
    if (sky_overridden) return; /* Game took control of this camera/scene. */
    if (sky_applied) {
        void *current_sky = FN(render_skybox, static_get_fn)(NULL);
        void *current_native = alive(current_sky) ?
            *(void **)((char *)current_sky + 0x10) : NULL;
        if (current_native != sky_material_native ||
            FN(camera_clear_flags, int (*)(void *, const void *))(camera, NULL) != 1) {
            sky_overridden = 1;
            report(SO2_BUNDLE_ACTIVE, "Game replaced camera/sky settings; sky paused");
        }
        return;
    }
    int flags = FN(camera_clear_flags, int (*)(void *, const void *))(camera, NULL);
    void *target = FN(camera_target, get_fn)(camera, NULL);
    if (FN(camera_type, int (*)(void *, const void *))(camera, NULL) != 1 ||
        !FN(behaviour_enabled, bool (*)(void *, const void *))(camera, NULL) ||
        alive(target) || (flags != 1 && flags != 2)) {
        report(SO2_BUNDLE_ACTIVE, "Sky material loaded; camera is not eligible");
        return;
    }
    void *shader = FN(material_shader, get_fn)(material, NULL);
    if (!alive(shader) ||
        !FN(shader_supported, bool (*)(void *, const void *))(shader, NULL)) {
        report(SO2_BUNDLE_ERROR, "Sky shader is unavailable on this renderer");
        return;
    }
    void *original = FN(render_skybox, static_get_fn)(NULL);
    sky_camera_handle = hold(camera);
    sky_original_handle = alive(original) ? hold(original) : 0;
    if (!sky_camera_handle || (alive(original) && !sky_original_handle)) {
        sky_restore();
        report(SO2_BUNDLE_ERROR, "Cannot retain original sky settings");
        return;
    }
    sky_camera_native = native;
    sky_material_native = *(void **)((char *)material + 0x10);
    sky_original_flags = flags;
    sky_scene = scene;
    if (!sky_material_native) { sky_restore(); return; }
    FN(render_skybox_set, void (*)(void *, const void *))(material, NULL);
    FN(camera_set_clear_flags, void (*)(void *, int, const void *))(camera, 1, NULL);
    sky_applied = 1;
    report(SO2_BUNDLE_ACTIVE, "Unity sky material applied to main camera");
}
#endif

static void unload(uintptr_t *handle) {
    void *p = object(*handle);
    if (alive(p)) FN(bundle_unload, void (*)(void *, bool, const void *))(p, true, NULL);
    release(handle);
}
#ifdef SO2_MODEL_RUNTIME
static void model_restore_rig(void) {
    void *custom = object(model_custom_renderer);
    void *bones = object(model_custom_bones);
    void *root = object(model_custom_root);
    if (alive(custom) && *(void **)((char *)custom + 0x10) == model_rig_custom_native) {
        if (bones)
            FN(skinned_set_bones, void (*)(void *, void *, const void *))(custom, bones, NULL);
        if (alive(root))
            FN(skinned_set_root_bone, void (*)(void *, void *, const void *))(custom, root, NULL);
    }
    release(&model_custom_renderer);
    release(&model_custom_bones);
    release(&model_custom_root);
    model_rig_actor = 0;
    model_rig_body_native = model_rig_custom_native = NULL;
}
/* The game changes these renderers when beh enters first-person mode. Values
 * saved while third-person was active must never override that later game
 * transition. A failed/stale view check also leaves the renderer to the game. */
static int model_view_is_third_person(void) {
    const uintptr_t view = atomic_load(&model_body_view);
    const uintptr_t body_model = atomic_load(&model_body_model);
    if (!model_renderer_actor ||
        model_renderer_model != body_model ||
        atomic_load(&model_binding_actor) != model_renderer_actor ||
        !model_readable(view, 0xB9)) return 0;
    uintptr_t actor = 0, view_model = 0;
    uint8_t mode = 1;
    memcpy(&actor, (const void *)(view + 0x18), sizeof(actor));
    memcpy(&view_model, (const void *)(view + 0x50), sizeof(view_model));
    memcpy(&mode, (const void *)(view + 0xB8), sizeof(mode));
    return actor == model_renderer_actor &&
        view_model == body_model && mode == 0;
}
/* Only renderers owned by the verified local actor are changed. The game's
 * Animator, hitboxes, controllers, weapon, and remote actors keep running. */
static void model_restore_renderers(void) {
    model_restore_rig();
    const int third_person = model_view_is_third_person();
    for (size_t i = 0; i < 3; ++i) {
        model_renderer_state *r = &model_renderers[i];
        void *p = object(r->handle);
        if (third_person && r->suppressed && alive(p) &&
            *(void **)((char *)p + 0x10) == r->native)
            FN(renderer_set_enabled, void (*)(void *, bool, const void *))(
                p, r->was_enabled != 0, NULL);
        release(&r->handle);
        memset(r, 0, sizeof(*r));
    }
    model_renderer_actor = 0;
    model_renderer_model = 0;
    model_renderer_owner = model_renderer_instance = 0;
    model_next_renderer_scan = 0;
}
#endif
static void clear_active(void) {
    void *p = object(instance_handle);
#ifdef SO2_KNIFE_RUNTIME
    if (alive(p)) FN(gameobject_set_active, void (*)(void *, bool, const void *))(p, false, NULL);
    knife_before_clear();
#endif
#ifdef SO2_SKY_RUNTIME
    sky_restore();
#endif
#ifdef SO2_FOG_RUNTIME
    fog_restore();
    fog_clear_material();
#endif
#ifdef SO2_MODEL_RUNTIME
    /* Destroy is deferred by Unity; turn off the replacement before the
     * original body becomes visible again. */
    if (alive(p)) FN(gameobject_set_active, void (*)(void *, bool, const void *))(p, false, NULL);
    model_restore_renderers();
#endif
#ifndef SO2_SKY_RUNTIME
    if (alive(p)) FN(destroy, void (*)(void *, const void *))(p, NULL);
#else
    (void)p; /* AssetBundle.Unload(true) owns the loaded Material. */
#endif
    release(&instance_handle);
    unload(&bundle_handle);
    if (active_file[0]) { unlink(active_file); active_file[0] = 0; }
#ifdef SO2_MODEL_RUNTIME
    model_visible = 0;
    model_camera_hidden = 0;
    model_waiting_for_rig = 0;
    model_wait_stage = model_rig_failure = model_reported_rig_failure = 0;
    model_rig_retry_actor = 0;
    model_rig_retry_body_native = model_rig_retry_instance_native = NULL;
    model_next_rig_retry = 0;
#endif
}
static void fail(const char *message) {
    release(&request_handle);
    unload(&next_bundle);
    if (pending_file[0]) { unlink(pending_file); pending_file[0] = 0; }
    phase = 0;
    report(SO2_BUNDLE_ERROR, message);
    atomic_store(&busy, 0);
}
#ifdef SO2_MODEL_RUNTIME
/* The host publishes exactly one local, live ake from its validated player
 * snapshot.  Recheck identity and the managed Unity Transform in the guest
 * before using it.  A stale or missing local actor hides this client-only
 * model; no remote player may become a fallback target. */
static int model_pose(float xyz[3], float rotation[4], uintptr_t *actor_out,
                      unsigned *owner_out, unsigned *instance_out) {
    if (milliseconds() - atomic_load(&model_actor_updated) > 1000) return 0;
    uintptr_t actor = atomic_load(&model_actor);
    unsigned owner = atomic_load(&model_owner), instance = atomic_load(&model_instance);
    if (owner < 1 || owner > 63 || instance < 1 || instance > 65535 ||
        !model_readable(actor, 0x78)) return 0;
    const unsigned char *a = (const unsigned char *)actor;
    uint16_t actual_instance;
    memcpy(&actual_instance, a + 0x16, sizeof(actual_instance));
    if (a[0x14] != owner || a[0x15] != 1 || actual_instance != instance) return 0;
    uintptr_t stats, view, transform;
    memcpy(&stats, a + 0x70, sizeof(stats));
    memcpy(&view, a + 0x68, sizeof(view));
    if (!model_readable(stats, 0x12) || !model_readable(view, 0x30)) return 0;
    uint16_t hp;
    memcpy(&hp, (void *)(stats + 0x10), sizeof(hp));
    if (!hp) return 0;
    memcpy(&transform, (void *)(view + 0x28), sizeof(transform));
    if (!model_readable(transform, 0x18) || !alive((void *)transform)) return 0;
    void *native = *(void **)(transform + 0x10);
    if (!native) return 0;
    FN(position_get, void (*)(void *, float *, const void *))(native, xyz, NULL);
    FN(rotation_get, void (*)(void *, float *, const void *))(native, rotation, NULL);
    for (int i = 0; i < 3; ++i)
        if (!isfinite(xyz[i]) || fabsf(xyz[i]) > 100000.f) return 0;
    float qlen = 0.f;
    for (int i = 0; i < 4; ++i) {
        if (!isfinite(rotation[i])) return 0;
        qlen += rotation[i] * rotation[i];
    }
    if (qlen <= .5f || qlen >= 1.5f) return 0;
    *actor_out = actor;
    *owner_out = owner;
    *instance_out = instance;
    return 1;
}
/* The host's ThirdPersonView resolver verifies that both of the local actor's
 * body systems refer to the same jgi + CharacterBindings pair. Recheck that
 * direct jgi+0x30 reference here. dwc.nzpj (+0x10) is a separate GameObject
 * hierarchy, so GetComponentInChildren on it cannot reliably find these
 * renderers. Never scan other players as a fallback. */
static int model_find_renderers(uintptr_t actor, void *found[3]) {
    if (atomic_load(&model_binding_actor) != actor) return 0;
    const uintptr_t body_model = atomic_load(&model_body_model);
    const uintptr_t bindings = atomic_load(&model_bindings);
    if (!model_readable(body_model, 0x38) ||
        !model_readable(bindings, 0x50)) return 0;
    uintptr_t actual_bindings = 0;
    memcpy(&actual_bindings, (const void *)(body_model + 0x30),
           sizeof(actual_bindings));
    if (actual_bindings != bindings) return 0;
    const size_t offsets[3] = {0x38, 0x40, 0x48};
    for (size_t i = 0; i < 3; ++i) {
        found[i] = NULL;
        memcpy(&found[i], (const void *)(bindings + offsets[i]), sizeof(void *));
        if (!model_readable((uintptr_t)found[i], 0x18) ||
            !alive(found[i])) found[i] = NULL;
    }
    return found[0] != NULL; /* Body is required; arms and gloves are optional. */
}
static int model_resolve_original(uintptr_t actor, unsigned owner, unsigned instance) {
    const uint64_t now = milliseconds();
    if (model_renderer_actor && (model_renderer_actor != actor ||
        model_renderer_owner != owner || model_renderer_instance != instance))
        model_restore_renderers();
    void *body = object(model_renderers[0].handle);
    if (model_renderer_actor && (!alive(body) ||
        *(void **)((char *)body + 0x10) != model_renderers[0].native))
        model_restore_renderers();
    if (!model_renderer_actor && now < model_next_renderer_scan) return 0;
    if (!model_renderer_actor || now >= model_next_renderer_scan) {
        model_next_renderer_scan = now + 350;
        void *found[3] = {0};
        if (!model_find_renderers(actor, found)) {
            model_restore_renderers();
            model_next_renderer_scan = now + 350;
            return 0;
        }
        int changed = model_renderer_actor != actor;
        for (size_t i = 0; i < 3 && !changed; ++i) {
            void *native = found[i] ? *(void **)((char *)found[i] + 0x10) : NULL;
            for (size_t j = 0; j < i; ++j)
                if (found[j] && native == *(void **)((char *)found[j] + 0x10))
                    native = NULL;
            changed = model_renderers[i].native != native;
        }
        if (changed) {
            model_restore_renderers();
            model_renderer_actor = actor;
            model_renderer_model = atomic_load(&model_body_model);
            model_renderer_owner = owner;
            model_renderer_instance = instance;
            model_next_renderer_scan = now + 350;
            for (size_t i = 0; i < 3; ++i) {
                if (!found[i]) continue;
                void *candidate_native = *(void **)((char *)found[i] + 0x10);
                int duplicate = 0;
                for (size_t j = 0; j < i; ++j)
                    if (model_renderers[j].native == candidate_native) duplicate = 1;
                if (duplicate) continue;
                model_renderers[i].handle = hold(found[i]);
                model_renderers[i].native = candidate_native;
                model_renderers[i].was_enabled = FN(renderer_enabled,
                    bool (*)(void *, const void *))(found[i], NULL);
            }
            if (!model_renderers[0].handle) {
                model_restore_renderers();
                return 0;
            }
        }
    }
    return 1;
}
static int model_suppress_original(void) {
    for (size_t i = 0; i < 3; ++i) {
        model_renderer_state *r = &model_renderers[i];
        void *p = object(r->handle);
        if (!r->handle) continue;
        if (!alive(p) || *(void **)((char *)p + 0x10) != r->native) {
            model_restore_renderers();
            return 0;
        }
        if (FN(renderer_enabled, bool (*)(void *, const void *))(p, NULL))
            FN(renderer_set_enabled, void (*)(void *, bool, const void *))(p, false, NULL);
        r->suppressed = 1;
        if (FN(renderer_enabled, bool (*)(void *, const void *))(p, NULL)) {
            model_restore_renderers();
            return 0;
        }
    }
    return 1;
}
static int model_bone_array(void *pointer, managed_array **out) {
    if (!model_readable((uintptr_t)pointer, sizeof(managed_array))) return 0;
    managed_array *a = pointer;
    if (a->length != 69 ||
        !model_readable((uintptr_t)pointer, sizeof(*a) + 69 * sizeof(void *))) return 0;
    *out = a;
    return 1;
}
static void *model_array_item(const managed_array *a, size_t index) {
    void *p = NULL;
    memcpy(&p, a->data + index * sizeof(p), sizeof(p));
    return p;
}
static int model_matching_bones(const managed_array *original,
                                const managed_array *replacement) {
    for (size_t i = 0; i < 69; ++i) {
        void *from = model_array_item(original, i);
        void *to = model_array_item(replacement, i);
        if (!alive(from) || !alive(to) ||
            !*(void **)((char *)from + 0x10) ||
            !*(void **)((char *)to + 0x10)) return 0;
        char from_name[96], to_name[96];
        if (!ascii_string(FN(object_name, get_fn)(from, NULL), from_name,
                          sizeof(from_name)) ||
            !ascii_string(FN(object_name, get_fn)(to, NULL), to_name,
                          sizeof(to_name)) || strcmp(from_name, to_name)) return 0;
    }
    return 1;
}
/* The supplied rigged bundle uses the same 69-bone Standoff skeleton as the
 * local CharacterRenderer. Rebind the replacement's skin to the already
 * animated local bones. A mismatched skeleton leaves the original visible. */
static int model_bind_rig(void *instance, uintptr_t actor) {
    void *source = object(model_renderers[0].handle);
    if (!alive(source)) { model_rig_failure = 9; return 0; }
    void *source_native = *(void **)((char *)source + 0x10);
    void *instance_native = *(void **)((char *)instance + 0x10);
    void *custom = object(model_custom_renderer);
    if (model_rig_actor == actor && model_rig_body_native == source_native &&
        alive(custom) && *(void **)((char *)custom + 0x10) == model_rig_custom_native) {
        model_rig_failure = 0;
        return 1;
    }
    if (model_rig_retry_actor == actor &&
        model_rig_retry_body_native == source_native &&
        model_rig_retry_instance_native == instance_native &&
        milliseconds() < model_next_rig_retry) return 0;
    model_rig_retry_actor = actor;
    model_rig_retry_body_native = source_native;
    model_rig_retry_instance_native = instance_native;
    model_next_rig_retry = milliseconds() + 1000;
    model_restore_rig();
    model_rig_failure = 0;
    if (!model_skinned_type)
        model_skinned_type = hold(type(
            "UnityEngine.SkinnedMeshRenderer, UnityEngine.CoreModule"));
    void *skinned_type = object(model_skinned_type);
    if (!skinned_type) { model_rig_failure = 1; return 0; }
    custom = FN(gameobject_child_component,
        void *(*)(void *, void *, bool, const void *))(
            instance, skinned_type, true, NULL);
    if (!alive(custom)) { model_rig_failure = 2; return 0; }
    void *source_bones = FN(skinned_bones, get_fn)(source, NULL);
    void *custom_bones = FN(skinned_bones, get_fn)(custom, NULL);
    uintptr_t source_array = hold(source_bones), custom_array = hold(custom_bones);
    managed_array *from = NULL, *to = NULL;
    uintptr_t source_root_handle = hold(FN(skinned_root_bone, get_fn)(source, NULL));
    uintptr_t custom_root_handle = hold(FN(skinned_root_bone, get_fn)(custom, NULL));
    void *source_root = object(source_root_handle);
    void *custom_root = object(custom_root_handle);
    int compatible = 1;
    if (!model_bone_array(object(source_array), &from)) {
        compatible = 0; model_rig_failure = 3;
    } else if (!model_bone_array(object(custom_array), &to)) {
        compatible = 0; model_rig_failure = 4;
    } else if (!model_matching_bones(from, to)) {
        compatible = 0; model_rig_failure = 5;
    } else if (!alive(source_root) || !alive(custom_root)) {
        compatible = 0; model_rig_failure = 6;
    }
    if (compatible) {
        char from_name[96], to_name[96];
        compatible = ascii_string(FN(object_name, get_fn)(source_root, NULL),
                                  from_name, sizeof(from_name)) &&
            ascii_string(FN(object_name, get_fn)(custom_root, NULL),
                         to_name, sizeof(to_name)) && !strcmp(from_name, to_name);
        if (!compatible) model_rig_failure = 6;
    }
    if (compatible) {
        model_custom_renderer = hold(custom);
        model_custom_bones = custom_array; custom_array = 0;
        model_custom_root = hold(custom_root);
        if (!model_custom_renderer || !model_custom_bones || !model_custom_root) {
            compatible = 0; model_rig_failure = 7;
        }
    }
    if (compatible) {
        model_rig_custom_native = *(void **)((char *)custom + 0x10);
        FN(skinned_set_bones, void (*)(void *, void *, const void *))(
            custom, object(source_array), NULL);
        FN(skinned_set_root_bone, void (*)(void *, void *, const void *))(
            custom, source_root, NULL);
        /* Verify the native binding before removing the original body. */
        void *check_root = FN(skinned_root_bone, get_fn)(custom, NULL);
        void *check_bones = FN(skinned_bones, get_fn)(custom, NULL);
        uintptr_t check_array = hold(check_bones);
        managed_array *check = NULL;
        compatible = alive(check_root) &&
            *(void **)((char *)check_root + 0x10) ==
                *(void **)((char *)source_root + 0x10) &&
            model_bone_array(object(check_array), &check);
        for (size_t i = 0; compatible && i < 69; ++i) {
            void *expected = model_array_item(from, i);
            void *actual = model_array_item(check, i);
            compatible = alive(actual) &&
                *(void **)((char *)actual + 0x10) ==
                    *(void **)((char *)expected + 0x10);
        }
        if (!compatible) model_rig_failure = 8;
        release(&check_array);
    }
    release(&source_array);
    release(&custom_array);
    release(&source_root_handle);
    release(&custom_root_handle);
    if (!compatible) {
        model_restore_rig();
        return 0;
    }
    model_rig_actor = actor;
    model_rig_body_native = source_native;
    model_next_rig_retry = 0;
    model_rig_failure = 0;
    return 1;
}
static const char *model_wait_message(int stage) {
    if (stage == 0) return "Model waiting for valid replacement transform";
    if (stage == 1) return "Model waiting for verified local CharacterRenderer";
    if (stage == 3) return "Model could not suppress original renderers";
    switch (model_rig_failure) {
        case 1: return "Model rig: SkinnedMeshRenderer type unavailable";
        case 2: return "Model rig: prefab has no SkinnedMeshRenderer";
        case 3: return "Model rig: local renderer has no 69-bone array";
        case 4: return "Model rig: prefab has no 69-bone array";
        case 5: return "Model rig: skeleton bone names differ";
        case 6: return "Model rig: skeleton root differs";
        case 7: return "Model rig: could not retain replacement rig";
        case 8: return "Model rig: rebinding could not be verified";
        case 9: return "Model rig: local renderer became invalid";
        default: return "Model waiting for matching 69-bone local rig";
    }
}
static int model_camera_inside(const float xyz[3]) {
    void *camera = FN(camera, static_get_fn)(NULL);
    // A missing or changing camera is not proof that the avatar can be shown
    // without covering the player's view. Keep it hidden until a pose is known.
    if (!alive(camera)) return 1;
    void *transform = FN(component_transform, get_fn)(camera, NULL);
    if (!alive(transform)) return 1;
    void *native = *(void **)((char *)transform + 16);
    if (!native) return 1;
    float eye[3];
    FN(position_get, void (*)(void *, float *, const void *))(native, eye, NULL);
    if (!isfinite(eye[0]) || !isfinite(eye[1]) || !isfinite(eye[2])) return 1;
    float dx = eye[0] - xyz[0], dy = eye[1] - xyz[1], dz = eye[2] - xyz[2];
    /* The 1.8m prefab can cover the reticle when the first-person camera is
     * above or behind its head, especially while looking down. Hide it for
     * nearby and overhead views. A camera clearly separated from the actor
     * (normal third-person or spectator distance) keeps the model visible. */
    const float horizontal_sq = dx * dx + dz * dz;
    return (horizontal_sq < 1.6f * 1.6f && dy > -0.5f && dy < 5.0f) ||
           (horizontal_sq + dy * dy < 2.5f * 2.5f);
}
static void place(void *instance) {
    if (!alive(instance)) return;
    float xyz[3], rotation[4];
    uintptr_t actor = 0;
    unsigned owner = 0, instance_id = 0;
    int valid = model_pose(xyz, rotation, &actor, &owner, &instance_id);
    if (!valid) {
        if (model_visible) {
            FN(gameobject_set_active, void (*)(void *, bool, const void *))(instance, false, NULL);
        }
        model_restore_renderers();
        if (model_visible || model_camera_hidden || model_waiting_for_rig) {
            report(SO2_BUNDLE_ACTIVE, "Model loaded; waiting for verified local actor");
        }
        model_visible = 0;
        model_camera_hidden = 0;
        model_waiting_for_rig = 0;
        model_wait_stage = model_reported_rig_failure = 0;
        return;
    }
    void *transform = FN(gameobject_transform, get_fn)(instance, NULL);
    void *native = alive(transform) ? *(void **)((char *)transform + 16) : NULL;
    if (!native) {
        if (model_visible)
            FN(gameobject_set_active, void (*)(void *, bool, const void *))(instance, false, NULL);
        model_restore_renderers();
        if (!model_waiting_for_rig)
            report(SO2_BUNDLE_ACTIVE, "Model waiting for valid replacement transform");
        model_visible = model_camera_hidden = 0;
        model_waiting_for_rig = 1;
        model_wait_stage = model_reported_rig_failure = 0;
        return;
    }
    FN(position_rotation_set, void (*)(void *, const float *, const float *, const void *))(
        native, xyz, rotation, NULL);
    if (model_camera_inside(xyz)) {
        if (model_visible) {
            FN(gameobject_set_active, void (*)(void *, bool, const void *))(instance, false, NULL);
        }
        model_restore_renderers();
        if (!model_camera_hidden) {
            report(SO2_BUNDLE_ACTIVE, "Model hidden for camera clearance");
        }
        model_visible = 0;
        model_camera_hidden = 1;
        model_waiting_for_rig = 0;
        model_wait_stage = model_reported_rig_failure = 0;
    } else {
        int wait_stage = 0;
        if (!model_resolve_original(actor, owner, instance_id)) wait_stage = 1;
        else if (!model_bind_rig(instance, actor)) wait_stage = 2;
        else if (!model_suppress_original()) wait_stage = 3;
        if (wait_stage) {
            if (model_visible)
                FN(gameobject_set_active, void (*)(void *, bool, const void *))(instance, false, NULL);
            if (model_visible || model_renderers[0].suppressed)
                model_restore_renderers();
            if (!model_waiting_for_rig || model_wait_stage != wait_stage ||
                (wait_stage == 2 && model_reported_rig_failure != model_rig_failure))
                report(SO2_BUNDLE_ACTIVE, model_wait_message(wait_stage));
            model_visible = 0;
            model_camera_hidden = 0;
            model_waiting_for_rig = 1;
            model_wait_stage = wait_stage;
            model_reported_rig_failure = model_rig_failure;
        } else if (!model_visible) {
            FN(gameobject_set_active, void (*)(void *, bool, const void *))(instance, true, NULL);
            model_visible = 1;
            model_camera_hidden = 0;
            model_waiting_for_rig = 0;
            model_wait_stage = model_reported_rig_failure = 0;
            report(SO2_BUNDLE_ACTIVE, "Local model active");
        }
    }
}
#elif defined(SO2_SKY_RUNTIME) || defined(SO2_KNIFE_RUNTIME)
static void place(void *unused) { (void)unused; }
#else
static void place(void *instance) {
    void *camera = FN(camera, static_get_fn)(NULL);
    if (!alive(camera) || !alive(instance)) return;
    void *ct = FN(component_transform, get_fn)(camera, NULL);
    void *it = FN(gameobject_transform, get_fn)(instance, NULL);
    if (!alive(ct) || !alive(it)) return;
    void *cn = *(void **)((char *)ct + 16), *in = *(void **)((char *)it + 16);
    if (!cn || !in) return;
    float xyz[3];
    FN(position_get, void (*)(void *, float *, const void *))(cn, xyz, NULL);
    if (isfinite(xyz[0]) && isfinite(xyz[1]) && isfinite(xyz[2])) {
#ifdef SO2_FOG_RUNTIME
        float rotation[4];
        FN(rotation_get, void (*)(void *, float *, const void *))(cn, rotation, NULL);
        float length = 0.f;
        for (size_t i = 0; i < 4; ++i) {
            if (!isfinite(rotation[i])) return;
            length += rotation[i] * rotation[i];
        }
        if (length > .5f && length < 1.5f)
            FN(position_rotation_set,
               void (*)(void *, const float *, const float *, const void *))(
                in, xyz, rotation, NULL);
#else
        FN(position_set, void (*)(void *, const float *, const void *))(in, xyz, NULL);
#endif
    }
}
#endif
static void frame(void) {
    if (!atomic_load(&ready)) return;
#ifdef SO2_KNIFE_RUNTIME
    if (atomic_exchange(&knife_disconnect_requested, 0)) {
        knife_cleanup_pending = 1;
        pthread_mutex_lock(&lock);
        if (has_queue && queued_file[0]) unlink(queued_file);
        has_queue = 0;
        queued_file[0] = 0;
        pthread_mutex_unlock(&lock);
    }
    if (knife_cleanup_pending && !phase) {
        clear_active();
        knife_cleanup_pending = 0;
        report(SO2_BUNDLE_IDLE, "Knife bridge disconnected; viewmodel restored");
        atomic_store(&busy, 0);
    }
#endif
#ifdef SO2_SKY_RUNTIME
    if (atomic_exchange(&sky_disconnect_requested, 0)) {
        sky_cleanup_pending = 1;
        pthread_mutex_lock(&lock);
        if (has_queue && queued_file[0]) unlink(queued_file);
        has_queue = 0;
        queued_file[0] = 0;
        pthread_mutex_unlock(&lock);
    }
    if (sky_cleanup_pending && !phase) {
        clear_active();
        sky_cleanup_pending = 0;
        report(SO2_BUNDLE_IDLE, "Sky restored after bridge disconnect");
        atomic_store(&busy, 0);
    }
#endif
#ifdef SO2_FOG_RUNTIME
    if (atomic_exchange(&fog_disconnect_requested, 0)) {
        fog_cleanup_pending = 1;
        pthread_mutex_lock(&lock);
        if (has_queue && queued_file[0]) unlink(queued_file);
        has_queue = 0;
        queued_file[0] = 0;
        pthread_mutex_unlock(&lock);
    }
    if (fog_cleanup_pending && !phase) {
        clear_active();
        fog_cleanup_pending = 0;
        report(SO2_BUNDLE_IDLE, "Fog cleared after bridge disconnect");
        atomic_store(&busy, 0);
    }
#endif
    pthread_mutex_lock(&lock);
    int take = has_queue;
    if (take) {
        current = queued;
        snprintf(pending_file, sizeof(pending_file), "%s", queued_file);
        has_queue = 0;
    }
    pthread_mutex_unlock(&lock);
    if (take) {
        current_sequence = current.sequence;
        if (current.operation == SO2_BUNDLE_CLEAR) {
            clear_active();
            report(SO2_BUNDLE_IDLE, "Unloaded");
            atomic_store(&busy, 0);
#ifdef SO2_FOG_RUNTIME
        } else if (current.operation == SO2_BUNDLE_FOG_SETTINGS) {
            float intensity = 0.f, distance = 0.f;
            if (!so2_fog_parse_settings(current.asset, &intensity, &distance) ||
                !fog_apply_settings(intensity, distance))
                report(SO2_BUNDLE_ERROR, "Invalid fog settings or prefab unavailable");
            else
                report(SO2_BUNDLE_ACTIVE,
                       intensity <= 0.f ? "Fog intensity is zero" :
                       fog_material_controlled ? "Fog active" :
                       "Scene fog active; wisp opacity unavailable");
            atomic_store(&busy, 0);
#endif
        } else {
            void *path = managed(pending_file);
            if (!path) { fail("Invalid bundle path"); return; }
            request_handle = hold(FN(bundle_load, get_fn)(path, NULL));
            if (!request_handle) { fail("Unity rejected LoadFromFileAsync"); return; }
            phase = 1; phase_started = milliseconds();
            report(SO2_BUNDLE_LOADING, "Unity: loading AssetBundle");
        }
    }
    if (phase && FN(done, bool (*)(void *, const void *))(object(request_handle), NULL)) {
        if (phase == 1) {
            next_bundle = hold(FN(bundle_get, get_fn)(object(request_handle), NULL));
            release(&request_handle);
            if (!next_bundle) { fail("AssetBundle load failed; check Android target and Unity 6000.3.13f1"); return; }
            void *name = managed(current.asset);
            if (!name) { fail("Prefab name must be valid UTF-8"); return; }
            request_handle = hold(FN(asset_load, void *(*)(void *, void *, void *, const void *))(
                object(next_bundle), name, object(gameobject_type), NULL));
            if (!request_handle) { fail("Unity rejected LoadAssetAsync"); return; }
            phase = 2;
#ifdef SO2_SKY_RUNTIME
            report(SO2_BUNDLE_LOADING, "Unity: loading sky Material");
#else
            report(SO2_BUNDLE_LOADING, "Unity: loading GameObject prefab");
#endif
        } else {
            void *prefab = FN(asset_get, get_fn)(object(request_handle), NULL);
#ifdef SO2_SKY_RUNTIME
            if (!alive(prefab)) { fail("Sky Material not found in bundle"); return; }
            void *sky_shader = FN(material_shader, get_fn)(prefab, NULL);
            if (!alive(sky_shader) ||
                !FN(shader_supported, bool (*)(void *, const void *))(sky_shader, NULL)) {
                fail("Sky shader is unsupported on this renderer"); return;
            }
            uintptr_t replacement = hold(prefab);
            release(&request_handle);
            if (!replacement) { fail("Cannot retain sky Material"); return; }
#else
            if (!alive(prefab)) { fail("GameObject prefab not found; use its full asset path and include dependencies"); return; }
            uintptr_t replacement = hold(FN(instantiate, get_fn)(prefab, NULL));
            release(&request_handle);
            if (!replacement) { fail("Unity returned an empty instance"); return; }
#endif
            clear_active();
            instance_handle = replacement;
            bundle_handle = next_bundle; next_bundle = 0;
            snprintf(active_file, sizeof(active_file), "%s", pending_file); pending_file[0] = 0;
            follow_camera = current.follow_camera;
#if defined(SO2_MODEL_RUNTIME) || defined(SO2_KNIFE_RUNTIME)
            FN(gameobject_set_active, void (*)(void *, bool, const void *))(
                object(instance_handle), false, NULL);
#ifdef SO2_MODEL_RUNTIME
            model_visible = 0;
            model_camera_hidden = 0;
            model_waiting_for_rig = 0;
            model_wait_stage = model_reported_rig_failure = 0;
#endif
#endif
            place(object(instance_handle));
            phase = 0;
#ifdef SO2_SKY_RUNTIME
            sky_update();
#endif
#ifdef SO2_MODEL_RUNTIME
            report(SO2_BUNDLE_ACTIVE, model_visible ? "Local model active" :
                   model_camera_hidden ? "Model hidden for camera clearance" :
                   model_waiting_for_rig ? model_wait_message(model_wait_stage) :
                   "Model loaded; waiting for verified local actor");
#elif defined(SO2_SKY_RUNTIME)
            report(SO2_BUNDLE_ACTIVE, sky_applied ?
                   "Unity sky material applied to main camera" :
                   "Sky Material loaded; waiting for eligible camera");
#elif defined(SO2_KNIFE_RUNTIME)
            report(SO2_BUNDLE_ACTIVE, "Butterfly loaded; waiting for local first-person knife");
#else
            report(SO2_BUNDLE_ACTIVE, "Prefab active");
#endif
            atomic_store(&busy, 0);
        }
    }
    /* AsyncOperation has no cancellation API. Keep its GC root until completion. */
    if (phase && milliseconds() - phase_started > 60000)
        report(SO2_BUNDLE_LOADING, "Unity load exceeds 60 seconds; operation is still pending");
    if (instance_handle && !alive(object(instance_handle))) {
        clear_active();
        if (!phase) report(SO2_BUNDLE_IDLE, "Scene changed; import the prefab again");
    }
#ifdef SO2_KNIFE_RUNTIME
    if (knife_cleanup_pending && !phase) {
        clear_active();
        knife_cleanup_pending = 0;
        report(SO2_BUNDLE_IDLE, "Knife bridge disconnected; viewmodel restored");
        atomic_store(&busy, 0);
    }
#endif
#ifdef SO2_SKY_RUNTIME
    if (sky_cleanup_pending && !phase) {
        clear_active();
        sky_cleanup_pending = 0;
        report(SO2_BUNDLE_IDLE, "Sky restored after bridge disconnect");
        atomic_store(&busy, 0);
    }
#endif
#ifdef SO2_FOG_RUNTIME
    if (fog_cleanup_pending && !phase) {
        clear_active();
        fog_cleanup_pending = 0;
        report(SO2_BUNDLE_IDLE, "Fog cleared after bridge disconnect");
        atomic_store(&busy, 0);
    }
#endif
#ifdef SO2_MODEL_RUNTIME
    if (instance_handle) place(object(instance_handle));
#elif defined(SO2_SKY_RUNTIME)
    if (instance_handle) sky_update();
#else
    if (instance_handle && follow_camera) place(object(instance_handle));
#endif
}

void so2_bundles_game_tick(void) {
    atomic_store(&last_frame, milliseconds());
    so2_bundles_start();
    if (atomic_load(&ready)) {
        frame();
#if !defined(SO2_MODEL_RUNTIME) && !defined(SO2_FOG_RUNTIME) && !defined(SO2_SKY_RUNTIME) && !defined(SO2_KNIFE_RUNTIME)
        sky_inventory_tick();
        sky_probe();
#endif
        return;
    }
    /* Retry only on game callbacks; no Unity calls on the socket worker. */
    static uint64_t last_attempt;
    uint64_t now = milliseconds();
    if (now - last_attempt < 5000) return;
    last_attempt = now;
    if (!bind_profile()) { report(SO2_BUNDLE_ERROR, "Unity profile mismatch or callback is not on the main thread"); return; }
    char version[64];
    if (!ascii_string(FN(unity_version, static_get_fn)(NULL), version, sizeof(version)) || strcmp(version, "6000.3.13f1")) {
        report(SO2_BUNDLE_ERROR, "This importer requires Unity 6000.3.13f1"); return;
    }
    if (!ascii_string(FN(cache_path, static_get_fn)(NULL), cache_dir, sizeof(cache_dir) - 20)) {
        report(SO2_BUNDLE_ERROR, "Cannot read Unity temporaryCachePath"); return;
    }
#ifdef SO2_MODEL_RUNTIME
    strcat(cache_dir, "/SO2Models");
#elif defined(SO2_FOG_RUNTIME)
    strcat(cache_dir, "/SO2Fog");
#elif defined(SO2_SKY_RUNTIME)
    strcat(cache_dir, "/SO2Sky");
#elif defined(SO2_KNIFE_RUNTIME)
    strcat(cache_dir, "/SO2Knives");
#else
    strcat(cache_dir, "/SO2Bundles");
#endif
    if (mkdir(cache_dir, 0700) && errno != EEXIST) { report(SO2_BUNDLE_ERROR, "Cannot create bundle cache directory"); return; }
#ifdef SO2_SKY_RUNTIME
    gameobject_type = hold(type("UnityEngine.Material, UnityEngine.CoreModule"));
#else
    gameobject_type = hold(type("UnityEngine.GameObject, UnityEngine.CoreModule"));
#endif
    if (!gameobject_type) {
        release(&gameobject_type);
        report(SO2_BUNDLE_ERROR, "Cannot resolve Unity asset type"); return;
    }
    atomic_store(&ready, 1);
    report(SO2_BUNDLE_IDLE, "Ready: Unity 6000.3.13f1 / Android");
    frame();
#if !defined(SO2_MODEL_RUNTIME) && !defined(SO2_FOG_RUNTIME) && !defined(SO2_SKY_RUNTIME) && !defined(SO2_KNIFE_RUNTIME)
    sky_probe();
#endif
}
void so2_bundles_set_unity_base(uintptr_t address) { atomic_store(&selected_base, address); }
static int transfer(int fd, void *bytes, size_t size, int sending) {
    char *p = bytes;
    while (size) {
        ssize_t n = sending ? send(fd, p, size, MSG_NOSIGNAL) : recv(fd, p, size, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return 0;
        p += n; size -= (size_t)n;
    }
    return 1;
}
static int receive_load(int fd, so2_bundle_request *r) {
#ifdef SO2_KNIFE_RUNTIME
    if (strcmp(r->asset, "assets/so2butterfly/butterfly.prefab") ||
        r->size > 128u * 1024u * 1024u) return 0;
#endif
    int accepted = atomic_load(&ready) && milliseconds() - atomic_load(&last_frame) < 3000 && !atomic_exchange(&busy, 1);
    char path[1024] = {0};
    FILE *f = NULL;
    if (accepted) {
        snprintf(path, sizeof(path), "%s/import-%u-%llu.bundle", cache_dir, r->sequence, (unsigned long long)milliseconds());
        f = fopen(path, "wb");
    }
    uint32_t left = r->size;
    int valid = f != NULL;
    unsigned char buffer[65536];
    while (left) {
        size_t n = left < sizeof(buffer) ? left : sizeof(buffer);
        if (!transfer(fd, buffer, n, 0)) {
            if (f) fclose(f);
            if (accepted) { unlink(path); atomic_store(&busy, 0); }
            return 0;
        }
        if (left == r->size && memcmp(buffer, "UnityFS\0", 8)) valid = 0;
        if (f && fwrite(buffer, 1, n, f) != n) valid = 0;
        left -= (uint32_t)n;
    }
    if (f && fclose(f)) valid = 0;
    if (!accepted || !valid) {
        if (accepted) { unlink(path); atomic_store(&busy, 0); }
        pthread_mutex_lock(&lock);
        status.state = SO2_BUNDLE_ERROR;
        snprintf(status.message, sizeof(status.message), "%s", !accepted ? "Importer is not ready or an operation is pending" : "Invalid UnityFS bundle or cache write failed");
        pthread_mutex_unlock(&lock);
        return 1;
    }
    pthread_mutex_lock(&lock);
    queued = *r;
    snprintf(queued_file, sizeof(queued_file), "%s", path);
    has_queue = 1;
    status.sequence = r->sequence;
    status.state = SO2_BUNDLE_LOADING;
    snprintf(status.message, sizeof(status.message), "Uploaded; waiting for Unity frame");
    pthread_mutex_unlock(&lock);
    return 1;
}
#ifdef SO2_FOG_RUNTIME
static void queue_fog_settings(const so2_bundle_request *r) {
    float intensity = 0.f, distance = 0.f;
    const int valid = so2_fog_parse_settings(r->asset, &intensity, &distance);
    const int ready_for_command = valid && atomic_load(&ready) &&
        milliseconds() - atomic_load(&last_frame) < 3000 &&
        !atomic_exchange(&busy, 1);
    int queued_command = 0;
    pthread_mutex_lock(&lock);
    if (ready_for_command && status.loaded &&
        status.state == SO2_BUNDLE_ACTIVE && !has_queue) {
        queued = *r;
        queued_file[0] = 0;
        has_queue = 1;
        status.sequence = r->sequence;
        status.state = SO2_BUNDLE_LOADING;
        snprintf(status.message, sizeof(status.message),
                 "Applying fog settings on Unity main thread");
        queued_command = 1;
    } else {
        status.sequence = r->sequence;
        status.state = SO2_BUNDLE_ERROR;
        snprintf(status.message, sizeof(status.message), "%s",
                 valid ? "Fog prefab is not active or Unity is busy" :
                         "Fog settings must be intensity=0..1;distance=5..60");
    }
    pthread_mutex_unlock(&lock);
    if (!queued_command && ready_for_command) atomic_store(&busy, 0);
}
#endif
static void *worker(void *unused) {
    (void)unused;
    for (;;) {
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) { sleep(1); continue; }
        struct timeval timeout = {15, 0};
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
        struct sockaddr_in addr = {0};
        addr.sin_family = AF_INET; addr.sin_port = htons(SO2_BUNDLE_PORT);
        inet_pton(AF_INET, "10.0.2.2", &addr.sin_addr);
        int connected = !connect(fd, (struct sockaddr *)&addr, sizeof(addr));
#ifdef SO2_KNIFE_RUNTIME
        atomic_store(&knife_bridge_connected, connected);
#endif
        if (connected) {
            for (;;) {
                so2_bundle_request r;
                if (!transfer(fd, &r, sizeof(r), 0) || !so2_bundle_request_valid(&r)) break;
#ifdef SO2_MODEL_RUNTIME
                if (r.operation == SO2_BUNDLE_POLL) {
                    unsigned pid = 0, owner = 0, instance = 0;
                    unsigned long long actor = 0, body_model = 0, bindings = 0, body_view = 0;
                    char trailing;
                    r.asset[SO2_BUNDLE_NAME_BYTES - 1] = 0;
                    if (sscanf(r.asset, "%u:%u:%u:%llx:%llx:%llx:%llx%c", &pid,
                               &owner, &instance, &actor, &body_model, &bindings,
                               &body_view, &trailing) == 7 &&
                        pid == (unsigned)getpid() && owner <= 63 &&
                        instance <= 65535 && actor < UINT64_C(0x800000000000) &&
                        body_model < UINT64_C(0x800000000000) &&
                        bindings < UINT64_C(0x800000000000) &&
                        body_view < UINT64_C(0x800000000000)) {
                        atomic_store(&model_actor, (uintptr_t)actor);
                        atomic_store(&model_body_model, (uintptr_t)body_model);
                        atomic_store(&model_bindings, (uintptr_t)bindings);
                        atomic_store(&model_body_view, (uintptr_t)body_view);
                        atomic_store(&model_binding_actor, (uintptr_t)actor);
                        atomic_store(&model_owner, owner);
                        atomic_store(&model_instance, instance);
                        atomic_store(&model_actor_updated, milliseconds());
                    }
                }
#endif
                if (r.operation == SO2_BUNDLE_LOAD && !receive_load(fd, &r)) break;
#ifdef SO2_FOG_RUNTIME
                if (r.operation == SO2_BUNDLE_FOG_SETTINGS)
                    queue_fog_settings(&r);
#endif
                if (r.operation == SO2_BUNDLE_CLEAR && atomic_load(&ready) && !atomic_exchange(&busy, 1)) {
                    pthread_mutex_lock(&lock);
                    queued = r; queued_file[0] = 0; has_queue = 1;
                    status.sequence = r.sequence; status.state = SO2_BUNDLE_LOADING;
                    snprintf(status.message, sizeof(status.message), "Waiting for Unity to unload the prefab");
                    pthread_mutex_unlock(&lock);
                }
                pthread_mutex_lock(&lock); so2_bundle_reply reply = status; pthread_mutex_unlock(&lock);
                if (atomic_load(&ready) && milliseconds() - atomic_load(&last_frame) > 3000) {
                    reply.state = SO2_BUNDLE_WAITING;
                    snprintf(reply.message, sizeof(reply.message), "Unity frames are paused; focus the game window");
                }
                if (!transfer(fd, &reply, sizeof(reply), 1)) break;
            }
        }
#ifdef SO2_FOG_RUNTIME
        if (connected) {
            /* A bridge can disappear while the game keeps rendering. Unity
             * state must be restored by the next main-thread callback. */
            atomic_store(&fog_disconnect_requested, 1);
        }
#endif
#ifdef SO2_SKY_RUNTIME
        if (connected) atomic_store(&sky_disconnect_requested, 1);
#endif
#ifdef SO2_KNIFE_RUNTIME
        atomic_store(&knife_bridge_connected, 0);
        if (connected) atomic_store(&knife_disconnect_requested, 1);
#endif
        close(fd);
        sleep(1);
    }
    return NULL;
}
void so2_bundles_start(void) {
    if (atomic_exchange(&started, 1)) return;
    pthread_t t;
    if (!pthread_create(&t, NULL, worker, NULL)) pthread_detach(t);
    else atomic_store(&started, 0);
}
