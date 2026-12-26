/* Independent material importer; never replaces rain, model or fog. */
#define SO2_BUNDLE_PORT 4449
#define SO2_SKY_RUNTIME 1
#define so2_bundles_game_tick so2_sky_game_tick
#define so2_bundles_start so2_sky_start
#define so2_bundles_set_unity_base so2_sky_set_unity_base
#include "bundle_runtime.c"
