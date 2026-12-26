#ifndef SO2_GLOVE_PROTOCOL_H
#define SO2_GLOVE_PROTOCOL_H

#include <stdint.h>

#ifndef SO2_GLOVE_PORT
#define SO2_GLOVE_PORT 4452
#endif
#define SO2_GLOVE_MAGIC UINT32_C(0x31564C47)
#define SO2_GLOVE_VERSION UINT16_C(1)
#define SO2_GLOVE_UNSET INT32_C(-1)

#pragma pack(push, 1)
typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t guest_pid;
    uint32_t sequence;
    uint8_t enabled;
    uint8_t reserved[3];
    int32_t glove_id;
} so2_glove_config;
#pragma pack(pop)

#ifdef __cplusplus
static_assert(sizeof(so2_glove_config) == 24, "glove wire size changed");
#else
_Static_assert(sizeof(so2_glove_config) == 24, "glove wire size changed");
#endif

#endif
