#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace so2::nerest::health_transition_probe {

struct Sample {
    std::uint8_t owner = 0;
    std::uint16_t instance = 0;
    std::uint64_t actor = 0;
    std::uint16_t hp = 0;
    bool health_valid = false;
};

enum class Kind { appear, change, disappear, respawn, replace, reappear };

struct Event {
    Kind kind;
    Sample before;
    Sample after;
};

// One slot per owner bounds memory and log volume. A missed actor must remain
// absent for two complete snapshots and 750 ms before it is reported gone.
class Probe {
public:
    void reset() {
        entries_ = {};
        pid_ = 0;
        epoch_ = 0;
    }

    template <typename Emit>
    void observe(std::uint32_t pid, std::uint64_t epoch, std::uint64_t now_ms,
                 const Sample* samples, std::size_t count, Emit emit) {
        if (!pid || !epoch || (!samples && count)) {
            reset();
            return;
        }
        if (pid != pid_ || epoch != epoch_) {
            reset();
            pid_ = pid;
            epoch_ = epoch;
        }

        std::array<bool, 64> seen_now{};
        for (std::size_t i = 0; i < count; ++i) {
            const Sample sample = samples[i];
            if (sample.owner >= entries_.size() || !sample.actor ||
                seen_now[sample.owner])
                continue;
            seen_now[sample.owner] = true;
            Entry& entry = entries_[sample.owner];
            if (!entry.seen) {
                emit(Event{Kind::appear, {}, sample});
            } else if (entry.sample.instance != sample.instance ||
                       entry.sample.actor != sample.actor) {
                emit(Event{entry.sample.instance != sample.instance ? Kind::respawn
                                                                   : Kind::replace,
                           entry.sample, sample});
            } else if (!entry.present) {
                emit(Event{Kind::reappear, entry.sample, sample});
            } else if (entry.sample.health_valid && sample.health_valid &&
                       entry.sample.hp != sample.hp) {
                emit(Event{Kind::change, entry.sample, sample});
            }
            // Preserve the last known HP across a failed read, while still
            // acknowledging that the actor itself was seen this snapshot.
            if (sample.health_valid || !entry.seen ||
                entry.sample.instance != sample.instance ||
                entry.sample.actor != sample.actor)
                entry.sample = sample;
            entry.seen = true;
            entry.present = true;
            entry.misses = 0;
            entry.last_seen_ms = now_ms;
        }

        for (std::size_t owner = 0; owner < entries_.size(); ++owner) {
            Entry& entry = entries_[owner];
            if (!entry.seen || !entry.present || seen_now[owner]) continue;
            if (entry.misses < 255) ++entry.misses;
            if (entry.misses >= 2 && now_ms >= entry.last_seen_ms &&
                now_ms - entry.last_seen_ms >= 750) {
                entry.present = false;
                emit(Event{Kind::disappear, entry.sample, {}});
            }
        }
    }

private:
    struct Entry {
        Sample sample{};
        std::uint64_t last_seen_ms = 0;
        std::uint8_t misses = 0;
        bool seen = false;
        bool present = false;
    };

    std::array<Entry, 64> entries_{};
    std::uint32_t pid_ = 0;
    std::uint64_t epoch_ = 0;
};

} // namespace so2::nerest::health_transition_probe
