#pragma once

#include "guest/assets/bundle_protocol.h"
#include <cstdint>
#include <cstring>
#include <string>

namespace so2::asset_bundles {

// A scene destroys the transient Unity instance, not the user's intention to
// keep rain in this connected process. This state never survives a connection.
class RainReloadPolicy {
public:
    struct Desired {
        std::wstring path;
        std::string asset;
        bool follow = false;
        std::uint32_t sequence = 0;
    };

    void clear() { desired_ = {}; stage_ = Stage::empty; scene_changed_ms_ = 0; }

    // Cancel a different explicit intent even if the importer is still busy.
    // An unaccepted duplicate of the same load does not cancel the first one.
    void explicit_intent(std::uint32_t operation, const std::wstring& path,
                         const char* asset, bool follow) {
        if (operation == SO2_BUNDLE_CLEAR ||
            (operation == SO2_BUNDLE_LOAD &&
             (desired_.path != path || desired_.asset != (asset ? asset : "") ||
              desired_.follow != follow))) clear();
    }

    void expect_explicit_load(std::uint32_t sequence, const std::wstring& path,
                              const char* asset, bool follow) {
        clear();
        if (!sequence || path.empty() || !rain_asset(asset)) return;
        desired_ = {path, asset, follow, sequence};
        stage_ = Stage::awaiting_active;
    }

    void observe(const so2_bundle_reply& reply, std::uint64_t now_ms) {
        if (stage_ == Stage::empty || reply.sequence != desired_.sequence) return;
        if (reply.state == SO2_BUNDLE_ERROR) { clear(); return; }
        if (reply.state == SO2_BUNDLE_ACTIVE && reply.loaded) {
            stage_ = Stage::active;
            scene_changed_ms_ = 0;
        } else if (stage_ == Stage::active && reply.state == SO2_BUNDLE_IDLE &&
                   !reply.loaded && !std::strcmp(reply.message,
                       "Scene changed; import the prefab again")) {
            stage_ = Stage::scene_changed;
            scene_changed_ms_ = now_ms;
        }
    }

    bool reload_due(std::uint64_t now_ms) const {
        return stage_ == Stage::scene_changed && now_ms >= scene_changed_ms_ &&
            now_ms - scene_changed_ms_ >= 500;
    }

    const Desired& desired() const { return desired_; }

    // One attempt per confirmed scene loss. Error, missing ACTIVE confirmation,
    // or transport failure cannot continuously resubmit the load.
    void reloading(std::uint32_t sequence) {
        if (stage_ != Stage::scene_changed || !sequence) { clear(); return; }
        desired_.sequence = sequence;
        stage_ = Stage::awaiting_active;
        scene_changed_ms_ = 0;
    }

private:
    enum class Stage { empty, awaiting_active, active, scene_changed };
    static bool rain_asset(const char* asset) {
        return asset && (!std::strcmp(asset, "assets/so2rain/rain.prefab") ||
            !std::strcmp(asset, "assets/customrain/customrain_rig.prefab"));
    }
    Desired desired_{};
    Stage stage_ = Stage::empty;
    std::uint64_t scene_changed_ms_ = 0;
};

} // namespace so2::asset_bundles
