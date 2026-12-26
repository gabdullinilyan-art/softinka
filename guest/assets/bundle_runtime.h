#ifndef SO2_BUNDLE_RUNTIME_H
#define SO2_BUNDLE_RUNTIME_H
#include <stdint.h>
/* Called from the existing guest callback, never from the Windows renderer. */
void so2_bundles_game_tick(void);
void so2_bundles_start(void);
void so2_bundles_set_unity_base(uintptr_t address);
#endif
