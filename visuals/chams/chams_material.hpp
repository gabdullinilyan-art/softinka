#pragma once
namespace so2::unity_chams {
// Wireframe geometry/fragment math adapted from Plutonium's ShaderLab shader.
// See third_party/plutonium/LICENSE. Unity matrices remain column-major here.
inline constexpr const char* material_vertex=R"GLSL(#version 330 core
layout(location=0) in vec3 chPosition;
layout(location=1) in vec3 chInputNormal;
uniform mat4 chModel;
uniform mat4 chVP;
uniform float chBias;
out vec3 vertexWorld;
out vec3 vertexNormal;
void main() {
    vec4 world=chModel*vec4(chPosition,1.0);
    vertexWorld=world.xyz;
    vertexNormal=transpose(inverse(mat3(chModel)))*chInputNormal;
    gl_Position=chVP*world;
    gl_Position.z+=chBias*gl_Position.w;
}
)GLSL";
inline constexpr const char* material_geometry=R"GLSL(#version 330 core
layout(triangles) in;
layout(triangle_strip,max_vertices=3) out;
in vec3 vertexWorld[];
in vec3 vertexNormal[];
out vec3 chWorld;
out vec3 chNormal;
out vec4 chDistance;
uniform float chWireThickness;
uniform int chStyle;
void main() {
    vec3 heights=vec3(0.0);
    if(chStyle==4) {
        for(int i=0;i<3;++i) if(abs(gl_in[i].gl_Position.w)<0.000001) return;
        vec2 p0=gl_in[0].gl_Position.xy/gl_in[0].gl_Position.w;
        vec2 p1=gl_in[1].gl_Position.xy/gl_in[1].gl_Position.w;
        vec2 p2=gl_in[2].gl_Position.xy/gl_in[2].gl_Position.w;
        vec2 e0=p2-p1,e1=p2-p0,e2=p1-p0;
        float area=abs(e1.x*e2.y-e1.y*e2.x);
        heights=area/max(vec3(length(e0),length(e1),length(e2)),vec3(0.000001));
        heights*=800.0-clamp(chWireThickness,0.0,800.0);
    }
    for(int i=0;i<3;++i) {
        gl_Position=gl_in[i].gl_Position;
        chWorld=vertexWorld[i]; chNormal=vertexNormal[i];
        chDistance=vec4(0.0);
        if(chStyle==4) {
            chDistance[i]=heights[i]*gl_Position.w;
            chDistance.w=1.0/gl_Position.w;
        }
        EmitVertex();
    }
    EndPrimitive();
}
)GLSL";
inline constexpr const char* material_fragment=R"GLSL(#version 330 core
in vec3 chWorld;
in vec3 chNormal;
in vec4 chDistance;
uniform vec4 chColor;
uniform vec4 chFillColor;
uniform int chDiscardFill;
uniform vec3 chEye;
uniform int chStyle;
layout(location=0) out vec4 outColor;
void main() {
    if(chStyle==4) {
        float edge=min(chDistance.x,min(chDistance.y,chDistance.z))*chDistance.w;
        if(edge>0.9) {
            if(chDiscardFill!=0) discard;
            outColor=vec4(chFillColor.rgb,chFillColor.a*chColor.a);
        } else outColor=chColor;
        return;
    }
    vec3 face=cross(dFdx(chWorld),dFdy(chWorld));
    vec3 N=normalize(dot(chNormal,chNormal)>0.000001?chNormal:face);
    vec3 V=normalize(chEye-chWorld);
    if(!gl_FrontFacing) N=-N;
    float nv=clamp(dot(N,V),0.0,1.0);
    float rim=pow(1.0-nv,2.4);
    vec3 L=normalize(vec3(-0.35,0.85,0.5));
    float diffuse=max(dot(N,L),0.0);
    float spec=pow(max(dot(N,normalize(L+V)),0.0),48.0);
    vec3 c=chColor.rgb;
    if(chStyle==1) c=c*(0.38+0.62*diffuse)+vec3(0.32)*spec+c*rim*0.24;
    else if(chStyle==2) c=c*(0.20+0.35*diffuse)+mix(c,vec3(1.0),0.35)*rim*1.4;
    else if(chStyle==3) {
        vec3 R=reflect(-V,N);
        float horizon=smoothstep(-0.12,0.14,R.y);
        vec3 environment=mix(vec3(0.08,0.10,0.15),vec3(0.75,0.85,1.0),horizon);
        c=mix(environment*c*1.35,c,0.20)+vec3(0.9)*spec+c*rim*0.35;
    }
    outColor=vec4(clamp(c,0.0,1.0),chColor.a);
}
)GLSL";
}
