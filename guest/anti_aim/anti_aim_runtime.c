#define _GNU_SOURCE
#include "anti_aim_runtime.h"
#include "anti_aim_core.h"

#include <android/log.h>
#include <arpa/inet.h>
#include <errno.h>
#include <math.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define AA_TAG "SO2AntiAim"

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static so2_anti_aim_settings g_settings;
static so2_anti_aim_phase g_phase;
static uint64_t g_updated_ms;
static uint64_t g_last_shadow_ms;
static uint64_t g_last_gate_ms;
static float g_last_pitch;
static float g_last_yaw;
static uint32_t g_last_gate_reason;
static uint32_t g_gate_count;
static uint32_t g_last_command_tick;
static _Atomic int g_started;
static _Atomic uint32_t g_shadows;

static uint64_t monotonic_ms(void) {
    struct timespec value;
    if (clock_gettime(CLOCK_MONOTONIC, &value) != 0) return 0;
    return (uint64_t)value.tv_sec * 1000u +
           (uint64_t)value.tv_nsec / 1000000u;
}

static int receive_full(int fd, void *buffer, size_t bytes) {
    unsigned char *cursor = (unsigned char *)buffer;
    while (bytes) {
        const ssize_t amount = recv(fd, cursor, bytes, 0);
        if (amount <= 0) return 0;
        cursor += amount;
        bytes -= (size_t)amount;
    }
    return 1;
}

static int send_full(int fd, const void *buffer, size_t bytes) {
    const unsigned char *cursor = (const unsigned char *)buffer;
    while (bytes) {
        const ssize_t amount = send(fd, cursor, bytes, MSG_NOSIGNAL);
        if (amount <= 0) return 0;
        cursor += amount;
        bytes -= (size_t)amount;
    }
    return 1;
}

static void invalidate(void) {
    pthread_mutex_lock(&g_lock);
    g_updated_ms = 0;
    memset(&g_settings, 0, sizeof(g_settings));
    so2_anti_aim_reset(&g_phase);
    g_last_shadow_ms = 0;
    g_last_pitch = 0.0f;
    g_last_yaw = 0.0f;
    atomic_store_explicit(&g_shadows, 0, memory_order_relaxed);
    g_last_gate_ms = 0;
    g_last_gate_reason = SO2_AA_GATE_NONE;
    g_gate_count = 0;
    g_last_command_tick = 0;
    pthread_mutex_unlock(&g_lock);
}

static void *receive_thread(void *unused) {
    (void)unused;
    const char *host = getenv("SO2_SILENT_HOST");
    if (!host || !*host) host = "10.0.2.2";
    for (;;) {
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) { usleep(250000); continue; }
        struct timeval timeout = {.tv_sec = 0, .tv_usec = 250000};
        (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout,
                         sizeof(timeout));
        (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout,
                         sizeof(timeout));
        struct sockaddr_in address;
        memset(&address, 0, sizeof(address));
        address.sin_family = AF_INET;
        address.sin_port = htons(SO2_ANTI_AIM_PORT);
        if (inet_pton(AF_INET, host, &address.sin_addr) != 1) {
            close(fd);
            return NULL;
        }
        if (connect(fd, (struct sockaddr *)&address, sizeof(address)) != 0) {
            close(fd);
            usleep(250000);
            continue;
        }
        __android_log_print(ANDROID_LOG_INFO, AA_TAG,
                            "connected port=%u", SO2_ANTI_AIM_PORT);
        for (;;) {
            so2_anti_aim_settings packet;
            if (!receive_full(fd, &packet, sizeof(packet))) break;
            if (!so2_anti_aim_settings_valid(&packet)) break;
            const uint64_t now = monotonic_ms();
            if (!now) break;
            pthread_mutex_lock(&g_lock);
            g_settings = packet;
            g_updated_ms = now;
            if (!packet.enabled) so2_anti_aim_reset(&g_phase);
            so2_anti_aim_feedback feedback = {
                .magic = SO2_ANTI_AIM_FEEDBACK_MAGIC,
                .sequence = packet.sequence,
                .shadow_count = atomic_load_explicit(&g_shadows,
                                                     memory_order_relaxed),
                .shadow_age_ms = g_last_shadow_ms && now >= g_last_shadow_ms &&
                                 now - g_last_shadow_ms < UINT32_MAX ?
                                 (uint32_t)(now - g_last_shadow_ms) : UINT32_MAX,
                .last_pitch = g_last_pitch,
                .last_yaw = g_last_yaw,
                .last_gate_reason = g_last_gate_reason,
                .gate_age_ms = g_last_gate_ms && now >= g_last_gate_ms &&
                               now - g_last_gate_ms < UINT32_MAX ?
                               (uint32_t)(now - g_last_gate_ms) : UINT32_MAX,
                .gate_count = g_gate_count,
                .last_command_tick = g_last_command_tick,
            };
            pthread_mutex_unlock(&g_lock);
            if (!send_full(fd, &feedback, sizeof(feedback))) break;
        }
        close(fd);
        invalidate();
        usleep(250000);
    }
}

void so2_anti_aim_start(void) {
    if (atomic_exchange_explicit(&g_started, 1, memory_order_acq_rel)) return;
    pthread_t thread;
    if (pthread_create(&thread, NULL, receive_thread, NULL) == 0)
        pthread_detach(thread);
    else
        atomic_store_explicit(&g_started, 0, memory_order_release);
}

int so2_anti_aim_prepare_current(
    const unsigned char source[SO2_COMMAND_SHADOW_BYTES],
    unsigned char shadow[SO2_COMMAND_SHADOW_BYTES],
    float *pitch, float *yaw) {
    const uint64_t now = monotonic_ms();
    if (!now) return 0;
    pthread_mutex_lock(&g_lock);
    const uint64_t age = g_updated_ms && now >= g_updated_ms ?
        now - g_updated_ms : UINT64_MAX;
    uint32_t reason = SO2_AA_GATE_NONE;
    const int result = so2_anti_aim_prepare_shadow_ex(
        &g_phase, &g_settings, age, now, source, shadow, pitch, yaw,
        &reason);
    g_last_gate_ms = now;
    g_last_gate_reason = reason;
    ++g_gate_count;
    if (source) memcpy(&g_last_command_tick, source + 0x10,
                       sizeof(g_last_command_tick));
    if (!result && age > SO2_ANTI_AIM_MAX_AGE_MS)
        so2_anti_aim_reset(&g_phase);
    pthread_mutex_unlock(&g_lock);
    return result;
}

void so2_anti_aim_note_forwarded(uint32_t tick, float pitch, float yaw) {
    const uint64_t now = monotonic_ms();
    if (!now || !isfinite(pitch) || !isfinite(yaw)) return;
    pthread_mutex_lock(&g_lock);
    g_last_shadow_ms = now;
    g_last_pitch = pitch;
    g_last_yaw = yaw;
    g_last_gate_ms = now;
    g_last_gate_reason = SO2_AA_GATE_FORWARDED;
    g_last_command_tick = tick;
    const uint32_t count = atomic_fetch_add_explicit(&g_shadows, 1,
                                                      memory_order_relaxed) + 1;
    pthread_mutex_unlock(&g_lock);
    if (count <= 4 || (count & (count - 1u)) == 0)
        __android_log_print(ANDROID_LOG_INFO, AA_TAG,
                            "serializer_shadow count=%u pitch=%.1f yaw=%.1f",
                            count, pitch, yaw);
}

void so2_anti_aim_note_silent_shot(uint32_t tick) {
    const uint64_t now = monotonic_ms();
    if (!now) return;
    pthread_mutex_lock(&g_lock);
    g_last_gate_ms = now;
    g_last_gate_reason = SO2_AA_GATE_ATTACK;
    g_last_command_tick = tick;
    ++g_gate_count;
    pthread_mutex_unlock(&g_lock);
}

void so2_anti_aim_note_invalid_command(void) {
    const uint64_t now = monotonic_ms();
    if (!now) return;
    pthread_mutex_lock(&g_lock);
    g_last_gate_ms = now;
    g_last_gate_reason = SO2_AA_GATE_INVALID_COMMAND;
    g_last_command_tick = 0;
    ++g_gate_count;
    pthread_mutex_unlock(&g_lock);
}
