// unity_types.hpp — managed-структуры Unity/il2cpp как они лежат в памяти
#pragma once
#include <cstdint>
#include <cmath>

namespace so2 {

#pragma pack(push, 1)

struct Vector2 { float x, y; };
struct Vector3 { float x, y, z; };
struct Vector4 { float x, y, z, w; };
struct Quaternion { float x, y, z, w; };

// Unity Matrix4x4 — column-major: элемент [row + col*4]
struct Matrix4x4 {
    float m[16];
    float get(int row, int col) const { return m[row + col * 4]; }
};

// Il2CppObject: {Il2CppClass* klass; void* monitor;}
// Il2CppString: object + int32 length @0x10 + utf16 chars @0x14
// Il2CppArray : object + bounds @0x10 + max_length(size_t) @0x18 + vector @0x20
struct Il2CppArray {
    uint8_t  obj_header[0x10];
    void*    bounds;      // 0x10
    uint64_t max_length;  // 0x18
    void*    vector[1];   // 0x20
};

#pragma pack(pop)

// ---- векторная математика ----
inline Vector3 operator+(const Vector3& a, const Vector3& b) { return { a.x + b.x, a.y + b.y, a.z + b.z }; }
inline Vector3 operator-(const Vector3& a, const Vector3& b) { return { a.x - b.x, a.y - b.y, a.z - b.z }; }
inline Vector3 operator*(const Vector3& a, float s) { return { a.x * s, a.y * s, a.z * s }; }
inline float  dot(const Vector3& a, const Vector3& b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline float  len3(const Vector3& a) { float d = dot(a, a); return d > 0.f ? std::sqrt(d) : 0.f; }
inline Vector3 cross(const Vector3& a, const Vector3& b) {
    return { a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x };
}
inline Vector3 normalize(const Vector3& a) {
    float l = len3(a);
    return l > 0.00001f ? a * (1.f / l) : Vector3{ 0,0,0 };
}

// World -> clip через view (worldToCameraMatrix) и proj (projectionMatrix, GL-стиль).
// Возвращает true если точка перед камерой (w > 0).
inline bool world_to_screen(const Vector3& world, const Matrix4x4& view, const Matrix4x4& proj,
                            float screen_w, float screen_h, Vector2& out) {
    // view * world
    Vector3 v;
    v.x = view.get(0,0) * world.x + view.get(0,1) * world.y + view.get(0,2) * world.z + view.get(0,3);
    v.y = view.get(1,0) * world.x + view.get(1,1) * world.y + view.get(1,2) * world.z + view.get(1,3);
    v.z = view.get(2,0) * world.x + view.get(2,1) * world.y + view.get(2,2) * world.z + view.get(2,3);
    if (v.z > -0.01f) return false; // за камерой (OpenGL view z назад отрицательный)
    // proj * view_pos
    float cx = proj.get(0,0) * v.x + proj.get(0,1) * v.y + proj.get(0,2) * v.z + proj.get(0,3);
    float cy = proj.get(1,0) * v.x + proj.get(1,1) * v.y + proj.get(1,2) * v.z + proj.get(1,3);
    float cw = proj.get(3,0) * v.x + proj.get(3,1) * v.y + proj.get(3,2) * v.z + proj.get(3,3);
    if (cw <= 0.0001f) return false;
    float ndc_x = cx / cw, ndc_y = cy / cw;
    out.x = (ndc_x * 0.5f + 0.5f) * screen_w;
    out.y = (1.0f - (ndc_y * 0.5f + 0.5f)) * screen_h;
    return true;
}

} // namespace so2
