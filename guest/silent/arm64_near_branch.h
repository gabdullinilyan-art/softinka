#ifndef SO2_ARM64_NEAR_BRANCH_H
#define SO2_ARM64_NEAR_BRANCH_H

#include <stddef.h>
#include <stdint.h>

/* AArch64 B has a signed 26-bit immediate measured in 4-byte instructions.
 * A single aligned word can therefore be published at a live function entry. */
static inline int so2_arm64_encode_b(uintptr_t from, uintptr_t to,
                                    uint32_t *instruction) {
    if (!instruction || (from & 3u) || (to & 3u)) return 0;
    uint32_t immediate;
    if (to >= from) {
        const uintptr_t distance = to - from;
        if (distance > UINT32_C(0x07fffffc)) return 0;
        immediate = (uint32_t)(distance >> 2);
    } else {
        const uintptr_t distance = from - to;
        if (distance > UINT32_C(0x08000000)) return 0;
        immediate = (uint32_t)(-(int64_t)(distance >> 2)) & UINT32_C(0x03ffffff);
    }
    *instruction = UINT32_C(0x14000000) | immediate;
    return 1;
}

/* Return the page in an unmapped half-open interval that is closest to the
 * branch source. The caller must still reserve it atomically: procfs is only
 * a snapshot, and a second thread can occupy a gap after it is read. */
static inline int so2_arm64_near_page_in_gap(uintptr_t from,
                                             uintptr_t gap_begin,
                                             uintptr_t gap_end,
                                             size_t page_size,
                                             uintptr_t *candidate) {
    if (!candidate || !page_size || (page_size & (page_size - 1u)) ||
        gap_end <= gap_begin || gap_begin > UINTPTR_MAX - (page_size - 1u))
        return 0;
    const uintptr_t first =
        (gap_begin + page_size - 1u) & ~(uintptr_t)(page_size - 1u);
    if (gap_end < page_size || first > gap_end - page_size) return 0;
    const uintptr_t last =
        (gap_end - page_size) & ~(uintptr_t)(page_size - 1u);
    uintptr_t page = from & ~(uintptr_t)(page_size - 1u);
    if (page < first) page = first;
    if (page > last) page = last;
    uint32_t branch;
    if (!so2_arm64_encode_b(from, page, &branch)) return 0;
    *candidate = page;
    return 1;
}

#endif
