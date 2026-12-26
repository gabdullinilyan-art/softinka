#pragma once

#include "features/norec/recoil_patch.hpp"
#include <cmath>
#include <cstring>

namespace so2::nerest {

// Local ELF verifies nrk.mxmv => object+30, qjf.ecpm => object[60],
// GunParameters.get_RecoilParameters => object[68]. Match their virtual slots
// to distinguish the runtime weapon classes from identically named content DTOs.
struct RecoilDataTarget {
    std::uint64_t parameters = 0;
    std::uint64_t klass = 0;
    std::array<std::uint64_t, 6> curves{};
};

inline constexpr std::array<std::uint64_t, 6> kRecoilDataFields{{
    0x10, 0x14, 0x18, 0x1C, 0x20, 0x5C,
}};

inline bool recoil_data_pointer(std::uint64_t pointer) {
    return pointer >= 0x100000000ULL && pointer < 0x7FFFFFFFFFFFULL && !(pointer & 7);
}

template <class Read>
bool recoil_class_method(const PatchContext& context, std::uint64_t object,
                         std::uint64_t slot, std::uint64_t method, Read&& read) {
    std::uint64_t klass = 0, actual = 0;
    return recoil_data_pointer(object) && read(context, object, &klass, 8) &&
        recoil_data_pointer(klass) && read(context, klass + slot, &actual, 8) &&
        actual == context.base + method;
}

template <class Read>
bool read_recoil_data(const PatchContext& context, std::uint64_t object,
                      RecoilDataTarget& target, std::array<std::uint32_t, 6>& values,
                      Read&& read) {
    target = {};
    if (!recoil_data_pointer(object)) return false;
    std::array<std::uint8_t, 0x70> bytes{};
    if (!read(context, object, bytes.data(), bytes.size())) return false;
    std::memcpy(&target.klass, bytes.data(), 8);
    if (!recoil_data_pointer(target.klass)) return false;
    std::uint64_t name_pointer = 0;
    char name[17]{};
    if (!read(context, target.klass + 0x198, &name_pointer, 8) ||
        name_pointer < 0x100000000ULL || name_pointer >= 0x7FFFFFFFFFFFULL ||
        !read(context, name_pointer, name, sizeof(name)) ||
        std::memcmp(name, "RecoilParameters", sizeof(name)) != 0) return false;
    std::memcpy(target.curves.data(), bytes.data() + 0x28, sizeof(target.curves));
    for (auto curve : target.curves)
        if (curve && !recoil_data_pointer(curve)) return false;
    for (std::size_t i = 0; i < values.size(); ++i) {
        std::memcpy(&values[i], bytes.data() + kRecoilDataFields[i], 4);
        float value;
        std::memcpy(&value, &values[i], 4);
        if (!std::isfinite(value) || std::fabs(value) > 1000.f) return false;
    }
    target.parameters = object;
    return true;
}

template <class Read>
bool resolve_recoil_data(const PatchContext& context, std::uint64_t local_actor,
                         RecoilDataTarget& result, Read&& read) {
    result = {};
    if (!recoil_data_pointer(local_actor)) return false;
    std::uint64_t owner = 0, parts = 0, array = 0, count = 0;
    if (!read(context, local_actor + 0x10, &owner, 8) || !owner ||
        !read(context, local_actor + 0x28, &parts, 8) || !recoil_data_pointer(parts) ||
        !read(context, parts + 0x20, &array, 8) || !recoil_data_pointer(array) ||
        !read(context, array + 0x18, &count, 8) || count == 0 || count > 128) return false;
    for (std::uint64_t i = 0; i < count; ++i) {
        std::uint64_t part = 0, part_owner = 0, weapon = 0, gun = 0, recoil = 0;
        if (!read(context, array + 0x20 + i * 8, &part, 8) ||
            !recoil_class_method(context, part, 0x1F0, 0x948953C, read) ||
            !read(context, part + 0x30, &part_owner, 8) || part_owner != owner ||
            !read(context, part + 0x78, &weapon, 8) ||
            !recoil_class_method(context, weapon, 0x1E0, 0x972C4B0, read) ||
            !read(context, weapon + 0x60, &gun, 8) ||
            !recoil_class_method(context, gun, 0x330, 0x973104C, read) ||
            !read(context, gun + 0x68, &recoil, 8)) continue;
        std::array<std::uint32_t, 6> values{};
        RecoilDataTarget candidate{};
        if (!read_recoil_data(context, recoil, candidate, values, read)) continue;
        // Reject a respawn/weapon switch occurring during chain traversal.
        std::uint64_t owner_after = 0, weapon_after = 0;
        if (!read(context, local_actor + 0x10, &owner_after, 8) || owner_after != owner ||
            !read(context, part + 0x78, &weapon_after, 8) || weapon_after != weapon) continue;
        result = candidate;
        return true;
    }
    return false;
}

// Restore persistent coefficients, not transient per-shot state. Never change
// durations, progress counters, curves, ammunition or the weapon's fire logic.
class RecoilDataPatch {
public:
    PatchState state() const { return state_; }
    bool pending() const {
        for (bool value : pending_) if (value) return true;
        return false;
    }
    std::uint64_t object() const { return target_.parameters; }

    template <class Read, class Write>
    bool apply(PatchContext context, const RecoilDataTarget& target, Read&& read, Write&& write) {
        if (pending() && state_ == PatchState::restore_pending)
            if (!restore(read, write)) return false;
        if (pending() && (!(context == context_) || !same_target(target)))
            if (!restore(read, write)) return false;
        RecoilDataTarget current{};
        std::array<std::uint32_t, 6> values{};
        if (!read_recoil_data(context, target.parameters, current, values, read) ||
            current.klass != target.klass || current.curves != target.curves) {
            state_ = pending() ? PatchState::restore_pending : PatchState::unsupported;
            return false;
        }
        if (!pending()) { context_ = context; target_ = target; original_ = values; }
        constexpr std::uint32_t zero = 0;
        for (std::size_t i = 0; i < values.size(); ++i) {
            if (values[i] == zero) continue;
            if (!pending_[i] || values[i] != original_[i]) {
                // The game refreshed this coefficient; retain its latest value.
                original_[i] = values[i];
            }
            pending_[i] = true;
            std::uint32_t observed = ~zero;
            if (!write(context_, target_.parameters + kRecoilDataFields[i], &zero, 4) ||
                !read(context_, target_.parameters + kRecoilDataFields[i], &observed, 4) || observed) {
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
        if (!pending()) { state_ = PatchState::off; return true; }
        RecoilDataTarget current{};
        std::array<std::uint32_t, 6> values{};
        if (!read_recoil_data(context_, target_.parameters, current, values, read)) {
            state_ = PatchState::restore_pending;
            return false;
        }
        if (!same_target(current)) {
            // Address reused for a different instance: do not write its data.
            pending_.fill(false); state_ = PatchState::off; return true;
        }
        for (std::size_t i = 0; i < values.size(); ++i) {
            if (!pending_[i]) continue;
            if (values[i] == original_[i]) { pending_[i] = false; continue; }
            bool owned = true;
            for (unsigned shift = 0; shift < 32; shift += 8) {
                const auto observed = static_cast<std::uint8_t>(values[i] >> shift);
                const auto original = static_cast<std::uint8_t>(original_[i] >> shift);
                if (observed != 0 && observed != original) owned = false;
            }
            if (!owned) {
                // A game-owned update superseded the installed zero.
                pending_[i] = false;
                continue;
            }
            write(context_, target_.parameters + kRecoilDataFields[i], &original_[i], 4);
            std::uint32_t observed = 0;
            if (read(context_, target_.parameters + kRecoilDataFields[i], &observed, 4) &&
                observed == original_[i]) pending_[i] = false;
        }
        state_ = pending() ? PatchState::restore_pending : PatchState::off;
        return !pending();
    }

private:
    bool same_target(const RecoilDataTarget& other) const {
        return other.parameters == target_.parameters && other.klass == target_.klass &&
            other.curves == target_.curves;
    }
    PatchContext context_{};
    RecoilDataTarget target_{};
    std::array<std::uint32_t, 6> original_{};
    std::array<bool, 6> pending_{};
    PatchState state_ = PatchState::off;
};

} // namespace so2::nerest
