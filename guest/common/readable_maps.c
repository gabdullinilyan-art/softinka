#define _GNU_SOURCE
#include "readable_maps.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define MAP_REFRESH_MS UINT64_C(500)
#define MAP_MAX_AGE_MS UINT64_C(2000)
static pthread_mutex_t g_refresh_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_snapshot_lock = PTHREAD_MUTEX_INITIALIZER;
static _Atomic uint64_t g_last_attempt;
static so2_memory_ranges g_snapshot;
static so2_memory_ranges g_scratch; /* Single refresher, never Unity's stack. */

static uint64_t maps_milliseconds(void) {
    struct timespec stamp;
    if (clock_gettime(CLOCK_MONOTONIC, &stamp)) return 0;
    return (uint64_t)stamp.tv_sec * 1000u + (uint64_t)stamp.tv_nsec / 1000000u;
}

void so2_readable_maps_refresh(void) {
    const uint64_t now = maps_milliseconds();
    const uint64_t last = atomic_load_explicit(&g_last_attempt, memory_order_relaxed);
    if (!now || (last && now >= last && now - last < MAP_REFRESH_MS) ||
        pthread_mutex_trylock(&g_refresh_lock)) return;
    const uint64_t locked_last = atomic_load_explicit(&g_last_attempt, memory_order_relaxed);
    if (locked_last && now >= locked_last && now - locked_last < MAP_REFRESH_MS) {
        pthread_mutex_unlock(&g_refresh_lock);
        return;
    }
    atomic_store_explicit(&g_last_attempt, now, memory_order_relaxed);
    memset(&g_scratch, 0, sizeof(g_scratch));
    FILE *maps = fopen("/proc/self/maps", "re");
    if (maps) {
        char *line = NULL, permissions[5];
        size_t capacity = 0;
        unsigned long long begin, end;
        g_scratch.valid = 1;
        while (getline(&line, &capacity, maps) >= 0) {
            if (sscanf(line, "%llx-%llx %4s", &begin, &end, permissions) != 3 ||
                begin >= end) { g_scratch.valid = 0; break; }
            if (permissions[0] == 'r' &&
                !so2_memory_ranges_add(&g_scratch, (uintptr_t)begin,
                                      (uintptr_t)end)) break;
        }
        free(line);
        if (ferror(maps) || !g_scratch.count) g_scratch.valid = 0;
        fclose(maps);
    }
    g_scratch.collected_ms = maps_milliseconds();
    pthread_mutex_lock(&g_snapshot_lock); /* Background worker only. */
    memcpy(&g_snapshot, &g_scratch, sizeof(g_snapshot));
    pthread_mutex_unlock(&g_snapshot_lock);
    pthread_mutex_unlock(&g_refresh_lock);
}

const so2_memory_ranges *so2_readable_maps_acquire(void) {
    if (pthread_mutex_trylock(&g_snapshot_lock)) return NULL;
    const uint64_t now = maps_milliseconds();
    if (!g_snapshot.valid || !g_snapshot.collected_ms ||
        now < g_snapshot.collected_ms ||
        now - g_snapshot.collected_ms > MAP_MAX_AGE_MS) {
        pthread_mutex_unlock(&g_snapshot_lock);
        return NULL;
    }
    return &g_snapshot;
}

void so2_readable_maps_release(void) {
    pthread_mutex_unlock(&g_snapshot_lock);
}
