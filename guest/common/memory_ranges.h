#ifndef SO2_MEMORY_RANGES_H
#define SO2_MEMORY_RANGES_H

#include <stddef.h>
#include <stdint.h>

#define SO2_MEMORY_RANGE_CAPACITY 8192u
typedef struct { uintptr_t begin, end; } so2_memory_range;
typedef struct {
    so2_memory_range ranges[SO2_MEMORY_RANGE_CAPACITY];
    size_t count;
    uint64_t collected_ms;
    int valid;
} so2_memory_ranges;

/* /proc/maps is ordered. Merge adjacent readable mappings so the query also
 * accepts a read that crosses a readable segment boundary. Overflow and
 * out-of-order input invalidate the entire snapshot. */
static inline int so2_memory_ranges_add(so2_memory_ranges *map,
                                        uintptr_t begin, uintptr_t end) {
    if (!map || !map->valid) return 0;
    if (begin >= end) { map->valid = 0; return 0; }
    if (map->count) {
        so2_memory_range *last = &map->ranges[map->count - 1u];
        if (begin < last->end) { map->valid = 0; return 0; }
        if (begin == last->end) { last->end = end; return 1; }
    }
    if (map->count == SO2_MEMORY_RANGE_CAPACITY) {
        map->valid = 0;
        return 0;
    }
    map->ranges[map->count].begin = begin;
    map->ranges[map->count].end = end;
    ++map->count;
    return 1;
}

static inline int so2_memory_ranges_contains(const so2_memory_ranges *map,
                                             uintptr_t address, size_t length) {
    if (!map || !map->valid || !length || address < UINT64_C(0x10000) ||
        address >= UINT64_C(0x0001000000000000) ||
        length > UINTPTR_MAX - address) return 0;
    size_t lo = 0, hi = map->count;
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2u;
        const so2_memory_range range = map->ranges[mid];
        if (address < range.begin) hi = mid;
        else if (address >= range.end) lo = mid + 1u;
        else return length <= range.end - address;
    }
    return 0;
}

#endif
