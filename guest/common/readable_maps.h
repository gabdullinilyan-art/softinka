#ifndef SO2_READABLE_MAPS_H
#define SO2_READABLE_MAPS_H

#include "memory_ranges.h"

/* Refresh only from an existing socket worker. It performs filesystem I/O;
 * the Unity thread only borrows a completed, immutable snapshot with trylock. */
void so2_readable_maps_refresh(void);
const so2_memory_ranges *so2_readable_maps_acquire(void);
void so2_readable_maps_release(void);

#endif
