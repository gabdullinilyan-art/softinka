#ifndef SO2_ADRP_LITERAL_H
#define SO2_ADRP_LITERAL_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define SO2_TRAMPOLINE_PREFIX_SIZE 40u
#define SO2_PLAIN_TRAMPOLINE_PREFIX_SIZE 32u

/* For a prologue whose first four instructions contain no PC-relative
 * operands, append the same absolute branch without relocating any opcode. */
static inline int so2_emit_plain_trampoline_prefix(
    uint8_t *code, size_t capacity, const uint8_t signature[16],
    uintptr_t source) {
    if (!code || !signature || capacity < SO2_PLAIN_TRAMPOLINE_PREFIX_SIZE ||
        sizeof(uintptr_t) != 8 || source > UINTPTR_MAX - 16u)
        return 0;
    const uint32_t load_resume = 0x58000050u;
    const uint32_t branch_resume = 0xD61F0200u;
    const uintptr_t resume = source + 16u;
    memcpy(code, signature, 16);
    memcpy(code + 16, &load_resume, sizeof(load_resume));
    memcpy(code + 20, &branch_resume, sizeof(branch_resume));
    memcpy(code + 24, &resume, sizeof(resume));
    return 1;
}

/* Emit the copied three-instruction prologue, an absolute load of the page
 * computed by the fourth (ADRP) instruction, and a literal branch back to
 * source+16.  All literals are local to this prefix, so its encoding is
 * independent of the anonymous mapping chosen for the trampoline. */
static inline int so2_emit_trampoline_prefix(
    uint8_t *code, size_t capacity, const uint8_t signature[16],
    uintptr_t source) {
    if (!code || !signature || capacity < SO2_TRAMPOLINE_PREFIX_SIZE ||
        sizeof(uintptr_t) != 8 || source > UINTPTR_MAX - 16u)
        return 0;

    uint32_t adrp;
    memcpy(&adrp, signature + 12, sizeof(adrp));
    if ((adrp & 0x9F000000u) != 0x90000000u) return 0;

    int64_t imm = ((int64_t)((adrp >> 5) & 0x7FFFFu) << 2) |
                  ((adrp >> 29) & 0x3u);
    if (imm & (1LL << 20)) imm -= (1LL << 21);
    const uintptr_t page = ((source + 12u) & ~(uintptr_t)0xFFFu) +
                           (uintptr_t)(imm * 4096);
    const uintptr_t resume = source + 16u;
    const uint32_t load_page = 0x58000000u | (5u << 5) | (adrp & 0x1Fu);
    const uint32_t load_resume = 0x58000050u; /* ldr x16, #8 */
    const uint32_t branch_resume = 0xD61F0200u; /* br x16 */

    memcpy(code, signature, 12);
    memcpy(code + 12, &load_page, sizeof(load_page));
    memcpy(code + 16, &load_resume, sizeof(load_resume));
    memcpy(code + 20, &branch_resume, sizeof(branch_resume));
    memcpy(code + 24, &resume, sizeof(resume));
    memcpy(code + 32, &page, sizeof(page));
    return 1;
}

#endif
