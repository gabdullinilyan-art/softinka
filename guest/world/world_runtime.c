#define _GNU_SOURCE
#include "world_runtime.h"
#include "world_protocol.h"
#include "world_profile.h"
#include "../assets/bundle_profile.h"
#include <arpa/inet.h>
#include <android/log.h>
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

typedef struct { float r, g, b, a; } color4;
typedef struct { void *klass, *monitor; int32_t length; uint16_t chars[]; } managed_string;
typedef struct { void *klass, *monitor, *bounds; uintptr_t length; void *items[]; } managed_array;
#define WORLD_COLORGRADING_ALL_RVA UINT64_C(0x67E27C4)
#define MAX_GRADING 24
typedef struct {
    uintptr_t handle;
    float original_exposure, applied_exposure;
    float original_brightness, applied_brightness;
    color4 original_filter, applied_filter;
    uint8_t override_exposure, override_brightness, override_filter;
} grading_state;
typedef struct {
    int captured, scene;
    int ambient_mode_original;
    color4 original[3], applied[3];
    float reflection_original, reflection_applied;
    grading_state grades[MAX_GRADING];
    unsigned grade_count;
    uint64_t next_grade_scan_ms;
} world_state;

static _Atomic uintptr_t selected_base;
static uintptr_t base; /* Unity main thread only. */
static int profile;     /* 0 pending, 1 ready, -1 mismatch. */
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t status_ready = PTHREAD_COND_INITIALIZER;
static so2_world_request wanted;
static so2_world_reply status = { SO2_WORLD_MAGIC, 0, 0, 0, 0, "Waiting for Unity" };
static _Atomic int disconnect_pending, worker_started;
static world_state state;
static uint32_t last_sequence;
static uint64_t last_apply_ms;

static uintptr_t grading_type_handle;

#define FN(rva, type) ((type)(base + (rva)))
static uint64_t now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000u + (uint64_t)t.tv_nsec / 1000000u;
}
static int finite_color(color4 c) {
    return isfinite(c.r) && isfinite(c.g) && isfinite(c.b) && isfinite(c.a) &&
           c.r >= 0.f && c.g >= 0.f && c.b >= 0.f && c.r <= 8.f &&
           c.g <= 8.f && c.b <= 8.f && c.a <= 8.f;
}
static int valid(const so2_world_request *r) {
    if (r->magic != SO2_WORLD_MAGIC || r->enabled > 1) return 0;
    const float levels[] = {r->sky, r->equator, r->ground, r->sun, r->reflection};
    for (unsigned i = 0; i < sizeof(levels)/sizeof(levels[0]); ++i)
        if (!isfinite(levels[i]) || levels[i] < 0.f || levels[i] > 1.f) return 0;
    for (int i = 0; i < 3; ++i)
        if (!isfinite(r->tint[i]) || r->tint[i] < 0.f || r->tint[i] > 2.f) return 0;
    return 1;
}
static int close_float(float a,float b);
static color4 tint(color4 in,float scale,const float rgb[3]);
static uintptr_t hold(void *value) {
    return value ? FN(AB_gc_alloc,uintptr_t (*)(void *,int,const void *))(
        value,2,NULL) : 0;
}
static void *object(uintptr_t handle) {
    return handle ? FN(AB_gc_target,void *(*)(uintptr_t *,const void *))(
        &handle,NULL) : NULL;
}
static void release(uintptr_t *handle) {
    if (*handle) FN(AB_gc_free,void (*)(uintptr_t *,const void *))(
        handle,NULL);
    *handle=0;
}
static void *managed_ascii(const char *value) {
    uint16_t buffer[160];
    const size_t count=strlen(value);
    if (count>=sizeof(buffer)/sizeof(buffer[0])) return NULL;
    for (size_t i=0;i<count;++i) buffer[i]=(uint8_t)value[i];
    return FN(AB_string_create,void *(*)(void *,const uint16_t *,int,int,
                                        const void *))(NULL,buffer,0,(int)count,NULL);
}
static void *grading_parameter(void *effect,size_t field) {
    return effect ? *(void **)((char *)effect+field) : NULL;
}
static void restore_grading(void) {
    for (unsigned i=0;i<state.grade_count;++i) {
        grading_state *saved=&state.grades[i];
        void *effect=object(saved->handle);
        if (effect && FN(AB_alive,bool (*)(void *,const void *))(effect,NULL)) {
            void *exposure=grading_parameter(effect,0xB8);
            void *brightness=grading_parameter(effect,0xB0);
            void *filter=grading_parameter(effect,0x98);
            if (exposure && close_float(*(float *)((char *)exposure+0x14),
                                        saved->applied_exposure)) {
                *(float *)((char *)exposure+0x14)=saved->original_exposure;
                *(uint8_t *)((char *)exposure+0x10)=saved->override_exposure;
            }
            if (brightness && close_float(*(float *)((char *)brightness+0x14),
                                          saved->applied_brightness)) {
                *(float *)((char *)brightness+0x14)=saved->original_brightness;
                *(uint8_t *)((char *)brightness+0x10)=saved->override_brightness;
            }
            if (filter) {
                color4 current=*(color4 *)((char *)filter+0x14);
                if (close_float(current.r,saved->applied_filter.r) &&
                    close_float(current.g,saved->applied_filter.g) &&
                    close_float(current.b,saved->applied_filter.b)) {
                    *(color4 *)((char *)filter+0x14)=saved->original_filter;
                    *(uint8_t *)((char *)filter+0x10)=saved->override_filter;
                }
            }
        }
        release(&saved->handle);
    }
    state.grade_count=0;
}
static void discover_grading(void) {
    if (state.grade_count || now_ms()<state.next_grade_scan_ms) return;
    state.next_grade_scan_ms=now_ms()+2000;
    if (!grading_type_handle) {
        void *name=managed_ascii("UnityEngine.Rendering.PostProcessing.ColorGrading, Unity.Postprocessing.Runtime");
        grading_type_handle=hold(name ? FN(AB_type_get,void *(*)(void *,const void *))(
            name,NULL) : NULL);
    }
    if (!grading_type_handle) return;
    void *found=FN(WORLD_COLORGRADING_ALL_RVA,void *(*)(void *,const void *))(
        object(grading_type_handle),NULL);
    uintptr_t array_handle=hold(found);
    managed_array *array=object(array_handle);
    if (!array || array->length>256) {
        release(&array_handle);
        return;
    }
    for (uintptr_t i=0;i<array->length && state.grade_count<MAX_GRADING;++i) {
        void *effect=array->items[i];
        if (!effect || !FN(AB_alive,bool (*)(void *,const void *))(
                effect,NULL) || !*(uint8_t *)((char *)effect+0x18)) continue;
        void *enabled=grading_parameter(effect,0x20);
        if (!enabled || !*(uint8_t *)((char *)enabled+0x11)) continue;
        void *exposure=grading_parameter(effect,0xB8);
        void *brightness=grading_parameter(effect,0xB0);
        void *filter=grading_parameter(effect,0x98);
        if (!exposure || !brightness || !filter) continue;
        const float original_exposure=*(float *)((char *)exposure+0x14);
        const float original_brightness=*(float *)((char *)brightness+0x14);
        const color4 original_filter=*(color4 *)((char *)filter+0x14);
        if (!isfinite(original_exposure) || fabsf(original_exposure)>20.f ||
            !isfinite(original_brightness) || fabsf(original_brightness)>100.f ||
            !finite_color(original_filter)) continue;
        grading_state *saved=&state.grades[state.grade_count];
        *saved=(grading_state){.handle=hold(effect),
            .original_exposure=original_exposure,
            .original_brightness=original_brightness,
            .original_filter=original_filter,
            .override_exposure=*(uint8_t *)((char *)exposure+0x10),
            .override_brightness=*(uint8_t *)((char *)brightness+0x10),
            .override_filter=*(uint8_t *)((char *)filter+0x10)};
        if (saved->handle) ++state.grade_count;
    }
    __android_log_print(ANDROID_LOG_INFO,"SO2NightMode",
        "scene=%d ColorGrading loaded=%llu active=%u",
        state.scene,(unsigned long long)array->length,state.grade_count);
    release(&array_handle);
}
static void apply_grading(const so2_world_request *request) {
    discover_grading();
    for (unsigned i=0;i<state.grade_count;++i) {
        grading_state *saved=&state.grades[i];
        void *effect=object(saved->handle);
        if (!effect || !FN(AB_alive,bool (*)(void *,const void *))(
                effect,NULL)) continue;
        void *exposure=grading_parameter(effect,0xB8);
        void *brightness=grading_parameter(effect,0xB0);
        void *filter=grading_parameter(effect,0x98);
        if (!exposure || !brightness || !filter) continue;
        /* The Light setter can dereference a missing native light in menu scenes.
           Apply the sun control in the image effect, which also darkens baked maps. */
        const float sun_dimming=1.f-request->sun;
        saved->applied_exposure=saved->original_exposure-1.4f*sun_dimming;
        saved->applied_brightness=fmaxf(-100.f,
            saved->original_brightness-15.4f*sun_dimming);
        saved->applied_filter=tint(saved->original_filter,1.f,request->tint);
        *(float *)((char *)exposure+0x14)=saved->applied_exposure;
        *(float *)((char *)brightness+0x14)=saved->applied_brightness;
        *(color4 *)((char *)filter+0x14)=saved->applied_filter;
        *(uint8_t *)((char *)exposure+0x10)=1;
        *(uint8_t *)((char *)brightness+0x10)=1;
        *(uint8_t *)((char *)filter+0x10)=1;
    }
}
static int signature(uintptr_t rva, const unsigned char *bytes) {
    return memcmp((const void *)(base + rva), bytes, 16) == 0;
}
static int bind_world(void) {
    if (profile) return profile > 0;
    base = atomic_load_explicit(&selected_base, memory_order_acquire);
    if (!base) return 0;
    for (unsigned i = 0; i < sizeof(so2_world_signatures)/sizeof(so2_world_signatures[0]); ++i)
        if (!signature(so2_world_signatures[i].rva, so2_world_signatures[i].signature))
            goto mismatch;
    static const unsigned char resources_signature[16] = {
        0xfe,0x57,0xbe,0xa9,0xf4,0x4f,0x01,0xa9,
        0x94,0xec,0x02,0xf0,0x55,0xb3,0x02,0xf0
    };
    if (!signature(WORLD_COLORGRADING_ALL_RVA,resources_signature)) goto mismatch;
    if (!FN(AB_main_thread, bool (*)(const void *))(NULL)) return 0;
    managed_string *version = FN(AB_unity_version, managed_string *(*)(const void *))(NULL);
    static const char expected[] = "6000.3.13f1";
    if (!version || version->length != (int)(sizeof(expected) - 1)) goto mismatch;
    for (unsigned i = 0; i < sizeof(expected) - 1; ++i)
        if (version->chars[i] != (uint16_t)expected[i]) goto mismatch;
    profile = 1;
    return 1;
mismatch:
    profile = -1;
    return 0;
}
static void get_color(uintptr_t rva, color4 *out) {
    FN(rva, void (*)(color4 *, const void *))(out, NULL);
}
static void set_color(uintptr_t rva, const color4 *value) {
    FN(rva, void (*)(const color4 *, const void *))(value, NULL);
}
static color4 tint(color4 in, float scale, const float rgb[3]) {
    return (color4){in.r * scale * rgb[0], in.g * scale * rgb[1],
                    in.b * scale * rgb[2], in.a};
}
static int close_float(float a, float b) { return isfinite(a) && fabsf(a-b) < .02f; }
static void restore(void) {
    if (!state.captured) return;
    restore_grading();
    if (FN(AB_scene_active, int (*)(const void *))(NULL) == state.scene) {
        if (FN(WORLD_MODE_GET,int (*)(const void *))(NULL)==1)
            FN(WORLD_MODE_SET,void (*)(int,const void *))(
                state.ambient_mode_original,NULL);
        const uintptr_t get[3] = { WORLD_SKY_GET, WORLD_EQUATOR_GET, WORLD_GROUND_GET };
        const uintptr_t set[3] = { WORLD_SKY_SET, WORLD_EQUATOR_SET, WORLD_GROUND_SET };
        for (int i = 0; i < 3; ++i) {
            color4 current;
            get_color(get[i], &current);
            if (close_float(current.r,state.applied[i].r) &&
                close_float(current.g,state.applied[i].g) &&
                close_float(current.b,state.applied[i].b))
                set_color(set[i], &state.original[i]);
        }
        float reflection = FN(WORLD_REFLECTION_GET, float (*)(const void *))(NULL);
        if (close_float(reflection,state.reflection_applied))
            FN(WORLD_REFLECTION_SET, void (*)(float, const void *))(
                state.reflection_original,NULL);
    }
    memset(&state,0,sizeof(state));
}
static int capture(void) {
    const int scene = FN(AB_scene_active, int (*)(const void *))(NULL);
    if (state.captured && state.scene != scene) {
        restore_grading();
        memset(&state,0,sizeof(state));
    }
    if (state.captured) return 1;
    world_state next = {0};
    next.scene = scene;
    next.ambient_mode_original = FN(WORLD_MODE_GET,int (*)(const void *))(NULL);
    if (next.ambient_mode_original != 0 && next.ambient_mode_original != 1 &&
        next.ambient_mode_original != 3 && next.ambient_mode_original != 4) return 0;
    get_color(WORLD_SKY_GET,&next.original[0]);
    get_color(WORLD_EQUATOR_GET,&next.original[1]);
    get_color(WORLD_GROUND_GET,&next.original[2]);
    for (int i=0;i<3;++i) if (!finite_color(next.original[i])) return 0;
    next.reflection_original = FN(WORLD_REFLECTION_GET,float (*)(const void *))(NULL);
    if (!isfinite(next.reflection_original) || next.reflection_original < 0.f ||
        next.reflection_original > 8.f) return 0;
    next.captured = 1;
    state = next;
    return 1;
}
static void apply(const so2_world_request *request) {
    if (!capture()) return;
    FN(WORLD_MODE_SET,void (*)(int,const void *))(1,NULL);
    const uintptr_t set[3] = { WORLD_SKY_SET, WORLD_EQUATOR_SET, WORLD_GROUND_SET };
    const float levels[3] = { request->sky, request->equator, request->ground };
    for (int i=0;i<3;++i) {
        state.applied[i] = tint(state.original[i],levels[i],request->tint);
        set_color(set[i],&state.applied[i]);
    }
    state.reflection_applied = state.reflection_original * request->reflection;
    FN(WORLD_REFLECTION_SET,void (*)(float,const void *))(
        state.reflection_applied,NULL);
    apply_grading(request);
}

static int grading_effective(void) {
    for (unsigned i=0;i<state.grade_count;++i) {
        const grading_state *saved=&state.grades[i];
        void *effect=object(saved->handle);
        if (!effect || !FN(AB_alive,bool (*)(void *,const void *))(
                effect,NULL)) continue;
        void *exposure=grading_parameter(effect,0xB8);
        if (exposure && *(uint8_t *)((char *)exposure+0x10) &&
            close_float(*(float *)((char *)exposure+0x14),
                        saved->applied_exposure)) return 1;
    }
    return 0;
}

static int ambient_effective(void) {
    if (!state.captured ||
        FN(AB_scene_active,int (*)(const void *))(NULL) != state.scene ||
        FN(WORLD_MODE_GET,int (*)(const void *))(NULL) != 1) return 0;
    const uintptr_t get[3] = { WORLD_SKY_GET, WORLD_EQUATOR_GET, WORLD_GROUND_GET };
    for (int i=0;i<3;++i) {
        color4 current;
        get_color(get[i],&current);
        if (!close_float(current.r,state.applied[i].r) ||
            !close_float(current.g,state.applied[i].g) ||
            !close_float(current.b,state.applied[i].b)) return 0;
    }
    const float reflection =
        FN(WORLD_REFLECTION_GET,float (*)(const void *))(NULL);
    return close_float(reflection,state.reflection_applied);
}

void so2_world_set_unity_base(uintptr_t address) {
    atomic_store_explicit(&selected_base,address,memory_order_release);
}
void so2_world_game_tick(void) {
    so2_world_start();
    if (!bind_world()) {
        if (profile < 0 && pthread_mutex_trylock(&lock) == 0) {
            status.ready = 0;
            snprintf(status.message,sizeof(status.message),"Unity profile mismatch");
            pthread_mutex_unlock(&lock);
        }
        return;
    }
    so2_world_request next;
    int disconnected = atomic_exchange(&disconnect_pending,0);
    if (pthread_mutex_trylock(&lock) != 0) return;
    next = wanted;
    pthread_mutex_unlock(&lock);
    if (disconnected || !next.enabled) {
        restore();
        last_sequence = 0;
    } else if (valid(&next)) {
        const int scene = FN(AB_scene_active,int (*)(const void *))(NULL);
        const uint64_t time = now_ms();
        if (!state.captured || state.scene != scene ||
            next.sequence != last_sequence || time - last_apply_ms >= 500) {
            apply(&next);
            last_sequence = next.sequence;
            last_apply_ms = time;
        }
    }
    if (pthread_mutex_trylock(&lock) == 0) {
        const int ambient_active = next.enabled && ambient_effective();
        const int grading_active = ambient_active && grading_effective();
        status.ready = 1;
        status.applied = ambient_active;
        status.sequence = next.sequence;
        status.scene = (uint32_t)FN(AB_scene_active,int (*)(const void *))(NULL);
        snprintf(status.message,sizeof(status.message),"%s",
                 profile < 0 ? "Unity profile mismatch" :
                 grading_active ? "Night Mode active (ambient and ColorGrading)" :
                 ambient_active ? "Night Mode active (ambient); ColorGrading unavailable" :
                 state.captured && next.enabled ? "Night Mode: ambient settings overwritten" :
                 "Night Mode idle");
        pthread_cond_broadcast(&status_ready);
        pthread_mutex_unlock(&lock);
    }
}
static int transfer(int fd, void *data, size_t size, int sending) {
    char *p = data;
    while (size) {
        ssize_t n = sending ? send(fd,p,size,MSG_NOSIGNAL) : recv(fd,p,size,0);
        if (n <= 0) return 0;
        p += n; size -= (size_t)n;
    }
    return 1;
}
static void *worker(void *unused) {
    (void)unused;
    for (;;) {
        int fd = socket(AF_INET,SOCK_STREAM,0);
        if (fd < 0) { sleep(1); continue; }
        struct timeval timeout = {3,0};
        setsockopt(fd,SOL_SOCKET,SO_RCVTIMEO,&timeout,sizeof(timeout));
        setsockopt(fd,SOL_SOCKET,SO_SNDTIMEO,&timeout,sizeof(timeout));
        struct sockaddr_in address = {0};
        address.sin_family = AF_INET;
        address.sin_port = htons(SO2_WORLD_PORT);
        inet_pton(AF_INET,"10.0.2.2",&address.sin_addr);
        if (!connect(fd,(struct sockaddr *)&address,sizeof(address))) {
            for (;;) {
                so2_world_request request;
                if (!transfer(fd,&request,sizeof(request),0) || !valid(&request)) break;
                pthread_mutex_lock(&lock);
                wanted = request;
                struct timespec deadline;
                clock_gettime(CLOCK_REALTIME,&deadline);
                deadline.tv_nsec+=250000000L;
                if (deadline.tv_nsec>=1000000000L) {
                    deadline.tv_nsec-=1000000000L;
                    ++deadline.tv_sec;
                }
                while (status.sequence!=request.sequence || !status.ready) {
                    if (pthread_cond_timedwait(&status_ready,&lock,&deadline)==ETIMEDOUT)
                        break;
                }
                so2_world_reply reply = status;
                if (reply.sequence!=request.sequence) {
                    reply.ready=reply.applied=0;
                    snprintf(reply.message,sizeof(reply.message),
                             "Waiting for Unity frame");
                }
                pthread_mutex_unlock(&lock);
                if (!transfer(fd,&reply,sizeof(reply),1)) break;
            }
            pthread_mutex_lock(&lock);
            memset(&wanted,0,sizeof(wanted));
            pthread_mutex_unlock(&lock);
            atomic_store(&disconnect_pending,1);
        }
        close(fd);
        sleep(1);
    }
    return NULL;
}
void so2_world_start(void) {
    if (atomic_exchange(&worker_started,1)) return;
    pthread_t thread;
    if (!pthread_create(&thread,NULL,worker,NULL)) pthread_detach(thread);
    else atomic_store(&worker_started,0);
}
