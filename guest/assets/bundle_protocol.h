#ifndef SO2_BUNDLE_PROTOCOL_H
#define SO2_BUNDLE_PROTOCOL_H
#include <stdint.h>
#ifndef SO2_BUNDLE_PORT
#define SO2_BUNDLE_PORT 4444
#endif
#define SO2_BUNDLE_MAGIC UINT32_C(0x41425531)
#define SO2_BUNDLE_MAX_BYTES (256u * 1024u * 1024u)
#define SO2_BUNDLE_NAME_BYTES 512
enum { SO2_BUNDLE_POLL = 0, SO2_BUNDLE_LOAD = 1, SO2_BUNDLE_CLEAR = 2,
       SO2_BUNDLE_FOG_SETTINGS = 3 };
enum { SO2_BUNDLE_WAITING = 0, SO2_BUNDLE_IDLE = 1, SO2_BUNDLE_LOADING = 2,
       SO2_BUNDLE_ACTIVE = 3, SO2_BUNDLE_ERROR = 4 };
/* Both supported platforms are little-endian. One request, one reply. */
#pragma pack(push, 1)
typedef struct {
    uint32_t magic, operation, sequence, size, follow_camera;
    char asset[SO2_BUNDLE_NAME_BYTES];
} so2_bundle_request;
typedef struct {
    uint32_t magic, sequence, state, loaded;
    char message[512];
} so2_bundle_reply;
#pragma pack(pop)
static inline int so2_bundle_request_valid(const so2_bundle_request *r) {
    if (r->magic != SO2_BUNDLE_MAGIC || r->follow_camera > 1) return 0;
#ifdef SO2_FOG_RUNTIME
    if (r->operation > SO2_BUNDLE_FOG_SETTINGS) return 0;
    if (r->operation == SO2_BUNDLE_FOG_SETTINGS) {
        if (r->size || r->follow_camera || !r->asset[0]) return 0;
        for (unsigned i = 0; i < sizeof(r->asset); ++i)
            if (!r->asset[i]) return 1;
        return 0;
    }
#else
    if (r->operation > SO2_BUNDLE_CLEAR) return 0;
#endif
    if (r->operation != SO2_BUNDLE_LOAD) return r->size == 0;
    if (r->size < 32 || r->size > SO2_BUNDLE_MAX_BYTES || !r->asset[0]) return 0;
    for (unsigned i = 0; i < sizeof(r->asset); ++i) if (!r->asset[i]) return 1;
    return 0;
}
#endif
