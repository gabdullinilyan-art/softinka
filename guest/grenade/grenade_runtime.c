#define _GNU_SOURCE
#include "grenade_runtime.h"
#include "grenade_protocol.h"
#include "grenade_prediction_core.h"
#include "../assets/bundle_profile.h"
#include "../common/readable_maps.h"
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

#define GRENADE_SPHERECAST_RVA UINT64_C(0x9051830)
#define GRENADE_THROW_RVA UINT64_C(0x91AAFBC)
#define GRENADE_WORLD_MASK ((1 << 14) | (1 << 25))
#define GRENADE_RESOURCES_ALL_RVA UINT64_C(0x67E27C4)
#define GRENADE_STATE_CREATE_RVA UINT64_C(0xA40E21C)
#define GRENADE_MATH_CREATE_RVA UINT64_C(0xA410C6C)
#define GRENADE_MATH_STEP_RVA UINT64_C(0xA41339C)
#define GRENADE_MATH_TICKS_RVA UINT64_C(0xA40CC1C)
#define GRENADE_MATH_NEXT_RVA UINT64_C(0xA40E0E4)
#define GRENADE_SIM_CREATE_RVA UINT64_C(0xA40C9D8)
#define GRENADE_SIM_STEP_RVA UINT64_C(0xA40BFF8)
#define GRENADE_STATE_GRAVITY_RVA UINT64_C(0xA41342C)
#define GRENADE_STATE_DRAG_RVA UINT64_C(0xA4132A8)
#define GRENADE_STATE_HIT_RVA UINT64_C(0xA411EB8)
#define GRENADE_DETONATION_TYPE_RVA UINT64_C(0xA7FCAC0)
#define GRENADE_DETONATION_CHECK_RVA UINT64_C(0xA413D24)
static const unsigned char sphere_signature[16] = {
    0xef,0x3b,0xb9,0x6d,0xed,0x33,0x01,0x6d,
    0xeb,0x2b,0x02,0x6d,0xe9,0x23,0x03,0x6d
};
static const unsigned char throw_signature[16] = {
    0xff,0x83,0x04,0xd1,0xef,0x3b,0x09,0x6d,
    0xed,0x33,0x0a,0x6d,0xeb,0x2b,0x0b,0x6d
};
typedef struct { uintptr_t rva; unsigned char bytes[16]; } grenade_signature;
static const grenade_signature native_signatures[] = {
    { GRENADE_RESOURCES_ALL_RVA, {0xfe,0x57,0xbe,0xa9,0xf4,0x4f,0x01,0xa9,0x94,0xec,0x02,0xf0,0x55,0xb3,0x02,0xf0} },
    { GRENADE_STATE_CREATE_RVA, {0xfe,0x5f,0xbd,0xa9,0xf6,0x57,0x01,0xa9,0xf4,0x4f,0x02,0xa9,0x34,0x0c,0x01,0xd0} },
    { GRENADE_MATH_CREATE_RVA, {0xfe,0x0f,0x1e,0xf8,0xf4,0x4f,0x01,0xa9,0x34,0x0c,0x01,0x90,0x93,0xd1,0x00,0xd0} },
    { GRENADE_MATH_STEP_RVA, {0x00,0x10,0x40,0xbd,0xc0,0x03,0x5f,0xd6,0xfe,0x0f,0x1e,0xf8,0xf4,0x4f,0x01,0xa9} },
    { GRENADE_MATH_TICKS_RVA, {0xff,0xc3,0x00,0xd1,0xe9,0x23,0x01,0x6d,0xfe,0x4f,0x02,0xa9,0x53,0x0b,0x01,0xf0} },
    { GRENADE_MATH_NEXT_RVA, {0xfe,0x57,0xbe,0xa9,0xf4,0x4f,0x01,0xa9,0x48,0x08,0x40,0xb9,0x49,0x00,0x40,0xf9} },
    { GRENADE_SIM_CREATE_RVA, {0xfe,0x0f,0x1e,0xf8,0xf4,0x4f,0x01,0xa9,0x53,0x0c,0x01,0x90,0xb4,0xd1,0x00,0xd0} },
    { GRENADE_SIM_STEP_RVA, {0xff,0x83,0x01,0xd1,0xfe,0x13,0x00,0xf9,0xf8,0x5f,0x03,0xa9,0xf6,0x57,0x04,0xa9} },
    { GRENADE_STATE_GRAVITY_RVA, {0xfe,0x0f,0x1e,0xf8,0xf4,0x4f,0x01,0xa9,0x14,0x0c,0x01,0xb0,0xf3,0x03,0x00,0xaa} },
    { GRENADE_STATE_DRAG_RVA, {0xfe,0x0f,0x1e,0xf8,0xf4,0x4f,0x01,0xa9,0x14,0x0c,0x01,0xb0,0xf3,0x03,0x00,0xaa} },
    { GRENADE_STATE_HIT_RVA, {0x08,0x20,0x40,0xb9,0x08,0x05,0x00,0x11,0x08,0x20,0x00,0xb9,0xc0,0x03,0x5f,0xd6} },
    { GRENADE_DETONATION_TYPE_RVA, {0xfe,0x0f,0x1e,0xf8,0xf4,0x4f,0x01,0xa9,0xd4,0xec,0x00,0xd0,0xf3,0x03,0x00,0xaa} },
    { GRENADE_DETONATION_CHECK_RVA, {0x48,0x00,0x40,0x39,0x1f,0x0d,0x00,0x71,0xe0,0x01,0x00,0x54,0x1f,0x09,0x00,0x71} },
};
typedef struct { void *klass, *monitor; int32_t length; uint16_t chars[]; } managed_string;
typedef struct {
    void *klass, *monitor, *bounds;
    uintptr_t length;
    void *items[];
} managed_array;
typedef struct {
    so2_grenade_vec3 position, velocity;
} ballistics_data;
_Static_assert(sizeof(ballistics_data)==0x18, "BallisticsData size drift");
typedef struct {
    so2_grenade_vec3 point, normal, next_position;
    uint32_t padding;
    void *collider;
} ballistics_hit;
_Static_assert(sizeof(ballistics_hit)==0x30, "SimulateHitDataValue size drift");
typedef struct {
    so2_grenade_vec3 point, normal;
    uint32_t face_id;
    float distance;
    float uv[2];
    uint64_t collider;
} unity_raycast_hit;
_Static_assert(sizeof(unity_raycast_hit) == 0x30, "Unity RaycastHit size drift");
typedef struct {
    so2_grenade_vec3 position;
    float rotation[4], mass;
    so2_grenade_vec3 velocity, angular_velocity;
    uint8_t react_to_impulses, padding[7];
} physic_parameters;
_Static_assert(sizeof(physic_parameters)==0x40, "PhysicParameters size drift");
_Static_assert(offsetof(physic_parameters,velocity)==0x20,
               "PhysicParameters velocity offset drift");

static _Atomic uintptr_t selected_base;
static uintptr_t base;  /* Unity main thread. */
static int profile;
static _Atomic int worker_started, disconnect_pending;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t result_ready = PTHREAD_COND_INITIALIZER;
static so2_grenade_request pending;
static int has_pending;
static so2_grenade_response result = { .magic = SO2_GRENADE_MAGIC };
static uint64_t last_run_ms;
static uintptr_t configuration_type_handle;
static uintptr_t ballistics_handles[5];
static uint64_t next_configuration_probe_ms[5];
static int last_configuration_scene = INT32_MIN;
static unsigned last_configuration_count;
static uint64_t milliseconds(void);

static uintptr_t hold(void *value) {
    return value ? ((uintptr_t (*)(void *,int,const void *))(base+AB_gc_alloc))(
        value,2,NULL) : 0;
}
static void *object(uintptr_t handle) {
    return handle ? ((void *(*)(uintptr_t *,const void *))(base+AB_gc_target))(
        &handle,NULL) : NULL;
}
static void release(uintptr_t *handle) {
    if (*handle)
        ((void (*)(uintptr_t *,const void *))(base+AB_gc_free))(handle,NULL);
    *handle=0;
}
static void *managed_ascii(const char *value) {
    uint16_t buffer[256];
    size_t count=strlen(value);
    if (count>=sizeof(buffer)/sizeof(buffer[0])) return NULL;
    for (size_t i=0;i<count;++i) buffer[i]=(uint8_t)value[i];
    return ((void *(*)(void *,const uint16_t *,int,int,const void *))
            (base+AB_string_create))(NULL,buffer,0,(int)count,NULL);
}
static int object_name(void *value,char out[96]) {
    managed_string *name=((managed_string *(*)(void *,const void *))
                          (base+AB_object_name))(value,NULL);
    if (!name || name->length<0 || name->length>=96) return 0;
    for (int i=0;i<name->length;++i) {
        if (!name->chars[i] || name->chars[i]>127) return 0;
        out[i]=(char)name->chars[i];
    }
    out[name->length]=0;
    return 1;
}
static int name_has(const char *name,const char *word) {
    size_t len=strlen(word);
    for (const char *start=name;*start;++start) {
        size_t n=0;
        while (n<len && start[n] &&
               (start[n]>='A' && start[n]<='Z' ? start[n]+32 : start[n])==word[n]) ++n;
        if (n==len) return 1;
    }
    return 0;
}
static int config_matches(const char *name,uint32_t weapon_id) {
    switch (weapon_id) {
        case 91: return name_has(name,"frag") || name_has(name,"explosive") ||
                        name_has(name,"grenadehe") || name_has(name,"hegrenade");
        case 92: return name_has(name,"smoke");
        case 93: return name_has(name,"flash");
        case 94: return name_has(name,"molotov") || name_has(name,"flame");
        case 95: return name_has(name,"incendiary") || name_has(name,"thermite");
        default: return 0;
    }
}
static void reset_configurations(void) {
    for (unsigned i=0;i<5;++i) release(&ballistics_handles[i]);
    memset(next_configuration_probe_ms,0,sizeof(next_configuration_probe_ms));
    last_configuration_count=0;
}
static void *ballistics_for(uint32_t weapon_id) {
    if (weapon_id<91 || weapon_id>95) return NULL;
    const int scene=((int (*)(const void *))(base+AB_scene_active))(NULL);
    if (scene!=last_configuration_scene) {
        reset_configurations();
        last_configuration_scene=scene;
    }
    const unsigned index=weapon_id-91;
    void *cached=object(ballistics_handles[index]);
    if (cached && ((bool (*)(void *,const void *))(base+AB_alive))(cached,NULL))
        return cached;
    if (milliseconds()<next_configuration_probe_ms[index]) return NULL;
    next_configuration_probe_ms[index]=milliseconds()+1500;
    if (!configuration_type_handle) {
        void *name=managed_ascii("Axlebolt.Standoff.Gameplay.Grenade.Configurations.GrenadeConfiguration, Axlebolt.Standoff.Gameplay.Grenades");
        void *kind=name ? ((void *(*)(void *,const void *))(base+AB_type_get))(
            name,NULL) : NULL;
        configuration_type_handle=hold(kind);
    }
    if (!configuration_type_handle) return NULL;
    void *array=((void *(*)(void *,const void *))(base+GRENADE_RESOURCES_ALL_RVA))(
        object(configuration_type_handle),NULL);
    uintptr_t array_handle=hold(array);
    managed_array *items=object(array_handle);
    if (!items || items->length>128) {
        release(&array_handle);
        return NULL;
    }
    void *first=NULL,*match=NULL;
    unsigned valid_count=0,match_count=0;
    int one_kind=1;
    for (uintptr_t i=0;i<items->length;++i) {
        void *config=items->items[i];
        if (!config || !((bool (*)(void *,const void *))(base+AB_alive))(
                config,NULL)) continue;
        void *parameters=*(void **)((char *)config+0x20);
        if (!parameters ||
            !((bool (*)(void *,const void *))(base+AB_alive))(
                parameters,NULL) ||
            !*(void **)((char *)parameters+0x20) ||
            !*(void **)((char *)parameters+0x28)) continue;
        ++valid_count;
        if (first && first!=parameters) one_kind=0;
        else if (!first) first=parameters;
        char name[96];
        if (!object_name(config,name)) name[0]=0;
        if (config_matches(name,weapon_id)) {
            if (match && match!=parameters) match_count=1000;
            else { match=parameters; ++match_count; }
        }
        if (last_configuration_count!=items->length && i<16)
            __android_log_print(ANDROID_LOG_INFO,"SO2GrenadePhysics",
                "config[%llu]=%s ballistics=%p",
                (unsigned long long)i,name,parameters);
    }
    if (last_configuration_count!=items->length)
        __android_log_print(ANDROID_LOG_INFO,"SO2GrenadePhysics",
            "scene=%d configs=%llu valid=%u shared=%d",
            scene,(unsigned long long)items->length,valid_count,one_kind);
    last_configuration_count=(unsigned)items->length;
    void *selected=match_count && match_count<1000 ? match :
                   (!match_count && one_kind ? first : NULL);
    release(&ballistics_handles[index]);
    ballistics_handles[index]=hold(selected);
    release(&array_handle);
    return object(ballistics_handles[index]);
}

static uint64_t milliseconds(void) {
    struct timespec time;
    clock_gettime(CLOCK_MONOTONIC,&time);
    return (uint64_t)time.tv_sec*1000u + (uint64_t)time.tv_nsec/1000000u;
}
static int bind_profile(void) {
    if (profile) return profile > 0;
    base = atomic_load_explicit(&selected_base,memory_order_acquire);
    if (!base) return 0;
    if (memcmp((const void *)(base+GRENADE_SPHERECAST_RVA),sphere_signature,16) ||
        memcmp((const void *)(base+GRENADE_THROW_RVA),throw_signature,16)) {
        profile = -1;
        return 0;
    }
    for (unsigned i=0;i<sizeof(native_signatures)/sizeof(native_signatures[0]);++i)
        if (memcmp((const void *)(base+native_signatures[i].rva),
                   native_signatures[i].bytes,16)) {
            profile=-1;
            return 0;
        }
    if (!((bool (*)(const void *))(base+AB_main_thread))(NULL)) return 0;
    managed_string *version = ((managed_string *(*)(const void *))
                               (base+AB_unity_version))(NULL);
    static const char expected[] = "6000.3.13f1";
    if (!version || version->length != (int)(sizeof(expected)-1)) {
        profile = -1;
        return 0;
    }
    for (unsigned i=0;i<sizeof(expected)-1;++i)
        if (version->chars[i] != (uint16_t)expected[i]) {
            profile = -1;
            return 0;
        }
    profile = 1;
    return 1;
}
static int world_cast(so2_grenade_vec3 from, so2_grenade_vec3 to,
                      float radius, so2_grenade_hit *hit, void *context) {
    (void)context;
    so2_grenade_vec3 delta = {to.x-from.x,to.y-from.y,to.z-from.z};
    const float length = sqrtf(so2_gdot(delta,delta));
    if (!isfinite(length) || length < .0001f) return 0;
    so2_grenade_vec3 direction = so2_gscale(delta,1.f/length);
    unity_raycast_hit raw = {0};
    typedef bool (*spherecast_fn)(so2_grenade_vec3,float,so2_grenade_vec3,
                                  unity_raycast_hit *,float,int,int,const void *);
    if (!((spherecast_fn)(base+GRENADE_SPHERECAST_RVA))(
            from,radius,direction,&raw,length,GRENADE_WORLD_MASK,1,NULL)) return 0;
    if (!isfinite(raw.distance) || raw.distance < 0.f || raw.distance > length+.05f)
        return 0;
    hit->point = raw.point;
    hit->normal = raw.normal;
    hit->distance = raw.distance;
    return 1;
}
static int request_valid(const so2_grenade_request *request) {
    if (request->magic != SO2_GRENADE_MAGIC ||
        request->guest_pid != (uint32_t)getpid() || request->near_throw > 1) return 0;
    if (!request->weapon_id) return 1; /* Clear the old path. */
    if (request->weapon_id < 91 || request->weapon_id > 95) return 0;
    so2_grenade_input in = {0};
    memcpy(&in.origin,request->origin,sizeof(in.origin));
    memcpy(&in.velocity,request->velocity,sizeof(in.velocity));
    in.gravity=request->gravity; in.drag=request->drag;
    in.restitution=request->restitution; in.friction=request->friction;
    in.radius=request->radius; in.duration=request->duration;
    in.impact_detonates=(int)request->impact_detonates;
    in.detonation_type=request->weapon_id==92 ? 1 :
        request->weapon_id>=94 ? 3 : 0;
    return so2_grenade_valid(&in);
}
static int exact_initial_state(const so2_grenade_request *request,
                               so2_grenade_input *input) {
    if (!request->weapon_context || !request->weapon_object ||
        !request->parameters_object) return 0;
    const so2_memory_ranges *maps=so2_readable_maps_acquire();
    if (!maps) return 0;
    const uintptr_t context=(uintptr_t)request->weapon_context;
    const uintptr_t weapon=(uintptr_t)request->weapon_object;
    const uintptr_t parameters=(uintptr_t)request->parameters_object;
    int valid=so2_memory_ranges_contains(maps,context,0x50) &&
        so2_memory_ranges_contains(maps,weapon,0x68) &&
        so2_memory_ranges_contains(maps,parameters,0x50);
    if (valid) {
        const uintptr_t active=*(const uintptr_t *)(context+0x48);
        const uintptr_t current_parameters=*(const uintptr_t *)(weapon+0x60);
        const uint8_t weapon_id=*(const uint8_t *)(weapon+0x10);
        const uintptr_t transform=*(const uintptr_t *)(context+0x10);
        const uintptr_t throw_parameters=*(const uintptr_t *)(parameters+
            (request->near_throw ? 0x48 : 0x40));
        valid=active==weapon && current_parameters==parameters &&
            weapon_id==request->weapon_id &&
            so2_memory_ranges_contains(maps,transform,0x30) &&
            so2_memory_ranges_contains(maps,throw_parameters,0x30);
    }
    if (valid) {
        typedef physic_parameters (*throw_fn)(const void *,const void *,
                                              bool,const void *);
        const physic_parameters initial=((throw_fn)(base+GRENADE_THROW_RVA))(
            (const void *)parameters,(const void *)context,
            request->near_throw!=0,NULL);
        so2_grenade_input candidate=*input;
        candidate.origin=initial.position;
        candidate.velocity=initial.velocity;
        valid=so2_grenade_valid(&candidate);
        if (valid) *input=candidate;
    }
    so2_readable_maps_release();
    return valid;
}
static int native_predict(const so2_grenade_request *request,
                          const so2_grenade_input *input,
                          so2_grenade_path *path) {
    void *parameters=ballistics_for(request->weapon_id);
    if (!parameters) return 0;
    void *state=((void *(*)(void *,const void *))(base+GRENADE_STATE_CREATE_RVA))(
        parameters,NULL);
    uintptr_t state_handle=hold(state);
    void *math=((void *(*)(const void *))(base+GRENADE_MATH_CREATE_RVA))(NULL);
    uintptr_t math_handle=hold(math);
    void *simulation=((void *(*)(const void *))(base+GRENADE_SIM_CREATE_RVA))(NULL);
    uintptr_t simulation_handle=hold(simulation);
    int okay=0;
    state=object(state_handle);
    math=object(math_handle);
    simulation=object(simulation_handle);
    if (!state || !math || !simulation) goto done;
    const float dt=((float (*)(void *,const void *))(base+GRENADE_MATH_STEP_RVA))(
        math,NULL);
    if (!isfinite(dt) || dt<.005f || dt>.1f) goto done;
    const float arc_duration=10.f;
    const int arc_ticks=((int (*)(void *,const float *,const void *))
        (base+GRENADE_MATH_TICKS_RVA))(math,&arc_duration,NULL);
    const int detonation_ticks=((int (*)(void *,const float *,const void *))
        (base+GRENADE_MATH_TICKS_RVA))(math,&input->duration,NULL);
    if (arc_ticks<1 || arc_ticks>2000 || detonation_ticks<1 ||
        detonation_ticks>arc_ticks) goto done;
    const so2_memory_ranges *maps=so2_readable_maps_acquire();
    if (!maps) goto done;
    int valid_parameters=so2_memory_ranges_contains(
        maps,(uintptr_t)request->parameters_object,0x80);
    so2_readable_maps_release();
    if (!valid_parameters) goto done;
    uint8_t detonation_type=((uint8_t (*)(void *,const void *))
        (base+GRENADE_DETONATION_TYPE_RVA))(
        (void *)(uintptr_t)request->parameters_object,NULL);
    if (detonation_type>3) goto done;
    const int mask=GRENADE_WORLD_MASK;
    const float radius=.05959504f;
    ballistics_data current={input->origin,input->velocity};
    path->count=path->bounce_count=0;
    path->points[path->count++]=(so2_grenade_point){current.position,0,0};
    unsigned slow_start_tick=UINT32_MAX;
    uint8_t grenade_state=0;
    int completed=0;
    const unsigned max_ticks=(unsigned)detonation_ticks;
    const unsigned stride=max_ticks >= SO2_GRENADE_MAX_POINTS ?
        (max_ticks+SO2_GRENADE_MAX_POINTS-2)/(SO2_GRENADE_MAX_POINTS-1) : 1;
    for (unsigned tick=0;tick<max_ticks;++tick) {
        float gravity=((float (*)(void *,const void *))
            (base+GRENADE_STATE_GRAVITY_RVA))(state,NULL);
        float drag=((float (*)(void *,const void *))
            (base+GRENADE_STATE_DRAG_RVA))(state,NULL);
        if (!isfinite(gravity) || gravity<0.f || gravity>50.f ||
            !isfinite(drag) || drag<0.f || drag>5.f) break;
        const so2_grenade_vec3 acceleration={0.f,-gravity,0.f};
        ballistics_data next={0},applied={0};
        ((void (*)(void *,const so2_grenade_vec3 *,const so2_grenade_vec3 *,
                   const so2_grenade_vec3 *,const float *,so2_grenade_vec3 *,
                   so2_grenade_vec3 *,const void *))
            (base+GRENADE_MATH_NEXT_RVA))(
            math,&current.position,&current.velocity,&acceleration,&drag,
            &next.position,&next.velocity,NULL);
        ballistics_hit hit_data={0};
        void *state_reference=state;
        const bool hit=((bool (*)(void *,const ballistics_data *,const ballistics_data *,
                       void *const *,const int *,const float *,ballistics_hit *,
                       ballistics_data *,const void *))
            (base+GRENADE_SIM_STEP_RVA))(
            simulation,&current,&next,&state_reference,&mask,&radius,
            &hit_data,&applied,NULL);
        if (!isfinite(applied.position.x) || !isfinite(applied.position.y) ||
            !isfinite(applied.position.z) || !isfinite(applied.velocity.x) ||
            !isfinite(applied.velocity.y) || !isfinite(applied.velocity.z) ||
            so2_gdot(applied.velocity,applied.velocity)>2500.f) break;
        current=applied;
        if (hit) {
            ++path->bounce_count;
            ((void (*)(void *,const void *))(base+GRENADE_STATE_HIT_RVA))(
                state,NULL);
        }
        if (so2_gdot(current.velocity,current.velocity)<.01f) {
            if (slow_start_tick==UINT32_MAX) slow_start_tick=tick;
            if (tick>slow_start_tick+20) grenade_state=1;
        }
        const bool timer_expired=(int)(tick+1)>=detonation_ticks;
        const bool detonates=((bool (*)(bool,const uint8_t *,const uint8_t *,
                              const bool *,const so2_grenade_vec3 *,const void *))
            (base+GRENADE_DETONATION_CHECK_RVA))(
            timer_expired,&grenade_state,&detonation_type,&hit,&hit_data.normal,NULL);
        if (hit || detonates || tick%stride==stride-1 || tick+1==max_ticks) {
            if (path->count>=SO2_GRENADE_MAX_POINTS) break;
            path->points[path->count++]=(so2_grenade_point){
                current.position,(uint8_t)hit,(uint8_t)detonates};
        }
        if (detonates) { completed=1; break; }
    }
    okay=completed && path->count>=2;
done:
    release(&state_handle);
    release(&math_handle);
    release(&simulation_handle);
    return okay;
}
void so2_grenade_set_unity_base(uintptr_t address) {
    atomic_store_explicit(&selected_base,address,memory_order_release);
}
void so2_grenade_game_tick(void) {
    so2_grenade_start();
    if (!bind_profile()) return;
    const uint64_t now=milliseconds();
    if (atomic_load(&disconnect_pending)) {
        if (pthread_mutex_trylock(&lock)==0) {
            atomic_store(&disconnect_pending,0);
            has_pending=0;
            result.count=result.bounce_count=0;
            pthread_mutex_unlock(&lock);
        }
    }
    if (now-last_run_ms < 40 || pthread_mutex_trylock(&lock)!=0) return;
    so2_grenade_request request = pending;
    int available=has_pending;
    has_pending=0;
    pthread_mutex_unlock(&lock);
    if (!available) return;
    last_run_ms=now;
    so2_grenade_response next = { .magic=SO2_GRENADE_MAGIC,
        .sequence=request.sequence, .guest_pid=(uint32_t)getpid(), .ready=1 };
    if (request.weapon_id) {
        so2_grenade_input in = {0};
        memcpy(&in.origin,request.origin,sizeof(in.origin));
        memcpy(&in.velocity,request.velocity,sizeof(in.velocity));
        in.gravity=request.gravity; in.drag=request.drag;
        in.restitution=request.restitution; in.friction=request.friction;
        in.radius=request.radius; in.duration=request.duration;
        in.impact_detonates=(int)request.impact_detonates;
        in.detonation_type=request.weapon_id==92 ? 1 :
            request.weapon_id>=94 ? 3 : 0;
        so2_grenade_path path;
        const int exact=exact_initial_state(&request,&in);
        next.source=exact ?
            SO2_GRENADE_SOURCE_EXACT : SO2_GRENADE_SOURCE_FALLBACK;
        const int native=exact && native_predict(&request,&in,&path);
        if (native) next.source=SO2_GRENADE_SOURCE_NATIVE;
        if (native || so2_grenade_predict(&in,world_cast,NULL,&path)) {
            next.count=path.count; next.bounce_count=path.bounce_count;
            for (uint32_t i=0;i<path.count;++i) {
                next.points[i].position[0]=path.points[i].position.x;
                next.points[i].position[1]=path.points[i].position.y;
                next.points[i].position[2]=path.points[i].position.z;
                next.points[i].bounce=path.points[i].bounce;
                next.points[i].detonates=path.points[i].detonates;
            }
        }
    }
    pthread_mutex_lock(&lock);
    result=next;
    pthread_cond_signal(&result_ready);
    pthread_mutex_unlock(&lock);
}
static int transfer(int fd,void *data,size_t size,int sending) {
    char *bytes=data;
    while (size) {
        ssize_t n=sending ? send(fd,bytes,size,MSG_NOSIGNAL) : recv(fd,bytes,size,0);
        if (n<=0) return 0;
        bytes+=n; size-=(size_t)n;
    }
    return 1;
}
static void *worker(void *unused) {
    (void)unused;
    for (;;) {
        int fd=socket(AF_INET,SOCK_STREAM,0);
        if (fd<0) { sleep(1); continue; }
        struct timeval timeout={3,0};
        setsockopt(fd,SOL_SOCKET,SO_SNDTIMEO,&timeout,sizeof(timeout));
        struct sockaddr_in address={0};
        address.sin_family=AF_INET; address.sin_port=htons(SO2_GRENADE_PORT);
        inet_pton(AF_INET,"10.0.2.2",&address.sin_addr);
        if (!connect(fd,(struct sockaddr *)&address,sizeof(address))) {
            for (;;) {
                so2_grenade_request request;
                if (!transfer(fd,&request,sizeof(request),0) ||
                    !request_valid(&request)) break;
                so2_readable_maps_refresh();
                pthread_mutex_lock(&lock);
                pending=request;
                has_pending=1;
                struct timespec deadline;
                clock_gettime(CLOCK_REALTIME,&deadline);
                deadline.tv_nsec+=500000000L;
                if (deadline.tv_nsec>=1000000000L) {
                    deadline.tv_nsec-=1000000000L;
                    ++deadline.tv_sec;
                }
                while (result.sequence!=request.sequence ||
                       result.guest_pid!=request.guest_pid) {
                    if (pthread_cond_timedwait(&result_ready,&lock,&deadline)==ETIMEDOUT)
                        break;
                }
                so2_grenade_response reply=result;
                if (reply.sequence!=request.sequence ||
                    reply.guest_pid!=request.guest_pid) {
                    if (has_pending && pending.sequence==request.sequence)
                        has_pending=0;
                    reply=(so2_grenade_response){ .magic=SO2_GRENADE_MAGIC,
                        .sequence=request.sequence, .guest_pid=request.guest_pid };
                }
                pthread_mutex_unlock(&lock);
                if (!transfer(fd,&reply,sizeof(reply),1)) break;
            }
            atomic_store(&disconnect_pending,1);
        }
        close(fd);
        sleep(1);
    }
    return NULL;
}
void so2_grenade_start(void) {
    if (atomic_exchange(&worker_started,1)) return;
    pthread_t thread;
    if (!pthread_create(&thread,NULL,worker,NULL)) pthread_detach(thread);
    else atomic_store(&worker_started,0);
}
