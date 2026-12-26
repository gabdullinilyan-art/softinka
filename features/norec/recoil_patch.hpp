#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>

namespace so2 {
namespace nerest {

template <std::size_t SignatureSize>
struct InstructionTarget {
    std::uint64_t rva;
    const char* name;
    std::array<std::uint8_t, SignatureSize> original;
};

struct PatchContext {
    std::uint64_t cr3 = 0;
    std::uint64_t base = 0;
    std::uint64_t identity = 0; // Caller-owned process/session identity.

    bool operator==(const PatchContext& other) const {
        return cr3 == other.cr3 && base == other.base && identity == other.identity;
    }
};

enum class PatchState { off, active, restore_pending, unsupported, error };

// A transaction of aligned ARM64 instruction replacements. The caller serializes
// access and supplies uncached read/write callbacks that validate the captured
// process/session before touching memory. Callback signature:
// bool(const Context&, uint64_t address, void*/const void* bytes, size_t size).
// Only the first instruction changes; the whole signature is checked every time.
template <std::size_t Count, std::size_t SignatureSize = 8>
class InstructionPatch {
public:
    static_assert(Count > 0 && SignatureSize >= 4, "Invalid patch dimensions");
    using Context = PatchContext;
    using State = PatchState;
    using Target = InstructionTarget<SignatureSize>;
    using Instruction = std::array<std::uint8_t, 4>;
    static constexpr std::size_t no_target = Count;

    explicit InstructionPatch(const std::array<Target, Count>& targets)
        : targets_(targets) {}

    State state() const { return state_; }
    bool active() const { return state_ == State::active; }
    bool pending() const {
        for (bool owned : pending_) if (owned) return true;
        return false;
    }
    const Context& context() const { return context_; }
    std::size_t failed_target() const { return failed_target_; }
    const std::array<Target, Count>& targets() const { return targets_; }
    const Instruction& instruction() const { return instruction_; }

    template <class Read, class Write>
    bool apply(Context context, const Instruction& instruction, Read&& read, Write&& write) {
        if (pending()) {
            if (active() && context == context_ && instruction == instruction_) return true;
            if (!restore(read, write)) return false;
        }

        state_ = State::off;
        failed_target_ = no_target;
        if (!context.cr3 || !context.base) {
            state_ = State::error;
            return false;
        }
        context_ = context;
        instruction_ = instruction;

        // Check all targets before writing any instruction. Never adopt another
        // writer's patch as an original, including an identical zero-return patch.
        for (std::size_t i = 0; i < Count; ++i) {
            const auto& target = targets_[i];
            if ((context_.base & 3) || (target.rva & 3) || context_.base >
                (std::numeric_limits<std::uint64_t>::max)() - (SignatureSize - 1) || target.rva >
                (std::numeric_limits<std::uint64_t>::max)() - context_.base - (SignatureSize - 1)) {
                return fail(State::error, i);
            }
            if (!read(context_, address(i), original_[i].data(), SignatureSize))
                return fail(State::error, i);
            if (original_[i] != target.original) return fail(State::unsupported, i);
        }

        for (std::size_t i = 0; i < Count; ++i) {
            Bytes observed{};
            State failure = State::error;
            bool unchanged = read(context_, address(i), observed.data(), SignatureSize);
            if (unchanged && observed != original_[i]) {
                unchanged = false;
                failure = State::unsupported;
            }
            if (!unchanged) {
                rollback(i, failure, read, write);
                return false;
            }

            // A failed write can still change some bytes. Keep ownership until
            // an uncached read proves the exact original has been restored.
            pending_[i] = true;
            const bool written = write(context_, address(i), instruction_.data(), instruction_.size());
            const bool verified = read(context_, address(i), observed.data(), SignatureSize)
                && observed == replacement(i);
            if (!written || !verified) {
                rollback(i, State::error, read, write);
                return false;
            }
        }
        state_ = State::active;
        return true;
    }

    template <class Read, class Write>
    bool restore(Read&& read, Write&& write) {
        failed_target_ = no_target;
        for (std::size_t i = Count; i-- > 0;) {
            if (!pending_[i]) continue;
            Bytes observed{};
            if (!read(context_, address(i), observed.data(), SignatureSize)) {
                if (failed_target_ == no_target) failed_target_ = i;
                continue;
            }
            if (observed == original_[i]) {
                pending_[i] = false;
                continue;
            }
            if (!owned_bytes(i, observed)) {
                // Foreign modifications are not ours to overwrite. Preserve
                // the backup and ownership so the conflict remains visible.
                if (failed_target_ == no_target) failed_target_ = i;
                continue;
            }
            write(context_, address(i), original_[i].data(), instruction_.size());
            if (read(context_, address(i), observed.data(), SignatureSize) && observed == original_[i]) {
                pending_[i] = false;
            } else if (failed_target_ == no_target) {
                failed_target_ = i;
            }
        }
        state_ = pending() ? State::restore_pending : State::off;
        return !pending();
    }

private:
    using Bytes = std::array<std::uint8_t, SignatureSize>;
    std::array<Target, Count> targets_;
    std::array<Bytes, Count> original_{};
    std::array<bool, Count> pending_{};
    Context context_{};
    Instruction instruction_{};
    State state_ = State::off;
    std::size_t failed_target_ = no_target;

    std::uint64_t address(std::size_t i) const { return context_.base + targets_[i].rva; }
    Bytes replacement(std::size_t i) const {
        Bytes bytes = original_[i];
        for (std::size_t n = 0; n < instruction_.size(); ++n) bytes[n] = instruction_[n];
        return bytes;
    }
    bool owned_bytes(std::size_t i, const Bytes& bytes) const {
        for (std::size_t n = 0; n < SignatureSize; ++n) {
            if (bytes[n] == original_[i][n]) continue;
            if (n >= instruction_.size() || bytes[n] != instruction_[n]) return false;
        }
        return true;
    }
    bool fail(State state, std::size_t target) {
        state_ = state;
        failed_target_ = target;
        return false;
    }
    template <class Read, class Write>
    void rollback(std::size_t failed, State failure, Read&& read, Write&& write) {
        if (restore(read, write)) state_ = failure;
        failed_target_ = failed;
    }
};

// Verified against dump100.cs RecoilState (TDI 19192) and local libunity.so.
// vez.lhgb -> vez.knou returns the 32-byte RecoilState through X8; knou keeps
// that output pointer in X19. Its common epilogue writes ActualPoint at +0x10
// and then PreviousActualPoint at +8. Replace the latter store with one STP
// XZR,XZR,[X19,#8], clearing both vectors without changing progress/timing.
// This directly used output path also covers inlined parameter reads; patching
// RecoilParameters getters alone did not (no direct callers in this image).
inline constexpr std::array<InstructionTarget<28>, 1> kRecoilTargets{{
    {0x9735D04, "RecoilState.PreviousActualPoint/ActualPoint", {
        0x6B, 0x2A, 0x01, 0x2D, // STP S11,S10,[X19,#8]
        0xEB, 0x2B, 0x42, 0x6D, // LDP D11,D10,[SP,#0x20]
        0x68, 0x26, 0x03, 0x2D, // STP S8,S9,[X19,#0x18]
        0xF4, 0x4F, 0x47, 0xA9,
        0xE9, 0x23, 0x43, 0x6D,
        0xEF, 0x3B, 0xC8, 0x6C,
        0xC0, 0x03, 0x5F, 0xD6,
    }},
}};
inline constexpr std::array<std::uint8_t, 4> kRecoilZeroInstruction{{0x7F, 0xFE, 0x00, 0xA9}};

class RecoilPatch : public InstructionPatch<1, 28> {
public:
    RecoilPatch() : InstructionPatch(kRecoilTargets) {}
    template <class Read, class Write>
    bool apply(Context context, Read&& read, Write&& write) {
        return InstructionPatch::apply(context, kRecoilZeroInstruction, read, write);
    }
};

} // namespace nerest
} // namespace so2
