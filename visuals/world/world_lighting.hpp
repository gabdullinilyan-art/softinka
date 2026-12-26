#pragma once
namespace so2::world_lighting {
struct Settings {
    bool enabled = false;
    float sky = .3f, equator = .32f, ground = .24f;
    float sun = .22f, reflection = .3f;
    float tint[3] = { .62f, .76f, 1.f };
};
// Optional screen tint from the supplied ambient_light module. This is drawn
// before ESP/menu content and does not modify Unity's world lighting.
struct AmbientOverlay {
    bool enabled = false;
    float color[3] = { .42f, .58f, 1.f };
    float intensity = .12f;
    bool pulse = false;
    float pulse_speed = 1.5f;
};
void start();
void stop();
void publish(const Settings& settings);
void draw_status();
void draw_ambient_overlay(const AmbientOverlay& settings,
                          float screen_width, float screen_height);
}
