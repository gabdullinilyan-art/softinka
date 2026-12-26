/*
 * elf_map.h - dependency-free ELF64/AArch64 image mapper core.
 *
 * The core never touches another process.  It parses the shared object,
 * lays the segments out at their link-time virtual addresses (base 0),
 * applies the dynamic relocations and hands back a flat buffer that the
 * caller writes into the target address space at one chosen base.
 *
 * Every symbol reference in the image is repaired to an absolute address
 * supplied by elf_map_resolve_fn, so the produced buffer is valid for
 * exactly the base it was relocated for.
 */
#ifndef SO2_ELF_MAP_H
#define SO2_ELF_MAP_H

#include <stddef.h>
#include <stdint.h>

#if defined(__cplusplus)
extern "C" {
#endif

#define ELF_MAP_PAGE 4096u
#define ELF_MAP_MAX_SEGMENTS 16
#define ELF_MAP_MAX_NEEDED 16
#define ELF_MAP_ERROR_SIZE 256u

/* Relocation classes the loader knows how to finish. */
typedef enum {
    ELF_MAP_REL_UNKNOWN = 0,
    ELF_MAP_REL_RELATIVE,
    ELF_MAP_REL_ABS64,
    ELF_MAP_REL_GLOB_DAT,
    ELF_MAP_REL_JUMP_SLOT,
    ELF_MAP_REL_ABS32
} elf_map_rel_kind;

typedef struct {
    uint64_t address;      /* link-time virtual address (r_offset)      */
    uint64_t addend;
    uint32_t type;         /* raw R_AARCH64_* type                     */
    uint32_t symbol;       /* dynsym index                             */
    elf_map_rel_kind kind;
} elf_map_reloc;

typedef struct {
    uintptr_t start;
    uintptr_t end;
    uint32_t flags;        /* ELF_MAP_PROT_* union for the page range  */
} elf_map_page;

typedef struct {
    uint32_t vaddr;
    uint32_t memsz;
    uint32_t filesz;
    uint64_t file_offset;
    uint32_t flags;
} elf_map_segment;

typedef struct {
    /* Input. */
    uint8_t *file;
    size_t file_size;
    char path[256];

    /* Parsed ELF state. */
    uint64_t entry;
    uint64_t phoff;
    uint16_t phnum;
    uint64_t dynamic_offset;
    uint64_t dynamic_size;
    uint64_t rela_off, rela_size;
    uint64_t jmprel_off, jmprel_size;
    uint64_t symtab_off, strtab_off, strsz;
    uint64_t hash_off, gnu_hash_off;
    uint64_t init_array, init_array_size;
    uint64_t preinit_array, preinit_array_size;
    uint64_t fini_array, fini_array_size;
    uint64_t init_fn, fini_fn;
    uint64_t relr_off, relr_size;
    uint64_t needed_off[ELF_MAP_MAX_NEEDED];
    unsigned needed_count;

    uint32_t sym_count;         /* 0 when neither hash table gives it  */
    int has_dynamic;

    /* Layout result. */
    elf_map_segment segments[ELF_MAP_MAX_SEGMENTS];
    unsigned segment_count;
    size_t image_size;          /* bytes from vaddr 0 to last segment  */
    uint8_t *image;             /* image_size bytes, vaddr == offset    */
    unsigned char *prot_map;    /* image_size/ELF_MAP_PAGE page protos  */

    elf_map_reloc *relocs;
    size_t reloc_count;
    size_t reloc_capacity;

    /* Counters for the caller's report. */
    unsigned resolved_imports;
    unsigned weak_imports;
    unsigned relative_fixups;

    char error[ELF_MAP_ERROR_SIZE];
} elf_map_image;

/* Result of resolving one dynamic symbol. */
typedef struct {
    uintptr_t address;          /* 0 for an unresolved weak symbol    */
    int weak;                   /* undefined symbol declared WEAK     */
} elf_map_symbol_value;

/*
 * Resolve `name` (version suffix already stripped) as seen from the image.
 * Return 1 on success, 0 when the symbol is not exported by any target
 * module, -1 on a hard error (message already stored in image->error).
 */
typedef int (*elf_map_resolve_fn)(void *context, const char *name,
                                  elf_map_symbol_value *out);

int elf_map_parse(elf_map_image *image, uint8_t *data, size_t size,
                  const char *path);
int elf_map_layout(elf_map_image *image);
int elf_map_relocate(elf_map_image *image, uintptr_t base,
                     elf_map_resolve_fn resolve, void *context);
void elf_map_free(elf_map_image *image);

uintptr_t elf_map_address(const elf_map_image *image, uintptr_t base,
                          uint64_t vaddr);
unsigned elf_map_protection_at(const elf_map_image *image, uint64_t vaddr);
const char *elf_map_needed(const elf_map_image *image, unsigned index);
const char *elf_map_symbol_name(const elf_map_image *image, uint32_t index);
unsigned elf_map_symbol_count(const elf_map_image *image);

/* Link-time value of a symbol from .symtab (local symbols included).
 * Returns 0 when the table is absent or the name is not found. */
uint64_t elf_map_lookup_symbol(const elf_map_image *image, const char *name,
                               uint64_t *size_out);

#if defined(__cplusplus)
}
#endif

#endif
