/* Unity main-thread dispatcher for this checked ARM64 build. The original
 * ExecuteTasks wrapper is forwarded through its existing managed methods,
 * so no anonymous executable trampoline is required by NativeBridge. */
#define _GNU_SOURCE
#include "bundle_runtime.h"
#include "fog_runtime.h"
#include "sky_runtime.h"
#include "bundle_profile.h"
#include "bundle_entry_profile.h"
#include "../feedback/feedback_runtime.h"
#include "../visibility/visibility_runtime.h"
#include "../damage/damage_runtime.h"
#include "../world/world_runtime.h"
#include "../grenade/grenade_runtime.h"
#include "../chams/chams_runtime.h"
#include "../skin/skin_runtime.h"
#include "../knife/knife_runtime.h"
#include <jni.h>
#include <stdint.h>
#include <string.h>
#include <stdatomic.h>
#include <time.h>
#include <sys/mman.h>
#include <unistd.h>

#ifndef SO2_DISABLE_SKIN_CHANGER
#define SO2_DISABLE_SKIN_CHANGER 0
#endif

void so2_model_game_tick(void);
void so2_model_start(void);
void so2_model_set_unity_base(uintptr_t address);

#define ASSET_CHALLENGE UINT64_C(0x4153534554494D50)
static uintptr_t unity_base;
static _Atomic uint32_t calls;
static _Atomic int installed;
static _Atomic int stopping;
static _Atomic unsigned inflight;

static void so2_asset_execute_tasks(const void *method) {
    atomic_fetch_add_explicit(&inflight, 1, memory_order_acq_rel);
    (void)method;
    uintptr_t address = unity_base;
    if (!address) {
        atomic_fetch_sub_explicit(&inflight, 1, memory_order_acq_rel);
        return;
    }
    /* Exact managed wrapper semantics from the 88 checked original bytes:
     * context = SynchronizationContext.Current as UnitySynchronizationContext;
     * context?.Exec(); */
    void *context = ((void *(*)(const void *))(address + AB_sync_current))(NULL);
    void *expected = *(void **)(address + SO2_ASSET_SYNC_SLOT_RVA);
    if (context && *(void **)context == expected)
        ((void (*)(void *, const void *))(address + AB_sync_exec))(context, NULL);
    atomic_fetch_add_explicit(&calls, 1, memory_order_relaxed);
    if (!atomic_load_explicit(&stopping, memory_order_acquire)) {
        so2_bundles_game_tick();
        so2_model_game_tick();
        so2_fog_game_tick();
        so2_sky_game_tick();
        so2_feedback_game_tick();
        so2_visibility_game_tick();
        so2_damage_game_tick();
#if !SO2_DISABLE_SKIN_CHANGER
        so2_skin_game_tick();
#endif
        so2_knife_game_tick();
        so2_world_game_tick();
        so2_grenade_game_tick();
        so2_chams_game_tick();
    }
    atomic_fetch_sub_explicit(&inflight, 1, memory_order_acq_rel);
}

/* Call before changing any bytes so a failed combined installation leaves
 * the game's Unity wrapper untouched. */
int so2_asset_preflight(uintptr_t target) {
    if (target < SO2_ASSET_TICK_RVA ||
        memcmp((void *)target, so2_asset_entry_signature,
               sizeof(so2_asset_entry_signature))) return 0;
    uintptr_t candidate = target - SO2_ASSET_TICK_RVA;
    uintptr_t klass = *(uintptr_t *)(candidate + SO2_ASSET_SYNC_SLOT_RVA);
    if (klass < 65536 || klass >= UINT64_C(0x0001000000000000) ||
        (klass & 7)) return 0;
    long page = sysconf(_SC_PAGESIZE);
    return page > 0 && !(page & (page - 1));
}

/* Used only for rollback when another hook in the combined helper fails. */
int so2_asset_uninstall(void) {
    if (!atomic_load_explicit(&installed, memory_order_acquire)) return 1;
    atomic_store_explicit(&stopping, 1, memory_order_release);
    struct timespec pause = {0, 1000000};
    for (unsigned attempt = 0;
         attempt < 1000 && atomic_load_explicit(&inflight, memory_order_acquire);
         ++attempt) nanosleep(&pause, NULL);
    if (atomic_load_explicit(&inflight, memory_order_acquire)) return 0;
#if !SO2_DISABLE_SKIN_CHANGER
    if (!so2_skin_uninstall()) return 0;
#endif
    uintptr_t target = unity_base + SO2_ASSET_TICK_RVA;
    long page = sysconf(_SC_PAGESIZE);
    if (!unity_base || page <= 0 || (page & (page - 1))) return 0;
    uintptr_t begin = target & ~((uintptr_t)page - 1);
    uintptr_t end = (target + 16 + (uintptr_t)page - 1) & ~((uintptr_t)page - 1);
    if (mprotect((void *)begin, end - begin, PROT_READ | PROT_WRITE | PROT_EXEC))
        return 0;
    memcpy((void *)target, so2_asset_entry_signature, sizeof(so2_asset_entry_signature));
    __builtin___clear_cache((char *)target, (char *)target + 16);
    if (mprotect((void *)begin, end - begin, PROT_READ | PROT_EXEC)) return 0;
    atomic_store_explicit(&installed, 0, memory_order_release);
    unity_base = 0;
    return 1;
}

JNIEXPORT jlong JNICALL Java_com_codex_assets_Bridge_installAt(
    JNIEnv *env, jclass receiver, jlong challenge, jlong target_address) {
    (void)env; (void)receiver;
    if ((uint64_t)challenge != ASSET_CHALLENGE || target_address <= 0) return -1;
    if (atomic_load(&installed)) return atomic_load(&calls);
    uintptr_t target = (uintptr_t)target_address;
    if (!so2_asset_preflight(target)) return -2;
    uintptr_t candidate = target - SO2_ASSET_TICK_RVA;
    long page = sysconf(_SC_PAGESIZE);
    uintptr_t begin = target & ~((uintptr_t)page - 1);
    uintptr_t end = (target + 16 + (uintptr_t)page - 1) & ~((uintptr_t)page - 1);
    if (mprotect((void *)begin, end - begin, PROT_READ | PROT_WRITE | PROT_EXEC)) return -5;
    unity_base = candidate;
    atomic_store_explicit(&stopping, 0, memory_order_release);
    so2_bundles_set_unity_base(candidate);
    so2_model_set_unity_base(candidate);
    so2_fog_set_unity_base(candidate);
    so2_sky_set_unity_base(candidate);
    so2_feedback_set_unity_base(candidate);
    so2_visibility_set_unity_base(candidate);
    so2_damage_set_unity_base(candidate);
#if !SO2_DISABLE_SKIN_CHANGER
    so2_skin_set_unity_base(candidate);
#endif
    so2_knife_set_unity_base(candidate);
    so2_world_set_unity_base(candidate);
    so2_grenade_set_unity_base(candidate);
    so2_chams_set_unity_base(candidate);
    uint32_t patch[4] = {0x58000050u, 0xd61f0200u, 0, 0};
    uintptr_t destination = (uintptr_t)&so2_asset_execute_tasks;
    memcpy((char *)patch + 8, &destination, 8);
    memcpy((void *)target, patch, sizeof(patch));
    __builtin___clear_cache((char *)target, (char *)target + 16);
    if (mprotect((void *)begin, end - begin, PROT_READ | PROT_EXEC)) {
        memcpy((void *)target, so2_asset_entry_signature, 16);
        __builtin___clear_cache((char *)target, (char *)target + 16);
        return -6;
    }
    atomic_store(&installed, 1);
    so2_bundles_start();
    so2_model_start();
    so2_fog_start();
    so2_sky_start();
    so2_visibility_start();
    so2_damage_start();
#if !SO2_DISABLE_SKIN_CHANGER
    so2_skin_start();
#endif
    so2_knife_start();
    so2_world_start();
    so2_grenade_start();
    so2_chams_start();
    return atomic_load(&calls);
}
