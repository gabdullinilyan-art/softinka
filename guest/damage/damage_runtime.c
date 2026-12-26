#define _GNU_SOURCE
#include "damage_runtime.h"
#include "damage_protocol.h"
#include "../assets/bundle_profile.h"
#include "../common/readable_maps.h"

#include <android/log.h>
#include <arpa/inet.h>
#include <errno.h>
#include <math.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define DAMAGE_TAG "SO2Damage"
#define DAMAGE_EVALUATE_RVA UINT64_C(0x6D1A26C)
#define DAMAGE_MAX_AGE_MS UINT64_C(250)
#define DAMAGE_MAX_DISTANCE_HUNDREDS 8.0f
#define DAMAGE_MAX_MULTIPLIER 10.0f

/* UnityEngine.AnimationCurve.Evaluate(float), exact first 16 bytes in the
 * pinned 6000.3.13f1 ARM64 libunity.so. */
static const unsigned char k_evaluate_signature[16] = {
    0xe8, 0x0f, 0x1e, 0xfc, 0xfe, 0x07, 0x00, 0xf9,
    0xf4, 0x4f, 0x01, 0xa9, 0x80, 0x02, 0x00, 0xb4
};

typedef struct {
    void *klass;
    void *monitor;
    int32_t length;
    uint16_t chars[];
} damage_managed_string;

typedef float (*damage_evaluate_fn)(const void *, float, const void *);

static _Atomic uintptr_t g_selected_base;
static _Atomic int g_worker_started;
static uintptr_t g_base; /* UnityMain only. */
static int g_profile_state; /* 0 unbound, 1 ready, -1 disabled. UnityMain only. */

static pthread_mutex_t g_mailbox_lock = PTHREAD_MUTEX_INITIALIZER;
static so2_damage_request g_request;
static uint64_t g_request_received_ms;
static int g_request_pending;
static so2_damage_response g_response;
static int g_response_pending;
static unsigned g_query_count;
static const so2_memory_ranges *g_readable_maps; /* Borrowed on UnityMain. */

static uint64_t damage_milliseconds(void) {
    struct timespec stamp;
    if (clock_gettime(CLOCK_MONOTONIC, &stamp)) return 0;
    return (uint64_t)stamp.tv_sec * 1000u + (uint64_t)stamp.tv_nsec / 1000000u;
}

static int damage_address(uintptr_t address) {
    return address >= UINT64_C(0x10000) &&
        address < UINT64_C(0x0001000000000000) && !(address & 7u);
}

static int damage_readable(uintptr_t address, size_t length) {
    return so2_memory_ranges_contains(g_readable_maps, address, length);
}

static int damage_profile_signature(uintptr_t rva) {
    for (size_t i = 0; i < sizeof(ab_signatures) / sizeof(ab_signatures[0]); ++i) {
        if (ab_signatures[i].rva == rva)
            return damage_readable(g_base + rva, 16) &&
                   memcmp((const void *)(g_base + rva), ab_signatures[i].bytes, 16) == 0;
    }
    return 0;
}

static int damage_bind(void) {
    if (g_profile_state) return g_profile_state > 0;
    g_base = atomic_load_explicit(&g_selected_base, memory_order_acquire);
    if (!g_base) return 0;
    if (!damage_profile_signature(AB_main_thread) ||
        !damage_profile_signature(AB_unity_version) ||
        !damage_readable(g_base + DAMAGE_EVALUATE_RVA, sizeof(k_evaluate_signature)) ||
        memcmp((const void *)(g_base + DAMAGE_EVALUATE_RVA), k_evaluate_signature,
               sizeof(k_evaluate_signature)) != 0) goto mismatch;
    if (!((bool (*)(const void *))(g_base + AB_main_thread))(NULL)) return 0;
    damage_managed_string *version =
        ((damage_managed_string *(*)(const void *))(g_base + AB_unity_version))(NULL);
    static const char expected[] = "6000.3.13f1";
    if (!version || !damage_readable((uintptr_t)version,
                                    sizeof(*version) + sizeof(expected) * 2u)) return 0;
    if (version->length != (int32_t)(sizeof(expected) - 1u)) goto mismatch;
    for (size_t i = 0; i < sizeof(expected) - 1u; ++i)
        if (version->chars[i] != (uint16_t)expected[i]) goto mismatch;
    g_profile_state = 1;
    __android_log_print(ANDROID_LOG_INFO, DAMAGE_TAG,
                        "AnimationCurve.Evaluate ready pid=%ld", (long)getpid());
    return 1;
mismatch:
    g_profile_state = -1;
    __android_log_print(ANDROID_LOG_ERROR, DAMAGE_TAG,
                        "Unity damage curve profile mismatch; evaluation disabled");
    return 0;
}

static int damage_reserved_zero(const uint8_t *bytes, size_t length) {
    for (size_t i = 0; i < length; ++i) if (bytes[i]) return 0;
    return 1;
}

static int damage_request_valid(const so2_damage_request *request) {
    if (request->magic != SO2_DAMAGE_REQUEST_MAGIC ||
        request->version != SO2_DAMAGE_VERSION ||
        request->size != sizeof(*request) ||
        !request->epoch || !request->sequence ||
        request->guest_pid != (uint32_t)getpid() ||
        request->reserved ||
        !damage_reserved_zero(request->reserved2, sizeof(request->reserved2)) ||
        request->target_count > SO2_DAMAGE_MAX_TARGETS ||
        !damage_address((uintptr_t)request->damage_object) ||
        (request->damage_curve &&
         !damage_address((uintptr_t)request->damage_curve)) ||
        (request->armor_curve &&
         !damage_address((uintptr_t)request->armor_curve))) return 0;
    for (unsigned i = 0; i < request->target_count; ++i) {
        const so2_damage_target *target = &request->targets[i];
        if (!target->actor_key || !target->owner || target->owner > 63 ||
            target->point_id > 20 ||
            !damage_reserved_zero(target->reserved, sizeof(target->reserved)) ||
            !isfinite(target->distance) || target->distance < 0.0f ||
            target->distance > DAMAGE_MAX_DISTANCE_HUNDREDS) return 0;
    }
    return 1;
}

static int damage_curve_pair_valid(const so2_damage_request *request) {
    const uintptr_t object = (uintptr_t)request->damage_object;
    const uintptr_t damage = (uintptr_t)request->damage_curve;
    const uintptr_t armor = (uintptr_t)request->armor_curve;
    if (!damage_readable(object, 0x31)) return 0;

    const uintptr_t object_damage = *(const uintptr_t *)(object + 0x18);
    const uintptr_t object_armor = *(const uintptr_t *)(object + 0x20);
    if (object_damage != damage || object_armor != armor) return 0;

    uintptr_t damage_class = 0, armor_class = 0;
    if (damage) {
        if (!damage_readable(damage, 0x18)) return 0;
        damage_class = *(const uintptr_t *)damage;
        const uintptr_t native = *(const uintptr_t *)(damage + 0x10);
        if (!damage_readable(damage_class, sizeof(uintptr_t)) ||
            !damage_readable(native, sizeof(uintptr_t))) return 0;
    }
    if (armor) {
        if (!damage_readable(armor, 0x18)) return 0;
        armor_class = *(const uintptr_t *)armor;
        const uintptr_t native = *(const uintptr_t *)(armor + 0x10);
        if (!damage_readable(armor_class, sizeof(uintptr_t)) ||
            !damage_readable(native, sizeof(uintptr_t))) return 0;
    }
    if (damage && armor && damage_class != armor_class) return 0;

    const int16_t head = *(const int16_t *)(object + 0x10);
    const int16_t chest = *(const int16_t *)(object + 0x12);
    const int16_t stomach = *(const int16_t *)(object + 0x14);
    const int16_t legs = *(const int16_t *)(object + 0x16);
    return head > 0 && chest > 0 && stomach > 0 && legs > 0;
}

static int damage_send_all(int fd, const void *data, size_t length) {
    const unsigned char *bytes = data;
    while (length) {
        ssize_t sent = send(fd, bytes, length, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (sent > 0) { bytes += sent; length -= (size_t)sent; continue; }
        if (sent < 0 && errno == EINTR) continue;
        if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct pollfd item = {fd, POLLOUT, 0};
            if (poll(&item, 1, 100) > 0 && (item.revents & POLLOUT)) continue;
        }
        return 0;
    }
    return 1;
}

static void *damage_worker(void *unused) {
    (void)unused;
    const char *host = getenv("SO2_DAMAGE_HOST");
    if (!host || !*host) host = getenv("SO2_SILENT_HOST");
    if (!host || !*host) host = "10.0.2.2";
    struct in_addr host_address;
    if (inet_pton(AF_INET, host, &host_address) != 1) {
        __android_log_print(ANDROID_LOG_ERROR, DAMAGE_TAG, "invalid host=%s", host);
        atomic_store(&g_worker_started, 0);
        return NULL;
    }
    for (;;) {
        so2_readable_maps_refresh();
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) { usleep(250000); continue; }
        struct sockaddr_in address;
        memset(&address, 0, sizeof(address));
        address.sin_family = AF_INET;
        address.sin_addr = host_address;
        address.sin_port = htons(SO2_DAMAGE_PORT);
        if (connect(fd, (struct sockaddr *)&address, sizeof(address))) {
            close(fd);
            usleep(250000);
            continue;
        }
        __android_log_print(ANDROID_LOG_INFO, DAMAGE_TAG,
                            "damage bridge connected port=%u", SO2_DAMAGE_PORT);
        pthread_mutex_lock(&g_mailbox_lock);
        g_request_pending = 0;
        g_response_pending = 0;
        pthread_mutex_unlock(&g_mailbox_lock);
        so2_damage_request incoming;
        size_t have = 0;
        for (;;) {
            so2_readable_maps_refresh();
            so2_damage_response outgoing;
            int send_response = 0;
            pthread_mutex_lock(&g_mailbox_lock);
            if (g_response_pending) {
                outgoing = g_response;
                g_response_pending = 0;
                send_response = 1;
            }
            pthread_mutex_unlock(&g_mailbox_lock);
            if (send_response && !damage_send_all(fd, &outgoing, sizeof(outgoing))) break;
            struct pollfd item = {fd, POLLIN, 0};
            int ready = poll(&item, 1, 15);
            if (ready < 0) { if (errno == EINTR) continue; break; }
            if (!ready) continue;
            if (item.revents & (POLLERR | POLLHUP | POLLNVAL)) break;
            if (!(item.revents & POLLIN)) continue;
            ssize_t received = recv(fd, (unsigned char *)&incoming + have,
                                    sizeof(incoming) - have, MSG_DONTWAIT);
            if (received < 0 && (errno == EINTR || errno == EAGAIN ||
                                 errno == EWOULDBLOCK)) continue;
            if (received <= 0) break;
            have += (size_t)received;
            if (have != sizeof(incoming)) continue;
            have = 0;
            if (!damage_request_valid(&incoming)) continue;
            pthread_mutex_lock(&g_mailbox_lock);
            g_request = incoming;
            g_request_received_ms = damage_milliseconds();
            g_request_pending = 1; /* Latest complete request replaces older one. */
            pthread_mutex_unlock(&g_mailbox_lock);
        }
        close(fd);
        pthread_mutex_lock(&g_mailbox_lock);
        g_request_pending = 0;
        g_response_pending = 0;
        pthread_mutex_unlock(&g_mailbox_lock);
        usleep(250000);
    }
}

void so2_damage_set_unity_base(uintptr_t address) {
    atomic_store_explicit(&g_selected_base, address, memory_order_release);
}

void so2_damage_start(void) {
    if (atomic_exchange_explicit(&g_worker_started, 1, memory_order_acq_rel))
        return;
    pthread_t worker;
    if (pthread_create(&worker, NULL, damage_worker, NULL) == 0)
        pthread_detach(worker);
    else
        atomic_store_explicit(&g_worker_started, 0, memory_order_release);
}

void so2_damage_game_tick(void) {
    so2_damage_request request;
    uint64_t received_ms = 0;
    if (pthread_mutex_trylock(&g_mailbox_lock)) return;
    int pending = g_request_pending;
    if (pending) {
        request = g_request;
        received_ms = g_request_received_ms;
        g_request_pending = 0;
    }
    pthread_mutex_unlock(&g_mailbox_lock);
    if (!pending) return;

    so2_damage_response response;
    memset(&response, 0, sizeof(response));
    response.magic = SO2_DAMAGE_RESPONSE_MAGIC;
    response.version = SO2_DAMAGE_VERSION;
    response.size = sizeof(response);
    response.epoch = request.epoch;
    response.sequence = request.sequence;
    response.guest_pid = (uint32_t)getpid();
    response.target_count = request.target_count;
    response.guest_ms = damage_milliseconds();
    for (unsigned i = 0; i < request.target_count; ++i) {
        response.targets[i].actor_key = request.targets[i].actor_key;
        response.targets[i].owner = request.targets[i].owner;
        response.targets[i].point_id = request.targets[i].point_id;
    }

    const int fresh = response.guest_ms && received_ms &&
        response.guest_ms >= received_ms &&
        response.guest_ms - received_ms <= DAMAGE_MAX_AGE_MS;
    const so2_memory_ranges *maps = fresh ? so2_readable_maps_acquire() : NULL;
    const so2_memory_ranges *previous_maps = g_readable_maps;
    if (maps) g_readable_maps = maps;
    if (fresh && maps && damage_bind() &&
        ((bool (*)(const void *))(g_base + AB_main_thread))(NULL) &&
        damage_curve_pair_valid(&request)) {
        damage_evaluate_fn evaluate =
            (damage_evaluate_fn)(g_base + DAMAGE_EVALUATE_RVA);
        const uintptr_t object = (uintptr_t)request.damage_object;
        int stable = 1;
        for (unsigned i = 0; i < request.target_count; ++i) {
            const float distance = request.targets[i].distance;
            /* The host may switch weapons between snapshot and UnityMain.
             * The full mapped-object check runs before and after the batch;
             * this cheap identity check runs for each evaluated point. */
            if (*(const uintptr_t *)(object + 0x18) !=
                    (uintptr_t)request.damage_curve ||
                *(const uintptr_t *)(object + 0x20) !=
                    (uintptr_t)request.armor_curve) {
                stable = 0;
                break;
            }
            const float damage = request.damage_curve
                ? evaluate((const void *)(uintptr_t)request.damage_curve,
                           distance, NULL)
                : 1.0f;
            const float armor = request.armor_curve
                ? evaluate((const void *)(uintptr_t)request.armor_curve,
                           distance, NULL)
                : 1.0f;
            if (!isfinite(damage) || damage <= 0.0f ||
                damage > DAMAGE_MAX_MULTIPLIER ||
                !isfinite(armor) || armor < 0.0f ||
                armor > DAMAGE_MAX_MULTIPLIER) continue;
            response.targets[i].state = SO2_DAMAGE_VALID;
            response.targets[i].damage_multiplier = damage;
            response.targets[i].armor_multiplier = armor;
        }
        if (!stable || !damage_curve_pair_valid(&request)) {
            for (unsigned i = 0; i < request.target_count; ++i) {
                response.targets[i].state = SO2_DAMAGE_UNKNOWN;
                response.targets[i].damage_multiplier = 0.0f;
                response.targets[i].armor_multiplier = 0.0f;
            }
        }
    }
    if (maps) {
        g_readable_maps = previous_maps;
        so2_readable_maps_release();
    }
    if (!pthread_mutex_trylock(&g_mailbox_lock)) {
        g_response = response;
        g_response_pending = 1;
        pthread_mutex_unlock(&g_mailbox_lock);
    }
    if (++g_query_count <= 4 || !(g_query_count & (g_query_count - 1u)))
        __android_log_print(ANDROID_LOG_INFO, DAMAGE_TAG,
                            "curve query count=%u targets=%u fresh=%d ready=%d seq=%llu",
                            g_query_count, request.target_count, fresh,
                            g_profile_state > 0,
                            (unsigned long long)request.sequence);
}
