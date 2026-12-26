#pragma once

#include "visuals/camera/third_person_patch.hpp"
#include <cmath>
#include <cstring>

namespace so2::nerest {

// Local ELF: the allocation at A5DE7A4 uses BE58818 -> C209850;
// its constructor is xmt::.ctor at 98C66F0. LateTick calls klass+260
// and increments object+28. These are data reads even under ARM translation.
inline constexpr std::uint64_t kMainCameraTypeInfo = 0xC209850;
inline constexpr std::uint32_t kMainCameraTypeIndex = 0x1206B;
// 6342E24 uses C572940, indexed by the encoded usage's Il2CppType index.
inline constexpr std::uint64_t kMainCameraTypeTable = 0xC572940;
inline constexpr std::uint64_t kMainCameraSyzn = 0x98C9EF8;
inline constexpr std::uint64_t kMainCameraSetOffset = 0x98C66DC;

struct MainCameraSample {
    std::uint64_t klass = 0, transform = 0, camera = 0;
    std::uint32_t tick = 0;
    float z = 0;
};

inline bool camera_heap_pointer(std::uint64_t value) {
    return value >= 0x100000000ULL && value < 0x7FFFFFFFFFFFULL && !(value & 7);
}

template <class Read>
bool main_camera_methods(const PatchContext& context, std::uint64_t klass, Read&& read) {
    std::uint64_t method = 0, setter = 0;
    if (!camera_heap_pointer(klass) || !read(context, klass + 0x260, &method, 8) ||
        !read(context, klass + 0x290, &setter, 8)) return false;
    if (method == context.base + kMainCameraSyzn && setter == context.base + kMainCameraSetOffset)
        return true;
    // A controller may inherit these methods from the other mapped image.
    // Verify actual code before accepting its field layout; class names alone
    // do not authorize a write into an unrelated camera implementation.
    if (method < 0x100000000ULL || method > 0x7FFFFFFFFFFFULL - 0x100 || (method & 3) ||
        setter < 0x100000000ULL || setter > 0x7FFFFFFFFFFFULL - 12 || (setter & 3)) return false;
    constexpr std::array<std::uint8_t, 12> expected_setter{{
        0x00, 0x04, 0x07, 0x2D, 0x02, 0x40, 0x00, 0xBD, 0xC0, 0x03, 0x5F, 0xD6,
    }};
    std::array<std::uint8_t, 12> setter_code{};
    std::array<std::uint8_t, 48> camera_code{};
    return read(context, setter, setter_code.data(), setter_code.size()) && setter_code == expected_setter &&
        read(context, method + 0xB8, camera_code.data(), camera_code.size()) &&
        camera_code == kThirdPersonTargets[0].original;
}

struct CameraGraphEntry {
    std::uint64_t object = 0, klass = 0, owner = 0, controller = 0;
    std::uint32_t field = 0;
    char name[40]{};
    bool system = false;
};

// gvl/urd are systems (chx), while rct contains data parts (eur).
// wmz.kgim at 74CA890 reads wmz+10; constructors 94A0C08 / 98E0B30
// store the injected main camera in gvl+80 / urd+30 respectively.
template <class Read, class Visit>
void visit_camera_graph(const PatchContext& context, std::uint64_t actor, Read&& read, Visit&& visit) {
    if (!camera_heap_pointer(actor)) return;
    std::uint64_t systems = 0, parts = 0;
    read(context, actor + 0x20, &systems, 8);
    read(context, actor + 0x28, &parts, 8);
    std::array<std::uint64_t, 512> seen{};
    std::size_t seen_count = 0;
    for (unsigned kind = 0; kind < 3; ++kind) {
        const auto container = kind == 2 ? parts : systems;
        const auto offset = kind == 0 ? 0x10 : kind == 1 ? 0x38 : 0x20;
        std::uint64_t array = 0, count = 0;
        if (!camera_heap_pointer(container) || !read(context, container + offset, &array, 8) ||
            !camera_heap_pointer(array) || !read(context, array + 0x18, &count, 8) || count > 256) continue;
        std::array<std::uint64_t, 256> objects{};
        if (!count || !read(context, array + 0x20, objects.data(), static_cast<std::size_t>(count) * 8)) continue;
        for (std::uint64_t i = 0; i < count && seen_count < seen.size(); ++i) {
            const auto object = objects[i];
            if (!camera_heap_pointer(object)) continue;
            bool duplicate = false;
            for (std::size_t j = 0; j < seen_count; ++j) if (seen[j] == object) { duplicate = true; break; }
            if (duplicate) continue;
            seen[seen_count++] = object;
            CameraGraphEntry entry{};
            entry.object = object; entry.system = kind != 2;
            std::uint64_t name = 0, method = 0;
            if (!read(context, object, &entry.klass, 8) || !camera_heap_pointer(entry.klass)) continue;
            if (read(context, entry.klass + 0x198, &name, 8) && name >= 0x100000000ULL && name < 0x7FFFFFFFFFFFULL)
                read(context, name, entry.name, sizeof(entry.name) - 1);
            if (entry.system) {
                read(context, object + 0x18, &entry.owner, 8);
                read(context, entry.klass + 0x250, &method, 8);
                if (!std::strcmp(entry.name, "gvl") || method == context.base + 0x948B65C) entry.field = 0x80;
                else if (!std::strcmp(entry.name, "urd") || method == context.base + 0x98EE35C) entry.field = 0x30;
                if (entry.field && entry.owner == actor)
                    read(context, object + entry.field, &entry.controller, 8);
            }
            visit(entry);
        }
    }
}

template <class Read>
bool read_camera_controller(const PatchContext& context, std::uint64_t object,
                            MainCameraSample& sample, Read&& read, bool require_source = true) {
    if (!camera_heap_pointer(object)) return false;
    std::array<std::uint8_t, 0x30> bytes{};
    if (!read(context, object, bytes.data(), bytes.size())) return false;
    auto copy = [&](auto& value, std::size_t offset) {
        std::memcpy(&value, bytes.data() + offset, sizeof(value));
    };
    copy(sample.klass, 0); copy(sample.transform, 0x18);
    copy(sample.camera, 0x20); copy(sample.tick, 0x28);
    std::uint64_t source = 0;
    copy(source, 0x10);
    if (!camera_heap_pointer(sample.klass) || (require_source && !camera_heap_pointer(source)) ||
        !camera_heap_pointer(sample.transform) || !camera_heap_pointer(sample.camera)) return false;
    // nrl's getters prove the shared Camera and LateTick fields. Other nrl
    // implementations can provide the real VP without owning xmt's offset.
    std::uint64_t getter = 0, counter = 0;
    if (!read(context, sample.klass + 0x1E0, &getter, 8) ||
        !read(context, sample.klass + 0x1F0, &counter, 8)) return false;
    if (getter == context.base + 0x98C67B4 && counter == context.base + 0x98C9FE4) return true;
    constexpr std::array<std::uint8_t, 8> expected_getter{{0x00,0x10,0x40,0xF9,0xC0,0x03,0x5F,0xD6}};
    constexpr std::array<std::uint8_t, 8> expected_counter{{0x00,0x28,0x40,0xB9,0xC0,0x03,0x5F,0xD6}};
    std::array<std::uint8_t, 8> getter_code{}, counter_code{};
    return getter >= 0x100000000ULL && getter < 0x7FFFFFFFFFF0ULL && !(getter & 3) &&
        counter >= 0x100000000ULL && counter < 0x7FFFFFFFFFF0ULL && !(counter & 3) &&
        read(context, getter, getter_code.data(), getter_code.size()) && getter_code == expected_getter &&
        read(context, counter, counter_code.data(), counter_code.size()) && counter_code == expected_counter;
}

template <class Read>
bool read_main_camera(const PatchContext& context, std::uint64_t object,
                      MainCameraSample& sample, Read&& read, bool require_source = true) {
    if (!read_camera_controller(context, object, sample, read, require_source) ||
        !read(context, object + 0x40, &sample.z, sizeof(sample.z)) ||
        !std::isfinite(sample.z) || std::fabs(sample.z) > 100.f) return false;
    return main_camera_methods(context, sample.klass, read);
}

// Own only the live controller's local Z field. X/Y remain game-owned.
// No executable bytes are changed, so translated code sees the new value.
class ThirdPersonCamera {
public:
    PatchState state() const { return state_; }
    bool pending() const { return pending_; }
    std::uint64_t object() const { return object_; }
    float distance() const { return pending_ ? -installed_ : 0.f; }

    template <class Read, class Write>
    bool apply(PatchContext context, std::uint64_t object, int distance,
               Read&& read, Write&& write) {
        if (pending_ && (!(context == context_) || object != object_))
            if (!restore(read, write)) return false;
        MainCameraSample current{};
        if (!read_main_camera(context, object, current, read)) {
            state_ = pending_ ? PatchState::restore_pending : PatchState::unsupported;
            return false;
        }
        if (pending_ && !same_instance(current)) {
            // The allocator reused the address; never restore into its new object.
            pending_ = false;
        }
        if (!pending_) {
            context_ = context; object_ = object; sample_ = current;
            original_ = current.z;
        } else if (current.z != installed_) {
            // The game reset its offset (e.g. on respawn); retain its fresh value.
            original_ = current.z;
        }
        const float next = -static_cast<float>(clamp_third_person_distance(distance));
        if (pending_ && current.z == next) { state_ = PatchState::active; return true; }
        installed_ = next;
        pending_ = true;
        const bool written = write(context_, object_ + 0x40, &installed_, sizeof(installed_));
        float observed = 0;
        if (written && read(context_, object_ + 0x40, &observed, sizeof(observed)) && observed == installed_) {
            state_ = PatchState::active;
            return true;
        }
        restore(read, write);
        if (!pending_) state_ = PatchState::error;
        return false;
    }

    template <class Read, class Write>
    bool restore(Read&& read, Write&& write) {
        if (!pending_) { state_ = PatchState::off; return true; }
        MainCameraSample current{};
        std::uint64_t klass = 0;
        if (!read(context_, object_, &klass, sizeof(klass))) {
            state_ = PatchState::restore_pending;
            return false;
        }
        if (klass != sample_.klass) { pending_ = false; state_ = PatchState::off; return true; }
        if (!read_main_camera(context_, object_, current, read, false)) {
            state_ = PatchState::restore_pending;
            return false;
        }
        if (!same_instance(current) || current.z != installed_) {
            pending_ = false; state_ = PatchState::off; return true;
        }
        write(context_, object_ + 0x40, &original_, sizeof(original_));
        float observed = 0;
        if (read(context_, object_ + 0x40, &observed, sizeof(observed)) && observed == original_) {
            pending_ = false; state_ = PatchState::off; return true;
        }
        state_ = PatchState::restore_pending;
        return false;
    }

private:
    bool same_instance(const MainCameraSample& sample) const {
        return sample.klass == sample_.klass && sample.transform == sample_.transform &&
            sample.camera == sample_.camera;
    }
    PatchContext context_{};
    MainCameraSample sample_{};
    std::uint64_t object_ = 0;
    float original_ = 0, installed_ = 0;
    bool pending_ = false;
    PatchState state_ = PatchState::off;
};

} // namespace so2::nerest
