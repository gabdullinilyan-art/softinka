#pragma once

#include "visuals/camera/third_person_camera.hpp"

namespace so2::nerest {

// dump100.cs: aad is a byte (ThirdPerson=0, FirstPerson=1). The ELF proves
// these setters only store that byte. beh::plkc then detects the change and
// runs gby::iwqc/asze on the Unity thread: body on, first-person arms off.
// oyc feeds the matching IsFirstPerson value into PlayerAnimationData.
struct ThirdPersonViewTarget {
    std::uint64_t object = 0, klass = 0, actor = 0, identity = 0;
    std::uint64_t model = 0, bindings = 0;
    std::uint8_t mode = 0;
};

inline constexpr std::array<std::uint64_t, 2> kViewGetterSlots{{0x250, 0x2E0}};
inline constexpr std::array<std::uint64_t, 2> kViewSetterSlots{{0x260, 0x2F0}};
inline constexpr std::array<std::uint64_t, 2> kViewModelFields{{0x50, 0x58}};

template <class Read>
bool read_third_person_view(const PatchContext& context, std::uint64_t object,
                            std::size_t kind, ThirdPersonViewTarget& result, Read&& read) {
    result = {};
    if (kind >= 2 || !camera_heap_pointer(object)) return false;
    std::uint64_t name = 0, getter = 0, setter = 0, model_class = 0;
    char class_name[4]{};
    std::array<std::uint8_t, 8> getter_code{}, setter_code{};
    constexpr std::array<std::uint8_t, 8> expected_getter{{0x00,0xE0,0x42,0x39,0xC0,0x03,0x5F,0xD6}};
    constexpr std::array<std::uint8_t, 8> expected_setter{{0x01,0xE0,0x02,0x39,0xC0,0x03,0x5F,0xD6}};
    if (!read(context, object, &result.klass, 8) || !camera_heap_pointer(result.klass) ||
        !read(context, result.klass + 0x198, &name, 8) ||
        name < 0x100000000ULL || name >= 0x7FFFFFFFF000ULL ||
        !read(context, name, class_name, sizeof(class_name)) ||
        std::strcmp(class_name, kind == 0 ? "beh" : "oyc") ||
        !read(context, result.klass + kViewGetterSlots[kind], &getter, 8) ||
        !read(context, result.klass + kViewSetterSlots[kind], &setter, 8) ||
        getter < 0x100000000ULL || getter >= 0x7FFFFFFFF000ULL || (getter & 3) ||
        setter < 0x100000000ULL || setter >= 0x7FFFFFFFF000ULL || (setter & 3) ||
        !read(context, getter, getter_code.data(), getter_code.size()) || getter_code != expected_getter ||
        !read(context, setter, setter_code.data(), setter_code.size()) || setter_code != expected_setter ||
        !read(context, object + 0x18, &result.actor, 8) || !camera_heap_pointer(result.actor) ||
        !read(context, result.actor + 0x10, &result.identity, 8) || !result.identity ||
        !read(context, object + kViewModelFields[kind], &result.model, 8) ||
        !camera_heap_pointer(result.model) || !read(context, result.model, &model_class, 8) ||
        !camera_heap_pointer(model_class) ||
        !read(context, model_class + 0x198, &name, 8) ||
        name < 0x100000000ULL || name >= 0x7FFFFFFFF000ULL ||
        !read(context, name, class_name, sizeof(class_name)) || std::strcmp(class_name, "jgi") ||
        !read(context, result.model + 0x30, &result.bindings, 8) || !camera_heap_pointer(result.bindings) ||
        !read(context, object + 0xB8, &result.mode, 1) || result.mode > 1) return false;
    result.object = object;
    return true;
}

inline bool same_third_person_view(const ThirdPersonViewTarget& a, const ThirdPersonViewTarget& b) {
    return a.object == b.object && a.klass == b.klass && a.actor == b.actor &&
        a.identity == b.identity && a.model == b.model && a.bindings == b.bindings;
}

template <class Read>
bool resolve_third_person_view(const PatchContext& context, std::uint64_t actor,
                               std::array<ThirdPersonViewTarget, 2>& targets, Read&& read) {
    targets = {};
    visit_camera_graph(context, actor, read, [&](const CameraGraphEntry& entry) {
        if (!entry.system || entry.owner != actor) return;
        const std::size_t kind = !std::strcmp(entry.name, "beh") ? 0 :
            !std::strcmp(entry.name, "oyc") ? 1 : 2;
        if (kind == 2 || targets[kind].object) return;
        ThirdPersonViewTarget candidate{};
        if (read_third_person_view(context, entry.object, kind, candidate, read) && candidate.actor == actor)
            targets[kind] = candidate;
    });
    return targets[0].object && targets[1].object && targets[0].model == targets[1].model &&
        targets[0].identity == targets[1].identity && targets[0].bindings == targets[1].bindings;
}

class ThirdPersonView {
public:
    PatchState state() const { return state_; }
    bool pending() const { return pending_[0] || pending_[1]; }

    template <class Read, class Write>
    bool apply(const PatchContext& context, std::uint64_t actor, Read&& read, Write&& write) {
        if (state_ == PatchState::restore_pending && !restore(read, write)) return false;
        std::array<ThirdPersonViewTarget, 2> next{};
        if (!resolve_third_person_view(context, actor, next, read)) {
            if (restore(read, write)) state_ = PatchState::unsupported;
            return false;
        }
        if (pending() && (!(context == context_) || !same_third_person_view(next[0], targets_[0]) ||
                          !same_third_person_view(next[1], targets_[1])))
            if (!restore(read, write)) return false;
        if (!pending()) { context_ = context; targets_ = next; }
        constexpr std::uint8_t third_person = 0;
        for (std::size_t i = 0; i < next.size(); ++i) {
            ThirdPersonViewTarget current{};
            if (!read_third_person_view(context_, targets_[i].object, i, current, read) ||
                !same_third_person_view(current, targets_[i])) {
                restore(read, write);
                if (!pending()) state_ = PatchState::error;
                return false;
            }
            if (current.mode == third_person) continue;
            original_[i] = current.mode;
            pending_[i] = true;
            std::uint8_t observed = 0xFF;
            if (!write(context_, current.object + 0xB8, &third_person, 1) ||
                !read(context_, current.object + 0xB8, &observed, 1) || observed != third_person) {
                restore(read, write);
                if (!pending()) state_ = PatchState::error;
                return false;
            }
        }
        state_ = PatchState::active;
        return true;
    }

    template <class Read, class Write>
    bool restore(Read&& read, Write&& write) {
        for (std::size_t i = pending_.size(); i-- > 0;) {
            if (!pending_[i]) continue;
            const auto& target = targets_[i];
            std::uint64_t klass = 0, actor = 0, identity = 0;
            if (!read(context_, target.object, &klass, 8) ||
                !read(context_, target.object + 0x18, &actor, 8)) continue;
            // Allocation/respawn reuse is not ours to restore.
            if (klass != target.klass || actor != target.actor) { pending_[i] = false; continue; }
            if (!read(context_, actor + 0x10, &identity, 8)) continue;
            if (identity != target.identity) { pending_[i] = false; continue; }
            // The model may already be detached during match teardown. The
            // original class/actor/incarnation still prove this byte is ours.
            std::uint8_t mode = 0xFF;
            if (!read(context_, target.object + 0xB8, &mode, 1)) continue;
            if (mode != 0) {
                pending_[i] = false;
                continue;
            }
            write(context_, target.object + 0xB8, &original_[i], 1);
            std::uint8_t observed = 0xFF;
            if (read(context_, target.object + 0xB8, &observed, 1) && observed == original_[i])
                pending_[i] = false;
        }
        state_ = pending() ? PatchState::restore_pending : PatchState::off;
        return !pending();
    }

private:
    PatchContext context_{};
    std::array<ThirdPersonViewTarget, 2> targets_{};
    std::array<std::uint8_t, 2> original_{};
    std::array<bool, 2> pending_{};
    PatchState state_ = PatchState::off;
};

} // namespace so2::nerest
