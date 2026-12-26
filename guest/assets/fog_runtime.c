/* Independent Unity importer for the fog prefab. Rain and local model keep
 * their own queues, GC roots and bridge ports. */
#define SO2_BUNDLE_PORT 4448
#define SO2_FOG_RUNTIME 1
#define so2_bundles_game_tick so2_fog_game_tick
#define so2_bundles_start so2_fog_start
#define so2_bundles_set_unity_base so2_fog_set_unity_base
#include "bundle_runtime.c"
