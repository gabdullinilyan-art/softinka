#ifndef SO2_FEEDBACK_RUNTIME_H
#define SO2_FEEDBACK_RUNTIME_H

#include <stdint.h>
#include "feedback_protocol.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The hook thread only enqueues packets. Unity API calls happen on the
 * already installed Unity main-thread dispatcher. */
void so2_feedback_submit(const so2_feedback_packet *packet);
void so2_feedback_set_unity_base(uintptr_t address);
void so2_feedback_game_tick(void);

#ifdef __cplusplus
}
#endif

#endif
