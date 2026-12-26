#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace so2::nerest::process_selection {

struct Candidate {
    uint32_t pid = 0;
    uint64_t mm = 0;
    uint64_t pgd = 0;
    // A failed image probe is temporary: Unity may map the library later.
    uint64_t no_libunity_ms = 0;
};

struct TaskIdentity {
    uint32_t pid = 0;
    // Zero means the task's mm could not be read, so its identity is unknown.
    uint64_t mm = 0;
};

inline bool retired_process_confirmed(const Candidate& active,
                                      const std::vector<TaskIdentity>& tasks,
                                      bool walk_complete) {
    if (!active.pid || !walk_complete) return false;
    for (const auto& task : tasks)
        if (task.pid == active.pid && (!task.mm || task.mm == active.mm)) return false;
    return true;
}

inline bool same_process(const Candidate& a, const Candidate& b) {
    return a.pid == b.pid && a.mm == b.mm && a.pgd == b.pgd;
}

inline std::vector<Candidate> refresh(const std::vector<Candidate>& discovered,
                                      const std::vector<Candidate>& previous) {
    std::vector<Candidate> result = discovered;
    for (auto& candidate : result) {
        for (const auto& old : previous) {
            if (same_process(candidate, old)) {
                candidate.no_libunity_ms = old.no_libunity_ms;
                break;
            }
        }
    }
    return result;
}

inline size_t preferred_index(const std::vector<Candidate>& candidates,
                              const Candidate& active) {
    for (size_t i = 0; i < candidates.size(); ++i)
        if (same_process(candidates[i], active)) return i;
    return 0;
}

inline size_t next_probe_index(const std::vector<Candidate>& candidates,
                               size_t current, uint64_t now_ms,
                               uint64_t retry_after_ms = 120000) {
    if (current >= candidates.size()) return candidates.size();
    for (size_t distance = 1; distance < candidates.size(); ++distance) {
        const size_t index = (current + distance) % candidates.size();
        const uint64_t failed = candidates[index].no_libunity_ms;
        if (!failed || now_ms < failed || now_ms - failed >= retry_after_ms)
            return index;
    }
    return candidates.size();
}

} // namespace so2::nerest::process_selection
