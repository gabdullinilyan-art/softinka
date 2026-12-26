#pragma once
#include <cstddef>
#include <cstdint>

// Local process control. This does not change the Android helper protocol.
namespace so2::asset_bundles::control {
constexpr uint32_t magic = 0x41424331;
constexpr uint32_t version = 1;
constexpr size_t path_units = 4096;
constexpr size_t asset_bytes = 512;
enum : uint32_t { status = 0, load = 1, unload = 2 };
enum : uint32_t { ok = 0, invalid_request = 1, not_ready = 2, operation_pending = 3 };
#pragma pack(push, 1)
struct request {
    uint32_t magic, version, operation, follow_camera;
    uint16_t path[path_units];
    char asset[asset_bytes];
};
struct response {
    uint32_t magic, version, result, connected, ready, state, loaded, sequence;
    char message[512];
};
#pragma pack(pop)
static_assert(sizeof(request) == 8720 && sizeof(response) == 544, "local control layout");
}

namespace so2::asset_bundles {
void start();
void stop();
void draw_menu();
}
