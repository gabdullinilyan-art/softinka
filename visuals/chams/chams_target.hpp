#pragma once
#include "game/unity_types.hpp"
#include <cmath>
#include <algorithm>
namespace so2::unity_chams {
struct Bounds {
    Vector3 lo{1e20f,1e20f,1e20f}, hi{-1e20f,-1e20f,-1e20f};
    void add(Vector3 p) {
        lo={std::min(lo.x,p.x),std::min(lo.y,p.y),std::min(lo.z,p.z)};
        hi={std::max(hi.x,p.x),std::max(hi.y,p.y),std::max(hi.z,p.z)};
    }
};
inline Vector3 transform(const float* m,Vector3 p) {
    return {m[0]*p.x+m[4]*p.y+m[8]*p.z+m[12],m[1]*p.x+m[5]*p.y+m[9]*p.z+m[13],m[2]*p.x+m[6]*p.y+m[10]*p.z+m[14]};
}
inline bool body_bounds_match(const Bounds& b,Vector3 feet,float head_y) {
    const float h=b.hi.y-b.lo.y, dx=b.hi.x-b.lo.x,dz=b.hi.z-b.lo.z;
    const float cx=(b.hi.x+b.lo.x)*.5f-feet.x,cz=(b.hi.z+b.lo.z)*.5f-feet.z;
    const float expected=std::clamp(head_y-feet.y,1.2f,2.1f);
    return std::isfinite(h) && std::isfinite(dx) && std::isfinite(dz) &&
        h>=expected*.60f && h<=expected+0.6f && dx>=.12f && dz>=.12f && dx<=2.6f && dz<=2.6f &&
        b.lo.y>=feet.y-.55f && b.lo.y<=feet.y+.65f && b.hi.y>=feet.y+expected*.70f &&
        b.hi.y<=feet.y+expected+.6f && cx*cx+cz*cz<=.65f*.65f;
}
// Revalidation of an already identified topology allows a crouching pose.
// Initial recognition still requires body_bounds_match, not this envelope.
inline bool body_envelope_matches(const Bounds& b,Vector3 feet,float head_y) {
    const float h=b.hi.y-b.lo.y, dx=b.hi.x-b.lo.x,dz=b.hi.z-b.lo.z;
    const float cx=(b.hi.x+b.lo.x)*.5f-feet.x,cz=(b.hi.z+b.lo.z)*.5f-feet.z;
    const float expected=std::clamp(head_y-feet.y,1.2f,2.1f);
    return std::isfinite(h+dx+dz+cx+cz) && h>=.6f && h<=expected+.6f &&
        dx>=.12f && dz>=.12f && dx<=2.6f && dz<=2.6f &&
        b.lo.y>=feet.y-.6f && b.hi.y<=feet.y+expected+.6f && cx*cx+cz*cz<=.85f*.85f;
}
inline bool origin_matches(const float* m,Vector3 feet,float max_distance=1.25f) {
    const float dx=m[12]-feet.x,dy=m[13]-feet.y,dz=m[14]-feet.z;
    return std::isfinite(dx+dy+dz) && dx*dx+dz*dz<max_distance*max_distance && std::fabs(dy)<1.1f &&
        std::fabs(m[3])<.001f && std::fabs(m[7])<.001f && std::fabs(m[11])<.001f && std::fabs(m[15]-1.f)<.001f;
}
}
