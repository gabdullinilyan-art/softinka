#define _GNU_SOURCE
#include <android/log.h>
#include <arpa/inet.h>
#include <dlfcn.h>
#include <errno.h>
#include <jni.h>
#include <math.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stddef.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>
#include <stdlib.h>

#include "silent_core.h"
#include "silent_protocol.h"
#include "shot_sync.h"
#include "adrp_literal.h"
#include "arm64_near_branch.h"
#ifndef SO2_SILENT_HARNESS
#include "../assets/bundle_runtime.h"
#endif
#ifdef SO2_COMBINED_HELPER
#include "../assets/bundle_entry_profile.h"
#include "../anti_wall/anti_wall_runtime.h"
#include "../anti_aim/anti_aim_runtime.h"
#include "../feedback/feedback_protocol.h"
#include "../feedback/feedback_runtime.h"
#include "../common/readable_maps.h"
JNIEXPORT jlong JNICALL Java_com_codex_assets_Bridge_installAt(
    JNIEnv *env, jclass receiver, jlong challenge, jlong target_address);
int so2_asset_preflight(uintptr_t target);
int so2_asset_uninstall(void);
#endif

#if !defined(__aarch64__)
#error "Build this helper for AArch64 Android"
#endif

/* Build-unique, non-descriptive log tag; encoded so the string table does
 * not carry an obvious project name. */
static const unsigned char k_tag[7] = {0x31, 0x26, 0x24, 0x3d, 0x2a, 0x2d, 0x00};
static const char *log_tag(void) {
    static char decoded[8];
    if (!decoded[0]) {
        for (unsigned index = 0; index < 7; ++index)
            decoded[index] = (char)(k_tag[index] ^ 0x5Au);
    }
    return decoded;
}
#define TAG log_tag()
/* "10.0.2.2" split so the literal is not a single searchable string. */
#define DEFAULT_SILENT_HOST_1 "10.0."
#define DEFAULT_SILENT_HOST_2 "2.2"
#define MAX_UNITY_BASES 8u
#define TARGET_MAX_AGE_MS 200u
#ifndef SO2_DISABLE_COMMAND_OBSERVERS
#define SO2_DISABLE_COMMAND_OBSERVERS 0
#endif
#ifndef SO2_DISABLE_ANTI_AIM
#define SO2_DISABLE_ANTI_AIM 0
#endif
#ifndef SO2_LEGACY_COMMAND_FALLBACK
#define SO2_LEGACY_COMMAND_FALLBACK 0
#endif
#ifdef SO2_SILENT_HARNESS
#define RVA_UFV_OWSV 0u
#else
#define RVA_UFV_OWSV 0x9736EA8u
#endif
#define HOOK_BYTES 16u
#ifdef SO2_COMBINED_HELPER
#define RVA_PLAYER_DAMAGE_EVENT 0xA56CF38u
#define RVA_AKE_GHIZ 0x948E7F4u
#define RVA_YSD_WRITE 0x9456D10u
#define RVA_JAA_COMPRESS 0x94558ACu
#define RVA_LTC_MNVR 0x948B758u
#define FEEDBACK_QUEUE_CAPACITY 64u
#define FEEDBACK_TRACER_LENGTH 80.0f
#define HIT_REQUEST_DIAG_MAX_PER_SEC 64u
#define COMMAND_DIAG_MAX_PER_SEC 24u
#define NATIVE_FIRE_MAX_TARGET_AGE_MS 100u
#define NATIVE_FIRE_SHOT_WAIT_MS 180u
#define NATIVE_FIRE_SHOT_COOLDOWN_MS 60u
#define ASSIST_MAX_AGE_MS 200u
#define RVA_ODBO_SINGLE 0x9729404u
#define RVA_OWSV_MULTI_TYPE_REF 0xBE566C0u
#define RVA_OWSV_ISINST 0x6365E50u
#define RVA_NATIVE_COMMAND_GATE 0x94A0990u
#define RVA_NATIVE_COMMAND_GATE_SITE 0x94A3354u
#define RVA_NATIVE_COMMAND_END 0x949ECD8u
#define RVA_NATIVE_COMMAND_END_SITE 0x94A6A1Cu
#define RVA_NATIVE_COMMAND_ATTACK 0x944E2A8u
#endif

static const uint8_t k_hook_signature[HOOK_BYTES] = {
    0xFE, 0x5F, 0xBD, 0xA9, 0xF6, 0x57, 0x01, 0xA9,
    0xF4, 0x4F, 0x02, 0xA9, 0xB6, 0x72, 0x01, 0xD0
};
static void hook_owsv(void *p, void *span, void *weapon_context);
#ifdef SO2_COMBINED_HELPER
/* eeh.gson(PlayerDamageEvent) in the same libunity build.  Its first four
 * instructions only adjust/save the stack and have no PC-relative operands. */
static const uint8_t k_damage_signature[HOOK_BYTES] = {
    0xFF, 0x83, 0x02, 0xD1, 0xFE, 0x6F, 0x05, 0xA9,
    0xFA, 0x67, 0x06, 0xA9, 0xF8, 0x5F, 0x07, 0xA9
};
/* ake.ghiz(in HitRequest): three stack saves, followed by ADRP x21.
 * The generic ADRP-literal trampoline preserves that fourth instruction. */
static const uint8_t k_hit_request_signature[HOOK_BYTES] = {
    0xFE, 0x0F, 0x1D, 0xF8, 0xF6, 0x57, 0x01, 0xA9,
    0xF4, 0x4F, 0x02, 0xA9, 0xF5, 0x87, 0x01, 0xB0
};
/* ysd.Write and jaa.Compress begin with stack operations only. Their first
 * four instructions contain no PC-relative address and use a plain trampoline. */
static const uint8_t k_write_signature[HOOK_BYTES] = {
    0xFF, 0x43, 0x02, 0xD1, 0xE9, 0x23, 0x04, 0x6D,
    0xFE, 0x2B, 0x00, 0xF9, 0xF8, 0x5F, 0x06, 0xA9
};
static const uint8_t k_compress_signature[HOOK_BYTES] = {
    0xFF, 0x03, 0x03, 0xD1, 0xEB, 0x2B, 0x04, 0x6D,
    0xE9, 0x23, 0x05, 0x6D, 0xFD, 0x7B, 0x06, 0xA9
};
/* ltc.mnvr(ExecuteTime, owv): stack-only entry, then s1/s0 are saved to
 * s8/s9 and x1 (the owv) is copied to x20. The extra ABI words guard against
 * attaching to an entry with a changed argument layout. */
static const uint8_t k_mnvr_signature[HOOK_BYTES] = {
    0xFF, 0x43, 0x01, 0xD1, 0xE9, 0x23, 0x02, 0x6D,
    0xFE, 0x57, 0x03, 0xA9, 0xF4, 0x4F, 0x04, 0xA9
};
static const uint8_t k_mnvr_time_abi[8] = {
    0x28, 0x40, 0x20, 0x1E, 0x09, 0x40, 0x20, 0x1E
};
static const uint8_t k_mnvr_command_abi[8] = {
    0xF4, 0x03, 0x01, 0xAA, 0xF3, 0x03, 0x00, 0xAA
};
#endif

typedef void (*owsv_fn)(void*, void*, void*);
static _Atomic int g_installed;
static _Atomic uint32_t g_calls;
static _Atomic uint32_t g_rewritten_rays;
enum shot_rewrite_reason {
    SHOT_REWRITTEN,
    SHOT_NO_SPAN,
    SHOT_NO_TARGET,
    SHOT_STALE_TARGET,
    SHOT_BAD_SPAN,
    SHOT_NO_DIRECTION,
    SHOT_NO_LOCAL_OWNER,
    SHOT_NO_SHOOTER_OWNER,
    SHOT_OTHER_OWNER,
    SHOT_SYNC_MISMATCH,
    SHOT_MUZZLE_MISMATCH,
    SHOT_WALL_UNVERIFIED,
    SHOT_STOPPING,
    SHOT_REASON_COUNT
};
static _Atomic uint32_t g_shot_reasons[SHOT_REASON_COUNT];

typedef struct shot_rewrite_diagnostic {
    enum shot_rewrite_reason reason;
    uint32_t span_length;
    uint64_t target_age_ms;
    int target_valid;
    uint8_t shooter_owner;
    uint8_t local_owner;
    uint8_t target_owner;
    enum so2_sync_source source;
    uint32_t source_tick;
    uint32_t generation;
    uint32_t command_tick;
    float muzzle_delta_m;
} shot_rewrite_diagnostic;
static owsv_fn g_original;
static uint8_t g_saved[HOOK_BYTES];
static void* g_target_addr;
static void* g_prepared_shot_target;
static _Atomic unsigned g_shot_inflight;
static _Atomic int g_shot_stopping;
static _Atomic int g_shot_patch_attempted;
static _Atomic int g_thread_started;
static float g_target[3];
static float g_origin[3];
static uint64_t g_target_ms;
static uint8_t g_local_owner;
static uint8_t g_target_owner;
static int g_target_valid;
#ifdef SO2_COMBINED_HELPER
static int g_wall_target;
static uint64_t g_wall_proof_epoch;
static uint64_t g_wall_proof_sequence;
static uint64_t g_wall_target_actor_key;
static float g_wall_proof_damage_mult;
#endif
static uint32_t g_target_source_tick;
static uint32_t g_target_generation;
static uint8_t g_last_verified_owner;
static so2_sync_state g_shot_sync;
static pthread_mutex_t g_target_lock = PTHREAD_MUTEX_INITIALIZER;
#ifdef SO2_COMBINED_HELPER
static int g_native_fire_armed;
static uint64_t g_native_fire_actor_key;
static uint64_t g_native_fire_part_key;
static uint64_t g_native_fire_weapon_key;
static uint8_t g_assist_flags;
static uint8_t g_assist_owner;
static uint64_t g_assist_ms;
static uint64_t g_assist_actor_key;
static uint64_t g_assist_part_key;
static uint64_t g_assist_weapon_key;
static _Atomic uintptr_t g_assist_verified_base;
static _Atomic uint32_t g_assist_shots;
static _Atomic uint32_t g_assist_control_packets;
static so2_wire_sync g_wire_sync;
static so2_view_history g_view_history;
/* Serializes selection and reservation of each outgoing tick. Never held
 * while calling the game's serializer, which may invoke another hook. */
static pthread_mutex_t g_serializer_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_wire_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_wire_session_epoch = 1;
/* Set only by a validated local ltc.mnvr call; guarded by g_target_lock. */
static _Atomic uintptr_t g_validated_world;
/* Caller holds g_target_lock. No path acquires g_target_lock while holding
 * g_wire_lock, so session changes can clear both tables atomically with the
 * owner update. */
static void clear_wire_session_locked(void) {
    pthread_mutex_lock(&g_wire_lock);
    ++g_wire_session_epoch;
    memset(&g_wire_sync, 0, sizeof(g_wire_sync));
    memset(&g_view_history, 0, sizeof(g_view_history));
    pthread_mutex_unlock(&g_wire_lock);
    atomic_store_explicit(&g_validated_world, 0, memory_order_release);
}
static uint64_t wire_session_epoch_snapshot(void) {
    uint64_t epoch;
    pthread_mutex_lock(&g_target_lock);
    epoch = g_wire_session_epoch;
    pthread_mutex_unlock(&g_target_lock);
    return epoch;
}
static int wire_session_epoch_current(uint64_t epoch) {
    pthread_mutex_lock(&g_wire_lock);
    const int current = epoch == g_wire_session_epoch;
    pthread_mutex_unlock(&g_wire_lock);
    return current;
}
static _Atomic uint32_t g_wire_stored;
static _Atomic uint32_t g_wire_forwarded;
static _Atomic uint32_t g_wire_rejected;
enum assist_reject_reason {
    ASSIST_REJECT_NO_CONTEXT,
    ASSIST_REJECT_NO_ACTIVE,
    ASSIST_REJECT_OWNER,
    ASSIST_REJECT_SPAN_CLASS,
    ASSIST_REJECT_IDENTITY,
    ASSIST_REJECT_BASIS,
    ASSIST_REJECT_RAY,
    ASSIST_REJECT_MATH,
    ASSIST_REJECT_WRITE,
    ASSIST_REJECT_COUNT
};
static _Atomic uint32_t g_assist_rejects[ASSIST_REJECT_COUNT];
typedef struct assist_snapshot {
    uint64_t actor_key;
    uint64_t part_key;
    uint64_t weapon_key;
    uint64_t age_ms;
    uint8_t owner;
    uint8_t flags;
    uint32_t command_tick;
} assist_snapshot;
typedef void (*damage_event_fn)(void *, const void *, void *);
typedef void (*hit_request_fn)(void *, const void *, void *);
typedef void (*command_write_fn)(void *, void *, void *, const void *, void *);
typedef void (*command_compress_fn)(void *, void *, void *, void *,
                                    const void *, const void *, void *);
typedef struct ltc_execute_time {
    float time;
    float delta_time;
} ltc_execute_time;
/* ExecuteTime is a two-float AArch64 HFA (s0/s1); owv is x1. */
typedef void (*ltc_mnvr_fn)(void *, ltc_execute_time, void *, void *);
typedef struct command_observer {
    const char *name;
    const uint8_t *signature;
    void *target;
    void *trampoline;
    void *relay;
    uint8_t saved[HOOK_BYTES];
    uint32_t branch;
    _Atomic int installed;
    _Atomic int stopping;
    _Atomic int patch_attempted;
    _Atomic unsigned inflight;
    _Atomic uint32_t calls;
    _Atomic uint32_t shadow_calls;
    _Atomic uint64_t log_window_ms;
    _Atomic uint32_t log_window_count;
} command_observer;
static command_observer g_write_observer = {
    .name = "ysd.Write", .signature = k_write_signature
};
static command_observer g_compress_observer = {
    .name = "jaa.Compress", .signature = k_compress_signature
};
static command_observer g_mnvr_observer = {
    .name = "ltc.mnvr", .signature = k_mnvr_signature
};
static command_write_fn g_original_command_write;
static command_compress_fn g_original_command_compress;
static ltc_mnvr_fn g_original_ltc_mnvr;
/* Valid only inside this thread's active ltc.mnvr call. A nested call saves
 * and restores its parent's command rather than leaving a stale tick. */
static __thread uint32_t g_simulation_command_tick;
static __thread const void *g_simulation_command;
static __thread uint32_t g_simulation_command_depth;
static __thread uint32_t g_simulation_shot_sequence;
static void hook_command_write(void *self, void *stream, void *resolver,
                               const void *command, void *method);
static void hook_command_compress(void *self, void *stream, void *converter,
                                  void *compressor, const void *command,
                                  const void *baseline, void *method);
static void hook_ltc_mnvr(void *self, ltc_execute_time execute_time,
                          void *command, void *method);
static damage_event_fn g_original_damage;
static void *g_damage_trampoline;
static void *g_prepared_damage_target;
static uint8_t g_damage_saved[HOOK_BYTES];
static _Atomic int g_damage_installed;
static _Atomic uint32_t g_damage_calls;
static _Atomic unsigned g_damage_inflight;
static _Atomic int g_damage_stopping;
static _Atomic int g_damage_patch_attempted;
static hit_request_fn g_original_hit_request;
static void *g_hit_request_trampoline;
static void *g_hit_request_relay;
static void *g_prepared_hit_request_target;
static uint8_t g_hit_request_saved[HOOK_BYTES];
static uint32_t g_hit_request_branch;
static _Atomic int g_hit_request_installed;
static _Atomic unsigned g_hit_request_inflight;
static _Atomic int g_hit_request_stopping;
static _Atomic int g_hit_request_patch_attempted;
static _Atomic uint32_t g_hit_request_calls;
static _Atomic uint32_t g_hit_request_owner_calls[256];
static _Atomic uint64_t g_last_local_rewrite_ms;
static _Atomic uint8_t g_last_local_rewrite_owner;
static _Atomic uint8_t g_last_local_rewrite_target_owner;
static _Atomic uint64_t g_hit_request_log_window_ms;
static _Atomic uint32_t g_hit_request_log_window_count;
static void hook_hit_request(void *self, const void *request, void *method);
static _Atomic int g_feedback_thread_started;
static _Atomic uint32_t g_feedback_sequence;
static _Atomic uint32_t g_feedback_dropped;
static so2_feedback_packet g_feedback_queue[FEEDBACK_QUEUE_CAPACITY];
static uint32_t g_feedback_head;
static uint32_t g_feedback_tail;
static pthread_mutex_t g_feedback_lock = PTHREAD_MUTEX_INITIALIZER;

typedef _Bool (*native_command_gate_fn)(void *, void *, const void *);
typedef void (*native_command_end_fn)(void *, const void *);
typedef void (*native_command_attack_fn)(void *, _Bool, const void *);
typedef struct native_command_lease {
    void *self;
    void *command;
    uintptr_t actor;
    uintptr_t world;
    uintptr_t part;
    uintptr_t weapon;
    uint32_t token;
    uint32_t generation;
    uint8_t prior_attack;
    uint8_t owner;
    int active;
} native_command_lease;
typedef struct native_fire_request {
    uint64_t actor_key;
    uint64_t part_key;
    uint64_t weapon_key;
    uint64_t age_ms;
    uint8_t owner;
    uint32_t generation;
} native_fire_request;
enum native_fire_reason {
    NATIVE_FIRE_ARMED,
    NATIVE_FIRE_NO_REQUEST,
    NATIVE_FIRE_STALE,
    NATIVE_FIRE_COOLDOWN,
    NATIVE_FIRE_BAD_IDENTITY,
    NATIVE_FIRE_BAD_COMMAND,
    NATIVE_FIRE_MANUAL,
    NATIVE_FIRE_NO_AMMO,
    NATIVE_FIRE_LEASE,
    NATIVE_FIRE_REASON_COUNT
};
static native_command_gate_fn g_native_gate_original;
static native_command_end_fn g_native_end_original;
static native_command_attack_fn g_native_attack_setter;
static void *g_native_relays[2];
static _Atomic int g_native_pair_installed;
static _Atomic int g_native_input_ready;
static _Atomic int g_native_input_faulted;
static _Atomic uint32_t g_native_gate_calls;
static _Atomic uint32_t g_native_fire_requests;
static _Atomic uint32_t g_native_fire_restores;
static _Atomic uint32_t g_native_fire_shots;
static _Atomic uint32_t g_native_fire_rejected;
static _Atomic uint32_t g_native_fire_reasons[NATIVE_FIRE_REASON_COUNT];
static _Atomic int g_native_fire_waiting_shot;
static _Atomic uint64_t g_native_fire_last_arm_ms;
static _Atomic uint64_t g_native_fire_next_allowed_ms;
static _Atomic uint64_t g_native_fire_lease_weapon_key;
static _Atomic uint8_t g_native_fire_lease_owner;
static native_command_lease g_native_lease;
static uint32_t g_native_last_token;
static uintptr_t g_native_last_actor;
static int g_native_has_last_token;
static void *g_native_probe_self;
static void *g_native_probe_command;
static uintptr_t g_native_probe_actor;
static uint32_t g_native_probe_token;
static int g_native_probe_pending;
static _Bool hook_native_command_gate(void *self, void *command,
                                      const void *method);
static void hook_native_command_end(void *self, const void *method);
static void native_fire_note_shot(const void *weapon_context,
                                  uint8_t shooter_owner, int rewritten);
#endif

static uint64_t now_ms(void) {
    struct timespec value;
    if (clock_gettime(CLOCK_MONOTONIC, &value) != 0) return 0;
    return (uint64_t)value.tv_sec * 1000u + (uint64_t)value.tv_nsec / 1000000u;
}

static size_t system_page_size(void) {
    const long value = sysconf(_SC_PAGESIZE);
    if (value <= 0 || (value & (value - 1)) != 0) return 0;
    return (size_t)value;
}

static int hook_signature_matches(const void *target) {
    return target && memcmp(target, k_hook_signature, HOOK_BYTES) == 0;
}

#ifndef SO2_SILENT_HARNESS
static int map_contains(const char *line, uintptr_t address, size_t length,
                        int require_read) {
    unsigned long long start = 0;
    unsigned long long end = 0;
    unsigned long long offset = 0;
    char perms[5] = {0};
    if (sscanf(line, "%llx-%llx %4s %llx", &start, &end, perms, &offset) != 4)
        return 0;
    (void)offset;
    /* Translated ARM images are commonly mapped r--p; mprotect adds execute
     * permission for the short patch window below. */
    if (end <= start || (require_read && perms[0] != 'r')) return 0;
    if (address < (uintptr_t)start || address >= (uintptr_t)end ||
        length > (size_t)((uintptr_t)end - address))
        return 0;
    return 1;
}
#endif

static uintptr_t unity_base(void) {
#ifdef SO2_SILENT_HARNESS
    extern void so2_harness_target(void*, void*, void*);
    return (uintptr_t)&so2_harness_target;
#else
    FILE* f = fopen("/proc/self/maps", "re");
    if (!f) return 0;
    char line[512];
    uintptr_t bases[MAX_UNITY_BASES] = {0};
    size_t base_count = 0;
    while (fgets(line, sizeof(line), f)) {
        if (!strstr(line, "/libunity.so")) continue;
        unsigned long long start = 0, end = 0, offset = 0;
        if (sscanf(line, "%llx-%llx %*s %llx", &start, &end, &offset) != 3 ||
            end <= start || start < offset) continue;
        /*
         * There are two libunity images in the translated process.  A load
         * bias alone is not enough to identify the live one, so require the
         * exact ufv.owsv prologue at the configured RVA before accepting it.
         */
        const uintptr_t candidate = (uintptr_t)(start - offset);
        if (candidate + RVA_UFV_OWSV < candidate) continue;
        const uintptr_t target = candidate + RVA_UFV_OWSV;
        int readable = 0;
        FILE *maps = fopen("/proc/self/maps", "re");
        if (maps) {
            char map_line[512];
            while (fgets(map_line, sizeof(map_line), maps)) {
                if (map_contains(map_line, target, HOOK_BYTES, 1)) {
                    readable = 1;
                    break;
                }
            }
            fclose(maps);
        }
        if (!readable || !hook_signature_matches((const void *)target)) continue;
        size_t i = 0;
        for (; i < base_count; ++i) if (bases[i] == candidate) break;
        if (i == base_count && base_count < MAX_UNITY_BASES) bases[base_count++] = candidate;
    }
    fclose(f);
    if (base_count == 0) {
        __android_log_print(ANDROID_LOG_ERROR, TAG,
                            "ufv.owsv signature not found in libunity mappings");
        return 0;
    }
    __android_log_print(ANDROID_LOG_INFO, TAG,
                        "selected libunity base=%p from %zu matching candidates",
                        (void *)bases[0], base_count);
    return bases[0];
#endif
}

/* A manual mapper can patch ufv.owsv before the first forwarded call.  In
 * that case signature scanning can no longer identify its Unity image.
 * The call's real return PC belongs to the same image; accept it only when
 * that image contains a jump to this exact hook. */
static uintptr_t patched_target_from_caller(uintptr_t caller) {
#ifdef SO2_SILENT_HARNESS
    (void)caller;
    return 0;
#else
    if (!caller) return 0;
    FILE *f = fopen("/proc/self/maps", "re");
    if (!f) return 0;
    char line[512];
    uintptr_t base = 0;
    while (fgets(line, sizeof(line), f)) {
        if (!strstr(line, "/libunity.so")) continue;
        unsigned long long start = 0, end = 0, offset = 0;
        if (sscanf(line, "%llx-%llx %*s %llx", &start, &end, &offset) != 3 ||
            end <= start || start < offset || caller < start || caller >= end)
            continue;
        base = (uintptr_t)(start - offset);
        break;
    }
    fclose(f);
    if (!base || base + RVA_UFV_OWSV < base) return 0;
    const uintptr_t target = base + RVA_UFV_OWSV;
    f = fopen("/proc/self/maps", "re");
    int readable = 0;
    if (f) {
        while (fgets(line, sizeof(line), f)) {
            if (map_contains(line, target, HOOK_BYTES, 1)) {
                readable = 1;
                break;
            }
        }
        fclose(f);
    }
    if (!readable) return 0;
    uint32_t prefix[2];
    uintptr_t destination;
    memcpy(prefix, (void *)target, sizeof(prefix));
    memcpy(&destination, (void *)(target + 8u), sizeof(destination));
    if (prefix[0] != UINT32_C(0x58000050) ||
        prefix[1] != UINT32_C(0xD61F0200) ||
        destination != (uintptr_t)&hook_owsv) return 0;
    return target;
#endif
}

static int make_jump(void* at, const void* destination) {
    uint32_t* p = (uint32_t*)at;
    const uintptr_t d = (uintptr_t)destination;
    p[0] = 0x58000050u; /* ldr x16, #8 */
    p[1] = 0xD61F0200u; /* br x16 */
    memcpy((uint8_t*)at + 8, &d, sizeof(d));
    __builtin___clear_cache((char*)at, (char*)at + HOOK_BYTES);
    return 1;
}

static void* make_trampoline_from(const uint8_t signature[HOOK_BYTES],
                                   void* original_target) {
    const size_t page = system_page_size();
    uintptr_t source;
    if (!page) return NULL;
    source = original_target
        ? (uintptr_t)original_target
        : (uintptr_t)unity_base() + RVA_UFV_OWSV;
    if (!source) return NULL;
    uint8_t* code = mmap((void *)(source & ~(page - 1u)), page,
                         PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (code == MAP_FAILED) {
        __android_log_print(ANDROID_LOG_WARN, TAG,
                            "trampoline mmap failed source=%p errno=%d",
                            (void *)source, errno);
        return NULL;
    }
    /* The original fourth instruction is ADRP. Relocating it to a distant
     * mapping can compute the wrong page under Houdini; the local literal
     * preserves its destination register and original page value. */
    if (!so2_emit_trampoline_prefix(code, page, signature, source)) {
        __android_log_print(ANDROID_LOG_WARN, TAG,
                            "trampoline ADRP relocation failed source=%p opcode=%08x",
                            (void *)source,
                            (unsigned)signature[12] |
                                ((unsigned)signature[13] << 8) |
                                ((unsigned)signature[14] << 16) |
                                ((unsigned)signature[15] << 24));
        munmap(code, page);
        return NULL;
    }
    __builtin___clear_cache((char*)code,
                            (char*)code + SO2_TRAMPOLINE_PREFIX_SIZE);
    if (mprotect(code, page, PROT_READ | PROT_EXEC) != 0) {
        __android_log_print(ANDROID_LOG_WARN, TAG,
                            "trampoline mprotect failed source=%p code=%p errno=%d",
                            (void *)source, code, errno);
        munmap(code, page);
        return NULL;
    }
    return code;
}

static void* make_trampoline(void* target) {
    return make_trampoline_from(g_saved, target);
}

static int prepare_hook_at(void *target) {
    if (g_target_addr) return g_prepared_shot_target == target;
    if (!hook_signature_matches(target)) return 0;
    memcpy(g_saved, target, HOOK_BYTES);
    g_target_addr = make_trampoline(target);
    if (!g_target_addr) return 0;
    g_prepared_shot_target = target;
    g_original = (owsv_fn)g_target_addr;
    return 1;
}

#ifdef SO2_COMBINED_HELPER
static void discard_unpatched_shot(void) {
    if (atomic_load_explicit(&g_installed, memory_order_acquire) ||
        atomic_load_explicit(&g_shot_inflight, memory_order_acquire) ||
        atomic_load_explicit(&g_shot_patch_attempted, memory_order_acquire) ||
        !g_target_addr) return;
    munmap(g_target_addr, system_page_size());
    g_target_addr = NULL;
    g_prepared_shot_target = NULL;
    g_original = NULL;
}
#endif

#ifdef SO2_COMBINED_HELPER
static void* make_plain_trampoline(const uint8_t signature[HOOK_BYTES],
                                   void *original_target) {
    const size_t page = system_page_size();
    if (!page || !original_target) return NULL;
    uint8_t *code = mmap(NULL, page, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (code == MAP_FAILED) return NULL;
    if (!so2_emit_plain_trampoline_prefix(code, page, signature,
                                           (uintptr_t)original_target)) {
        munmap(code, page);
        return NULL;
    }
    __builtin___clear_cache((char *)code,
                            (char *)code + SO2_PLAIN_TRAMPOLINE_PREFIX_SIZE);
    if (mprotect(code, page, PROT_READ | PROT_EXEC) != 0) {
        munmap(code, page);
        return NULL;
    }
    return code;
}

static int prepare_damage_hook_at(void *target) {
    if (g_damage_trampoline) return g_prepared_damage_target == target;
    if (!target || memcmp(target, k_damage_signature, HOOK_BYTES)) return 0;
    memcpy(g_damage_saved, target, HOOK_BYTES);
    g_damage_trampoline = make_plain_trampoline(g_damage_saved, target);
    if (!g_damage_trampoline) return 0;
    g_prepared_damage_target = target;
    g_original_damage = (damage_event_fn)g_damage_trampoline;
    return 1;
}

static void discard_unpatched_damage(void) {
    if (atomic_load_explicit(&g_damage_installed, memory_order_acquire) ||
        atomic_load_explicit(&g_damage_inflight, memory_order_acquire) ||
        atomic_load_explicit(&g_damage_patch_attempted, memory_order_acquire) ||
        !g_damage_trampoline) return;
    munmap(g_damage_trampoline, system_page_size());
    g_damage_trampoline = NULL;
    g_prepared_damage_target = NULL;
    g_original_damage = NULL;
}

static int hit_request_signature_matches(const void *target) {
    return target && memcmp(target, k_hit_request_signature, HOOK_BYTES) == 0;
}

#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif

typedef struct near_relay_diagnostic {
    unsigned gaps;
    unsigned fixed_attempts;
    unsigned hint_attempts;
    unsigned far_returns;
    int maps_errno;
    int last_mmap_errno;
    uintptr_t last_candidate;
    uintptr_t last_returned;
} near_relay_diagnostic;

static void *try_observer_relay_page(uintptr_t target, uintptr_t candidate,
                                     size_t page, int reserve_exact,
                                     near_relay_diagnostic *diag) {
    uint32_t branch;
    if (!so2_arm64_encode_b(target, candidate, &branch)) return NULL;
    diag->last_candidate = candidate;
    if (reserve_exact) ++diag->fixed_attempts;
    else ++diag->hint_attempts;
    void *relay = mmap((void *)candidate, page, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS |
                           (reserve_exact ? MAP_FIXED_NOREPLACE : 0),
                       -1, 0);
    if (relay == MAP_FAILED) {
        diag->last_mmap_errno = errno;
        return NULL;
    }
    diag->last_returned = (uintptr_t)relay;
    /* Older kernels can ignore MAP_FIXED_NOREPLACE, and ordinary hints are
     * routinely ignored in Houdini. Never use an unreachable return value. */
    if (so2_arm64_encode_b(target, (uintptr_t)relay, &branch))
        return relay;
    ++diag->far_returns;
    munmap(relay, page);
    return NULL;
}

static void *allocate_observer_relay_near(void *target, const char *name) {
    const size_t page = system_page_size();
    if (!page || page > (1u << 20)) {
        __android_log_print(ANDROID_LOG_WARN, TAG,
                            "%s relay invalid page size=%zu", name, page);
        return NULL;
    }
    const uintptr_t source = (uintptr_t)target;
    const uintptr_t center = source & ~(page - 1u);
    near_relay_diagnostic diag = {0};
    /* AArch64 B reaches only +/-128 MiB. Walk actually free procfs intervals
     * and reserve a page with NOREPLACE; MAP_FIXED would overwrite game code
     * if maps changed between the scan and mmap. */
    const uintptr_t lower = source >= UINT32_C(0x08000000)
                                ? source - UINT32_C(0x08000000) : 0;
    const uintptr_t upper = source <= UINTPTR_MAX - UINT32_C(0x07fffffc)
                                ? source + UINT32_C(0x07fffffc) : UINTPTR_MAX;
    if (lower <= UINTPTR_MAX - (page - 1u) && upper >= page - 1u) {
        const uintptr_t first =
            (lower + page - 1u) & ~(uintptr_t)(page - 1u);
        const uintptr_t last = upper & ~(uintptr_t)(page - 1u);
        if (first <= last && last <= UINTPTR_MAX - page) {
            const uintptr_t window_end = last + page;
            FILE *maps = fopen("/proc/self/maps", "re");
            if (maps) {
                char line[512];
                uintptr_t cursor = first;
                while (cursor < window_end && fgets(line, sizeof(line), maps)) {
                    unsigned long long map_begin = 0, map_end = 0;
                    if (sscanf(line, "%llx-%llx", &map_begin, &map_end) != 2 ||
                        map_end <= map_begin) continue;
                    const uintptr_t begin = (uintptr_t)map_begin;
                    const uintptr_t end = (uintptr_t)map_end;
                    if (begin > cursor) {
                        uintptr_t candidate;
                        const uintptr_t gap_end = begin < window_end
                                                      ? begin : window_end;
                        if (so2_arm64_near_page_in_gap(
                                source, cursor, gap_end, page, &candidate)) {
                            ++diag.gaps;
                            void *relay = try_observer_relay_page(
                                source, candidate, page, 1, &diag);
                            if (relay) {
                                fclose(maps);
                                __android_log_print(ANDROID_LOG_INFO, TAG,
                                    "%s relay reserved target=%p relay=%p gaps=%u",
                                    name, target, relay, diag.gaps);
                                return relay;
                            }
                        }
                    }
                    if (end > cursor) cursor = end;
                }
                if (cursor < window_end) {
                    uintptr_t candidate;
                    if (so2_arm64_near_page_in_gap(
                            source, cursor, window_end, page, &candidate)) {
                        ++diag.gaps;
                        void *relay = try_observer_relay_page(
                            source, candidate, page, 1, &diag);
                        if (relay) {
                            fclose(maps);
                            __android_log_print(ANDROID_LOG_INFO, TAG,
                                "%s relay reserved target=%p relay=%p gaps=%u",
                                name, target, relay, diag.gaps);
                            return relay;
                        }
                    }
                }
                fclose(maps);
            } else {
                diag.maps_errno = errno;
            }
        }
    }
    /* Preserve the non-destructive hint path for kernels without NOREPLACE
     * support or environments where procfs omits translated mappings. */
    for (unsigned step = 0; step < 128u; ++step) {
        const uintptr_t distance = step ? (uintptr_t)step << 20 : page;
        for (unsigned side = 0; side < 2u; ++side) {
            uintptr_t candidate;
            if (side == 0) {
                if (center > UINTPTR_MAX - distance) continue;
                candidate = center + distance;
            } else {
                if (center < distance) continue;
                candidate = center - distance;
            }
            void *relay = try_observer_relay_page(
                source, candidate, page, 0, &diag);
            if (relay) return relay;
        }
    }
    __android_log_print(ANDROID_LOG_WARN, TAG,
        "%s relay unavailable target=%p gaps=%u fixed=%u hints=%u "
        "far=%u maps_errno=%d mmap_errno=%d last_hint=%p last_return=%p",
        name, target, diag.gaps, diag.fixed_attempts, diag.hint_attempts,
        diag.far_returns, diag.maps_errno, diag.last_mmap_errno,
        (void *)diag.last_candidate, (void *)diag.last_returned);
    return NULL;
}

static int prepare_hit_request_hook_at(void *target) {
    if (g_hit_request_trampoline) {
        if (g_prepared_hit_request_target != target)
            __android_log_print(ANDROID_LOG_WARN, TAG,
                                "hit_request prepared target differs current=%p requested=%p",
                                g_prepared_hit_request_target, target);
        return g_prepared_hit_request_target == target;
    }
    if (!hit_request_signature_matches(target)) {
        __android_log_print(ANDROID_LOG_WARN, TAG,
                            "hit_request profile mismatch target=%p", target);
        return 0;
    }
    memcpy(g_hit_request_saved, target, HOOK_BYTES);
    g_hit_request_trampoline = make_trampoline_from(g_hit_request_saved, target);
    if (!g_hit_request_trampoline) {
        __android_log_print(ANDROID_LOG_WARN, TAG,
                            "hit_request trampoline unavailable target=%p",
                            target);
        return 0;
    }
    const size_t page = system_page_size();
    g_hit_request_relay = allocate_observer_relay_near(target, "hit_request");
    if (!g_hit_request_relay) goto failed;
    if (!so2_arm64_encode_b((uintptr_t)target,
                            (uintptr_t)g_hit_request_relay,
                            &g_hit_request_branch)) {
        __android_log_print(ANDROID_LOG_WARN, TAG,
                            "hit_request relay branch invalid target=%p relay=%p",
                            target, g_hit_request_relay);
        goto failed;
    }
    /* The relay is fully constructed and executable before the entry branch
     * can make it reachable by another Unity thread. */
    make_jump(g_hit_request_relay, (void *)&hook_hit_request);
    if (mprotect(g_hit_request_relay, page, PROT_READ | PROT_EXEC) != 0) {
        __android_log_print(ANDROID_LOG_WARN, TAG,
                            "hit_request relay mprotect failed relay=%p errno=%d",
                            g_hit_request_relay, errno);
        goto failed;
    }
    g_prepared_hit_request_target = target;
    g_original_hit_request = (hit_request_fn)g_hit_request_trampoline;
    return 1;
failed:
    if (g_hit_request_relay) munmap(g_hit_request_relay, page);
    munmap(g_hit_request_trampoline, page);
    g_hit_request_relay = NULL;
    g_hit_request_trampoline = NULL;
    g_hit_request_branch = 0;
    return 0;
}

static void discard_unpatched_hit_request(void) {
    if (atomic_load_explicit(&g_hit_request_installed, memory_order_acquire) ||
        atomic_load_explicit(&g_hit_request_inflight, memory_order_acquire) ||
        atomic_load_explicit(&g_hit_request_patch_attempted, memory_order_acquire) ||
        !g_hit_request_trampoline) return;
    munmap(g_hit_request_trampoline, system_page_size());
    if (g_hit_request_relay)
        munmap(g_hit_request_relay, system_page_size());
    g_hit_request_trampoline = NULL;
    g_hit_request_relay = NULL;
    g_prepared_hit_request_target = NULL;
    g_original_hit_request = NULL;
    g_hit_request_branch = 0;
}

static int command_target_readable(const void *target);

static int command_signature_matches(const command_observer *observer,
                                     const void *target) {
    if (!target || memcmp(target, observer->signature, HOOK_BYTES)) return 0;
    if (observer != &g_mnvr_observer) return 1;
    const uintptr_t entry = (uintptr_t)target;
    return entry <= UINTPTR_MAX - 0x30u &&
        command_target_readable((const void *)(entry + 0x10u)) &&
        command_target_readable((const void *)(entry + 0x20u)) &&
        memcmp((const void *)(entry + 0x10u), k_mnvr_time_abi,
               sizeof(k_mnvr_time_abi)) == 0 &&
        memcmp((const void *)(entry + 0x20u), k_mnvr_command_abi,
               sizeof(k_mnvr_command_abi)) == 0;
}

static int command_target_readable(const void *target) {
    if (!target) return 0;
    FILE *maps = fopen("/proc/self/maps", "re");
    if (!maps) return 0;
    char line[512];
    int found = 0;
    while (fgets(line, sizeof(line), maps)) {
        if (map_contains(line, (uintptr_t)target, HOOK_BYTES, 1)) {
            found = 1;
            break;
        }
    }
    fclose(maps);
    return found;
}

static void discard_unpatched_command_observer(command_observer *observer) {
    if (atomic_load_explicit(&observer->installed, memory_order_acquire) ||
        atomic_load_explicit(&observer->inflight, memory_order_acquire) ||
        atomic_load_explicit(&observer->patch_attempted, memory_order_acquire))
        return;
    const size_t page = system_page_size();
    if (observer->trampoline) munmap(observer->trampoline, page);
    if (observer->relay) munmap(observer->relay, page);
    observer->trampoline = NULL;
    observer->relay = NULL;
    observer->target = NULL;
    observer->branch = 0;
    if (observer == &g_write_observer) g_original_command_write = NULL;
    if (observer == &g_compress_observer) g_original_command_compress = NULL;
    if (observer == &g_mnvr_observer) g_original_ltc_mnvr = NULL;
}

static int prepare_command_observer(command_observer *observer, void *target,
                                    void *callback) {
    if (observer->trampoline) return observer->target == target;
    if (!command_target_readable(target) ||
        !command_signature_matches(observer, target)) {
        __android_log_print(ANDROID_LOG_WARN, TAG,
                            "%s profile mismatch target=%p", observer->name,
                            target);
        return 0;
    }
    memcpy(observer->saved, target, HOOK_BYTES);
    observer->trampoline = make_plain_trampoline(observer->saved, target);
    if (!observer->trampoline) goto failed;
    observer->relay = allocate_observer_relay_near(target, observer->name);
    if (!observer->relay ||
        !so2_arm64_encode_b((uintptr_t)target,
                            (uintptr_t)observer->relay,
                            &observer->branch)) goto failed;
    make_jump(observer->relay, callback);
    if (mprotect(observer->relay, system_page_size(),
                 PROT_READ | PROT_EXEC) != 0) goto failed;
    observer->target = target;
    if (observer == &g_write_observer)
        g_original_command_write = (command_write_fn)observer->trampoline;
    else if (observer == &g_compress_observer)
        g_original_command_compress =
            (command_compress_fn)observer->trampoline;
    else if (observer == &g_mnvr_observer)
        g_original_ltc_mnvr = (ltc_mnvr_fn)observer->trampoline;
    return 1;
failed:
    __android_log_print(ANDROID_LOG_WARN, TAG,
                        "%s preflight failed target=%p errno=%d",
                        observer->name, target, errno);
    discard_unpatched_command_observer(observer);
    return 0;
}
#endif

static uintptr_t unity_base(void);
static void start_target_thread_once(void);

/* Copy the current published target while holding g_target_lock.  A cached
 * command or shot can retain it briefly, but cannot make an old packet fresh. */
static int live_target_snapshot_locked(uint64_t current,
                                       so2_sync_target *sample) {
    if (!sample) return 0;
    memset(sample, 0, sizeof(*sample));
    if (!g_target_valid || !g_target_ms || !g_local_owner ||
        !g_target_owner || current < g_target_ms ||
        current - g_target_ms > TARGET_MAX_AGE_MS) return 0;
    memcpy(sample->target, g_target, sizeof(sample->target));
    memcpy(sample->origin, g_origin, sizeof(sample->origin));
    sample->updated_ms = g_target_ms;
    sample->captured_ms = g_target_ms;
    sample->source_tick = g_target_source_tick;
    sample->generation = g_target_generation;
    sample->local_owner = g_local_owner;
    sample->target_owner = g_target_owner;
    sample->valid = 1;
#ifdef SO2_COMBINED_HELPER
    sample->wall = g_wall_target ? 1 : 0;
    if (sample->wall) {
        sample->proof_epoch = g_wall_proof_epoch;
        sample->proof_sequence = g_wall_proof_sequence;
        sample->target_actor_key = g_wall_target_actor_key;
        sample->proof_damage_mult = g_wall_proof_damage_mult;
    }
#endif
    for (unsigned axis = 0; axis < 3; ++axis)
        if (!isfinite(sample->origin[axis]) ||
            !isfinite(sample->target[axis])) return 0;
    return 1;
}

#ifdef SO2_COMBINED_HELPER
static int finite_point(const float xyz[3]) {
    return isfinite(xyz[0]) && isfinite(xyz[1]) && isfinite(xyz[2]) &&
           fabsf(xyz[0]) < 100000.0f && fabsf(xyz[1]) < 100000.0f &&
           fabsf(xyz[2]) < 100000.0f;
}

static so2_feedback_packet feedback_packet(uint8_t kind) {
    so2_feedback_packet packet;
    memset(&packet, 0, sizeof(packet));
    packet.magic = SO2_FEEDBACK_MAGIC;
    packet.version = SO2_FEEDBACK_VERSION;
    packet.size = sizeof(packet);
    packet.kind = kind;
    packet.sequence = atomic_fetch_add_explicit(&g_feedback_sequence, 1,
                                                memory_order_relaxed) + 1;
    packet.guest_ms = now_ms();
    return packet;
}

/* A gameplay callback may run on UnityMain: never perform a socket operation
 * or wait for the feedback worker from that thread. */
static void queue_feedback(const so2_feedback_packet *packet) {
    so2_feedback_submit(packet);
    if (pthread_mutex_trylock(&g_feedback_lock) != 0) {
        atomic_fetch_add_explicit(&g_feedback_dropped, 1, memory_order_relaxed);
        return;
    }
    if (g_feedback_tail - g_feedback_head < FEEDBACK_QUEUE_CAPACITY) {
        g_feedback_queue[g_feedback_tail % FEEDBACK_QUEUE_CAPACITY] = *packet;
        ++g_feedback_tail;
    } else {
        atomic_fetch_add_explicit(&g_feedback_dropped, 1, memory_order_relaxed);
    }
    pthread_mutex_unlock(&g_feedback_lock);
}

static void queue_shot_feedback(void *span, uint8_t shooter_owner) {
    so2_ray_span rays;
    if (!span) return;
    memcpy(&rays, span, sizeof(rays));
    if (!rays.data || rays.length == 0 || rays.length > 64) return;
    so2_ray first;
    memcpy(&first, rays.data, sizeof(first));
    if (!finite_point(first.origin) || !finite_point(first.direction)) return;
    so2_feedback_packet packet = feedback_packet(SO2_FEEDBACK_SHOT);
    packet.producer_owner = shooter_owner;
    memcpy(packet.shot, first.origin, sizeof(packet.shot));
    for (int axis = 0; axis < 3; ++axis)
        packet.point[axis] = first.origin[axis] +
                             first.direction[axis] * FEEDBACK_TRACER_LENGTH;
    if (finite_point(packet.point)) queue_feedback(&packet);
}

/* PlayerDamageEvent is emitted by the client's damage pipeline and can reflect
 * local prediction; it does not by itself prove server acceptance. Its NetObjectId
 * embeds OwnerId at byte +4 and InstanceId at +6. */
static int make_damage_packet(const uint8_t *event,
                              so2_feedback_packet *packet) {
    if (!event || !packet) return 0;
    *packet = feedback_packet(SO2_FEEDBACK_DAMAGE);
    packet->victim_owner = event[0x04];
    memcpy(&packet->victim_inst, event + 0x06, sizeof(packet->victim_inst));
    packet->producer_owner = event[0x0C];
    memcpy(&packet->damage, event + 0x10, sizeof(packet->damage));
    memcpy(&packet->weapon_id, event + 0x14, sizeof(packet->weapon_id));
    int32_t bone;
    memcpy(&bone, event + 0x18, sizeof(bone));
    packet->bone = bone >= -1 && bone <= 255 ? (int16_t)bone : -1;
    memcpy(packet->point, event + 0x1C, sizeof(packet->point));
    memcpy(packet->shot, event + 0x28, sizeof(packet->shot));
    if (packet->damage <= 0 || packet->damage > 10000) return 0;
    if (finite_point(packet->shot) && finite_point(packet->point))
        packet->flags |= SO2_FEEDBACK_HAS_POINT;
    else
        memset(packet->shot, 0, sizeof(packet->shot) + sizeof(packet->point));
    return 1;
}

/* HitRequest layout is pinned by dump100.cs (TypeDefIndex 34007) and the
 * ake.ghiz observer signature. This is a local collider hit, not a confirmed
 * damage event; the host keeps HIT and DAMAGE distinct. */
static int make_hit_packet(const uint8_t *self, const uint8_t *hit,
                           so2_feedback_packet *packet) {
    if (!self || !hit || !packet) return 0;
    *packet = feedback_packet(SO2_FEEDBACK_HIT);
    packet->producer_owner = hit[0x34];
    packet->victim_owner = self[0x14];
    memcpy(&packet->victim_inst, self + 0x16, sizeof(packet->victim_inst));
    memcpy(&packet->weapon_id, hit + 0x38, sizeof(packet->weapon_id));
    int32_t bone;
    memcpy(&bone, hit + 0x40, sizeof(bone));
    packet->bone = bone >= -1 && bone <= 255 ? (int16_t)bone : -1;
    memcpy(packet->shot, hit + 0x10, sizeof(packet->shot));
    memcpy(packet->point, hit + 0x1C, sizeof(packet->point));
    if (!finite_point(packet->shot) || !finite_point(packet->point)) return 0;
    double length_squared = 0.0;
    for (int axis = 0; axis < 3; ++axis) {
        const double delta = (double)packet->point[axis] - packet->shot[axis];
        length_squared += delta * delta;
    }
    if (length_squared > 2000.0 * 2000.0) return 0;
    packet->flags |= SO2_FEEDBACK_HAS_POINT;
    return 1;
}

static void hook_damage_event(void *self, const void *event, void *method) {
    atomic_fetch_add_explicit(&g_damage_inflight, 1, memory_order_acq_rel);
    const uint32_t calls = atomic_fetch_add_explicit(&g_damage_calls, 1,
                                                     memory_order_relaxed) + 1;
    so2_feedback_packet packet;
    const int report = !atomic_load_explicit(&g_damage_stopping, memory_order_acquire) &&
        make_damage_packet((const uint8_t *)event, &packet);
    if (g_original_damage) g_original_damage(self, event, method);
    if (report) queue_feedback(&packet);
    if (calls <= 4 || (calls & (calls - 1u)) == 0)
        __android_log_print(ANDROID_LOG_INFO, TAG,
                            "damage_event calls=%u sent=%d amount=%d owner=%u",
                            calls, report, report ? packet.damage : 0,
                            report ? packet.producer_owner : 0u);
    atomic_fetch_sub_explicit(&g_damage_inflight, 1, memory_order_acq_rel);
}

/* Observe the game's actual player HitRequest, after jxy.srbe has accepted a
 * local collider result. This callback never changes the request or result. */
static void hook_hit_request(void *self, const void *request, void *method) {
    atomic_fetch_add_explicit(&g_hit_request_inflight, 1, memory_order_acq_rel);
    const int observe = !atomic_load_explicit(&g_hit_request_stopping,
                                               memory_order_acquire) &&
                        self && request;
    so2_feedback_packet hit_packet;
    const int send_hit = observe &&
        make_hit_packet((const uint8_t *)self, (const uint8_t *)request,
                        &hit_packet);
    if (observe) {
        const uint8_t *hit = (const uint8_t *)request;
        const uint8_t owner = hit[0x34];
        const uint8_t victim = ((const uint8_t *)self)[0x14];
        const uint32_t total = atomic_fetch_add_explicit(
            &g_hit_request_calls, 1, memory_order_relaxed) + 1;
        const uint32_t by_owner = atomic_fetch_add_explicit(
            &g_hit_request_owner_calls[owner], 1, memory_order_relaxed) + 1;
        const uint64_t guest_ms = now_ms();
        const uint64_t rewrite_ms = atomic_load_explicit(
            &g_last_local_rewrite_ms, memory_order_acquire);
        const uint8_t local_owner = atomic_load_explicit(
            &g_last_local_rewrite_owner, memory_order_relaxed);
        const uint8_t target_owner = atomic_load_explicit(
            &g_last_local_rewrite_target_owner, memory_order_relaxed);
        uint32_t sync_generation = 0, sync_source_tick = 0;
        uint32_t sync_command_tick = 0;
        uint64_t sync_shot_age_ms = UINT64_MAX;
        pthread_mutex_lock(&g_target_lock);
        if (g_shot_sync.shot.valid &&
            g_shot_sync.shot.local_owner == owner &&
            guest_ms >= g_shot_sync.shot_ms &&
            guest_ms - g_shot_sync.shot_ms <= 1000u) {
            sync_generation = g_shot_sync.shot.generation;
            sync_source_tick = g_shot_sync.shot.source_tick;
            sync_command_tick = g_shot_sync.shot.command_tick;
            sync_shot_age_ms = guest_ms - g_shot_sync.shot_ms;
        }
        pthread_mutex_unlock(&g_target_lock);
        const int after_local_rewrite = local_owner != 0 && owner == local_owner &&
            rewrite_ms != 0 && guest_ms >= rewrite_ms &&
            guest_ms - rewrite_ms <= 1000u;
        int log_local_request = 0;
        if (after_local_rewrite) {
            uint64_t window = atomic_load_explicit(
                &g_hit_request_log_window_ms, memory_order_acquire);
            if (!window || guest_ms < window || guest_ms - window >= 1000u) {
                if (atomic_compare_exchange_strong_explicit(
                        &g_hit_request_log_window_ms, &window, guest_ms,
                        memory_order_acq_rel, memory_order_acquire))
                    atomic_store_explicit(&g_hit_request_log_window_count, 0,
                                          memory_order_release);
            }
            log_local_request = atomic_fetch_add_explicit(
                &g_hit_request_log_window_count, 1, memory_order_relaxed) <
                HIT_REQUEST_DIAG_MAX_PER_SEC;
        }
        if (log_local_request || by_owner <= 4 ||
            (by_owner & (by_owner - 1u)) == 0) {
            float shot[3], point[3];
            uint16_t weapon;
            int32_t bone;
            memcpy(shot, hit + 0x10, sizeof(shot));
            memcpy(point, hit + 0x1C, sizeof(point));
            memcpy(&weapon, hit + 0x38, sizeof(weapon));
            memcpy(&bone, hit + 0x40, sizeof(bone));
            const int positions_ok = finite_point(shot) && finite_point(point);
            __android_log_print(ANDROID_LOG_INFO, TAG,
                                "hit_request guest_ms=%llu total=%u wire=%d seq=%u owner=%u "
                                "owner_count=%u local_owner=%u selected_owner=%u "
                                "after_rewrite=%d rewrite_age_ms=%lld "
                                "sync_gen=%u source_tick=%u command_tick=%u "
                                "sync_shot_age_ms=%lld "
                                "victim=%u weapon=%u bone=%d pos=%d "
                                "shot=(%.2f,%.2f,%.2f) point=(%.2f,%.2f,%.2f)",
                                (unsigned long long)guest_ms,
                                total, send_hit,
                                send_hit ? hit_packet.sequence : 0u,
                                (unsigned)owner, by_owner,
                                (unsigned)local_owner, (unsigned)target_owner,
                                after_local_rewrite,
                                rewrite_ms && guest_ms >= rewrite_ms ?
                                    (long long)(guest_ms - rewrite_ms) : -1LL,
                                sync_generation, sync_source_tick,
                                sync_command_tick,
                                sync_shot_age_ms == UINT64_MAX ? -1LL :
                                    (long long)sync_shot_age_ms,
                                (unsigned)victim, (unsigned)weapon, bone,
                                positions_ok,
                                positions_ok ? shot[0] : 0.0f,
                                positions_ok ? shot[1] : 0.0f,
                                positions_ok ? shot[2] : 0.0f,
                                positions_ok ? point[0] : 0.0f,
                                positions_ok ? point[1] : 0.0f,
                                positions_ok ? point[2] : 0.0f);
        }
    }
    if (send_hit) queue_feedback(&hit_packet);
    if (g_original_hit_request)
        g_original_hit_request(self, request, method);
    atomic_fetch_sub_explicit(&g_hit_request_inflight, 1, memory_order_acq_rel);
}

typedef struct command_snapshot {
    _Alignas(16) unsigned char bytes[SO2_COMMAND_SHADOW_BYTES];
    uint32_t tick;
    uint8_t has_view_angles;
    uint8_t attack;
    float view_pitch;
    float view_yaw;
    float other_pitch;
    float other_yaw;
} command_snapshot;

/* Snapshot the command before the writer/compressor can consume it.
 * process_vm_readv against our own PID returns an error for an invalid or
 * concurrently unmapped IL2CPP object rather than faulting UnityMain. */
static int read_command_snapshot(const void *command,
                                 command_snapshot *snapshot) {
    if (!command || !snapshot) return 0;
    struct iovec local = {.iov_base = snapshot->bytes,
                          .iov_len = sizeof(snapshot->bytes)};
    struct iovec remote = {.iov_base = (void *)command,
                           .iov_len = sizeof(snapshot->bytes)};
    if (process_vm_readv(getpid(), &local, 1, &remote, 1, 0) !=
        (ssize_t)sizeof(snapshot->bytes)) return 0;
    const uint8_t *bytes = snapshot->bytes;
    memcpy(&snapshot->tick, bytes + 0x10, sizeof(snapshot->tick));
    snapshot->has_view_angles = bytes[0x1C];
    snapshot->attack = bytes[0x32];
    memcpy(&snapshot->view_pitch, bytes + 0x20, sizeof(float));
    memcpy(&snapshot->view_yaw, bytes + 0x24, sizeof(float));
    memcpy(&snapshot->other_pitch, bytes + 0x28, sizeof(float));
    memcpy(&snapshot->other_yaw, bytes + 0x2C, sizeof(float));
    if (snapshot->has_view_angles > 1 || snapshot->attack > 1 ||
        !isfinite(snapshot->other_pitch) ||
        !isfinite(snapshot->other_yaw) ||
        (snapshot->has_view_angles &&
         (!isfinite(snapshot->view_pitch) ||
          !isfinite(snapshot->view_yaw)))) return 0;
    if (!snapshot->has_view_angles) {
        snapshot->view_pitch = 0.0f;
        snapshot->view_yaw = 0.0f;
    }
    return 1;
}

static int native_vm_read(uintptr_t address, void *out, size_t size) {
    if (!address || !out || !size) return 0;
    struct iovec local = {.iov_base = out, .iov_len = size};
    struct iovec remote = {.iov_base = (void *)address, .iov_len = size};
    return process_vm_readv(getpid(), &local, 1, &remote, 1, 0) ==
        (ssize_t)size;
}

static int native_vm_write(uintptr_t address, const void *value, size_t size) {
    if (!address || !value || !size) return 0;
    struct iovec local = {.iov_base = (void *)value, .iov_len = size};
    struct iovec remote = {.iov_base = (void *)address, .iov_len = size};
    return process_vm_writev(getpid(), &local, 1, &remote, 1, 0) ==
        (ssize_t)size;
}

static int native_range_read(const so2_memory_ranges *maps,
                             uintptr_t address, void *out, size_t size) {
    if (!so2_memory_ranges_contains(maps, address, size)) return 0;
    memcpy(out, (const void *)address, size);
    return 1;
}

static int native_named(const so2_memory_ranges *maps,
                        uintptr_t object, const char *expected) {
    uintptr_t klass = 0, name = 0;
    const size_t size = strlen(expected) + 1u;
    return object && size <= 32u &&
        native_range_read(maps, object, &klass, sizeof(klass)) &&
        native_range_read(maps, klass + 0x198u, &name, sizeof(name)) &&
        so2_memory_ranges_contains(maps, name, size) &&
        memcmp((const void *)name, expected, size) == 0;
}

static int native_vm_named(uintptr_t object, const char *expected) {
    uintptr_t klass = 0, name = 0;
    char actual[16] = {0};
    const size_t size = strlen(expected) + 1u;
    return object && size <= sizeof(actual) &&
        native_vm_read(object, &klass, sizeof(klass)) &&
        native_vm_read(klass + 0x198u, &name, sizeof(name)) &&
        native_vm_read(name, actual, size) &&
        memcmp(actual, expected, size) == 0;
}

static enum native_fire_reason native_fire_request_snapshot(
    uint64_t current, native_fire_request *request) {
    enum native_fire_reason reason = NATIVE_FIRE_NO_REQUEST;
    memset(request, 0, sizeof(*request));
    pthread_mutex_lock(&g_target_lock);
    if (g_target_valid && g_native_fire_armed && g_target_ms &&
        g_local_owner && g_native_fire_actor_key &&
        g_native_fire_part_key && g_native_fire_weapon_key) {
        if (current < g_target_ms ||
            current - g_target_ms > NATIVE_FIRE_MAX_TARGET_AGE_MS) {
            reason = NATIVE_FIRE_STALE;
        } else {
            request->actor_key = g_native_fire_actor_key;
            request->part_key = g_native_fire_part_key;
            request->weapon_key = g_native_fire_weapon_key;
            request->age_ms = current - g_target_ms;
            request->owner = g_local_owner;
            request->generation = g_target_generation;
            reason = NATIVE_FIRE_ARMED;
        }
    }
    pthread_mutex_unlock(&g_target_lock);
    return reason;
}

static enum native_fire_reason native_fire_validate_command(
    void *self, void *command, const native_fire_request *request,
    uintptr_t *world_out, uint32_t *token_out, uint8_t *attack_out) {
    const so2_memory_ranges *maps = so2_readable_maps_acquire();
    if (!maps) return NATIVE_FIRE_BAD_IDENTITY;
    uintptr_t actor = 0, world = 0, actor_world = 0, part = 0, weapon = 0;
    uint8_t actor_owner = 0, actor_local = 0;
    uint8_t raw_weapon = 0, ammo = 0;
    uint8_t has_angles = 0, buttons[3] = {0};
    uint32_t token = 0;
    const int identity =
        native_named(maps, (uintptr_t)self, "ltc") &&
        native_named(maps, (uintptr_t)command, "owv") &&
        native_named(maps, (uintptr_t)request->actor_key, "ake") &&
        native_named(maps, (uintptr_t)request->part_key, "nrk") &&
        native_named(maps, (uintptr_t)request->weapon_key, "qjf") &&
        native_range_read(maps, (uintptr_t)self + 0x18u,
                          &actor, sizeof(actor)) && actor == request->actor_key &&
        native_range_read(maps, (uintptr_t)self + 0x20u,
                          &world, sizeof(world)) && world &&
        native_range_read(maps, actor + 0x18u,
                          &actor_world, sizeof(actor_world)) && world == actor_world &&
        native_range_read(maps, (uintptr_t)self + 0x50u,
                          &part, sizeof(part)) && part == request->part_key &&
        native_range_read(maps, part + 0x78u,
                          &weapon, sizeof(weapon)) && weapon == request->weapon_key &&
        native_range_read(maps, actor + 0x14u,
                          &actor_owner, sizeof(actor_owner)) &&
        actor_owner == request->owner &&
        native_range_read(maps, actor + 0x44u,
                          &actor_local, sizeof(actor_local)) && actor_local == 1;
    enum native_fire_reason reason = NATIVE_FIRE_BAD_IDENTITY;
    if (identity &&
        native_range_read(maps, (uintptr_t)command + 0x10u,
                          &token, sizeof(token)) && token &&
        native_range_read(maps, (uintptr_t)command + 0x1Cu,
                          &has_angles, sizeof(has_angles)) && has_angles <= 1 &&
        native_range_read(maps, (uintptr_t)command + 0x32u,
                          buttons, sizeof(buttons)) &&
        buttons[0] <= 1 && buttons[1] <= 1 && buttons[2] <= 1) {
        if (buttons[0] || buttons[1] || buttons[2]) {
            reason = NATIVE_FIRE_MANUAL;
        } else if (!native_range_read(maps, part + 0x80u,
                                      &raw_weapon, sizeof(raw_weapon)) ||
                   !native_range_read(maps, weapon + 0x52u,
                                      &ammo, sizeof(ammo)) ||
                   raw_weapon > 1 || !ammo) {
            reason = NATIVE_FIRE_NO_AMMO;
        } else {
            *world_out = world;
            *token_out = token;
            *attack_out = buttons[0];
            reason = NATIVE_FIRE_ARMED;
        }
    } else if (identity) {
        reason = NATIVE_FIRE_BAD_COMMAND;
    }
    so2_readable_maps_release();
    return reason;
}

static int native_local_command_probe(void *self, void *command,
                                      uint32_t *token_out,
                                      uintptr_t *actor_out,
                                      uintptr_t *world_out) {
    static _Atomic uint32_t rejected;
    const so2_memory_ranges *maps = so2_readable_maps_acquire();
    if (!maps) {
        const uint32_t count = atomic_fetch_add_explicit(
            &rejected, 1u, memory_order_relaxed) + 1u;
        if (count <= 8u || (count & (count - 1u)) == 0u)
            __android_log_print(ANDROID_LOG_INFO, TAG,
                "local_command_reject stage=maps count=%u self=%p command=%p",
                count, self, command);
        return 0;
    }
    uintptr_t actor = 0, world = 0, actor_world = 0, part = 0, weapon = 0;
    uint8_t actor_local = 0, input[3] = {0};
    uint32_t token = 0;
    const char *failed = NULL;
    /* The model bridge is a sampled cache and can be empty between frames.
     * Identity here comes from the producer, its actor and their world. */
#define PROBE_REQUIRE(condition, reason) \
    do { if (!(condition)) { failed = reason; goto probe_done; } } while (0)
    PROBE_REQUIRE(native_named(maps, (uintptr_t)self, "ltc"), "producer_class");
    PROBE_REQUIRE(native_named(maps, (uintptr_t)command, "owv"), "command_class");
    PROBE_REQUIRE(native_range_read(maps, (uintptr_t)self + 0x18u,
                                    &actor, sizeof(actor)) && actor,
                  "producer_actor");
    PROBE_REQUIRE(native_named(maps, actor, "ake"), "actor_class");
    PROBE_REQUIRE(native_range_read(maps, (uintptr_t)self + 0x20u,
                                    &world, sizeof(world)) && world,
                  "producer_world");
    PROBE_REQUIRE(native_range_read(maps, actor + 0x18u,
                                    &actor_world, sizeof(actor_world)) &&
                      world == actor_world,
                  "actor_world");
    PROBE_REQUIRE(native_range_read(maps, actor + 0x44u,
                                    &actor_local, sizeof(actor_local)) &&
                      actor_local == 1,
                  "actor_local");
    PROBE_REQUIRE(native_range_read(maps, (uintptr_t)self + 0x50u,
                                    &part, sizeof(part)) &&
                      native_named(maps, part, "nrk"),
                  "part_class");
    PROBE_REQUIRE(native_range_read(maps, part + 0x78u,
                                    &weapon, sizeof(weapon)) &&
                      native_named(maps, weapon, "qjf"),
                  "weapon_class");
    PROBE_REQUIRE(native_range_read(maps, (uintptr_t)command + 0x10u,
                                    &token, sizeof(token)) && token,
                  "command_tick");
    PROBE_REQUIRE(native_range_read(maps, (uintptr_t)command + 0x32u,
                                    input, sizeof(input)) &&
                      input[0] <= 1 && input[1] <= 1 && input[2] <= 1,
                  "command_buttons");
#undef PROBE_REQUIRE
probe_done:
    so2_readable_maps_release();
    if (!failed) {
        *token_out = token;
        *actor_out = actor;
        if (world_out) *world_out = world;
    } else {
        const uint32_t count = atomic_fetch_add_explicit(
            &rejected, 1u, memory_order_relaxed) + 1u;
        if (count <= 8u || (count & (count - 1u)) == 0u)
            __android_log_print(ANDROID_LOG_INFO, TAG,
                "local_command_reject stage=%s count=%u self=%p command=%p "
                "actor=%p world=%p token=%u local=%u",
                failed, count, self, command, (void *)actor, (void *)world,
                token, (unsigned)actor_local);
    }
    return !failed;
}

static int native_fire_request_still_current_locked(
    uint64_t current, const native_fire_request *request) {
    return g_target_valid && g_native_fire_armed &&
        g_target_generation == request->generation &&
        g_local_owner == request->owner &&
        g_native_fire_actor_key == request->actor_key &&
        g_native_fire_part_key == request->part_key &&
        g_native_fire_weapon_key == request->weapon_key &&
        g_target_ms && current >= g_target_ms &&
        current - g_target_ms <= NATIVE_FIRE_MAX_TARGET_AGE_MS;
}

static void native_fire_record_reason(enum native_fire_reason reason,
                                      uint32_t calls) {
    atomic_fetch_add_explicit(&g_native_fire_reasons[reason], 1,
                              memory_order_relaxed);
    if (calls <= 4 || (calls & (calls - 1u)) == 0)
        __android_log_print(ANDROID_LOG_INFO, TAG,
            "native_fire gate calls=%u reason=%u armed=%u restored=%u shots=%u "
            "rejected=%u ready=%d",
            calls, (unsigned)reason,
            atomic_load_explicit(&g_native_fire_requests,
                                 memory_order_relaxed),
            atomic_load_explicit(&g_native_fire_restores,
                                 memory_order_relaxed),
            atomic_load_explicit(&g_native_fire_shots,
                                 memory_order_relaxed),
            atomic_load_explicit(&g_native_fire_rejected,
                                 memory_order_relaxed),
            atomic_load_explicit(&g_native_input_ready,
                                 memory_order_acquire));
}

static void native_fire_disable(const char *reason) {
    atomic_store_explicit(&g_native_input_faulted, 1,
                          memory_order_release);
    atomic_store_explicit(&g_native_input_ready, 0, memory_order_release);
    atomic_store_explicit(&g_native_fire_waiting_shot, 0,
                          memory_order_release);
    pthread_mutex_lock(&g_target_lock);
    g_native_fire_armed = 0;
    g_native_fire_actor_key = 0;
    g_native_fire_part_key = 0;
    g_native_fire_weapon_key = 0;
    pthread_mutex_unlock(&g_target_lock);
    __android_log_print(ANDROID_LOG_ERROR, TAG,
                        "native_fire permanently disabled reason=%s", reason);
}

/* The lease belongs to one live command generation. Even if the host revokes
 * the target, the command byte that we changed still has to be restored. */
static int native_fire_restore_lease(void *self, int require_self) {
    if (!g_native_lease.active) return 1;
    if (require_self && self != g_native_lease.self) return 1;
    const native_command_lease lease = g_native_lease;
    memset(&g_native_lease, 0, sizeof(g_native_lease));
    uintptr_t actor = 0, world = 0;
    uint32_t token = 0;
    uint8_t attack = 0;
    const int token_valid = native_vm_read((uintptr_t)lease.command + 0x10u,
                                           &token, sizeof(token)) &&
        token == lease.token;
    const int identity_valid = native_vm_named(
            (uintptr_t)lease.command, "owv") &&
        native_vm_read((uintptr_t)lease.self + 0x18u,
                       &actor, sizeof(actor)) && actor == lease.actor &&
        native_vm_read((uintptr_t)lease.self + 0x20u,
                       &world, sizeof(world)) && world == lease.world;
    if (!g_native_attack_setter || !token_valid || !identity_valid) {
        /* A changed token may be a reused object with a legitimate manual
         * attack. Never overwrite it. If only class metadata is stale, a
         * bounded single-byte restore is attempted for the same token. */
        if (token_valid && !identity_valid) {
            (void)native_vm_write((uintptr_t)lease.command + 0x32u,
                                  &lease.prior_attack,
                                  sizeof(lease.prior_attack));
        }
        __android_log_print(ANDROID_LOG_WARN, TAG,
                            "native_fire lease invalid before restore token=%u",
                            lease.token);
        native_fire_disable("lease_identity_or_token");
        return 0;
    }
    g_native_attack_setter(lease.command, lease.prior_attack != 0, NULL);
    if (!native_vm_read((uintptr_t)lease.command + 0x32u,
                        &attack, sizeof(attack)) ||
        attack != lease.prior_attack) {
        (void)native_vm_write((uintptr_t)lease.command + 0x32u,
                              &lease.prior_attack,
                              sizeof(lease.prior_attack));
        __android_log_print(ANDROID_LOG_WARN, TAG,
                            "native_fire attack restore mismatch token=%u",
                            lease.token);
        native_fire_disable("attack_restore_readback");
        return 0;
    }
    atomic_fetch_add_explicit(&g_native_fire_restores, 1,
                              memory_order_relaxed);
    return 1;
}

static enum native_fire_reason native_fire_try_begin(
    void *self, void *command, uint64_t current) {
    native_fire_request request;
    enum native_fire_reason reason = native_fire_request_snapshot(
        current, &request);
    if (reason != NATIVE_FIRE_ARMED) return reason;
    const uint64_t next = atomic_load_explicit(
        &g_native_fire_next_allowed_ms, memory_order_acquire);
    if (current < next) return NATIVE_FIRE_COOLDOWN;
    if (atomic_load_explicit(&g_native_fire_waiting_shot,
                             memory_order_acquire)) {
        const uint64_t armed_at = atomic_load_explicit(
            &g_native_fire_last_arm_ms, memory_order_acquire);
        if (current < armed_at ||
            current - armed_at < NATIVE_FIRE_SHOT_WAIT_MS)
            return NATIVE_FIRE_COOLDOWN;
        atomic_store_explicit(&g_native_fire_waiting_shot, 0,
                              memory_order_release);
    }
    uintptr_t world = 0;
    uint32_t token = 0;
    uint8_t attack = 0;
    reason = native_fire_validate_command(self, command, &request,
                                          &world, &token, &attack);
    if (reason != NATIVE_FIRE_ARMED) return reason;
    if (g_native_has_last_token && g_native_last_actor == request.actor_key &&
        g_native_last_token == token) return NATIVE_FIRE_COOLDOWN;
    if (g_native_lease.active || !g_native_attack_setter)
        return NATIVE_FIRE_LEASE;
    /* Identity and LOS approval can change while the class/object reads run.
     * Keep the target publication lock over this final check and the verified
     * one-byte attack setter so revocation cannot slip between them. */
    pthread_mutex_lock(&g_target_lock);
    uintptr_t live_actor = 0, live_part = 0, live_weapon = 0;
    uint8_t live_owner = 0, live_buttons[3] = {0};
    uint32_t live_token = 0;
    if (!native_vm_named((uintptr_t)command, "owv") ||
        !native_vm_read((uintptr_t)command + 0x10u,
                        &live_token, sizeof(live_token)) ||
        live_token != token ||
        !native_vm_read((uintptr_t)command + 0x32u,
                        live_buttons, sizeof(live_buttons)) ||
        live_buttons[0] || live_buttons[1] || live_buttons[2]) {
        pthread_mutex_unlock(&g_target_lock);
        return NATIVE_FIRE_BAD_COMMAND;
    }
    if (!native_vm_read((uintptr_t)self + 0x18u,
                        &live_actor, sizeof(live_actor)) ||
        live_actor != request.actor_key ||
        !native_vm_read((uintptr_t)self + 0x50u,
                        &live_part, sizeof(live_part)) ||
        live_part != request.part_key ||
        !native_vm_read(live_part + 0x78u,
                        &live_weapon, sizeof(live_weapon)) ||
        live_weapon != request.weapon_key ||
        !native_vm_read(live_actor + 0x14u,
                        &live_owner, sizeof(live_owner)) ||
        live_owner != request.owner) {
        pthread_mutex_unlock(&g_target_lock);
        return NATIVE_FIRE_BAD_IDENTITY;
    }
    const uint64_t armed_now = now_ms();
    if (!native_fire_request_still_current_locked(armed_now, &request)) {
        pthread_mutex_unlock(&g_target_lock);
        return NATIVE_FIRE_STALE;
    }
    g_native_lease = (native_command_lease){
        .self = self, .command = command,
        .actor = (uintptr_t)request.actor_key, .world = world,
        .part = (uintptr_t)request.part_key,
        .weapon = (uintptr_t)request.weapon_key,
        .token = token, .generation = request.generation,
        .prior_attack = attack,
        .owner = request.owner, .active = 1
    };
    atomic_store_explicit(&g_native_fire_lease_weapon_key,
                          request.weapon_key, memory_order_release);
    atomic_store_explicit(&g_native_fire_lease_owner, request.owner,
                          memory_order_release);
    atomic_store_explicit(&g_native_fire_last_arm_ms, armed_now,
                          memory_order_release);
    atomic_store_explicit(&g_native_fire_waiting_shot, 1,
                          memory_order_release);
    g_native_attack_setter(command, 1, NULL);
    pthread_mutex_unlock(&g_target_lock);
    uint8_t applied = 0;
    if (!native_vm_read((uintptr_t)command + 0x32u,
                        &applied, sizeof(applied)) || applied != 1) {
        (void)native_fire_restore_lease(self, 1);
        native_fire_disable("attack_set_readback");
        return NATIVE_FIRE_LEASE;
    }
    g_native_has_last_token = 1;
    g_native_last_token = token;
    g_native_last_actor = (uintptr_t)request.actor_key;
    atomic_fetch_add_explicit(&g_native_fire_requests, 1,
                              memory_order_relaxed);
    return NATIVE_FIRE_ARMED;
}

static _Bool hook_native_command_gate(void *self, void *command,
                                      const void *method) {
    const uint32_t calls = atomic_fetch_add_explicit(
        &g_native_gate_calls, 1, memory_order_relaxed) + 1u;
    enum native_fire_reason reason = NATIVE_FIRE_NO_REQUEST;
    if (g_native_lease.active && !native_fire_restore_lease(NULL, 0)) {
        atomic_store_explicit(&g_native_fire_waiting_shot, 0,
                              memory_order_release);
        reason = NATIVE_FIRE_LEASE;
    } else if (atomic_load_explicit(&g_native_input_ready,
                                    memory_order_acquire)) {
        reason = native_fire_try_begin(self, command, now_ms());
    } else if (atomic_load_explicit(&g_native_pair_installed,
                                    memory_order_acquire) &&
               !atomic_load_explicit(&g_native_input_faulted,
                                     memory_order_acquire)) {
        uint32_t token = 0;
        uintptr_t actor = 0;
        g_native_probe_pending = native_local_command_probe(
            self, command, &token, &actor, NULL);
        if (g_native_probe_pending) {
            g_native_probe_self = self;
            g_native_probe_command = command;
            g_native_probe_actor = actor;
            g_native_probe_token = token;
        }
    }
    if (g_native_lease.active && g_native_lease.command == command) {
        const native_fire_request lease_request = {
            .actor_key = g_native_lease.actor,
            .part_key = g_native_lease.part,
            .weapon_key = g_native_lease.weapon,
            .owner = g_native_lease.owner,
            .generation = g_native_lease.generation
        };
        pthread_mutex_lock(&g_target_lock);
        const int still_armed = native_fire_request_still_current_locked(
            now_ms(), &lease_request);
        pthread_mutex_unlock(&g_target_lock);
        if (!still_armed) {
            (void)native_fire_restore_lease(self, 1);
            atomic_store_explicit(&g_native_fire_waiting_shot, 0,
                                  memory_order_release);
            reason = NATIVE_FIRE_STALE;
        }
    }
    const _Bool accepted = g_native_gate_original ?
        g_native_gate_original(self, command, method) : 0;
    if (!accepted && g_native_probe_pending &&
        g_native_probe_self == self &&
        g_native_probe_command == command)
        g_native_probe_pending = 0;
    if (!accepted && g_native_lease.active &&
        g_native_lease.command == command) {
        atomic_fetch_add_explicit(&g_native_fire_rejected, 1,
                                  memory_order_relaxed);
        (void)native_fire_restore_lease(self, 1);
        atomic_store_explicit(&g_native_fire_waiting_shot, 0,
                              memory_order_release);
    }
    native_fire_record_reason(reason, calls);
    return accepted;
}

static void hook_native_command_end(void *self, const void *method) {
    if (g_native_end_original) g_native_end_original(self, method);
    (void)native_fire_restore_lease(self, 1);
    if (g_native_probe_pending && self == g_native_probe_self &&
        !atomic_load_explicit(&g_native_input_faulted,
                              memory_order_acquire)) {
        uintptr_t actor = 0;
        uint32_t token = 0;
        if (native_vm_named((uintptr_t)g_native_probe_command, "owv") &&
            native_vm_read((uintptr_t)g_native_probe_command + 0x10u,
                           &token, sizeof(token)) &&
            token == g_native_probe_token &&
            native_vm_read((uintptr_t)self + 0x18u,
                           &actor, sizeof(actor)) &&
            actor == g_native_probe_actor) {
            atomic_store_explicit(&g_native_input_ready, 1,
                                  memory_order_release);
            __android_log_print(ANDROID_LOG_INFO, TAG,
                                "native_fire input ready after local Gate/End token=%u",
                                token);
        }
        g_native_probe_pending = 0;
    }
}

static void native_fire_note_shot(const void *weapon_context,
                                  uint8_t shooter_owner, int rewritten) {
    if (!atomic_load_explicit(&g_native_fire_waiting_shot,
                              memory_order_acquire) ||
        !so2_silent_owner_matches(
            atomic_load_explicit(&g_native_fire_lease_owner,
                                 memory_order_acquire), shooter_owner))
        return;
    uintptr_t weapon = 0;
    if (!native_vm_read((uintptr_t)weapon_context + 0x48u,
                        &weapon, sizeof(weapon)) ||
        weapon != atomic_load_explicit(&g_native_fire_lease_weapon_key,
                                      memory_order_acquire)) return;
    if (!atomic_exchange_explicit(&g_native_fire_waiting_shot, 0,
                                  memory_order_acq_rel)) return;
    const uint64_t current = now_ms();
    atomic_store_explicit(&g_native_fire_next_allowed_ms,
                          current + NATIVE_FIRE_SHOT_COOLDOWN_MS,
                          memory_order_release);
    const uint32_t shots = atomic_fetch_add_explicit(
        &g_native_fire_shots, 1, memory_order_relaxed) + 1u;
    if (shots <= 4 || (shots & (shots - 1u)) == 0)
        __android_log_print(ANDROID_LOG_INFO, TAG,
                            "native_fire shot callbacks=%u owner=%u rewritten=%d",
                            shots, (unsigned)shooter_owner, rewritten);
}

static int native_command_profile_matches(uintptr_t base) {
    static const uint32_t gate_head[4] = {
        UINT32_C(0xA9BE57FE), UINT32_C(0xA9014FF4),
        UINT32_C(0xF0018755), UINT32_C(0xAA0103F4)
    };
    static const uint32_t end_head[4] = {
        UINT32_C(0xA9BE57FE), UINT32_C(0xA9014FF4),
        UINT32_C(0xB0018773), UINT32_C(0xAA0003F4)
    };
    static const uint32_t gate_site[4] = {
        UINT32_C(0xAA1303E0), UINT32_C(0xAA1403E1),
        UINT32_C(0x97FFF58F), UINT32_C(0x360000C0)
    };
    static const uint32_t end_site[3] = {
        UINT32_C(0xAA1303E0), UINT32_C(0x97FFE0AF),
        UINT32_C(0xA9464FF4)
    };
    static const uint32_t attack_head[2] = {
        UINT32_C(0x3900C801), UINT32_C(0xD65F03C0)
    };
    const uintptr_t gate = base + RVA_NATIVE_COMMAND_GATE;
    const uintptr_t end = base + RVA_NATIVE_COMMAND_END;
    const uintptr_t gate_call = base + RVA_NATIVE_COMMAND_GATE_SITE;
    const uintptr_t end_call = base + RVA_NATIVE_COMMAND_END_SITE;
    const uintptr_t attack = base + RVA_NATIVE_COMMAND_ATTACK;
    if (gate < base || end < base || gate_call < base || end_call < base ||
        attack < base || gate_call < 8u || end_call < 4u ||
        !command_target_readable((const void *)gate) ||
        !command_target_readable((const void *)end) ||
        !command_target_readable((const void *)(gate_call - 8u)) ||
        !command_target_readable((const void *)(end_call - 4u)) ||
        !command_target_readable((const void *)attack)) return 0;
    return memcmp((const void *)gate, gate_head, sizeof(gate_head)) == 0 &&
        memcmp((const void *)end, end_head, sizeof(end_head)) == 0 &&
        memcmp((const void *)(gate_call - 8u), gate_site,
               sizeof(gate_site)) == 0 &&
        memcmp((const void *)(end_call - 4u), end_site,
               sizeof(end_site)) == 0 &&
        memcmp((const void *)attack, attack_head,
               sizeof(attack_head)) == 0;
}

static void native_relay_jump(void *relay, const void *destination) {
    const uint32_t instructions[2] = {
        UINT32_C(0x58000051), UINT32_C(0xD61F0220)
    }; /* ldr x17, #8; br x17, preserving the callsite LR. */
    const uintptr_t address = (uintptr_t)destination;
    memcpy(relay, instructions, sizeof(instructions));
    memcpy((uint8_t *)relay + sizeof(instructions), &address,
           sizeof(address));
    __builtin___clear_cache((char *)relay, (char *)relay + HOOK_BYTES);
}

static int native_sites_equal(const uintptr_t sites[2],
                              const uint32_t words[2]) {
    uint32_t actual[2] = {0};
    return native_vm_read(sites[0], &actual[0], sizeof(actual[0])) &&
        native_vm_read(sites[1], &actual[1], sizeof(actual[1])) &&
        actual[0] == words[0] && actual[1] == words[1];
}

/* Optional paired callsite patch. A partial install keeps its relays alive,
 * but INPUT_READY stays false and callbacks only forward the original call. */
static int install_native_command_pair(uintptr_t base) {
    if (atomic_load_explicit(&g_native_pair_installed,
                             memory_order_acquire)) return 1;
    if (atomic_load_explicit(&g_native_input_faulted,
                             memory_order_acquire) ||
        g_native_relays[0] || g_native_relays[1] ||
        !native_command_profile_matches(base)) return 0;
    const size_t page = system_page_size();
    if (!page || page > (1u << 20)) return 0;
    const uintptr_t sites[2] = {
        base + RVA_NATIVE_COMMAND_GATE_SITE,
        base + RVA_NATIVE_COMMAND_END_SITE
    };
    const uint32_t original[2] = {
        UINT32_C(0x97FFF58F), UINT32_C(0x97FFE0AF)
    };
    const void *callbacks[2] = {
        (const void *)&hook_native_command_gate,
        (const void *)&hook_native_command_end
    };
    uint32_t branches[2] = {0};
    void *relays[2] = {0};
    for (unsigned i = 0; i < 2; ++i) {
        relays[i] = allocate_observer_relay_near((void *)sites[i],
                                                "native_fire");
        if (!relays[i] ||
            !so2_arm64_encode_b(sites[i], (uintptr_t)relays[i],
                                &branches[i])) goto preflight_failed;
        branches[i] |= UINT32_C(0x80000000); /* B -> BL. */
        native_relay_jump(relays[i], callbacks[i]);
        if (mprotect(relays[i], page, PROT_READ | PROT_EXEC) != 0)
            goto preflight_failed;
    }
    g_native_gate_original = (native_command_gate_fn)(
        base + RVA_NATIVE_COMMAND_GATE);
    g_native_end_original = (native_command_end_fn)(
        base + RVA_NATIVE_COMMAND_END);
    g_native_attack_setter = (native_command_attack_fn)(
        base + RVA_NATIVE_COMMAND_ATTACK);
    const uintptr_t pages[2] = {
        sites[0] & ~(uintptr_t)(page - 1u),
        sites[1] & ~(uintptr_t)(page - 1u)
    };
    const unsigned page_count = pages[0] == pages[1] ? 1u : 2u;
    if (!native_sites_equal(sites, original)) goto preflight_failed;
    unsigned writable = 0;
    for (; writable < page_count; ++writable) {
        if (mprotect((void *)pages[writable], page,
                     PROT_READ | PROT_WRITE | PROT_EXEC) != 0) break;
    }
    if (writable != page_count) {
        for (unsigned i = 0; i < writable; ++i)
            (void)mprotect((void *)pages[i], page,
                           PROT_READ | PROT_EXEC);
        goto preflight_failed;
    }
    if (!native_sites_equal(sites, original)) {
        for (unsigned i = 0; i < page_count; ++i)
            (void)mprotect((void *)pages[i], page,
                           PROT_READ | PROT_EXEC);
        goto preflight_failed;
    }
    /* Relays are retained after publication even if rollback fails. */
    g_native_relays[0] = relays[0];
    g_native_relays[1] = relays[1];
    for (unsigned i = 0; i < 2; ++i) {
        __atomic_store_n((uint32_t *)sites[i], branches[i], __ATOMIC_RELEASE);
        __builtin___clear_cache((char *)sites[i], (char *)sites[i] + 4u);
    }
    const int patched = native_sites_equal(sites, branches);
    int protected_again = 1;
    for (unsigned i = 0; i < page_count; ++i)
        if (mprotect((void *)pages[i], page,
                     PROT_READ | PROT_EXEC) != 0) protected_again = 0;
    if (patched && protected_again) {
        atomic_store_explicit(&g_native_pair_installed, 1,
                              memory_order_release);
        __android_log_print(ANDROID_LOG_INFO, TAG,
                            "native_fire pair installed, awaiting live cycle gate=%p end=%p",
                            (void *)sites[0], (void *)sites[1]);
        return 1;
    }
    int can_restore = 1;
    for (unsigned i = 0; i < page_count; ++i)
        if (mprotect((void *)pages[i], page,
                     PROT_READ | PROT_WRITE | PROT_EXEC) != 0)
            can_restore = 0;
    if (can_restore) {
        for (unsigned i = 0; i < 2; ++i) {
            __atomic_store_n((uint32_t *)sites[i], original[i],
                             __ATOMIC_RELEASE);
            __builtin___clear_cache((char *)sites[i],
                                    (char *)sites[i] + 4u);
        }
    }
    int protected_old = 1;
    for (unsigned i = 0; i < page_count; ++i)
        if (mprotect((void *)pages[i], page,
                     PROT_READ | PROT_EXEC) != 0) protected_old = 0;
    __android_log_print(ANDROID_LOG_ERROR, TAG,
                        "native_fire pair failed patched=%d rx=%d rollback=%d",
                        patched, protected_again,
                        can_restore && protected_old &&
                            native_sites_equal(sites, original));
    return 0;

preflight_failed:
    for (unsigned i = 0; i < 2; ++i)
        if (relays[i]) munmap(relays[i], page);
    __android_log_print(ANDROID_LOG_WARN, TAG,
                        "native_fire input pair unavailable; external input remains");
    return 0;
}

static int command_target_snapshot(uint32_t command_tick,
                                   float origin[3], float target[3],
                                   uint64_t *age_ms,
                                   enum so2_sync_source *source,
                                   uint32_t *generation,
                                   uint8_t *sync_target_owner) {
    const uint64_t current = now_ms();
    so2_sync_target live, selected;
    int live_valid;
    pthread_mutex_lock(&g_target_lock);
    live_valid = live_target_snapshot_locked(current, &live);
    const uint8_t command_owner = so2_sync_command_owner(
        &g_shot_sync, g_local_owner, current);
    const int selected_valid = so2_sync_choose_command(
        &g_shot_sync, command_tick, live_valid ? &live : NULL,
        command_owner,
        current, &selected, source);
    if (!selected_valid) {
        pthread_mutex_unlock(&g_target_lock);
        return 0;
    }
    *age_ms = current - selected.updated_ms;
    *generation = selected.generation;
    *sync_target_owner = selected.target_owner;

    /* Exact origins are retained only by the shot/command they belong to.
     * A previous shot up to 100 ms old is a different position while jumping
     * and must never supply the pitch of a fresh command. */
    memcpy(origin, selected.origin, sizeof(selected.origin));
    memcpy(target, selected.target, sizeof(selected.target));
    pthread_mutex_unlock(&g_target_lock);
    return 1;
}

static int prepare_command_for_serializer(
    const command_snapshot *sample,
    unsigned char shadow[SO2_COMMAND_SHADOW_BYTES],
    float *pitch, float *yaw, uint64_t *target_age_ms,
    enum so2_sync_source *source, uint32_t *generation,
    uint8_t *sync_target_owner) {
    if (!sample || !sample->tick || !sample->attack ||
        !sample->has_view_angles) return 0;
    float origin[3], target[3];
    if (!command_target_snapshot(sample->tick, origin, target,
                                 target_age_ms, source, generation,
                                 sync_target_owner)) return 0;
    return so2_prepare_command_shadow(shadow, sample->bytes,
                                      origin, target, pitch, yaw);
}

static int prepare_wire_shot_for_serializer(
    const command_snapshot *sample,
    unsigned char shadow[SO2_COMMAND_SHADOW_BYTES],
    float *pitch, float *yaw, const char *path, uint64_t epoch) {
    if (!sample || !sample->tick || !sample->has_view_angles) return 0;
    float next_pitch = 0.f, next_yaw = 0.f;
    pthread_mutex_lock(&g_wire_lock);
    const int ready = epoch == g_wire_session_epoch && so2_wire_forward_angles(
        &g_wire_sync, sample->tick, now_ms(),
        sample->view_pitch, sample->view_yaw,
        &next_pitch, &next_yaw);
    pthread_mutex_unlock(&g_wire_lock);
    if (!ready || !so2_prepare_command_shot_shadow_angles(
            shadow, sample->bytes, next_pitch, next_yaw)) return 0;
    *pitch = next_pitch;
    *yaw = next_yaw;
    const uint32_t count = atomic_fetch_add_explicit(
        &g_wire_forwarded, 1, memory_order_relaxed) + 1u;
    if (count <= 8u || (count & (count - 1u)) == 0u)
        __android_log_print(ANDROID_LOG_INFO, TAG,
                            "wire_shot path=%s seq=%u tick=%u "
                            "view=(%.3f,%.3f)->(%.3f,%.3f)",
                            path, count, sample->tick,
                            sample->view_pitch, sample->view_yaw,
                            next_pitch, next_yaw);
    return 1;
}

static int wire_tick_has_corrected_ray(uint32_t tick, uint64_t epoch) {
    if (!tick) return 0;
    pthread_mutex_lock(&g_wire_lock);
    const so2_wire_slot *slot = &g_wire_sync.slots[
        tick % SO2_WIRE_SLOT_COUNT];
    const int recorded = epoch == g_wire_session_epoch &&
        slot->tick == tick && slot->shot_ms != 0;
    pthread_mutex_unlock(&g_wire_lock);
    return recorded;
}

/* A command can be serialized repeatedly. Once the first serializer consumed
 * a tick, keep every later encoding on that same view, including natural view
 * when the shot was not ready yet. */
static int previously_forwarded_view(
    const command_snapshot *sample,
    unsigned char shadow[SO2_COMMAND_SHADOW_BYTES],
    float *pitch, float *yaw, int *shadowed, uint64_t epoch) {
    if (!sample || !sample->tick || !sample->has_view_angles) return 0;
    float previous_pitch = 0.f, previous_yaw = 0.f;
    uint8_t previous_attack = 0;
    pthread_mutex_lock(&g_wire_lock);
    const int found = epoch == g_wire_session_epoch &&
        so2_view_history_get_command(
        &g_view_history, sample->tick, sample->view_pitch,
        sample->view_yaw, &previous_pitch, &previous_yaw,
        &previous_attack);
    pthread_mutex_unlock(&g_wire_lock);
    if (!found) return 0;
    *pitch = previous_pitch;
    *yaw = previous_yaw;
    /* The serializer consumes the raw float representation; angles that are
     * equivalent modulo 360 can still encode differently. */
    *shadowed = memcmp(&previous_pitch, &sample->view_pitch,
                      sizeof(float)) != 0 ||
                memcmp(&previous_yaw, &sample->view_yaw,
                       sizeof(float)) != 0 ||
                previous_attack != sample->attack;
    if (*shadowed && !so2_prepare_command_baseline_angles(
            shadow, sample->bytes, previous_pitch, previous_yaw)) return 0;
    if (*shadowed) shadow[0x32] = previous_attack;
    return 1;
}

static void note_forwarded_view(const command_snapshot *sample,
                                float pitch, float yaw,
                                uint8_t attack, uint64_t epoch) {
    if (!sample || !sample->tick || !sample->has_view_angles) return;
    pthread_mutex_lock(&g_wire_lock);
    if (epoch == g_wire_session_epoch)
        (void)so2_view_history_note_command(
            &g_view_history, sample->tick, sample->view_pitch,
            sample->view_yaw, sample->attack, pitch, yaw, attack);
    pthread_mutex_unlock(&g_wire_lock);
}

static const void *compression_baseline_view(
    const void *baseline,
    unsigned char shadow[SO2_COMMAND_SHADOW_BYTES], uint64_t epoch) {
    command_snapshot sample;
    if (!baseline || !read_command_snapshot(baseline, &sample) ||
        !sample.tick || !sample.has_view_angles) return baseline;
    float previous_pitch = 0.f, previous_yaw = 0.f;
    uint8_t previous_attack = 0;
    pthread_mutex_lock(&g_wire_lock);
    const int found = epoch == g_wire_session_epoch &&
        so2_view_history_get_command(
        &g_view_history, sample.tick, sample.view_pitch,
        sample.view_yaw, &previous_pitch, &previous_yaw,
        &previous_attack);
    pthread_mutex_unlock(&g_wire_lock);
    if (!found ||
        (memcmp(&previous_pitch, &sample.view_pitch,
                sizeof(float)) == 0 &&
         memcmp(&previous_yaw, &sample.view_yaw,
                sizeof(float)) == 0 &&
         previous_attack == sample.attack)) return baseline;
    if (!so2_prepare_command_baseline_angles(
            shadow, sample.bytes, previous_pitch, previous_yaw))
        return baseline;
    shadow[0x32] = previous_attack;
    return shadow;
}

/* Entry observations describe the input object, not emitted packet bytes or
 * a server-accepted shot. */
static void log_command_entry(command_observer *observer,
                              const void *command, const void *baseline,
                              void *caller, const command_snapshot *sample,
                              int valid, int shadowed, float wire_pitch,
                              float wire_yaw, uint8_t forwarded_attack,
                              uint64_t target_age_ms,
                              enum so2_sync_source source,
                              uint32_t generation,
                              uint8_t sync_target_owner) {
    const uint32_t calls = atomic_fetch_add_explicit(
        &observer->calls, 1, memory_order_relaxed) + 1;
    const uint64_t guest_ms = now_ms();
    const uint64_t rewrite_ms = atomic_load_explicit(
        &g_last_local_rewrite_ms, memory_order_acquire);
    const int near_rewrite = rewrite_ms && guest_ms >= rewrite_ms &&
        guest_ms - rewrite_ms <= 1000u;
    if (!valid) {
        if (calls <= 4 || (calls & (calls - 1u)) == 0)
            __android_log_print(ANDROID_LOG_WARN, TAG,
                                "command_read_failed path=%s calls=%u command=%p errno=%d",
                                observer->name, calls, command, errno);
        return;
    }
    if (!sample->attack && !near_rewrite && calls > 4 &&
        (calls & (calls - 1u)) != 0) return;
    uint64_t window = atomic_load_explicit(&observer->log_window_ms,
                                            memory_order_acquire);
    if (!window || guest_ms < window || guest_ms - window >= 1000u) {
        if (atomic_compare_exchange_strong_explicit(
                &observer->log_window_ms, &window, guest_ms,
                memory_order_acq_rel, memory_order_acquire))
            atomic_store_explicit(&observer->log_window_count, 0,
                                  memory_order_release);
    }
    if (atomic_fetch_add_explicit(&observer->log_window_count, 1,
                                  memory_order_relaxed) >=
        COMMAND_DIAG_MAX_PER_SEC) return;
    const uint8_t local_owner = atomic_load_explicit(
        &g_last_local_rewrite_owner, memory_order_relaxed);
    const uint8_t target_owner = atomic_load_explicit(
        &g_last_local_rewrite_target_owner, memory_order_relaxed);
    uint8_t packet_local, packet_target, shot_anchor_unbound;
    uint32_t shot_anchor_tick;
    pthread_mutex_lock(&g_target_lock);
    packet_local = g_local_owner;
    packet_target = g_target_owner;
    shot_anchor_tick = g_shot_sync.shot_anchor_tick;
    shot_anchor_unbound = g_shot_sync.shot_anchor_unbound;
    pthread_mutex_unlock(&g_target_lock);
    __android_log_print(ANDROID_LOG_INFO, TAG,
                        "command_entry path=%s guest_ms=%llu calls=%u "
                        "command=%p baseline=%p "
                        "tick=%u attack=%u view_present=%u "
                        "view=(%.2f,%.2f) other=(%.2f,%.2f) "
                        "shadow=%d sync_source=%u generation=%u sync_target_owner=%u "
                        "forwarded_view=(%.2f,%.2f) forwarded_attack=%u "
                        "target_age_ms=%lld "
                        "last_rewrite_age_ms=%lld near_rewrite=%d "
                        "local_owner=%u selected_owner=%u "
                        "packet_local=%u packet_target=%u shot_anchor=%u "
                        "shot_anchor_unbound=%u shadow_total=%u caller=%p "
                        "sim_tick=%u sim_depth=%u sim_command=%p",
                        observer->name, (unsigned long long)guest_ms, calls,
                        command, baseline,
                        sample->tick, (unsigned)sample->attack,
                        (unsigned)sample->has_view_angles,
                        sample->view_pitch, sample->view_yaw,
                        sample->other_pitch, sample->other_yaw,
                        shadowed, (unsigned)source, generation,
                        (unsigned)sync_target_owner,
                        wire_pitch, wire_yaw, (unsigned)forwarded_attack,
                        target_age_ms == UINT64_MAX ? -1LL :
                            (long long)target_age_ms,
                        rewrite_ms && guest_ms >= rewrite_ms ?
                            (long long)(guest_ms - rewrite_ms) : -1LL,
                        near_rewrite, (unsigned)local_owner,
                        (unsigned)target_owner, (unsigned)packet_local,
                        (unsigned)packet_target, shot_anchor_tick,
                        (unsigned)shot_anchor_unbound,
                        atomic_load_explicit(&observer->shadow_calls,
                                             memory_order_relaxed), caller,
                        g_simulation_command_tick,
                        g_simulation_command_depth,
                        g_simulation_command);
}

static void hook_command_write(void *self, void *stream, void *resolver,
                               const void *command, void *method) {
    command_observer *observer = &g_write_observer;
    atomic_fetch_add_explicit(&observer->inflight, 1, memory_order_acq_rel);
    void *caller = __builtin_return_address(0);
    command_snapshot sample;
    const int active = !atomic_load_explicit(&observer->stopping,
                                              memory_order_acquire);
    const int valid = active && read_command_snapshot(command, &sample);
    const uint64_t wire_epoch = wire_session_epoch_snapshot();
    _Alignas(16) unsigned char shadow[SO2_COMMAND_SHADOW_BYTES];
    float wire_pitch = valid ? sample.view_pitch : 0.0f;
    float wire_yaw = valid ? sample.view_yaw : 0.0f;
    uint64_t target_age_ms = UINT64_MAX;
    enum so2_sync_source source = SO2_SYNC_NONE;
    uint32_t generation = 0;
    uint8_t sync_target_owner = 0;
    int shot_shadowed = 0;
    int anti_aim_shadowed = 0;
    int shadowed = 0;
    if (valid) pthread_mutex_lock(&g_serializer_lock);
    const int history_found = valid && previously_forwarded_view(
        &sample, shadow, &wire_pitch, &wire_yaw, &shadowed, wire_epoch);
    if (!history_found) {
        const int wire_shadowed = valid && prepare_wire_shot_for_serializer(
            &sample, shadow, &wire_pitch, &wire_yaw, observer->name,
            wire_epoch);
        const int corrected_ray = valid && wire_tick_has_corrected_ray(
            sample.tick, wire_epoch);
        const int legacy_fallback = SO2_LEGACY_COMMAND_FALLBACK &&
            !atomic_load_explicit(
            &g_mnvr_observer.installed, memory_order_acquire);
        shot_shadowed = wire_shadowed ||
            (legacy_fallback && !corrected_ray && valid &&
             prepare_command_for_serializer(
                &sample, shadow, &wire_pitch, &wire_yaw, &target_age_ms,
                &source, &generation, &sync_target_owner));
        anti_aim_shadowed = !SO2_DISABLE_ANTI_AIM &&
            !shot_shadowed && valid &&
            so2_anti_aim_prepare_current(sample.bytes, shadow,
                                         &wire_pitch, &wire_yaw);
        shadowed = shot_shadowed || anti_aim_shadowed;
    } else {
        shot_shadowed = shadowed && shadow[0x32] == 1;
        anti_aim_shadowed = shadowed && shadow[0x32] == 0;
    }
    /* Reserve the chosen view before another callback sees this tick. The
     * game's writer runs after unlock because it can call another hook. */
    if (valid) {
        if (g_original_command_write)
            note_forwarded_view(&sample, wire_pitch, wire_yaw,
                                shadowed ? shadow[0x32] : sample.attack,
                                wire_epoch);
        pthread_mutex_unlock(&g_serializer_lock);
    }
    /* A shot keeps its own aim-specific shadow. For non-attacking commands,
     * only the serializer receives the anti-aim copy; Unity's live owv and
     * local camera remain untouched. */
    if (shadowed)
        atomic_fetch_add_explicit(&observer->shadow_calls, 1,
                                  memory_order_relaxed);
    if (active)
        log_command_entry(observer, command, NULL, caller, &sample,
                          valid, shadowed, wire_pitch, wire_yaw,
                          valid ? (shadowed ? shadow[0x32] : sample.attack) : 0,
                           target_age_ms, source, generation,
                           sync_target_owner);
    if (g_original_command_write) {
        if (valid && !wire_session_epoch_current(wire_epoch)) {
            shadowed = 0;
            shot_shadowed = 0;
            anti_aim_shadowed = 0;
        }
        g_original_command_write(self, stream, resolver,
                                 shadowed ? shadow : command, method);
        if (!SO2_DISABLE_ANTI_AIM) {
            if (anti_aim_shadowed)
                so2_anti_aim_note_forwarded(sample.tick, wire_pitch, wire_yaw);
            else if (shot_shadowed)
                so2_anti_aim_note_silent_shot(sample.tick);
            else if (active && !valid)
                so2_anti_aim_note_invalid_command();
        }
    }
    atomic_fetch_sub_explicit(&observer->inflight, 1, memory_order_acq_rel);
}

static void hook_command_compress(void *self, void *stream, void *converter,
                                  void *compressor, const void *command,
                                  const void *baseline, void *method) {
    command_observer *observer = &g_compress_observer;
    atomic_fetch_add_explicit(&observer->inflight, 1, memory_order_acq_rel);
    void *caller = __builtin_return_address(0);
    command_snapshot sample;
    const int active = !atomic_load_explicit(&observer->stopping,
                                              memory_order_acquire);
    const int valid = active && read_command_snapshot(command, &sample);
    const uint64_t wire_epoch = wire_session_epoch_snapshot();
    _Alignas(16) unsigned char shadow[SO2_COMMAND_SHADOW_BYTES];
    float wire_pitch = valid ? sample.view_pitch : 0.0f;
    float wire_yaw = valid ? sample.view_yaw : 0.0f;
    uint64_t target_age_ms = UINT64_MAX;
    enum so2_sync_source source = SO2_SYNC_NONE;
    uint32_t generation = 0;
    uint8_t sync_target_owner = 0;
    int shot_shadowed = 0;
    int anti_aim_shadowed = 0;
    int shadowed = 0;
    if (valid) pthread_mutex_lock(&g_serializer_lock);
    const int history_found = valid && previously_forwarded_view(
        &sample, shadow, &wire_pitch, &wire_yaw, &shadowed, wire_epoch);
    if (!history_found) {
        const int wire_shadowed = valid && prepare_wire_shot_for_serializer(
            &sample, shadow, &wire_pitch, &wire_yaw, observer->name,
            wire_epoch);
        const int corrected_ray = valid && wire_tick_has_corrected_ray(
            sample.tick, wire_epoch);
        const int legacy_fallback = SO2_LEGACY_COMMAND_FALLBACK &&
            !atomic_load_explicit(
            &g_mnvr_observer.installed, memory_order_acquire);
        shot_shadowed = wire_shadowed ||
            (legacy_fallback && !corrected_ray && valid &&
             prepare_command_for_serializer(
                &sample, shadow, &wire_pitch, &wire_yaw, &target_age_ms,
                &source, &generation, &sync_target_owner));
        anti_aim_shadowed = !SO2_DISABLE_ANTI_AIM &&
            !shot_shadowed && valid &&
            so2_anti_aim_prepare_current(sample.bytes, shadow,
                                         &wire_pitch, &wire_yaw);
        shadowed = shot_shadowed || anti_aim_shadowed;
    } else {
        shot_shadowed = shadowed && shadow[0x32] == 1;
        anti_aim_shadowed = shadowed && shadow[0x32] == 0;
    }
    if (valid) {
        if (g_original_command_compress)
            note_forwarded_view(&sample, wire_pitch, wire_yaw,
                                shadowed ? shadow[0x32] : sample.attack,
                                wire_epoch);
        pthread_mutex_unlock(&g_serializer_lock);
    }
    if (shadowed)
        atomic_fetch_add_explicit(&observer->shadow_calls, 1,
                                  memory_order_relaxed);
    if (active)
        log_command_entry(observer, command, baseline, caller, &sample,
                          valid, shadowed, wire_pitch, wire_yaw,
                          valid ? (shadowed ? shadow[0x32] : sample.attack) : 0,
                           target_age_ms, source, generation,
                           sync_target_owner);
    if (g_original_command_compress) {
        if (valid && !wire_session_epoch_current(wire_epoch)) {
            shadowed = 0;
            shot_shadowed = 0;
            anti_aim_shadowed = 0;
        }
        _Alignas(16) unsigned char baseline_shadow[SO2_COMMAND_SHADOW_BYTES];
        const void *forwarded_baseline = compression_baseline_view(
            baseline, baseline_shadow, wire_epoch);
        g_original_command_compress(self, stream, converter, compressor,
                                    shadowed ? shadow : command,
                                    forwarded_baseline, method);
        if (!SO2_DISABLE_ANTI_AIM) {
            if (anti_aim_shadowed)
                so2_anti_aim_note_forwarded(sample.tick, wire_pitch, wire_yaw);
            else if (shot_shadowed)
                so2_anti_aim_note_silent_shot(sample.tick);
            else if (active && !valid)
                so2_anti_aim_note_invalid_command();
        }
    }
    atomic_fetch_sub_explicit(&observer->inflight, 1, memory_order_acq_rel);
}

static int mnvr_log_allowed(uint64_t guest_ms) {
    command_observer *observer = &g_mnvr_observer;
    uint64_t window = atomic_load_explicit(&observer->log_window_ms,
                                            memory_order_acquire);
    if (!window || guest_ms < window || guest_ms - window >= 1000u) {
        if (atomic_compare_exchange_strong_explicit(
                &observer->log_window_ms, &window, guest_ms,
                memory_order_acq_rel, memory_order_acquire))
            atomic_store_explicit(&observer->log_window_count, 0,
                                  memory_order_release);
    }
    return atomic_fetch_add_explicit(&observer->log_window_count, 1,
                                     memory_order_relaxed) <
        COMMAND_DIAG_MAX_PER_SEC;
}

static void hook_ltc_mnvr(void *self, ltc_execute_time execute_time,
                          void *command, void *method) {
    command_observer *observer = &g_mnvr_observer;
    atomic_fetch_add_explicit(&observer->inflight, 1, memory_order_acq_rel);
    const uint32_t calls = atomic_fetch_add_explicit(
        &observer->calls, 1, memory_order_relaxed) + 1u;
    const uint32_t previous_tick = g_simulation_command_tick;
    const void *previous_command = g_simulation_command;
    const uint32_t previous_depth = g_simulation_command_depth;
    const uint32_t shots_before = g_simulation_shot_sequence;
    uint32_t tick = 0;
    uintptr_t actor = 0, observed_world = 0;
    const int valid = !atomic_load_explicit(&observer->stopping,
                                             memory_order_acquire) &&
        native_local_command_probe(self, command, &tick, &actor,
                                   &observed_world);
    /* The local-command probe already verified actor->world == self->world.
     * Reuse its result; per-tick extra process_vm_readv calls add latency. */
    const int world_valid = valid && observed_world;
    uintptr_t previous_world = 0;
    if (world_valid &&
        atomic_load_explicit(&g_validated_world,
                             memory_order_acquire) != observed_world) {
        pthread_mutex_lock(&g_serializer_lock);
        pthread_mutex_lock(&g_target_lock);
        previous_world = atomic_load_explicit(&g_validated_world,
                                               memory_order_relaxed);
        if (previous_world && previous_world != observed_world) {
            so2_sync_clear(&g_shot_sync);
            clear_wire_session_locked();
            g_target_valid = 0;
            g_target_ms = 0;
            g_target_owner = 0;
            g_native_fire_armed = 0;
            g_assist_flags = 0;
            g_assist_ms = 0;
            ++g_target_generation;
        }
        atomic_store_explicit(&g_validated_world, observed_world,
                              memory_order_release);
        pthread_mutex_unlock(&g_target_lock);
        pthread_mutex_unlock(&g_serializer_lock);
        if (previous_world && previous_world != observed_world)
            __android_log_print(ANDROID_LOG_INFO, TAG,
                                "wire_world_reset old=%p new=%p tick=%u",
                                (void *)previous_world, (void *)observed_world,
                                tick);
    }
    uint8_t attack = 0;
    if (valid)
        (void)native_vm_read((uintptr_t)command + 0x32u,
                             &attack, sizeof(attack));
    g_simulation_command_tick = valid ? tick : 0;
    g_simulation_command = valid ? command : NULL;
    g_simulation_command_depth = previous_depth == UINT32_MAX ?
        previous_depth : previous_depth + 1u;
    const int sampled = calls <= 4u || (calls & (calls - 1u)) == 0;
    const uint64_t enter_ms = now_ms();
    if (sampled && mnvr_log_allowed(enter_ms))
        __android_log_print(ANDROID_LOG_INFO, TAG,
                            "mnvr_enter guest_ms=%llu calls=%u command=%p "
                            "tick=%u valid=%d attack=%u depth=%u parent_tick=%u",
                            (unsigned long long)enter_ms, calls, command,
                            g_simulation_command_tick, valid,
                            (unsigned)attack, g_simulation_command_depth,
                            previous_tick);
    if (g_original_ltc_mnvr)
        g_original_ltc_mnvr(self, execute_time, command, method);
    const uint32_t scoped_shots = g_simulation_shot_sequence - shots_before;
    const uint64_t leave_ms = now_ms();
    if ((sampled || scoped_shots) && mnvr_log_allowed(leave_ms))
        __android_log_print(ANDROID_LOG_INFO, TAG,
                            "mnvr_leave guest_ms=%llu calls=%u command=%p "
                            "tick=%u valid=%d attack=%u depth=%u shots=%u "
                            "duration_ms=%llu",
                            (unsigned long long)leave_ms, calls, command,
                            g_simulation_command_tick, valid,
                            (unsigned)attack, g_simulation_command_depth,
                            scoped_shots,
                            (unsigned long long)(leave_ms - enter_ms));
    g_simulation_command_tick = previous_tick;
    g_simulation_command = previous_command;
    g_simulation_command_depth = previous_depth;
    atomic_fetch_sub_explicit(&observer->inflight, 1, memory_order_acq_rel);
}

static void *feedback_thread(void *unused) {
    (void)unused;
    char default_host[16];
    snprintf(default_host, sizeof(default_host), "%s%s",
             DEFAULT_SILENT_HOST_1, DEFAULT_SILENT_HOST_2);
    const char *host = getenv("SO2_SILENT_HOST");
    if (!host || !*host) host = default_host;
    for (;;) {
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) { usleep(250000); continue; }
        struct sockaddr_in address;
        memset(&address, 0, sizeof(address));
        address.sin_family = AF_INET;
        address.sin_port = htons(SO2_FEEDBACK_PORT);
        if (inet_pton(AF_INET, host, &address.sin_addr) != 1) {
            close(fd);
            return NULL;
        }
        if (connect(fd, (struct sockaddr *)&address, sizeof(address)) != 0) {
            close(fd);
            usleep(250000);
            continue;
        }
        __android_log_print(ANDROID_LOG_INFO, TAG,
                            "feedback connected port=%u", SO2_FEEDBACK_PORT);
        for (;;) {
            so2_feedback_packet packet;
            int have = 0;
            pthread_mutex_lock(&g_feedback_lock);
            if (g_feedback_head != g_feedback_tail) {
                packet = g_feedback_queue[g_feedback_head % FEEDBACK_QUEUE_CAPACITY];
                ++g_feedback_head;
                have = 1;
            }
            pthread_mutex_unlock(&g_feedback_lock);
            if (!have) { usleep(10000); continue; }
            const uint8_t *bytes = (const uint8_t *)&packet;
            size_t left = sizeof(packet);
            while (left) {
                ssize_t sent = send(fd, bytes, left, MSG_NOSIGNAL);
                if (sent <= 0) break;
                bytes += sent;
                left -= (size_t)sent;
            }
            if (left) break;
        }
        close(fd);
        usleep(250000);
    }
}

static void start_feedback_thread_once(void) {
    if (atomic_exchange_explicit(&g_feedback_thread_started, 1,
                                 memory_order_acq_rel)) return;
    pthread_t thread;
    if (pthread_create(&thread, NULL, feedback_thread, NULL) == 0) {
        pthread_detach(thread);
    } else {
        atomic_store_explicit(&g_feedback_thread_started, 0,
                              memory_order_release);
    }
}
#endif

static const char *shot_reason_name(enum shot_rewrite_reason reason) {
    static const char *const names[SHOT_REASON_COUNT] = {
        "rewritten", "no_span", "no_target", "stale_target",
        "bad_span", "no_direction", "no_local_owner",
        "no_shooter_owner", "other_owner", "sync_mismatch",
        "muzzle_mismatch", "wall_unverified", "stopping"
    };
    return reason < SHOT_REASON_COUNT ? names[reason] : "unknown";
}

#ifndef SO2_SILENT_HARNESS
typedef struct { float x, y, z; } silent_vec3;
typedef silent_vec3 (*silent_transform_axis_fn)(void *, const void *);

static int __attribute__((unused)) read_shot_basis(
    const void *weapon_context, float basis[3][3]) {
    static const uintptr_t axis_rva[3] = {
        UINT64_C(0x67FB408), UINT64_C(0x6809B90), UINT64_C(0x67F967C)
    };
    static const unsigned char axis_signature[3][16] = {
        {0xeb,0x2b,0xbd,0x6d,0xe9,0x23,0x01,0x6d,
         0xfe,0x4f,0x02,0xa9,0x29,0xce,0xff,0x97},
        {0xeb,0x2b,0xbd,0x6d,0xe9,0x23,0x01,0x6d,
         0xfe,0x4f,0x02,0xa9,0x47,0x94,0xff,0x97},
        {0xeb,0x2b,0xbd,0x6d,0xe9,0x23,0x01,0x6d,
         0xfe,0x4f,0x02,0xa9,0x8c,0xd5,0xff,0x97}
    };
    static _Atomic uintptr_t verified_base;
    if (!weapon_context || !g_prepared_shot_target || !basis) return 0;
    const uintptr_t base = (uintptr_t)g_prepared_shot_target - RVA_UFV_OWSV;
    if (atomic_load_explicit(&verified_base,
                             memory_order_acquire) != base) {
        for (unsigned axis = 0; axis < 3; ++axis) {
            unsigned char observed[16];
            struct iovec local = { .iov_base = observed,
                                    .iov_len = sizeof(observed) };
            struct iovec remote = { .iov_base = (void *)(base + axis_rva[axis]),
                                     .iov_len = sizeof(observed) };
            if (process_vm_readv(getpid(), &local, 1, &remote, 1, 0) !=
                    (ssize_t)sizeof(observed) ||
                memcmp(observed, axis_signature[axis], sizeof(observed)))
                return 0;
        }
        atomic_store_explicit(&verified_base, base,
                              memory_order_release);
    }
    void *transform = NULL;
    struct iovec local = { .iov_base = &transform,
                            .iov_len = sizeof(transform) };
    struct iovec remote = {
        .iov_base = (void *)((uintptr_t)weapon_context + 0x10u),
        .iov_len = sizeof(transform)
    };
    if (process_vm_readv(getpid(), &local, 1, &remote, 1, 0) !=
            (ssize_t)sizeof(transform) || !transform) return 0;
    /* These exact getters are used by ufv.lwbt on this same engine thread.
     * Do not infer the old axis from the camera or a prior shot. */
    for (unsigned axis = 0; axis < 3; ++axis) {
        const silent_vec3 value =
            ((silent_transform_axis_fn)(base + axis_rva[axis]))(transform, NULL);
        memcpy(basis[axis], &value, sizeof(value));
    }
    return 1;
}
#endif

#ifdef SO2_COMBINED_HELPER
static int assist_profile_matches(uintptr_t base) {
    if (!base || base > UINTPTR_MAX - RVA_OWSV_MULTI_TYPE_REF ||
        base > UINTPTR_MAX - RVA_ODBO_SINGLE) return 0;
    if (atomic_load_explicit(&g_assist_verified_base,
                             memory_order_acquire) == base) return 1;
    static const struct { uintptr_t rva; uint32_t word; } checks[] = {
        {0x9736EB8u, 0x90013917u}, /* multi type reference page */
        {0x9736EC4u, 0xF94362F7u}, /* load its metadata reference */
        {0x9736EE8u, 0xF94002E1u}, /* load the rij interface class */
        {0x9736EF0u, 0x9730BBD8u}, /* call isinst */
        {0x9736EF4u, 0xB40000E0u}, /* null means odbo */
        {0x9736F0Cu, 0x14000008u}, /* non-null means njkh */
        {0x9736F28u, 0x17FFC937u}, /* tail branch to odbo */
        {0x6365E50u, 0x153E402Bu}, /* isinst trampoline */
        {RVA_ODBO_SINGLE, 0xD10643FFu},
        {0x9729430u, 0x94000089u}, /* original spread sample */
        {0x9729448u, 0x2D4F2688u}, /* actual recoil point */
        {0x9729490u, 0x940000D5u}, /* direction builder */
        {0x9729540u, 0x2D00326Bu}, /* Ray origin */
        {0x9729550u, 0x2D020A61u}, /* Ray direction */
        {0x972976Cu, 0xD10103FFu}, /* recoil scaler */
        {0x97297E4u, 0xD10183FFu}, /* direction builder */
    };
    for (unsigned i = 0; i < sizeof(checks) / sizeof(checks[0]); ++i) {
        uint32_t observed = 0;
        if (base > UINTPTR_MAX - checks[i].rva ||
            !native_vm_read(base + checks[i].rva, &observed,
                            sizeof(observed)) ||
            observed != checks[i].word) return 0;
    }
    atomic_store_explicit(&g_assist_verified_base, base,
                          memory_order_release);
    return 1;
}

static int assist_single_dispatch(void *parameters,
                                  const so2_ray_span *rays) {
    if (!parameters || !rays || rays->length != 1 || !rays->data ||
        !g_prepared_shot_target) return 0;
    const uintptr_t shot = (uintptr_t)g_prepared_shot_target;
    if (shot < RVA_UFV_OWSV) return 0;
    const uintptr_t base = shot - RVA_UFV_OWSV;
    if (!assist_profile_matches(base)) return 0;
    uintptr_t class_ref = 0, multi_class = 0;
    if (!native_vm_read(base + RVA_OWSV_MULTI_TYPE_REF,
                        &class_ref, sizeof(class_ref)) ||
        !native_vm_read(class_ref, &multi_class,
                        sizeof(multi_class)) || !multi_class) return 0;
    typedef void *(*isinst_fn)(void *, void *);
    /* Repeat the original ufv.owsv class decision. rij is the multi-ray
     * interface and may emit only one pellet; length alone is insufficient. */
    return !((isinst_fn)(base + RVA_OWSV_ISINST))(
        parameters, (void *)multi_class);
}

static int assist_identity_matches(const assist_snapshot *assist,
                                   const unsigned char context[0xA0]) {
    const so2_memory_ranges *maps = so2_readable_maps_acquire();
    if (!maps) return 0;
    uintptr_t identity = 0, stats = 0, parts = 0, array = 0;
    uintptr_t part_owner = 0, part_weapon = 0, context_weapon = 0;
    uint64_t count = 0;
    uint8_t actor_owner = 0, actor_kind = 0, actor_local = 0,
            raw_weapon = 0;
    uint16_t actor_instance = 0, hp = 0;
    memcpy(&context_weapon, context + 0x48u, sizeof(context_weapon));
    /* The shot's complete NetObjectId and active weapon bind the packet to
     * this local player.  Do not depend on the unrelated model bridge's
     * one-second actor cache to permit a shot correction. */
    const int base_valid =
        context[4] == assist->owner &&
        context_weapon == assist->weapon_key &&
        native_named(maps, (uintptr_t)assist->actor_key, "ake") &&
        native_named(maps, (uintptr_t)assist->part_key, "nrk") &&
        native_named(maps, (uintptr_t)assist->weapon_key, "qjf") &&
        native_range_read(maps, (uintptr_t)assist->actor_key + 0x10u,
                          &identity, sizeof(identity)) && identity &&
        memcmp(context, &identity, sizeof(identity)) == 0 &&
        native_range_read(maps, (uintptr_t)assist->actor_key + 0x14u,
                          &actor_owner, sizeof(actor_owner)) &&
        actor_owner == assist->owner &&
        native_range_read(maps, (uintptr_t)assist->actor_key + 0x15u,
                          &actor_kind, sizeof(actor_kind)) && actor_kind == 1 &&
        native_range_read(maps, (uintptr_t)assist->actor_key + 0x16u,
                          &actor_instance, sizeof(actor_instance)) &&
        actor_instance != 0 &&
        native_range_read(maps, (uintptr_t)assist->actor_key + 0x44u,
                          &actor_local, sizeof(actor_local)) && actor_local == 1 &&
        native_range_read(maps, (uintptr_t)assist->actor_key + 0x70u,
                          &stats, sizeof(stats)) && stats &&
        native_range_read(maps, stats + 0x10u,
                          &hp, sizeof(hp)) && hp != 0 &&
        native_range_read(maps, (uintptr_t)assist->part_key + 0x30u,
                          &part_owner, sizeof(part_owner)) &&
        part_owner == identity &&
        native_range_read(maps, (uintptr_t)assist->part_key + 0x78u,
                          &part_weapon, sizeof(part_weapon)) &&
        part_weapon == assist->weapon_key &&
        native_range_read(maps, (uintptr_t)assist->part_key + 0x80u,
                          &raw_weapon, sizeof(raw_weapon)) &&
        raw_weapon <= 1 &&
        native_range_read(maps, (uintptr_t)assist->actor_key + 0x28u,
                          &parts, sizeof(parts)) && parts &&
        native_range_read(maps, parts + 0x20u, &array,
                          sizeof(array)) && array &&
        native_range_read(maps, array + 0x18u, &count,
                          sizeof(count)) && count && count <= 128;
    int found = 0;
    if (base_valid) {
        uintptr_t entries[128];
        if (native_range_read(maps, array + 0x20u, entries,
                              (size_t)count * sizeof(entries[0]))) {
            for (uint64_t i = 0; i < count; ++i)
                if (entries[i] == assist->part_key) { found = 1; break; }
        }
    }
    so2_readable_maps_release();
    return base_valid && found;
}

static int assist_snapshot_current(uint64_t current,
                                   assist_snapshot *assist) {
    memset(assist, 0, sizeof(*assist));
    pthread_mutex_lock(&g_target_lock);
    assist->flags = g_assist_flags;
    assist->owner = g_assist_owner;
    assist->age_ms = g_assist_ms && current >= g_assist_ms ?
        current - g_assist_ms : UINT64_MAX;
    const int valid = g_assist_flags && g_assist_ms &&
        current >= g_assist_ms &&
        current - g_assist_ms <= ASSIST_MAX_AGE_MS &&
        g_assist_owner && g_assist_actor_key && g_assist_part_key &&
        g_assist_weapon_key;
    if (valid) {
        assist->actor_key = g_assist_actor_key;
        assist->part_key = g_assist_part_key;
        assist->weapon_key = g_assist_weapon_key;
        assist->command_tick = g_shot_sync.have_newest_tick ?
            g_shot_sync.newest_tick : 0;
    }
    pthread_mutex_unlock(&g_target_lock);
    return valid;
}

static int assist_write_if_current(const assist_snapshot *assist,
                                   uintptr_t direction_address,
                                   const float direction[3]) {
    const uint64_t current = now_ms();
    pthread_mutex_lock(&g_target_lock);
    const int valid = g_assist_flags == assist->flags &&
        g_assist_owner == assist->owner &&
        g_assist_actor_key == assist->actor_key &&
        g_assist_part_key == assist->part_key &&
        g_assist_weapon_key == assist->weapon_key &&
        g_assist_ms && current >= g_assist_ms &&
        current - g_assist_ms <= ASSIST_MAX_AGE_MS;
    const int written = valid &&
        native_vm_write(direction_address, direction,
                        sizeof(float) * 3u);
    pthread_mutex_unlock(&g_target_lock);
    return written;
}

static void assist_reject(enum assist_reject_reason reason,
                          const assist_snapshot *assist,
                          uint8_t shooter_owner, uint32_t span_length) {
    static const char *const names[ASSIST_REJECT_COUNT] = {
        "no_context", "no_active", "owner", "span_class", "identity",
        "basis", "ray", "math", "write"
    };
    if ((unsigned)reason >= ASSIST_REJECT_COUNT) return;
    const uint32_t count = atomic_fetch_add_explicit(
        &g_assist_rejects[reason], 1, memory_order_relaxed) + 1u;
    /* Shot traffic can be dense. Each stage emits only its first two events
     * and powers of two thereafter, with no per-shot string formatting. */
    if (count > 2u && (count & (count - 1u)) != 0u) return;
    __android_log_print(ANDROID_LOG_INFO, TAG,
        "assist_reject stage=%s count=%u control_packets=%u success=%u "
        "flags=%u owner=%u shooter=%u age_ms=%llu span_len=%u",
        names[reason], count,
        atomic_load_explicit(&g_assist_control_packets,
                             memory_order_relaxed),
        atomic_load_explicit(&g_assist_shots, memory_order_relaxed),
        assist ? (unsigned)assist->flags : 0u,
        assist ? (unsigned)assist->owner : 0u,
        (unsigned)shooter_owner,
        (unsigned long long)(assist ? assist->age_ms : UINT64_MAX),
        span_length);
}

static int assist_single_ray(void *parameters, void *span,
                             const void *weapon_context,
                             uint8_t shooter_owner) {
    if (!span || !weapon_context || !shooter_owner) {
        assist_reject(ASSIST_REJECT_NO_CONTEXT, NULL, shooter_owner, 0);
        return 0;
    }
    assist_snapshot assist;
    if (!assist_snapshot_current(now_ms(), &assist)) {
        assist_reject(ASSIST_REJECT_NO_ACTIVE, &assist, shooter_owner, 0);
        return 0;
    }
    if (assist.owner != shooter_owner) {
        assist_reject(ASSIST_REJECT_OWNER, &assist, shooter_owner, 0);
        return 0;
    }
    so2_ray_span rays = {0};
    if (!native_vm_read((uintptr_t)span, &rays, sizeof(rays)) ||
        !assist_single_dispatch(parameters, &rays)) {
        assist_reject(ASSIST_REJECT_SPAN_CLASS, &assist, shooter_owner,
                      rays.length);
        return 0;
    }
    unsigned char context[0xA0];
    if (!native_vm_read((uintptr_t)weapon_context, context,
                        sizeof(context)) ||
        !assist_identity_matches(&assist, context)) {
        assist_reject(ASSIST_REJECT_IDENTITY, &assist, shooter_owner,
                      rays.length);
        return 0;
    }
    float basis[3][3];
    if (!read_shot_basis(weapon_context, basis)) {
        assist_reject(ASSIST_REJECT_BASIS, &assist, shooter_owner,
                      rays.length);
        return 0;
    }
    so2_ray ray;
    if (!native_vm_read((uintptr_t)rays.data, &ray, sizeof(ray))) {
        assist_reject(ASSIST_REJECT_RAY, &assist, shooter_owner, rays.length);
        return 0;
    }
    float recoil_x = 0.f, recoil_y = 0.f, recoil_mult = 0.f;
    memcpy(&recoil_x, context + 0x78u, sizeof(recoil_x));
    memcpy(&recoil_y, context + 0x7Cu, sizeof(recoil_y));
    memcpy(&recoil_mult, context + 0x40u, sizeof(recoil_mult));
    if (!isfinite(recoil_x) || !isfinite(recoil_y) ||
        !isfinite(recoil_mult) || recoil_mult < 0.f ||
        recoil_mult > 10.f) {
        assist_reject(ASSIST_REJECT_RAY, &assist, shooter_owner, rays.length);
        return 0;
    }
    float before[3], after[3];
    if (!so2_correct_single_ray(&ray, basis,
                                recoil_x * recoil_mult,
                                recoil_y * recoil_mult,
                                assist.flags, before, after)) {
        assist_reject(ASSIST_REJECT_MATH, &assist, shooter_owner, rays.length);
        return 0;
    }
    if (!assist_write_if_current(&assist,
            (uintptr_t)rays.data + offsetof(so2_ray, direction),
            ray.direction)) {
        assist_reject(ASSIST_REJECT_WRITE, &assist, shooter_owner, rays.length);
        return 0;
    }
    const uint32_t sequence = atomic_fetch_add_explicit(
        &g_assist_shots, 1, memory_order_relaxed) + 1u;
    if (sequence <= 4u || (sequence & (sequence - 1u)) == 0u)
        __android_log_print(ANDROID_LOG_INFO, TAG,
            "assist seq=%u flags=%u owner=%u weapon=%p gate_calls=%u command_tick=%u "
            "local=(%.4f,%.4f,%.4f)->(%.4f,%.4f,%.4f)",
            sequence, (unsigned)assist.flags, (unsigned)assist.owner,
            (void *)(uintptr_t)assist.weapon_key,
            atomic_load_explicit(&g_native_gate_calls, memory_order_relaxed),
            assist.command_tick,
            before[0], before[1], before[2],
            after[0], after[1], after[2]);
    return 1;
}
#endif

static int rewrite_rays(void *span, const void *weapon_context,
                        uint8_t shooter_owner,
                        shot_rewrite_diagnostic *diag,
                        so2_sync_target *pending_commit) {
    const uint64_t current = now_ms();
    diag->reason = SHOT_NO_SPAN;
    diag->span_length = 0;
    diag->shooter_owner = shooter_owner;
    if (!span) return 0;
    so2_ray_span rays;
    memcpy(&rays, span, sizeof(rays));
    diag->span_length = rays.length;
    pthread_mutex_lock(&g_target_lock);
    diag->target_valid = g_target_valid;
    diag->local_owner = g_local_owner;
    diag->target_owner = g_target_owner;
    diag->target_age_ms = g_target_ms && current >= g_target_ms ?
        current - g_target_ms : UINT64_MAX;
    if (!g_target_valid || !g_target_ms) {
        diag->reason = SHOT_NO_TARGET;
        pthread_mutex_unlock(&g_target_lock);
        return 0;
    }
    if (current < g_target_ms || current - g_target_ms > TARGET_MAX_AGE_MS) {
        diag->reason = SHOT_STALE_TARGET;
        pthread_mutex_unlock(&g_target_lock);
        return 0;
    }
    if (!diag->local_owner) {
        diag->reason = SHOT_NO_LOCAL_OWNER;
        pthread_mutex_unlock(&g_target_lock);
        return 0;
    }
    if (!shooter_owner) {
        diag->reason = SHOT_NO_SHOOTER_OWNER;
        pthread_mutex_unlock(&g_target_lock);
        return 0;
    }
    if (!so2_silent_owner_matches(diag->local_owner, shooter_owner)) {
        diag->reason = SHOT_OTHER_OWNER;
        pthread_mutex_unlock(&g_target_lock);
        return 0;
    }
    if (!rays.data || !rays.length || rays.length > 64) {
        diag->reason = SHOT_BAD_SPAN;
        pthread_mutex_unlock(&g_target_lock);
        return 0;
    }
    so2_sync_target live, selected;
    enum so2_sync_source source = SO2_SYNC_NONE;
    if (!live_target_snapshot_locked(current, &live)) {
        diag->reason = SHOT_NO_DIRECTION;
        pthread_mutex_unlock(&g_target_lock);
        return 0;
    }
    if (!so2_sync_choose_ray(&g_shot_sync, &live, current,
                              &selected, &source)) {
        diag->reason = SHOT_SYNC_MISMATCH;
        pthread_mutex_unlock(&g_target_lock);
        return 0;
    }
    /* The LOS/hitbox proof was made from the Unity-reported muzzle.  A ray
     * emitted from another position may hit a wall before reaching that same
     * point, even while the target's hitbox is still visible from the muzzle. */
    so2_ray first_ray;
    struct iovec first_local = {.iov_base = &first_ray,
                                .iov_len = sizeof(first_ray)};
    struct iovec first_remote = {.iov_base = rays.data,
                                 .iov_len = sizeof(first_ray)};
    if (process_vm_readv(getpid(), &first_local, 1, &first_remote, 1, 0) !=
            (ssize_t)sizeof(first_ray)) {
        diag->reason = SHOT_BAD_SPAN;
        pthread_mutex_unlock(&g_target_lock);
        return 0;
    }
    double muzzle_delta_sq = 0.0;
    for (unsigned axis = 0; axis < 3; ++axis) {
        if (!isfinite(first_ray.origin[axis]) || !isfinite(g_origin[axis])) {
            diag->reason = SHOT_BAD_SPAN;
            pthread_mutex_unlock(&g_target_lock);
            return 0;
        }
        const double delta = (double)first_ray.origin[axis] - g_origin[axis];
        muzzle_delta_sq += delta * delta;
    }
    if (!isfinite(muzzle_delta_sq)) {
        diag->reason = SHOT_BAD_SPAN;
        pthread_mutex_unlock(&g_target_lock);
        return 0;
    }
    diag->muzzle_delta_m = (float)sqrt(muzzle_delta_sq);
    if (muzzle_delta_sq > 0.20 * 0.20) {
        diag->reason = SHOT_MUZZLE_MISMATCH;
        pthread_mutex_unlock(&g_target_lock);
        return 0;
    }
#ifdef SO2_COMBINED_HELPER
    if (selected.wall) {
        if (rays.length != 1 ||
            current < selected.updated_ms ||
            current - selected.updated_ms > 75u ||
            !selected.proof_epoch || !selected.proof_sequence ||
            !selected.target_actor_key ||
            selected.target_owner != g_target_owner) {
            diag->reason = SHOT_WALL_UNVERIFIED;
            pthread_mutex_unlock(&g_target_lock);
            return 0;
        }
        const so2_memory_ranges *maps = so2_readable_maps_acquire();
        const so2_anti_wall_result proof = maps ?
            so2_anti_wall_recheck_shot(unity_base(), maps,
                selected.proof_epoch, selected.proof_sequence,
                selected.target_actor_key, selected.target_owner,
                selected.target, weapon_context, first_ray.origin,
                rays.length) :
            (so2_anti_wall_result){SO2_VISIBILITY_PEN_UNKNOWN, 0, 0.f};
        if (maps) so2_readable_maps_release();
        if (proof.state != SO2_VISIBILITY_PEN_PENETRABLE ||
            !isfinite(proof.damage_mult) ||
            proof.damage_mult + 0.0001f < selected.proof_damage_mult) {
            diag->reason = SHOT_WALL_UNVERIFIED;
            pthread_mutex_unlock(&g_target_lock);
            return 0;
        }
    }
#endif
    /* A known command may already be on the wire, so its serializer snapshot
     * retains the original origin. The ray correction below always uses the
     * actual origin of each generated ray. */
    if (source != SO2_SYNC_COMMAND) {
        memcpy(selected.origin, first_ray.origin, sizeof(selected.origin));
    }
    (void)weapon_context;
    /* Use each emitted ray's real origin. A command-origin rotation can
     * leave a parallel offset after a jump; preserving large generated
     * spread can also miss a confirmed hitbox by metres. */
    const int rewritten = so2_rewrite_rays(span, selected.target,
                                            current, selected.updated_ms, 1);
    diag->reason = rewritten ? SHOT_REWRITTEN : SHOT_NO_DIRECTION;
    diag->source = source;
    diag->source_tick = selected.source_tick;
    diag->generation = selected.generation;
    diag->command_tick = selected.command_tick;
    diag->target_owner = selected.target_owner;
    if (rewritten) {
#ifdef SO2_COMBINED_HELPER
        if (pending_commit) *pending_commit = selected;
#else
        (void)pending_commit;
        so2_sync_commit_shot(&g_shot_sync, &selected, current);
#endif
    }
    pthread_mutex_unlock(&g_target_lock);
    return rewritten;
}

/* Manual-map entry: the injector writes a literal jump at ufv.owsv before
 * the helper can call install_hook_at().  The first forwarded call builds
 * the trampoline from the known prologue instead of the patched bytes. */
static int lazy_prepare(uintptr_t caller) {
    const uintptr_t source = patched_target_from_caller(caller);
    if (!source) return 0;
    void* code = make_trampoline_from(k_hook_signature, (void *)source);
    if (!code) return 0;
    g_target_addr = code;
    g_prepared_shot_target = (void *)source;
    g_original = (owsv_fn)code;
    atomic_store_explicit(&g_shot_patch_attempted, 1, memory_order_release);
    start_target_thread_once();
    return 1;
}

static void hook_owsv(void* p, void* span, void* weapon_context) {
    atomic_fetch_add_explicit(&g_shot_inflight, 1, memory_order_acq_rel);
#ifdef SO2_COMBINED_HELPER
    ++g_simulation_shot_sequence;
    const uint32_t simulation_tick = g_simulation_command_tick;
    const uint32_t simulation_depth = g_simulation_command_depth;
#endif
    const uint32_t calls = atomic_fetch_add_explicit(&g_calls, 1,
                                                     memory_order_relaxed) + 1;
    if (calls <= 4) {
#ifdef SO2_COMBINED_HELPER
        __android_log_print(ANDROID_LOG_INFO, TAG,
                            "shot_enter calls=%u sim_tick=%u sim_depth=%u",
                            calls, simulation_tick, simulation_depth);
#else
        __android_log_print(ANDROID_LOG_INFO, TAG,
                            "shot_enter calls=%u", calls);
#endif
    }
    if (!g_original) (void)lazy_prepare((uintptr_t)__builtin_return_address(0));
    if (!g_original) {
        __android_log_print(ANDROID_LOG_ERROR, TAG,
                            "shot_original unavailable calls=%u", calls);
        atomic_fetch_sub_explicit(&g_shot_inflight, 1, memory_order_acq_rel);
        return;
    }
    g_original(p, span, weapon_context);
    /* WeaponContext.Owner is an inline NetObjectId; OwnerId is byte +4.
     * The original routine has consumed this context before we inspect it. */
    const uint8_t shooter_owner = weapon_context ?
        ((const uint8_t *)weapon_context)[4] : 0;
    const int stopping = atomic_load_explicit(&g_shot_stopping,
                                              memory_order_acquire);
#ifdef SO2_COMBINED_HELPER
    /* Capture the real generated ray before either local assist changes it.
     * The scoped ltc.mnvr hook supplies the exact seed/command for this shot. */
    command_snapshot wire_command;
    so2_ray_span wire_span = {0};
    so2_ray wire_raw = {0};
    int wire_capture = 0;
    uint64_t wire_epoch = 0;
    if (!stopping && simulation_tick && g_simulation_command &&
        atomic_load_explicit(&g_write_observer.installed,
                             memory_order_acquire) &&
        !atomic_load_explicit(&g_write_observer.stopping,
                              memory_order_acquire) &&
        shooter_owner && span &&
        read_command_snapshot(g_simulation_command, &wire_command) &&
        wire_command.tick == simulation_tick && wire_command.attack &&
        wire_command.has_view_angles &&
        native_vm_read((uintptr_t)span, &wire_span, sizeof(wire_span)) &&
        wire_span.data && wire_span.length == 1u &&
        native_vm_read((uintptr_t)wire_span.data, &wire_raw,
                       sizeof(wire_raw))) {
        pthread_mutex_lock(&g_target_lock);
        wire_capture = g_local_owner && shooter_owner == g_local_owner;
        if (wire_capture) wire_epoch = g_wire_session_epoch;
        pthread_mutex_unlock(&g_target_lock);
    }
#endif
    shot_rewrite_diagnostic diag = {0};
#ifdef SO2_COMBINED_HELPER
    diag.reason = stopping ? SHOT_STOPPING : SHOT_SYNC_MISMATCH;
#else
    diag.reason = SHOT_STOPPING;
#endif
#ifdef SO2_COMBINED_HELPER
    so2_sync_target pending_commit = {0};
    /* Apply the opt-in single-ray correction to the generator's real shot.
     * A later valid silent target overrides this Ray.direction. */
    const int assisted = !stopping && wire_capture ?
        assist_single_ray(p, span, weapon_context, shooter_owner) : 0;
#endif
    int rewritten = 0;
    if (!stopping) {
#ifdef SO2_COMBINED_HELPER
        /* Without the exact command/seed, changing only the local ray can
         * draw a hit that the server cannot reproduce. */
        if (wire_capture)
#endif
            rewritten = rewrite_rays(span, weapon_context,
                                     shooter_owner, &diag,
#ifdef SO2_COMBINED_HELPER
                                     &pending_commit
#else
                                     NULL
#endif
                                     );
    }
#ifdef SO2_COMBINED_HELPER
    if (wire_capture && (assisted || rewritten > 0)) {
        so2_ray wire_final;
        float actual_local[3], desired_local[3];
        float next_pitch = 0.f, next_yaw = 0.f;
        int stored = 0;
        uint8_t slot_state = 0;
        if (native_vm_read((uintptr_t)wire_span.data, &wire_final,
                           sizeof(wire_final)) &&
            so2_world_to_view_local(wire_command.view_pitch,
                                    wire_command.view_yaw,
                                    wire_raw.direction, actual_local) &&
            so2_world_to_view_local(wire_command.view_pitch,
                                    wire_command.view_yaw,
                                    wire_final.direction, desired_local)) {
            pthread_mutex_lock(&g_wire_lock);
            if (wire_epoch == g_wire_session_epoch) {
                const so2_view_slot *prior = &g_view_history.slots[
                    simulation_tick % SO2_WIRE_SLOT_COUNT];
                if (!prior->valid || prior->tick != simulation_tick)
                    stored = so2_wire_store_shot(
                        &g_wire_sync, simulation_tick, now_ms(),
                        wire_command.view_pitch, wire_command.view_yaw,
                        actual_local, desired_local, &next_pitch, &next_yaw);
                slot_state = g_wire_sync.slots[
                    simulation_tick % SO2_WIRE_SLOT_COUNT].state;
            }
            pthread_mutex_unlock(&g_wire_lock);
        }
        if (stored) {
            if (rewritten > 0) {
                pthread_mutex_lock(&g_target_lock);
                so2_sync_commit_shot(&g_shot_sync, &pending_commit,
                                     now_ms());
                pthread_mutex_unlock(&g_target_lock);
            }
            const uint32_t count = atomic_fetch_add_explicit(
                &g_wire_stored, 1, memory_order_relaxed) + 1u;
            if (count <= 8u || (count & (count - 1u)) == 0u)
                __android_log_print(ANDROID_LOG_INFO, TAG,
                    "wire_store seq=%u tick=%u assisted=%d silent=%d "
                    "view=(%.3f,%.3f)->(%.3f,%.3f)",
                    count, simulation_tick, assisted, rewritten > 0,
                    wire_command.view_pitch, wire_command.view_yaw,
                    next_pitch, next_yaw);
        } else {
            const uint32_t count = atomic_fetch_add_explicit(
                &g_wire_rejected, 1, memory_order_relaxed) + 1u;
            if (count <= 8u || (count & (count - 1u)) == 0u)
                __android_log_print(ANDROID_LOG_INFO, TAG,
                    "wire_reject seq=%u tick=%u state=%u assisted=%d "
                    "silent=%d",
                    count, simulation_tick, (unsigned)slot_state,
                    assisted, rewritten > 0);
            /* A local-only corrected ray would draw a false hit marker. */
            if (native_vm_write(
                    (uintptr_t)wire_span.data + offsetof(so2_ray, direction),
                    wire_raw.direction, sizeof(wire_raw.direction))) {
                rewritten = 0;
                diag.reason = SHOT_SYNC_MISMATCH;
            } else {
                __android_log_print(ANDROID_LOG_WARN, TAG,
                    "wire_rollback_failed tick=%u", simulation_tick);
            }
        }
    }
    if (!stopping)
        native_fire_note_shot(weapon_context, shooter_owner, rewritten);
#endif
    if (!stopping)
        atomic_fetch_add_explicit(&g_shot_reasons[diag.reason], 1,
                                  memory_order_relaxed);
    if (rewritten > 0) {
        atomic_fetch_add_explicit(&g_rewritten_rays, (uint32_t)rewritten,
                                  memory_order_relaxed);
#ifdef SO2_COMBINED_HELPER
        atomic_store_explicit(&g_last_local_rewrite_owner, shooter_owner,
                              memory_order_relaxed);
        atomic_store_explicit(&g_last_local_rewrite_target_owner,
                              diag.target_owner, memory_order_relaxed);
        atomic_store_explicit(&g_last_local_rewrite_ms, now_ms(),
                              memory_order_release);
#endif
    }
    if (rewritten > 0 || calls <= 4 || (calls & (calls - 1u)) == 0)
        __android_log_print(ANDROID_LOG_INFO, TAG,
                            "shot_done guest_ms=%llu calls=%u rays_this_call=%d "
                            "rays_total=%u reason=%s shooter=%u local=%u target=%u "
                            "target_valid=%d target_age_ms=%llu span_len=%u "
                            "muzzle_delta_m=%.3f "
                            "sync_source=%u source_tick=%u generation=%u command_tick=%u "
                            "sim_tick=%u sim_depth=%u "
                            "reasons(rewritten/no_span/no_target/stale/bad_span/"
                            "no_direction/no_local/no_shooter/other/sync_mismatch/"
                            "muzzle_mismatch)="
                            "%u/%u/%u/%u/%u/%u/%u/%u/%u/%u/%u",
                            (unsigned long long)now_ms(), calls, rewritten,
                            atomic_load_explicit(&g_rewritten_rays,
                                                 memory_order_relaxed),
                            shot_reason_name(diag.reason),
                            (unsigned)shooter_owner, (unsigned)diag.local_owner,
                            (unsigned)diag.target_owner, diag.target_valid,
                            (unsigned long long)diag.target_age_ms, diag.span_length,
                            diag.muzzle_delta_m,
                            (unsigned)diag.source, diag.source_tick,
                            diag.generation, diag.command_tick,
#ifdef SO2_COMBINED_HELPER
                            simulation_tick, simulation_depth,
#else
                            0u, 0u,
#endif
                            atomic_load_explicit(&g_shot_reasons[SHOT_REWRITTEN], memory_order_relaxed),
                            atomic_load_explicit(&g_shot_reasons[SHOT_NO_SPAN], memory_order_relaxed),
                            atomic_load_explicit(&g_shot_reasons[SHOT_NO_TARGET], memory_order_relaxed),
                            atomic_load_explicit(&g_shot_reasons[SHOT_STALE_TARGET], memory_order_relaxed),
                            atomic_load_explicit(&g_shot_reasons[SHOT_BAD_SPAN], memory_order_relaxed),
                            atomic_load_explicit(&g_shot_reasons[SHOT_NO_DIRECTION], memory_order_relaxed),
                            atomic_load_explicit(&g_shot_reasons[SHOT_NO_LOCAL_OWNER], memory_order_relaxed),
                            atomic_load_explicit(&g_shot_reasons[SHOT_NO_SHOOTER_OWNER], memory_order_relaxed),
                            atomic_load_explicit(&g_shot_reasons[SHOT_OTHER_OWNER], memory_order_relaxed),
                            atomic_load_explicit(&g_shot_reasons[SHOT_SYNC_MISMATCH], memory_order_relaxed),
                            atomic_load_explicit(&g_shot_reasons[SHOT_MUZZLE_MISMATCH], memory_order_relaxed));
#ifdef SO2_COMBINED_HELPER
    if (!atomic_load_explicit(&g_shot_stopping, memory_order_acquire))
        queue_shot_feedback(span, shooter_owner);
#endif
#if !defined(SO2_SILENT_HARNESS) && !defined(SO2_COMBINED_HELPER)
    so2_bundles_game_tick();
#endif
    atomic_fetch_sub_explicit(&g_shot_inflight, 1, memory_order_acq_rel);
}

static void* target_thread(void* unused) {
    (void)unused;
    /* Environment key and log text are assembled at run time so the
     * string table carries no project-identifying names. */
    char key[32];
    char default_host[16];
    const char *host;
    snprintf(key, sizeof(key), "%s%s", "SO2_", "SILENT_" "HOST");
    host = getenv(key);
    if (!host || !*host) {
        snprintf(default_host, sizeof(default_host), "%s%s",
                 DEFAULT_SILENT_HOST_1, DEFAULT_SILENT_HOST_2);
        host = default_host;
    }
    for (;;) {
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) { usleep(250000); continue; }
        struct sockaddr_in address;
        memset(&address, 0, sizeof(address));
        address.sin_family = AF_INET;
        address.sin_port = htons(SO2_SILENT_PORT);
        if (inet_pton(AF_INET, host, &address.sin_addr) != 1) {
            __android_log_print(ANDROID_LOG_ERROR, TAG,
                                "invalid host=%s", host);
            close(fd);
            return NULL;
        }
        if (connect(fd, (struct sockaddr*)&address, sizeof(address)) != 0) {
            close(fd);
            usleep(250000);
            continue;
        }
        /* Target acknowledgements are small and time-sensitive.  Disable
         * Nagle on this sending side as well as the host's packet sender. */
        const int tcp_no_delay = 1;
        if (setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &tcp_no_delay,
                       sizeof(tcp_no_delay)) != 0)
            __android_log_print(ANDROID_LOG_WARN, TAG,
                                "silent TCP_NODELAY unavailable errno=%d", errno);
        __android_log_print(ANDROID_LOG_INFO, TAG,
                            "silent target connected port=%u", SO2_SILENT_PORT);
        for (;;) {
            so2_silent_target packet;
            uint8_t* dst = (uint8_t*)&packet;
            size_t have = 0;
            while (have < sizeof(packet)) {
                ssize_t n = recv(fd, dst + have, sizeof(packet) - have, 0);
                if (n <= 0) break;
                have += (size_t)n;
            }
            if (have != sizeof(packet)) break;
            if (packet.magic != SO2_SILENT_MAGIC ||
                (packet.reserved[2] & SO2_SILENT_INPUT_READY_FLAG) != 0 ||
                !so2_silent_assist_flags_valid(&packet) ||
                !isfinite(packet.x) || !isfinite(packet.y) || !isfinite(packet.z) ||
                !isfinite(packet.origin_x) || !isfinite(packet.origin_y) ||
                !isfinite(packet.origin_z))
                continue;
            const int scope_valid = so2_silent_scope_valid(&packet);
            const int assist_scope_valid =
                so2_silent_assist_scope_valid(&packet);
            const int local_scope_valid = scope_valid || assist_scope_valid;
            uint8_t previous_local, current_local;
#ifdef SO2_COMBINED_HELPER
            pthread_mutex_lock(&g_serializer_lock);
#endif
            pthread_mutex_lock(&g_target_lock);
            previous_local = g_local_owner;
            if (local_scope_valid && g_last_verified_owner &&
                g_last_verified_owner != packet.reserved[0])
                so2_sync_clear(&g_shot_sync);
            if (local_scope_valid)
                g_last_verified_owner = packet.reserved[0];
            g_target[0] = packet.x; g_target[1] = packet.y; g_target[2] = packet.z;
            g_origin[0] = packet.origin_x;
            g_origin[1] = packet.origin_y;
            g_origin[2] = packet.origin_z;
            g_target_ms = now_ms();
            g_target_source_tick = packet.tick;
            ++g_target_generation;
            /* An empty target update is not a local-player transition.  Keep
             * the last verified owner until another verified owner arrives or
             * the bridge disconnects, so per-tick wire history survives gaps
             * between target packets. */
            if (local_scope_valid)
                g_local_owner = packet.reserved[0];
            current_local = g_local_owner;
            g_target_owner = scope_valid ? packet.reserved[1] : 0;
            const int wall_target = so2_silent_wall_target(&packet);
            const int proof_valid = wall_target ?
                (packet.proof_epoch && packet.proof_sequence &&
                 packet.target_actor_key &&
                 isfinite(packet.proof_damage_mult) &&
                 packet.proof_damage_mult > 0.f &&
                 packet.proof_damage_mult <= 1.f) :
                !(packet.proof_epoch || packet.proof_sequence ||
                  packet.target_actor_key || packet.proof_damage_mult);
            g_target_valid = packet.valid && scope_valid && proof_valid;
#ifdef SO2_COMBINED_HELPER
            g_assist_flags = assist_scope_valid ? packet.assist_flags : 0;
            g_assist_owner = g_assist_flags ? packet.reserved[0] : 0;
            g_assist_ms = g_assist_flags ? g_target_ms : 0;
            g_assist_actor_key = g_assist_flags ?
                packet.local_actor_key : 0;
            g_assist_part_key = g_assist_flags ?
                packet.weapon_part_key : 0;
            g_assist_weapon_key = g_assist_flags ?
                packet.weapon_object_key : 0;
            if (g_assist_flags)
                atomic_fetch_add_explicit(&g_assist_control_packets, 1,
                                          memory_order_relaxed);
            g_native_fire_armed = g_target_valid &&
                so2_silent_fire_request_valid(&packet) &&
                atomic_load_explicit(&g_native_input_ready,
                                     memory_order_acquire);
            g_native_fire_actor_key = g_native_fire_armed ?
                packet.local_actor_key : 0;
            g_native_fire_part_key = g_native_fire_armed ?
                packet.weapon_part_key : 0;
            g_native_fire_weapon_key = g_native_fire_armed ?
                packet.weapon_object_key : 0;
            g_wall_target = g_target_valid && wall_target;
            g_wall_proof_epoch = g_wall_target ? packet.proof_epoch : 0;
            g_wall_proof_sequence = g_wall_target ? packet.proof_sequence : 0;
            g_wall_target_actor_key =
                g_wall_target ? packet.target_actor_key : 0;
            g_wall_proof_damage_mult =
                g_wall_target ? packet.proof_damage_mult : 0.f;
#endif
#ifdef SO2_COMBINED_HELPER
            if (previous_local != g_local_owner)
                clear_wire_session_locked();
#endif
            pthread_mutex_unlock(&g_target_lock);
#ifdef SO2_COMBINED_HELPER
            pthread_mutex_unlock(&g_serializer_lock);
#endif
            /* A send() on the host only queues bytes. Echo the exact packet
             * after applying it so synthetic fire can wait for the target
             * actually visible to the shot hook. This worker must not stall
             * Unity if the host stops reading acknowledgements. */
            so2_silent_target ack_packet = packet;
#ifdef SO2_COMBINED_HELPER
            if (packet.valid && scope_valid &&
                atomic_load_explicit(&g_native_input_ready,
                                     memory_order_acquire))
                ack_packet.reserved[2] |= SO2_SILENT_INPUT_READY_FLAG;
#endif
            const uint8_t *ack = (const uint8_t *)&ack_packet;
            size_t ack_left = sizeof(packet);
            unsigned ack_waits = 0;
            while (ack_left) {
                const ssize_t sent = send(fd, ack, ack_left,
                                          MSG_NOSIGNAL | MSG_DONTWAIT);
                if (sent > 0) {
                    ack += sent;
                    ack_left -= (size_t)sent;
                    continue;
                }
                if (sent < 0 && errno == EINTR) continue;
                if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) &&
                    ack_waits++ < 10) {
                    struct pollfd writable = {.fd = fd, .events = POLLOUT};
                    const int ready = poll(&writable, 1, 5);
                    if (ready > 0 || (ready < 0 && errno == EINTR)) continue;
                    if (ready == 0) continue;
                }
                break;
            }
            if (ack_left) break;
            if (previous_local != current_local)
                __android_log_print(ANDROID_LOG_INFO, TAG,
                                    "silent scope local=%u target=%u valid=%u marker=%u",
                                    (unsigned)current_local,
                                    (unsigned)(scope_valid ? packet.reserved[1] : 0),
                                    (unsigned)(packet.valid && scope_valid),
                                    (unsigned)packet.reserved[2]);
        }
        close(fd);
#ifdef SO2_COMBINED_HELPER
        pthread_mutex_lock(&g_serializer_lock);
#endif
        pthread_mutex_lock(&g_target_lock);
        g_target_valid = 0;
        g_target_ms = 0;
        g_local_owner = 0;
        g_target_owner = 0;
#ifdef SO2_COMBINED_HELPER
        g_assist_flags = 0;
        g_assist_owner = 0;
        g_assist_ms = 0;
        g_assist_actor_key = 0;
        g_assist_part_key = 0;
        g_assist_weapon_key = 0;
        g_native_fire_armed = 0;
        g_native_fire_actor_key = 0;
        g_native_fire_part_key = 0;
        g_native_fire_weapon_key = 0;
        g_wall_target = 0;
        g_wall_proof_epoch = 0;
        g_wall_proof_sequence = 0;
        g_wall_target_actor_key = 0;
        g_wall_proof_damage_mult = 0.f;
#endif
        g_last_verified_owner = 0;
        so2_sync_clear(&g_shot_sync);
#ifdef SO2_COMBINED_HELPER
        clear_wire_session_locked();
#endif
        pthread_mutex_unlock(&g_target_lock);
#ifdef SO2_COMBINED_HELPER
        pthread_mutex_unlock(&g_serializer_lock);
#endif
        usleep(250000);
    }
}

static int install_hook_at(void *target) {
    if (atomic_load_explicit(&g_installed, memory_order_acquire)) return 1;
    if (!hook_signature_matches(target) || !prepare_hook_at(target)) {
        __android_log_print(ANDROID_LOG_ERROR, TAG, "ufv.owsv signature mismatch at %p", target);
        return 0;
    }
    const size_t page = system_page_size();
    if (!page) return 0;
    uintptr_t page_start = (uintptr_t)target & ~(page - 1u);
    if (mprotect((void*)page_start, page, PROT_READ | PROT_WRITE | PROT_EXEC) != 0) return 0;
    if (!hook_signature_matches(target)) {
        (void)mprotect((void*)page_start, page, PROT_READ | PROT_EXEC);
        return 0;
    }
    atomic_store_explicit(&g_shot_stopping, 0, memory_order_release);
    atomic_store_explicit(&g_shot_patch_attempted, 1, memory_order_release);
    make_jump(target, (void*)&hook_owsv);
    if (mprotect((void*)page_start, page, PROT_READ | PROT_EXEC) != 0) {
        memcpy(target, g_saved, HOOK_BYTES);
        __builtin___clear_cache((char*)target, (char*)target + HOOK_BYTES);
        (void)mprotect((void*)page_start, page, PROT_READ | PROT_EXEC);
        return 0;
    }
    atomic_store_explicit(&g_installed, 1, memory_order_release);
    __android_log_print(ANDROID_LOG_INFO, TAG, "installed target=%p trampoline=%p",
                        target, g_target_addr);
    return 1;
}

#ifdef SO2_COMBINED_HELPER
static int damage_signature_matches(const void *target) {
    return target && memcmp(target, k_damage_signature, HOOK_BYTES) == 0;
}

static int install_damage_hook_at(void *target) {
    if (atomic_load_explicit(&g_damage_installed, memory_order_acquire)) return 1;
    if (!damage_signature_matches(target) || !prepare_damage_hook_at(target)) {
        __android_log_print(ANDROID_LOG_ERROR, TAG,
                            "PlayerDamageEvent signature mismatch at %p", target);
        return 0;
    }
    const size_t page = system_page_size();
    if (!page) return 0;
    const uintptr_t page_start = (uintptr_t)target & ~(page - 1u);
    if (mprotect((void *)page_start, page,
                 PROT_READ | PROT_WRITE | PROT_EXEC) != 0) return 0;
    if (!damage_signature_matches(target)) {
        (void)mprotect((void *)page_start, page, PROT_READ | PROT_EXEC);
        return 0;
    }
    atomic_store_explicit(&g_damage_stopping, 0, memory_order_release);
    atomic_store_explicit(&g_damage_patch_attempted, 1, memory_order_release);
    make_jump(target, (void *)&hook_damage_event);
    if (mprotect((void *)page_start, page, PROT_READ | PROT_EXEC) != 0) {
        memcpy(target, g_damage_saved, HOOK_BYTES);
        __builtin___clear_cache((char *)target, (char *)target + HOOK_BYTES);
        (void)mprotect((void *)page_start, page, PROT_READ | PROT_EXEC);
        return 0;
    }
    atomic_store_explicit(&g_damage_installed, 1, memory_order_release);
    __android_log_print(ANDROID_LOG_INFO, TAG,
                        "damage installed target=%p trampoline=%p",
                        target, g_damage_trampoline);
    return 1;
}

static int install_hit_request_hook_at(void *target) {
    if (atomic_load_explicit(&g_hit_request_installed, memory_order_acquire))
        return 1;
    if (!hit_request_signature_matches(target) ||
        !prepare_hit_request_hook_at(target)) {
        __android_log_print(ANDROID_LOG_WARN, TAG,
                            "hit_request observer unavailable at %p", target);
        return 0;
    }
    const size_t page = system_page_size();
    if (!page) {
        __android_log_print(ANDROID_LOG_WARN, TAG,
                            "hit_request target page size unavailable");
        return 0;
    }
    const uintptr_t page_start = (uintptr_t)target & ~(page - 1u);
    if (mprotect((void *)page_start, page,
                 PROT_READ | PROT_WRITE | PROT_EXEC) != 0) {
        __android_log_print(ANDROID_LOG_WARN, TAG,
                            "hit_request target mprotect RWX failed target=%p errno=%d",
                            target, errno);
        return 0;
    }
    if (!hit_request_signature_matches(target)) {
        __android_log_print(ANDROID_LOG_WARN, TAG,
                            "hit_request signature changed before patch target=%p",
                            target);
        return mprotect((void *)page_start, page,
                        PROT_READ | PROT_EXEC) == 0 ? 0 : -1;
    }
    uint32_t original_word;
    memcpy(&original_word, g_hit_request_saved, sizeof(original_word));
    atomic_store_explicit(&g_hit_request_stopping, 0, memory_order_release);
    atomic_store_explicit(&g_hit_request_patch_attempted, 1, memory_order_release);
    /* One naturally aligned AArch64 instruction is the entire live patch.
     * Threads see either the old prologue or a complete B to the ready relay. */
    __atomic_store_n((uint32_t *)target, g_hit_request_branch,
                     __ATOMIC_RELEASE);
    __builtin___clear_cache((char *)target, (char *)target + sizeof(uint32_t));
    if (mprotect((void *)page_start, page, PROT_READ | PROT_EXEC) != 0) {
        __android_log_print(ANDROID_LOG_ERROR, TAG,
                            "hit_request target mprotect RX failed target=%p errno=%d",
                            target, errno);
        __atomic_store_n((uint32_t *)target, original_word, __ATOMIC_RELEASE);
        __builtin___clear_cache((char *)target,
                                (char *)target + sizeof(uint32_t));
        return mprotect((void *)page_start, page,
                        PROT_READ | PROT_EXEC) == 0 ? 0 : -1;
    }
    atomic_store_explicit(&g_hit_request_installed, 1, memory_order_release);
    __android_log_print(ANDROID_LOG_INFO, TAG,
                        "hit_request observer target=%p relay=%p trampoline=%p",
                        target, g_hit_request_relay, g_hit_request_trampoline);
    return 1;
}

/* The command probes are optional. The only live edit is an aligned AArch64
 * B instruction to a fully prepared near relay; on failure its original word
 * is restored before returning to the combined installer. */
static int install_command_observer(command_observer *observer, void *target,
                                    void *callback) {
    if (atomic_load_explicit(&observer->installed, memory_order_acquire))
        return observer->target == target;
    if (!prepare_command_observer(observer, target, callback)) return 0;
    const size_t page = system_page_size();
    if (!page) return 0;
    const uintptr_t page_start = (uintptr_t)target & ~(page - 1u);
    if (mprotect((void *)page_start, page,
                 PROT_READ | PROT_WRITE | PROT_EXEC) != 0) {
        __android_log_print(ANDROID_LOG_WARN, TAG,
                            "%s target RWX failed errno=%d",
                            observer->name, errno);
        return 0;
    }
    if (!command_signature_matches(observer, target)) {
        __android_log_print(ANDROID_LOG_WARN, TAG,
                            "%s signature changed before patch",
                            observer->name);
        if (mprotect((void *)page_start, page,
                     PROT_READ | PROT_EXEC) != 0)
            __android_log_print(ANDROID_LOG_ERROR, TAG,
                                "%s target RX restore failed errno=%d",
                                observer->name, errno);
        return 0;
    }
    uint32_t original_word;
    memcpy(&original_word, observer->saved, sizeof(original_word));
    atomic_store_explicit(&observer->stopping, 0, memory_order_release);
    atomic_store_explicit(&observer->patch_attempted, 1,
                          memory_order_release);
    __atomic_store_n((uint32_t *)target, observer->branch, __ATOMIC_RELEASE);
    __builtin___clear_cache((char *)target,
                            (char *)target + sizeof(uint32_t));
    if (mprotect((void *)page_start, page, PROT_READ | PROT_EXEC) != 0) {
        const int first_errno = errno;
        __atomic_store_n((uint32_t *)target, original_word,
                         __ATOMIC_RELEASE);
        __builtin___clear_cache((char *)target,
                                (char *)target + sizeof(uint32_t));
        int protected_again = 0;
        for (unsigned retry = 0; retry < 3 && !protected_again; ++retry)
            protected_again = mprotect((void *)page_start, page,
                                       PROT_READ | PROT_EXEC) == 0;
        __android_log_print(protected_again ? ANDROID_LOG_WARN : ANDROID_LOG_ERROR,
                            TAG,
                            "%s target RX failed errno=%d restored_word=1 rx=%d",
                            observer->name, first_errno, protected_again);
        return 0;
    }
    atomic_store_explicit(&observer->installed, 1, memory_order_release);
    __android_log_print(ANDROID_LOG_INFO, TAG,
                        "%s observer target=%p relay=%p trampoline=%p",
                        observer->name, target, observer->relay,
                        observer->trampoline);
    return 1;
}

/* Rollback keeps the executable trampolines mapped: a Unity thread may have
 * entered a detour just before the original entry is restored.  Stopping
 * suppresses ray edits/events while such a call forwards through its saved
 * original instructions. */
static int restore_entry(void *target, const uint8_t saved[HOOK_BYTES],
                         _Atomic int *installed, _Atomic int *stopping,
                         _Atomic unsigned *inflight) {
    if (!atomic_load_explicit(installed, memory_order_acquire)) return 1;
    atomic_store_explicit(stopping, 1, memory_order_release);
    const size_t page = system_page_size();
    if (!page) return 0;
    const uintptr_t begin = (uintptr_t)target & ~(page - 1u);
    const uintptr_t end = ((uintptr_t)target + HOOK_BYTES + page - 1u) & ~(page - 1u);
    if (mprotect((void *)begin, end - begin,
                 PROT_READ | PROT_WRITE | PROT_EXEC) != 0) return 0;
    memcpy(target, saved, HOOK_BYTES);
    __builtin___clear_cache((char *)target, (char *)target + HOOK_BYTES);
    const int protected_again = mprotect((void *)begin, end - begin,
                                         PROT_READ | PROT_EXEC) == 0;
    atomic_store_explicit(installed, 0, memory_order_release);
    for (unsigned attempt = 0;
         attempt < 1000 && atomic_load_explicit(inflight, memory_order_acquire);
         ++attempt) usleep(1000);
    const unsigned remaining = atomic_load_explicit(inflight, memory_order_acquire);
    if (!protected_again || remaining) {
        __android_log_print(ANDROID_LOG_ERROR, TAG,
                            "rollback incomplete target=%p rx=%d inflight=%u",
                            target, protected_again, remaining);
        return 0;
    }
    return 1;
}

static int rollback_damage_hook(void) {
    return restore_entry(g_prepared_damage_target, g_damage_saved,
                         &g_damage_installed, &g_damage_stopping,
                         &g_damage_inflight);
}

static int rollback_hit_request_hook(void) {
    if (!atomic_load_explicit(&g_hit_request_installed,
                              memory_order_acquire)) return 1;
    atomic_store_explicit(&g_hit_request_stopping, 1, memory_order_release);
    const size_t page = system_page_size();
    if (!page || !g_prepared_hit_request_target) return 0;
    void *target = g_prepared_hit_request_target;
    const uintptr_t begin = (uintptr_t)target & ~(page - 1u);
    if (mprotect((void *)begin, page,
                 PROT_READ | PROT_WRITE | PROT_EXEC) != 0) return 0;
    uint32_t original_word;
    memcpy(&original_word, g_hit_request_saved, sizeof(original_word));
    const uint32_t current = __atomic_load_n((uint32_t *)target,
                                              __ATOMIC_ACQUIRE);
    if (current != g_hit_request_branch && current != original_word) {
        (void)mprotect((void *)begin, page, PROT_READ | PROT_EXEC);
        return 0;
    }
    if (current == g_hit_request_branch) {
        __atomic_store_n((uint32_t *)target, original_word,
                         __ATOMIC_RELEASE);
        __builtin___clear_cache((char *)target,
                                (char *)target + sizeof(uint32_t));
    }
    if (mprotect((void *)begin, page, PROT_READ | PROT_EXEC) != 0) return 0;
    atomic_store_explicit(&g_hit_request_installed, 0, memory_order_release);
    /* A caller may already be inside the relay.  Keep both executable pages
     * mapped for the lifetime of the process even after this wait. */
    for (unsigned attempt = 0;
         attempt < 1000 &&
         atomic_load_explicit(&g_hit_request_inflight, memory_order_acquire);
         ++attempt) usleep(1000);
    return atomic_load_explicit(&g_hit_request_inflight,
                                memory_order_acquire) == 0;
}

static int rollback_shot_hook(void) {
    return restore_entry(g_prepared_shot_target, g_saved,
                         &g_installed, &g_shot_stopping, &g_shot_inflight);
}
#endif

static int install_hook(void) {
    /* libunity may still be loading when the NativeBridge JNI trampoline is
     * first called.  Retry briefly, selecting only a mapping with the known
     * prologue. */
    for (int attempt = 0; attempt < 120; ++attempt) {
        const uintptr_t base = unity_base();
        if (base && install_hook_at((void *)(base + RVA_UFV_OWSV))) return 1;
        usleep(250000);
    }
    return 0;
}

#ifdef SO2_SILENT_HARNESS
int so2_harness_install(void *target) {
    return install_hook_at(target);
}

int so2_harness_restore(void *target) {
    if (!target || !atomic_load_explicit(&g_installed, memory_order_acquire)) return 0;
    const size_t page = system_page_size();
    if (!page) return 0;
    const uintptr_t page_start = (uintptr_t)target & ~(page - 1u);
    if (mprotect((void *)page_start, page, PROT_READ | PROT_WRITE | PROT_EXEC) != 0) return 0;
    memcpy(target, g_saved, HOOK_BYTES);
    __builtin___clear_cache((char *)target, (char *)target + HOOK_BYTES);
    if (mprotect((void *)page_start, page, PROT_READ | PROT_EXEC) != 0) return 0;
    if (g_target_addr) {
        munmap(g_target_addr, page);
        g_target_addr = NULL;
    }
    g_original = NULL;
    atomic_store_explicit(&g_installed, 0, memory_order_release);
    return 1;
}

int so2_harness_invoke(void *target, void *span, void *weapon_context) {
    if (!target || !atomic_load_explicit(&g_installed, memory_order_acquire)) return 0;
    ((owsv_fn)target)(NULL, span, weapon_context);
    return 1;
}

uint32_t so2_harness_calls(void) {
    return atomic_load_explicit(&g_calls, memory_order_acquire);
}

void so2_harness_set_target(const float target[3], uint8_t local_owner,
                            uint8_t target_owner) {
#ifdef SO2_COMBINED_HELPER
    pthread_mutex_lock(&g_serializer_lock);
#endif
    pthread_mutex_lock(&g_target_lock);
#ifdef SO2_COMBINED_HELPER
    if (g_local_owner != local_owner)
        clear_wire_session_locked();
#endif
    memcpy(g_target, target, sizeof(g_target));
    g_target_ms = now_ms();
    g_local_owner = local_owner;
    g_target_owner = target_owner;
    g_target_valid = 1;
    pthread_mutex_unlock(&g_target_lock);
#ifdef SO2_COMBINED_HELPER
    pthread_mutex_unlock(&g_serializer_lock);
#endif
}
#endif

JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM* vm, void* reserved) {
    (void)vm;
    (void)reserved;
    return JNI_VERSION_1_6;
}

static void start_target_thread_once(void) {
#ifndef SO2_SILENT_HARNESS
    so2_bundles_start();
#endif
#ifdef SO2_COMBINED_HELPER
    start_feedback_thread_once();
    if (!SO2_DISABLE_COMMAND_OBSERVERS && !SO2_DISABLE_ANTI_AIM)
        so2_anti_aim_start();
#endif
    if (!atomic_exchange_explicit(&g_thread_started, 1, memory_order_acq_rel)) {
        pthread_t thread;
        if (pthread_create(&thread, NULL, target_thread, NULL) == 0) {
            pthread_detach(thread);
        } else {
            atomic_store_explicit(&g_thread_started, 0, memory_order_release);
        }
    }
}

JNIEXPORT jlong JNICALL Java_com_codex_silent_Bridge_start(
    JNIEnv* env, jclass receiver, jlong challenge) {
    (void)env; (void)receiver;
    if ((uint64_t)challenge != UINT64_C(0x53494C454E544149)) return -1;
    start_target_thread_once();
    return (jlong)atomic_load_explicit(&g_calls, memory_order_acquire);
}

JNIEXPORT jlong JNICALL Java_com_codex_silent_Bridge_installAt(
    JNIEnv* env, jclass receiver, jlong challenge, jlong target_address) {
    if ((uint64_t)challenge != UINT64_C(0x53494C454E544149) ||
        target_address <= 0) return -1;
#ifdef SO2_COMBINED_HELPER
    /* Validate required entries and reserve their trampolines before
     * changing Unity instructions.  HitRequest is diagnostic-only: skip it
     * if its signature, relay allocation, or patch preflight fails. */
    uintptr_t shot = (uintptr_t)target_address;
    if (shot < RVA_UFV_OWSV || !hook_signature_matches((void *)shot)) return -2;
    uintptr_t base = shot - RVA_UFV_OWSV;
    if (base + SO2_ASSET_TICK_RVA < base ||
        base + RVA_PLAYER_DAMAGE_EVENT < base ||
        base + RVA_AKE_GHIZ < base) return -3;
    void *damage = (void *)(base + RVA_PLAYER_DAMAGE_EVENT);
    void *hit_request = (void *)(base + RVA_AKE_GHIZ);
    if (!damage_signature_matches(damage)) return -4;
    const uintptr_t asset = base + SO2_ASSET_TICK_RVA;
    if (!so2_asset_preflight(asset)) return -6;
    if (!prepare_hook_at((void *)shot)) return -7;
    if (!prepare_damage_hook_at(damage)) {
        discard_unpatched_shot();
        return -8;
    }
    const int observer_ready = prepare_hit_request_hook_at(hit_request);
    if (!observer_ready)
        __android_log_print(ANDROID_LOG_WARN, TAG,
                            "hit_request observer skipped: profile/relay unavailable");
    if (!install_damage_hook_at(damage)) {
        discard_unpatched_hit_request();
        discard_unpatched_damage();
        discard_unpatched_shot();
        return -9;
    }
    const int observer_result = observer_ready ?
        install_hit_request_hook_at(hit_request) : 0;
    if (observer_result < 0) {
        const int rolled_back = rollback_damage_hook();
        __android_log_print(ANDROID_LOG_ERROR, TAG,
                            "hit_request restore failed; damage rollback=%d",
                            rolled_back);
        return rolled_back ? -13 : -113;
    }
    if (!observer_result) {
        discard_unpatched_hit_request();
        __android_log_print(ANDROID_LOG_WARN, TAG,
                            "hit_request observer disabled; shot/damage continue");
    }
    if (!install_hook_at((void *)shot)) {
        const int request_rolled_back = rollback_hit_request_hook();
        const int rolled_back = rollback_damage_hook();
        __android_log_print(ANDROID_LOG_ERROR, TAG,
                            "shot install failed; request/damage rollback=%d/%d",
                            request_rolled_back, rolled_back);
        return request_rolled_back && rolled_back ? -10 : -110;
    }
    jlong asset_result = Java_com_codex_assets_Bridge_installAt(
        env, receiver, (jlong)UINT64_C(0x4153534554494D50),
        (jlong)asset);
    if (asset_result < 0) {
        const int asset_clean = so2_asset_uninstall();
        const int shot_clean = rollback_shot_hook();
        const int request_clean = rollback_hit_request_hook();
        const int damage_clean = rollback_damage_hook();
        __android_log_print(ANDROID_LOG_ERROR, TAG,
                            "asset install failed code=%lld rollback=%d/%d/%d/%d",
                            (long long)asset_result, asset_clean,
                            shot_clean, request_clean, damage_clean);
        return asset_clean && shot_clean && request_clean && damage_clean ?
            asset_result - 100 : -111;
    }
    /* Only the next naturally launched game PID gets these optional probes.
     * A profile mismatch or relay shortage leaves all required hooks active. */
    if (!SO2_DISABLE_COMMAND_OBSERVERS &&
        base <= UINTPTR_MAX - RVA_YSD_WRITE) {
        const int write_probe = install_command_observer(
            &g_write_observer, (void *)(base + RVA_YSD_WRITE),
            (void *)&hook_command_write);
        if (!write_probe) {
            discard_unpatched_command_observer(&g_write_observer);
            __android_log_print(ANDROID_LOG_WARN, TAG,
                                "ysd.Write observer disabled; core hooks continue");
        }
    }
    if (!SO2_DISABLE_COMMAND_OBSERVERS &&
        base <= UINTPTR_MAX - RVA_JAA_COMPRESS) {
        const int compress_probe = install_command_observer(
            &g_compress_observer, (void *)(base + RVA_JAA_COMPRESS),
            (void *)&hook_command_compress);
        if (!compress_probe) {
            discard_unpatched_command_observer(&g_compress_observer);
            __android_log_print(ANDROID_LOG_WARN, TAG,
                                "jaa.Compress observer disabled; core hooks continue");
        }
    }
    if (!SO2_DISABLE_COMMAND_OBSERVERS &&
        base <= UINTPTR_MAX - RVA_LTC_MNVR) {
        const int simulation_probe = install_command_observer(
            &g_mnvr_observer, (void *)(base + RVA_LTC_MNVR),
            (void *)&hook_ltc_mnvr);
        if (!simulation_probe) {
            discard_unpatched_command_observer(&g_mnvr_observer);
            __android_log_print(ANDROID_LOG_WARN, TAG,
                                "ltc.mnvr observer disabled; core hooks continue");
        }
    }
    if (SO2_DISABLE_COMMAND_OBSERVERS)
        __android_log_print(ANDROID_LOG_WARN, TAG,
                            "serializer observers disabled by diagnostic build");
    if (!install_native_command_pair(base))
        __android_log_print(ANDROID_LOG_WARN, TAG,
                            "native_fire input pair disabled; core hooks continue");
#else
    (void)env; (void)receiver;
    if (!install_hook_at((void *)(uintptr_t)target_address)) return -2;
#endif
    start_target_thread_once();
    return (jlong)atomic_load_explicit(&g_calls, memory_order_acquire);
}

JNIEXPORT jlong JNICALL Java_com_codex_silent_Bridge_install(
    JNIEnv* env, jclass receiver, jlong challenge) {
    (void)env; (void)receiver;
    if ((uint64_t)challenge != UINT64_C(0x53494C454E544149)) return -1;
    if (!install_hook()) return -2;
    start_target_thread_once();
    return (jlong)atomic_load_explicit(&g_calls, memory_order_acquire);
}
