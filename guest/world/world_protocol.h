#ifndef SO2_WORLD_PROTOCOL_H
#define SO2_WORLD_PROTOCOL_H
#include <stdint.h>

#define SO2_WORLD_MAGIC UINT32_C(0x574F5231)
#define SO2_WORLD_PORT 4454

#pragma pack(push, 1)
typedef struct {
    uint32_t magic, sequence, enabled;
    float sky, equator, ground, sun, reflection;
    float tint[3];
} so2_world_request;
typedef struct {
    uint32_t magic, sequence, ready, applied;
    uint32_t scene;
    char message[96];
} so2_world_reply;
#pragma pack(pop)

#endif
