/* A second, independent importer instance.  It listens on 4445, keeps its
 * own Unity handles, and never replaces the rain prefab on port 4444. */
#define SO2_BUNDLE_PORT 4445
#define SO2_MODEL_RUNTIME 1
#define so2_bundles_game_tick so2_model_game_tick
#define so2_bundles_start so2_model_start
#define so2_bundles_set_unity_base so2_model_set_unity_base
#include "bundle_runtime.c"
#include "../common/memory_ranges.h"

uint32_t so2_model_local_owner(void) {
    const uint64_t updated = atomic_load(&model_actor_updated);
    const uint64_t now = milliseconds();
    const unsigned owner = atomic_load(&model_owner);
    if (!updated || now < updated || now - updated > 1000 ||
        !atomic_load(&model_actor) || owner < 1 || owner > 63) return 0;
    return owner;
}

/* Borrow only the recently verified local actor. Callers must not retain this
 * pointer across frames or use it as a fallback for an unverified player. */
static uintptr_t model_local_actor_checked(const so2_memory_ranges *ranges) {
    const uint64_t updated = atomic_load(&model_actor_updated);
    const uint64_t now = milliseconds();
    if (!updated || now < updated || now - updated > 1000) return 0;
    const uintptr_t actor = atomic_load(&model_actor);
    const unsigned owner = atomic_load(&model_owner);
    const unsigned instance = atomic_load(&model_instance);
    if (!actor || owner < 1 || owner > 63 || instance < 1 ||
        instance > 65535 ||
        !(ranges ? so2_memory_ranges_contains(ranges, actor, 0x78)
                 : model_readable(actor, 0x78))) return 0;
    const unsigned char *bytes = (const unsigned char *)actor;
    uint16_t actual_instance = 0;
    memcpy(&actual_instance, bytes + 0x16, sizeof(actual_instance));
    if (bytes[0x14] != owner || bytes[0x15] != 1 ||
        actual_instance != instance) return 0;
    uintptr_t stats = 0;
    memcpy(&stats, bytes + 0x70, sizeof(stats));
    if (!(ranges ? so2_memory_ranges_contains(ranges, stats, 0x12)
                 : model_readable(stats, 0x12))) return 0;
    uint16_t hp = 0;
    memcpy(&hp, (const void *)(stats + 0x10), sizeof(hp));
    return hp ? actor : 0;
}

uintptr_t so2_model_local_actor(void) {
    return model_local_actor_checked(NULL);
}

/* The Physics query already holds this immutable snapshot. Reusing it avoids
 * refreshing the model importer's separate /proc/maps cache on UnityMain. */
uintptr_t so2_model_local_actor_in_ranges(const so2_memory_ranges *ranges) {
    return ranges ? model_local_actor_checked(ranges) : 0;
}
