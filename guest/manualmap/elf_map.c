/*
 * elf_map.c - ELF64/AArch64 manual-mapping core.
 *
 * The core never touches another process: it parses the object, lays the
 * PT_LOAD segments out at their link-time virtual addresses (base 0), applies
 * dynamic relocations with a caller-supplied symbol resolver, and returns a
 * flat buffer for one chosen base.
 */
#include "elf_map.h"

#include <stdlib.h>
#include <string.h>

#define EM_MACHINE_AARCH64 183u
#define ELF_ET_DYN 3u
#define ELF_PT_LOAD 1u
#define ELF_PT_DYNAMIC 2u
#define ELF_PT_TLS 7u
#define ELF_PF_X 0x1u
#define ELF_PF_W 0x2u
#define ELF_PF_R 0x4u

#define DT_NEEDED 1
#define DT_PLTRELSZ 2
#define DT_HASH 4
#define DT_STRTAB 5
#define DT_SYMTAB 6
#define DT_RELA 7
#define DT_RELASZ 8
#define DT_STRSZ 10
#define DT_INIT 12
#define DT_FINI 13
#define DT_JMPREL 23
#define DT_INIT_ARRAY 25
#define DT_FINI_ARRAY 26
#define DT_INIT_ARRAYSZ 27
#define DT_FINI_ARRAYSZ 28
#define DT_PREINIT_ARRAY 32
#define DT_PREINIT_ARRAYSZ 33
#define DT_RELRSZ 35
#define DT_RELR 36
#define DT_NULL 0
#define DT_GNU_HASH 0x6ffffef5u

#define R_AARCH64_ABS64 257u
#define R_AARCH64_ABS32 258u
#define R_AARCH64_GLOB_DAT 1025u
#define R_AARCH64_JUMP_SLOT 1026u
#define R_AARCH64_RELATIVE 1027u
#define R_AARCH64_IRELATIVE 1032u
#define R_AARCH64_TLS_FIRST 512u
#define R_AARCH64_TLS_LAST 1031u

#define SHN_UNDEF 0u
#define STB_WEAK 2u

typedef struct {
    uint32_t st_name;
    uint8_t st_info;
    uint8_t st_other;
    uint16_t st_shndx;
    uint64_t st_value;
    uint64_t st_size;
} map_sym;

typedef struct {
    uint64_t r_offset;
    uint64_t r_info;
    int64_t r_addend;
} map_rela;

static void set_error(elf_map_image *image, const char *format,
                      unsigned long long value) {
    size_t used = 0;
    const char *cursor = format;
    while (*cursor && used + 1 < sizeof(image->error)) {
        if (cursor[0] == '%' && cursor[1] == 'l' && cursor[2] == 'l' &&
            cursor[3] == 'u') {
            unsigned long long remaining = value;
            char digits[24];
            size_t count = 0;
            do {
                digits[count++] = (char)('0' + (int)(remaining % 10ull));
                remaining /= 10ull;
            } while (remaining && count < sizeof(digits));
            while (count && used + 1 < sizeof(image->error))
                image->error[used++] = digits[--count];
            cursor += 4;
            continue;
        }
        image->error[used++] = *cursor++;
    }
    image->error[used] = '\0';
}

static void set_text_error(elf_map_image *image, const char *prefix,
                           const char *text) {
    size_t used = 0;
    while (*prefix && used + 1 < sizeof(image->error))
        image->error[used++] = *prefix++;
    while (text && *text && used + 1 < sizeof(image->error))
        image->error[used++] = *text++;
    image->error[used] = '\0';
}

static int read_bytes(const elf_map_image *image, uint64_t offset,
                      void *destination, size_t size) {
    if (offset > image->file_size || size > image->file_size - offset)
        return 0;
    memcpy(destination, image->file + (size_t)offset, size);
    return 1;
}

static uint16_t load16(const uint8_t *bytes) {
    return (uint16_t)(bytes[0] | ((uint16_t)bytes[1] << 8));
}

static uint32_t load32(const uint8_t *bytes) {
    return (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8) |
           ((uint32_t)bytes[2] << 16) | ((uint32_t)bytes[3] << 24);
}

static uint64_t load64(const uint8_t *bytes) {
    return (uint64_t)load32(bytes) | ((uint64_t)load32(bytes + 4) << 32);
}

static void store32(uint8_t *bytes, uint32_t value) {
    bytes[0] = (uint8_t)value;
    bytes[1] = (uint8_t)(value >> 8);
    bytes[2] = (uint8_t)(value >> 16);
    bytes[3] = (uint8_t)(value >> 24);
}

static void store64(uint8_t *bytes, uint64_t value) {
    store32(bytes, (uint32_t)value);
    store32(bytes + 4, (uint32_t)(value >> 32));
}

static uint32_t page_align_down(uint64_t value) {
    return (uint32_t)(value & ~(uint64_t)(ELF_MAP_PAGE - 1u));
}

static uint32_t page_align_up(uint64_t value) {
    if (value > (uint64_t)0xffffffffu - ELF_MAP_PAGE) return 0;
    return (uint32_t)((value + ELF_MAP_PAGE - 1u) &
                      ~(uint64_t)(ELF_MAP_PAGE - 1u));
}

/* PT_LOAD ranges overlap after stripping (GNU_RELRO padding and a BSS-only
 * segment can start inside the previous segment's address range).  A page
 * may be described by a zero-filesz segment first, so scan every segment
 * and prefer the one that actually backs the address with file data. */
static int vaddr_to_offset(const elf_map_image *image, uint64_t vaddr,
                           uint64_t *offset) {
    for (unsigned index = 0; index < image->segment_count; ++index) {
        const elf_map_segment *segment = &image->segments[index];
        if (vaddr < segment->vaddr) continue;
        if (vaddr - segment->vaddr >= segment->filesz) continue;
        *offset = segment->file_offset + (vaddr - segment->vaddr);
        return 1;
    }
    return 0;
}

static const char *string_at(const elf_map_image *image, uint64_t vaddr) {
    uint64_t offset = 0;
    if (!image->strtab_off || vaddr >= image->strsz) return NULL;
    if (vaddr > UINT64_MAX - image->strtab_off) return NULL;
    if (!vaddr_to_offset(image, image->strtab_off + vaddr, &offset))
        return NULL;
    if (offset >= image->file_size) return NULL;
    const char *text = (const char *)(const void *)(image->file + offset);
    uint64_t available = image->strsz - vaddr;
    if (available > image->file_size - offset)
        available = image->file_size - offset;
    return memchr(text, '\0', (size_t)available) ? text : NULL;
}

static int read_symbol(const elf_map_image *image, uint32_t index,
                       map_sym *out) {
    uint64_t offset = 0;
    if (!image->symtab_off || index >= image->sym_count) return 0;
    if (!vaddr_to_offset(image, image->symtab_off + (uint64_t)index * 24u,
                         &offset))
        return 0;
    uint8_t raw[24];
    if (!read_bytes(image, offset, raw, sizeof(raw))) return 0;
    out->st_name = load32(raw);
    out->st_info = raw[4];
    out->st_other = raw[5];
    out->st_shndx = load16(raw + 6);
    out->st_value = load64(raw + 8);
    out->st_size = load64(raw + 16);
    return 1;
}

const char *elf_map_symbol_name(const elf_map_image *image, uint32_t index) {
    map_sym symbol;
    if (!read_symbol(image, index, &symbol)) return NULL;
    if (!symbol.st_name) return "";
    return string_at(image, symbol.st_name);
}

unsigned elf_map_symbol_count(const elf_map_image *image) {
    return image->sym_count;
}

const char *elf_map_needed(const elf_map_image *image, unsigned index) {
    if (index >= image->needed_count) return NULL;
    return string_at(image, image->needed_off[index]);
}

unsigned elf_map_protection_at(const elf_map_image *image, uint64_t vaddr) {
    if (!image->prot_map || vaddr >= image->image_size) return 0;
    return image->prot_map[vaddr / ELF_MAP_PAGE];
}

uintptr_t elf_map_address(const elf_map_image *image, uintptr_t base,
                          uint64_t vaddr) {
    (void)image;
    return base + (uintptr_t)vaddr;
}

static unsigned protection_flags(uint32_t program_flags) {
    unsigned result = 0;
    if (program_flags & ELF_PF_R) result |= 0x1u;
    if (program_flags & ELF_PF_W) result |= 0x2u;
    if (program_flags & ELF_PF_X) result |= 0x4u;
    return result;
}

static int symbol_count_from_gnu_hash(const elf_map_image *image,
                                      uint32_t *count_out) {
    uint64_t base = 0;
    if (!vaddr_to_offset(image, image->gnu_hash_off, &base)) return 0;
    if (base + 16u > image->file_size) return 0;
    const uint8_t *table = image->file + (size_t)base;
    const uint32_t buckets = load32(table);
    const uint32_t symbol_offset = load32(table + 4);
    const uint32_t bloom_size = load32(table + 8);
    if (!buckets || !bloom_size || buckets > (1u << 20)) return 0;
    const uint64_t bucket_off = 16u + (uint64_t)bloom_size * 8u;
    const uint64_t chain_off = bucket_off + (uint64_t)buckets * 4u;
    if (base + chain_off > image->file_size) return 0;
    uint32_t highest = 0;
    for (uint32_t index = 0; index < buckets; ++index) {
        const uint32_t value = load32(table + bucket_off + index * 4u);
        if (value > highest) highest = value;
    }
    if (highest < symbol_offset) {
        *count_out = symbol_offset;
        return 1;
    }
    for (uint64_t index = highest; index < (1u << 22); ++index) {
        const uint64_t position = base + chain_off +
                                  (index - symbol_offset) * 4u;
        if (position + 4u > image->file_size) return 0;
        if (load32(image->file + position) & 1u) {
            *count_out = (uint32_t)(index + 1u);
            return 1;
        }
    }
    return 0;
}

static int append_reloc(elf_map_image *image, const map_rela *rela,
                        elf_map_rel_kind kind) {
    if (image->reloc_count == image->reloc_capacity) {
        size_t grown = image->reloc_capacity ? image->reloc_capacity * 2u : 64u;
        if (grown < image->reloc_capacity) return 0;
        elf_map_reloc *replacement = (elf_map_reloc *)realloc(
            image->relocs, grown * sizeof(*replacement));
        if (!replacement) return 0;
        image->relocs = replacement;
        image->reloc_capacity = grown;
    }
    elf_map_reloc *entry = &image->relocs[image->reloc_count++];
    entry->address = rela->r_offset;
    entry->addend = (uint64_t)rela->r_addend;
    entry->type = (uint32_t)(rela->r_info & 0xffffffffu);
    entry->symbol = (uint32_t)(rela->r_info >> 32);
    entry->kind = kind;
    return 1;
}

int elf_map_parse(elf_map_image *image, uint8_t *data, size_t size,
                  const char *path) {
    memset(image, 0, sizeof(*image));
    image->file = data;
    image->file_size = size;
    if (path) {
        size_t length = strlen(path);
        if (length >= sizeof(image->path)) length = sizeof(image->path) - 1u;
        memcpy(image->path, path, length);
        image->path[length] = '\0';
    }
    if (size < 64u || memcmp(data, "\x7f" "ELF", 4) != 0) {
        set_error(image, "not an ELF file", 0);
        return 0;
    }
    if (data[4] != 2u || data[5] != 1u) {
        set_error(image, "expected ELF64 little-endian", 0);
        return 0;
    }
    if (load16(data + 18) != EM_MACHINE_AARCH64) {
        set_error(image, "expected AArch64, e_machine=", load16(data + 18));
        return 0;
    }
    if (load16(data + 16) != ELF_ET_DYN) {
        set_error(image, "expected ET_DYN shared object", 0);
        return 0;
    }
    image->entry = load64(data + 24);
    image->phoff = load64(data + 32);
    const uint16_t phentsize = load16(data + 54);
    image->phnum = load16(data + 56);
    if (phentsize != 56u || !image->phnum ||
        image->phnum > ELF_MAP_MAX_SEGMENTS * 2u ||
        image->phoff > size ||
        (uint64_t)image->phnum * phentsize > size - image->phoff) {
        set_error(image, "invalid program header table", image->phnum);
        return 0;
    }
    uint8_t raw[56];
    for (uint16_t index = 0; index < image->phnum; ++index) {
        if (!read_bytes(image, image->phoff + (uint64_t)index * phentsize,
                        raw, sizeof(raw))) {
            set_error(image, "program header out of file", index);
            return 0;
        }
        const uint32_t type = load32(raw);
        const uint32_t flags = load32(raw + 4);
        const uint64_t offset = load64(raw + 8);
        const uint64_t vaddr = load64(raw + 16);
        const uint64_t filesz = load64(raw + 32);
        const uint64_t memsz = load64(raw + 40);
        if (type == ELF_PT_TLS) {
            set_error(image, "PT_TLS present: image uses thread storage", 0);
            return 0;
        }
        if (type == ELF_PT_DYNAMIC) {
            if (image->has_dynamic) {
                set_error(image, "duplicate PT_DYNAMIC", 0);
                return 0;
            }
            image->has_dynamic = 1;
            /* Keep the virtual address: tables are addressed by vaddr and
             * the file offset can differ (noseparate-code, RELRO). */
            image->dynamic_offset = vaddr;
            image->dynamic_size = filesz;
            continue;
        }
        if (type != ELF_PT_LOAD) continue;
        if (image->segment_count >= ELF_MAP_MAX_SEGMENTS) {
            set_error(image, "too many PT_LOAD segments", image->segment_count);
            return 0;
        }
        if (filesz > memsz || vaddr > 0xffffffffu ||
            memsz > 0xffffffffu - vaddr || offset > size ||
            filesz > size - offset) {
            set_error(image, "invalid PT_LOAD bounds", index);
            return 0;
        }
        elf_map_segment *segment = &image->segments[image->segment_count++];
        segment->vaddr = (uint32_t)vaddr;
        segment->filesz = (uint32_t)filesz;
        segment->memsz = (uint32_t)memsz;
        segment->file_offset = offset;
        segment->flags = flags;
    }
    if (!image->segment_count || !image->dynamic_offset ||
        image->dynamic_size % 16u) {
        set_error(image, "missing PT_LOAD or PT_DYNAMIC", 0);
        return 0;
    }
    uint64_t dynamic_file = 0;
    if (!vaddr_to_offset(image, image->dynamic_offset, &dynamic_file)) {
        set_error(image, "PT_DYNAMIC outside PT_LOAD", 0);
        return 0;
    }
    if (dynamic_file > size || image->dynamic_size > size - dynamic_file) {
        set_error(image, "PT_DYNAMIC outside file", 0);
        return 0;
    }
    int dynamic_terminated = 0;
    for (uint64_t position = 0; position + 16u <= image->dynamic_size;
         position += 16u) {
        uint8_t raw_dyn[16];
        if (!read_bytes(image, dynamic_file + position, raw_dyn, sizeof(raw_dyn)))
            break;
        const uint64_t tag = load64(raw_dyn);
        const uint64_t value = load64(raw_dyn + 8);
        if (tag == DT_NULL) {
            dynamic_terminated = 1;
            break;
        }
        switch (tag) {
        case DT_NEEDED:
            if (image->needed_count >= ELF_MAP_MAX_NEEDED) {
                set_error(image, "too many DT_NEEDED entries", 0);
                return 0;
            }
            image->needed_off[image->needed_count++] = value;
            break;
        case DT_STRTAB: image->strtab_off = value; break;
        case DT_STRSZ: image->strsz = value; break;
        case DT_SYMTAB: image->symtab_off = value; break;
        case DT_HASH: image->hash_off = value; break;
        case DT_GNU_HASH: image->gnu_hash_off = value; break;
        case DT_RELA: image->rela_off = value; break;
        case DT_RELASZ: image->rela_size = value; break;
        case DT_JMPREL: image->jmprel_off = value; break;
        case DT_PLTRELSZ: image->jmprel_size = value; break;
        case DT_INIT: image->init_fn = value; break;
        case DT_FINI: image->fini_fn = value; break;
        case DT_INIT_ARRAY: image->init_array = value; break;
        case DT_INIT_ARRAYSZ: image->init_array_size = value; break;
        case DT_FINI_ARRAY: image->fini_array = value; break;
        case DT_FINI_ARRAYSZ: image->fini_array_size = value; break;
        case DT_PREINIT_ARRAY: image->preinit_array = value; break;
        case DT_PREINIT_ARRAYSZ: image->preinit_array_size = value; break;
        case DT_RELR: image->relr_off = value; break;
        case DT_RELRSZ: image->relr_size = value; break;
        default: break;
        }
    }
    if (!dynamic_terminated) {
        set_error(image, "missing DT_NULL terminator", 0);
        return 0;
    }
    if (image->relr_size) {
        set_error(image,
                  "DT_RELR unsupported; rebuild with pack-dyn-relocs=none=",
                  image->relr_size);
        return 0;
    }
    if (!image->symtab_off || !image->strtab_off) {
        set_error(image, "missing dynamic symbol or string table", 0);
        return 0;
    }
    if (image->hash_off) {
        uint64_t hash_file = 0;
        if (vaddr_to_offset(image, image->hash_off, &hash_file) &&
            hash_file + 8u <= size)
            image->sym_count = load32(image->file + hash_file + 4u);
    } else if (image->gnu_hash_off) {
        uint32_t count = 0;
        if (symbol_count_from_gnu_hash(image, &count)) image->sym_count = count;
    }
    if (!image->sym_count) {
        set_error(image, "cannot determine dynamic symbol count", 0);
        return 0;
    }
    return 1;
}

int elf_map_layout(elf_map_image *image) {
    if (!image->has_dynamic) {
        set_error(image, "layout called before parse", 0);
        return 0;
    }
    uint64_t end = 0;
    for (unsigned index = 0; index < image->segment_count; ++index) {
        const elf_map_segment *segment = &image->segments[index];
        const uint64_t segment_end = (uint64_t)segment->vaddr + segment->memsz;
        if (segment_end > end) end = segment_end;
    }
    const uint32_t size = page_align_up(end);
    if (!size) {
        set_error(image, "image too large", 0);
        return 0;
    }
    image->image_size = size;
    image->prot_map = (unsigned char *)calloc(size / ELF_MAP_PAGE, 1u);
    image->image = (uint8_t *)calloc(size, 1u);
    if (!image->prot_map || !image->image) {
        set_error(image, "out of memory for image buffer=", size);
        free(image->prot_map);
        free(image->image);
        image->prot_map = NULL;
        image->image = NULL;
        return 0;
    }
    for (unsigned index = 0; index < image->segment_count; ++index) {
        const elf_map_segment *segment = &image->segments[index];
        if (!segment->memsz) continue;
        if (segment->filesz)
            memcpy(image->image + segment->vaddr,
                   image->file + segment->file_offset, segment->filesz);
        const unsigned flags = protection_flags(segment->flags);
        const uint32_t first = page_align_down(segment->vaddr);
        const uint32_t last = page_align_up(
            (uint64_t)segment->vaddr + segment->memsz);
        for (uint32_t offset = first; offset < last; offset += ELF_MAP_PAGE)
            image->prot_map[offset / ELF_MAP_PAGE] |= (unsigned char)flags;
    }
    return 1;
}

static elf_map_rel_kind classify(uint32_t type) {
    switch (type) {
    case R_AARCH64_RELATIVE: return ELF_MAP_REL_RELATIVE;
    case R_AARCH64_ABS64: return ELF_MAP_REL_ABS64;
    case R_AARCH64_GLOB_DAT: return ELF_MAP_REL_GLOB_DAT;
    case R_AARCH64_JUMP_SLOT: return ELF_MAP_REL_JUMP_SLOT;
    case R_AARCH64_ABS32: return ELF_MAP_REL_ABS32;
    default: return ELF_MAP_REL_UNKNOWN;
    }
}

static int collect_table(elf_map_image *image, uint64_t file_offset,
                         uint64_t size) {
    if (!size) return 1;
    if (size % 24u) {
        set_error(image, "relocation table size is not a multiple of 24=", size);
        return 0;
    }
    for (uint64_t position = 0; position < size; position += 24u) {
        uint8_t raw[24];
        if (!read_bytes(image, file_offset + position, raw, sizeof(raw))) {
            set_error(image, "relocation entry outside file=",
                      file_offset + position);
            return 0;
        }
        map_rela rela;
        rela.r_offset = load64(raw);
        rela.r_info = load64(raw + 8);
        rela.r_addend = (int64_t)load64(raw + 16);
        const uint32_t type = (uint32_t)(rela.r_info & 0xffffffffu);
        if (type == 0u) continue;
        const elf_map_rel_kind kind = classify(type);
        if (kind == ELF_MAP_REL_UNKNOWN) {
            if (type == R_AARCH64_IRELATIVE ||
                (type >= R_AARCH64_TLS_FIRST && type <= R_AARCH64_TLS_LAST))
                set_error(image, "unsupported TLS/IRELATIVE relocation=", type);
            else
                set_error(image, "unsupported relocation type=", type);
            return 0;
        }
        if (!append_reloc(image, &rela, kind)) {
            set_error(image, "cannot allocate relocation list", 0);
            return 0;
        }
    }
    return 1;
}

static int table_file_offset(elf_map_image *image, uint64_t vaddr,
                             uint64_t size, uint64_t *offset) {
    if (!size) {
        *offset = 0;
        return 1;
    }
    if (!vaddr_to_offset(image, vaddr, offset)) {
        set_error(image, "relocation table outside PT_LOAD=", vaddr);
        return 0;
    }
    if (*offset > image->file_size || size > image->file_size - *offset) {
        set_error(image, "relocation table outside file=", vaddr);
        return 0;
    }
    return 1;
}

int elf_map_relocate(elf_map_image *image, uintptr_t base,
                     elf_map_resolve_fn resolve, void *context) {
    if (!image->image || !image->prot_map) {
        set_error(image, "relocate called before layout", 0);
        return 0;
    }
    uint64_t rela_offset = 0;
    uint64_t jmprel_offset = 0;
    if (!table_file_offset(image, image->rela_off, image->rela_size,
                           &rela_offset) ||
        !table_file_offset(image, image->jmprel_off, image->jmprel_size,
                           &jmprel_offset))
        return 0;
    image->reloc_count = 0;
    if (!collect_table(image, rela_offset, image->rela_size) ||
        !collect_table(image, jmprel_offset, image->jmprel_size))
        return 0;
    image->resolved_imports = 0;
    image->weak_imports = 0;
    image->relative_fixups = 0;
    for (size_t index = 0; index < image->reloc_count; ++index) {
        const elf_map_reloc *reloc = &image->relocs[index];
        const unsigned width = reloc->kind == ELF_MAP_REL_ABS32 ? 4u : 8u;
        if (reloc->address > image->image_size ||
            width > image->image_size - reloc->address) {
            set_error(image, "relocation outside image=", reloc->address);
            return 0;
        }
        uint64_t value = 0;
        switch (reloc->kind) {
        case ELF_MAP_REL_RELATIVE:
            value = (uint64_t)base + reloc->addend;
            ++image->relative_fixups;
            break;
        case ELF_MAP_REL_ABS64:
        case ELF_MAP_REL_GLOB_DAT:
        case ELF_MAP_REL_JUMP_SLOT:
        case ELF_MAP_REL_ABS32: {
            map_sym symbol;
            if (!read_symbol(image, reloc->symbol, &symbol)) {
                set_error(image, "relocation references invalid symbol=",
                          reloc->symbol);
                return 0;
            }
            if (reloc->symbol == 0u) {
                value = reloc->addend;
            } else if (symbol.st_shndx == SHN_UNDEF) {
                const char *name = elf_map_symbol_name(image, reloc->symbol);
                if (!name) name = "";
                if (!resolve) {
                    set_error(image, "no symbol resolver for import", 0);
                    return 0;
                }
                elf_map_symbol_value resolved;
                memset(&resolved, 0, sizeof(resolved));
                const int status = resolve(context, name, &resolved);
                if (status < 0) return 0;
                if (!status) {
                    if (((symbol.st_info >> 4) & 0xfu) == STB_WEAK) {
                        resolved.address = 0;
                        resolved.weak = 1;
                    } else {
                        set_text_error(image, "unresolved import: ", name);
                        return 0;
                    }
                }
                if (resolved.weak) ++image->weak_imports;
                else ++image->resolved_imports;
                value = (uint64_t)resolved.address + reloc->addend;
            } else if (symbol.st_shndx == 0xfff1u /* SHN_ABS */) {
                value = symbol.st_value + reloc->addend;
            } else {
                value = (uint64_t)base + symbol.st_value + reloc->addend;
            }
            if (reloc->kind == ELF_MAP_REL_ABS32) {
                if (value > 0xffffffffull) {
                    set_error(image, "ABS32 relocation overflows base=",
                              reloc->address);
                    return 0;
                }
                store32(image->image + reloc->address, (uint32_t)value);
                continue;
            }
            break;
        }
        default:
            set_error(image, "unclassified relocation=", reloc->type);
            return 0;
        }
        store64(image->image + reloc->address, value);
    }
    return 1;
}

void elf_map_free(elf_map_image *image) {
    if (!image) return;
    free(image->relocs);
    free(image->prot_map);
    free(image->image);
    memset(image, 0, sizeof(*image));
}

uint64_t elf_map_lookup_symbol(const elf_map_image *image, const char *name,
                               uint64_t *size_out) {
    uint64_t shoff, strtab_off = 0, strtab_size = 0;
    unsigned shentsize, shnum;
    if (size_out) *size_out = 0;
    if (!image || !image->file || image->file_size < 64u || !name) return 0;
    shoff = load64(image->file + 40);
    shentsize = load16(image->file + 58);
    shnum = load16(image->file + 60);
    if (!shoff || shentsize != 64u || !shnum || shnum > 4096u) return 0;
    if (shoff > image->file_size || (uint64_t)shnum * 64u > image->file_size - shoff)
        return 0;
    for (unsigned index = 0; index < shnum; ++index) {
        const uint8_t *section = image->file + shoff + (uint64_t)index * 64u;
        const uint32_t type = load32(section + 4);
        if (type == 8u /* SHT_NOBITS */) continue;
        const uint64_t offset = load64(section + 24);
        const uint64_t size = load64(section + 32);
        if (offset > image->file_size || size > image->file_size - offset)
            continue;
        if (type == 2u /* SHT_SYMTAB */) {
            const uint32_t link = load32(section + 40);
            if (link >= shnum) continue;
            const uint8_t *strings = image->file + shoff + (uint64_t)link * 64u;
            if (load32(strings + 4) != 3u /* SHT_STRTAB */) continue;
            strtab_off = load64(strings + 24);
            strtab_size = load64(strings + 32);
            if (strtab_off > image->file_size ||
                strtab_size > image->file_size - strtab_off)
                continue;
            const uint64_t entsize = load64(section + 56);
            if (entsize != 24u || size % entsize) continue;
            for (uint64_t position = 0; position < size;
                 position += entsize) {
                const uint8_t *symbol = image->file + offset + position;
                const uint32_t name_offset = load32(symbol);
                if (name_offset >= strtab_size) continue;
                if (load16(symbol + 6) == SHN_UNDEF) continue;
                const char *text = (const char *)
                    (image->file + strtab_off + name_offset);
                if (!memchr(text, '\0', (size_t)(strtab_size - name_offset)))
                    continue;
                if (strcmp(text, name) != 0) continue;
                if (size_out) *size_out = load64(symbol + 16);
                return load64(symbol + 8);
            }
        }
    }
    return 0;
}
