#ifndef SO2_GRENADE_PREDICTION_CORE_H
#define SO2_GRENADE_PREDICTION_CORE_H
#include <math.h>
#include <stdint.h>

#define SO2_GRENADE_MAX_POINTS 208
typedef struct { float x,y,z; } so2_grenade_vec3;
typedef struct {
    so2_grenade_vec3 point, normal;
    float distance;
} so2_grenade_hit;
typedef int (*so2_grenade_cast)(so2_grenade_vec3 from, so2_grenade_vec3 to,
                                float radius, so2_grenade_hit *hit, void *context);
typedef struct {
    so2_grenade_vec3 origin, velocity;
    float gravity, drag, restitution, friction, radius, duration;
    int impact_detonates;
    int detonation_type; /* 0 timer, 1 stopped, 2 hit, 3 floor hit. */
} so2_grenade_input;
typedef struct {
    so2_grenade_vec3 position;
    uint8_t bounce, detonates;
} so2_grenade_point;
typedef struct {
    uint32_t count, bounce_count;
    so2_grenade_point points[SO2_GRENADE_MAX_POINTS];
} so2_grenade_path;

static inline so2_grenade_vec3 so2_gadd(so2_grenade_vec3 a, so2_grenade_vec3 b) {
    return (so2_grenade_vec3){a.x+b.x,a.y+b.y,a.z+b.z};
}
static inline so2_grenade_vec3 so2_gscale(so2_grenade_vec3 a, float s) {
    return (so2_grenade_vec3){a.x*s,a.y*s,a.z*s};
}
static inline float so2_gdot(so2_grenade_vec3 a, so2_grenade_vec3 b) {
    return a.x*b.x+a.y*b.y+a.z*b.z;
}
static inline int so2_grenade_valid(const so2_grenade_input *in) {
    if (!in || !isfinite(in->origin.x) || !isfinite(in->origin.y) ||
        !isfinite(in->origin.z) || !isfinite(in->velocity.x) ||
        !isfinite(in->velocity.y) || !isfinite(in->velocity.z) ||
        !isfinite(in->gravity) || !isfinite(in->drag) ||
        !isfinite(in->restitution) || !isfinite(in->friction) ||
        !isfinite(in->radius) || !isfinite(in->duration)) return 0;
    return fabsf(in->origin.x) <= 100000.f &&
        fabsf(in->origin.y) <= 100000.f &&
        fabsf(in->origin.z) <= 100000.f &&
        in->gravity >= 0.f && in->gravity <= 50.f &&
        in->drag >= 0.f && in->drag <= 5.f &&
        in->restitution >= 0.f && in->restitution <= .99f &&
        in->friction >= 0.f && in->friction <= 1.f &&
        in->radius >= .01f && in->radius <= .5f &&
        in->duration >= .1f && in->duration <= 10.f &&
        so2_gdot(in->velocity,in->velocity) <= 2500.f &&
        in->impact_detonates >= 0 && in->impact_detonates <= 1 &&
        in->detonation_type >= 0 && in->detonation_type <= 3;
}
static inline int so2_grenade_predict(const so2_grenade_input *in,
                                       so2_grenade_cast cast, void *context,
                                       so2_grenade_path *path) {
    if (!path || !cast || !so2_grenade_valid(in)) return 0;
    path->count = path->bounce_count = 0;
    so2_grenade_vec3 position = in->origin, velocity = in->velocity;
    path->points[path->count++] = (so2_grenade_point){position,0,0};
    /* Unity's default FixedUpdate step is 20 ms in this build. Keep the
     * physics step small even when the wire path must be downsampled. */
    const float dt = .02f;
    const float limit = in->duration;
    const unsigned ticks=(unsigned)fmaxf(1.f,nearbyintf(limit/dt));
    const unsigned stride=(ticks+SO2_GRENADE_MAX_POINTS-2)/
                          (SO2_GRENADE_MAX_POINTS-1);
    unsigned slow_start_tick=UINT32_MAX;
    for (unsigned tick=0; tick<ticks &&
         path->count < SO2_GRENADE_MAX_POINTS; ++tick) {
        const float step=dt;
        velocity.y -= in->gravity*step;
        /* BallisticMath.GetVelocityForTimeStep (libunity RVA A4110C8)
         * multiplies the accelerated velocity by clamp01(1-drag*dt). */
        const float damping = fmaxf(0.f,fminf(1.f,1.f-in->drag*step));
        velocity = so2_gscale(velocity,damping);
        const so2_grenade_vec3 destination = so2_gadd(position,so2_gscale(velocity,step));
        so2_grenade_hit hit = {0};
        const int collided=cast(position,destination,in->radius,&hit,context);
        if (collided) {
            const float normal_length = sqrtf(so2_gdot(hit.normal,hit.normal));
            if (!isfinite(normal_length) || normal_length < .7f ||
                normal_length > 1.3f || !isfinite(hit.point.x) ||
                !isfinite(hit.point.y) || !isfinite(hit.point.z)) return 0;
            so2_grenade_vec3 normal = so2_gscale(hit.normal,1.f/normal_length);
            position = so2_gadd(hit.point,so2_gscale(normal,in->radius+.002f));
            ++path->bounce_count;
            const int impact_detonation=in->detonation_type==2 ||
                (in->detonation_type==3 && normal.y>.8f);
            if (impact_detonation) {
                path->points[path->count++] = (so2_grenade_point){position,1,1};
                return 1;
            }
            const float into = so2_gdot(velocity,normal);
            if (into < 0.f) {
                so2_grenade_vec3 normal_part = so2_gscale(normal,into);
                so2_grenade_vec3 tangent = so2_gadd(velocity,so2_gscale(normal_part,-1.f));
                velocity = so2_gadd(so2_gscale(tangent,in->friction),
                                    so2_gscale(normal_part,-in->restitution));
            }
        } else {
            position = destination;
        }
        const int slow=so2_gdot(velocity,velocity)<.01f;
        if (slow && slow_start_tick==UINT32_MAX) slow_start_tick=tick;
        const int stopped=slow && slow_start_tick!=UINT32_MAX &&
            tick>slow_start_tick+20 &&
            (in->detonation_type==1 || in->detonation_type==3);
        const int timed=tick+1>=ticks;
        if (collided || stopped || timed || tick%stride==stride-1 ||
            tick+1==ticks) {
            path->points[path->count++] = (so2_grenade_point){
                position,(uint8_t)collided,(uint8_t)(stopped||timed)};
        }
        if (stopped || timed) return path->count>=2;
    }
    return path->count >= 2;
}
#endif
