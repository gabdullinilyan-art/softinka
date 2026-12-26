/* Dedicated Android Unity importer for the operator-built CS2 Butterfly
 * bundle. The native SkinId 47502 path remains the fallback until both the
 * imported Animation and the verified local first-person knife are usable. */
#define SO2_BUNDLE_PORT 4456
#define SO2_KNIFE_RUNTIME 1
#define so2_bundles_game_tick so2_knife_import_tick
#define so2_bundles_start so2_knife_start
#define so2_bundles_set_unity_base so2_knife_set_unity_base

static void knife_before_clear(void);
static _Atomic int knife_disconnect_requested;
static _Atomic int knife_bridge_connected;
static int knife_cleanup_pending;
#include "../assets/bundle_runtime.c"
#include "../skin/skin_runtime.h"

#define KNIFE_ANIMATION_GET_COMPONENT UINT64_C(0x67DF10C)
#define KNIFE_ANIMATION_ITEM UINT64_C(0x8835760)
#define KNIFE_ANIMATION_PLAY UINT64_C(0x8824CDC) /* Play(string, PlayMode) */
#define KNIFE_SET_PARENT UINT64_C(0x6805208)
#define KNIFE_LOCAL_POSITION UINT64_C(0x67FE6D8) /* set_localPosition_Injected */
#define KNIFE_LOCAL_ROTATION UINT64_C(0x6800EDC) /* set_localRotation_Injected */
#define KNIFE_LOCAL_SCALE UINT64_C(0x68025C0) /* set_localScale_Injected */
#define KNIFE_RENDERER_CAP 16u

typedef struct {
    uintptr_t handle;
    void *native;
    int enabled;
} knife_renderer;
static knife_renderer knife_renderers[KNIFE_RENDERER_CAP];
static size_t knife_renderer_count;
static uintptr_t knife_animation_type, knife_animation_handle;
static uintptr_t knife_actor, knife_viewmodel, knife_renderer_owner;
static uintptr_t knife_animation_data;
static void *knife_viewmodel_native, *knife_instance_native;
static int knife_visible, knife_last_state = -1, knife_last_attack = -1;
static int knife_last_alternative = -1;
static float knife_last_enter_time;
static int knife_profile_state;

static int knife_profile_valid(void) {
    static const ab_signature signatures[] = {
        { KNIFE_ANIMATION_GET_COMPONENT, {0xfe,0x0f,0x1d,0xf8,0xf6,0x57,0x01,0xa9,0xf4,0x4f,0x02,0xa9,0xb4,0xec,0x02,0xd0} },
        { KNIFE_ANIMATION_ITEM, {0xe7,0xe8,0xff,0x17,0xfe,0x4f,0xbf,0xa9,0xe5,0xe8,0xff,0x97,0xe1,0x03,0x1f,0xaa} },
        { KNIFE_ANIMATION_PLAY, {0xff,0x83,0x01,0xd1,0xfe,0x1b,0x00,0xf9,0xf6,0x57,0x04,0xa9,0xf4,0x4f,0x05,0xa9} },
        { KNIFE_SET_PARENT, {0xfe,0x0f,0x1d,0xf8,0xf6,0x57,0x01,0xa9,0xf4,0x4f,0x02,0xa9,0x96,0xeb,0x02,0xb0} },
        { KNIFE_LOCAL_POSITION, {0xfe,0x57,0xbe,0xa9,0xf4,0x4f,0x01,0xa9,0xd5,0xeb,0x02,0x90,0xf3,0x03,0x01,0xaa} },
        { KNIFE_LOCAL_ROTATION, {0xfe,0x57,0xbe,0xa9,0xf4,0x4f,0x01,0xa9,0xb5,0xeb,0x02,0xd0,0xf3,0x03,0x01,0xaa} },
        { KNIFE_LOCAL_SCALE, {0xfe,0x57,0xbe,0xa9,0xf4,0x4f,0x01,0xa9,0xb5,0xeb,0x02,0x90,0xf3,0x03,0x01,0xaa} },
    };
    if (knife_profile_state) return knife_profile_state > 0;
    for (size_t i = 0; i < sizeof(signatures) / sizeof(signatures[0]); ++i) {
        const uintptr_t p = base + signatures[i].rva;
        if (!readable(p, sizeof(signatures[i].bytes)) ||
            memcmp((const void *)p, signatures[i].bytes,
                   sizeof(signatures[i].bytes))) {
            knife_profile_state = -1;
            report(SO2_BUNDLE_ERROR, "CS2 Butterfly Unity method profile mismatch");
            return 0;
        }
    }
    knife_profile_state = 1;
    return 1;
}

static int knife_read(uintptr_t address, void *out, size_t size) {
    if (!address || !readable(address, size)) return 0;
    memcpy(out, (const void *)address, size);
    return 1;
}

static int knife_native_matches(void *p, void *native) {
    void *actual = NULL;
    return alive(p) && knife_read((uintptr_t)p + 0x10, &actual, sizeof(actual)) &&
           actual == native;
}

/* The gby.dkzn list is the first-person weapon's MeshRenderer list. The
 * separate bxqz list can contain arms; those remain under the game's control. */
static int knife_collect_renderers(uintptr_t gby) {
    uintptr_t list = 0, array = 0;
    int32_t count = 0;
    if (!knife_read(gby + 0x30, &list, sizeof(list)) ||
        !knife_read(list + 0x10, &array, sizeof(array)) ||
        !knife_read(list + 0x18, &count, sizeof(count)) ||
        count < 1 || count > (int32_t)KNIFE_RENDERER_CAP ||
        !readable(array + 0x20, (size_t)count * sizeof(uintptr_t))) return 0;
    for (int32_t i = 0; i < count; ++i) {
        void *renderer = NULL, *native = NULL;
        if (!knife_read(array + 0x20 + (uintptr_t)i * 8u, &renderer, sizeof(renderer)) ||
            !alive(renderer) ||
            !knife_read((uintptr_t)renderer + 0x10, &native, sizeof(native)) || !native)
            return 0;
        for (int32_t j = 0; j < i; ++j)
            if (object(knife_renderers[j].handle) == renderer) return 0;
        uintptr_t handle = hold(renderer);
        if (!handle) return 0;
        knife_renderer *saved = &knife_renderers[knife_renderer_count++];
        *saved = (knife_renderer){handle, native,
            FN(renderer_enabled, bool (*)(void *, const void *))(renderer, NULL)};
    }
    return 1;
}

static void knife_restore(void) {
    void *instance = object(instance_handle);
    if (alive(instance))
        FN(gameobject_set_active, void (*)(void *, bool, const void *))(
            instance, false, NULL);
    for (size_t i = 0; i < knife_renderer_count; ++i) {
        knife_renderer *saved = &knife_renderers[i];
        void *renderer = object(saved->handle);
        if (knife_native_matches(renderer, saved->native) &&
            !FN(renderer_enabled, bool (*)(void *, const void *))(renderer, NULL))
            FN(renderer_set_enabled, void (*)(void *, bool, const void *))(
                renderer, saved->enabled != 0, NULL);
        release(&saved->handle);
        memset(saved, 0, sizeof(*saved));
    }
    knife_renderer_count = 0;
    release(&knife_animation_handle);
    knife_actor = knife_viewmodel = knife_renderer_owner = knife_animation_data = 0;
    knife_viewmodel_native = knife_instance_native = NULL;
    knife_visible = 0;
    knife_last_state = knife_last_attack = knife_last_alternative = -1;
    knife_last_enter_time = 0.f;
}

static void knife_before_clear(void) { knife_restore(); }

static const char *knife_clip(const so2_knife_view *view) {
    switch (view->state) {
        case 1: return view->alternative_attack ? "heavy_hit1" :
                       ((view->attack_index & 1) ? "light_hit2" : "light_hit1");
        case 3: return (view->attack_index % 3 == 0) ? "lookat01" :
                       (view->attack_index % 3 == 1) ? "lookat02" : "lookat03";
        case 4: return (view->attack_index & 1) ? "draw2" : "draw";
        case 0: return "idle1";
        default: return "idle2";
    }
}

static int knife_play(void *animation, const char *clip) {
    void *name = managed(clip);
    return name && ((bool (*)(void *, void *, int, const void *))
        (base + KNIFE_ANIMATION_PLAY))(animation, name, 0, NULL);
}

/* These calls use generated libunity RVAs from dump100.cs. A failed clip
 * lookup leaves the native weapon visible. */
static int knife_clips_complete(void *animation) {
    static const char *required[] = {
        "draw", "draw2", "idle1", "idle2", "lookat01", "lookat02", "lookat03",
        "light_hit1", "light_hit2", "heavy_hit1", "heavy_miss1",
        "light_miss1", "light_miss2", "heavy_backstab",
        "light_backstab", "light_backstab2"
    };
    for (size_t i = 0; i < sizeof(required) / sizeof(required[0]); ++i) {
        void *name = managed(required[i]);
        void *state = name ? ((void *(*)(void *, void *, const void *))
            (base + KNIFE_ANIMATION_ITEM))(animation, name, NULL) : NULL;
        void *native = NULL;
        if (!state || !knife_read((uintptr_t)state + 0x10, &native,
                                  sizeof(native)) || !native) return 0;
    }
    return 1;
}

static int knife_attach(void *instance, const so2_knife_view *view) {
    if (!knife_animation_type)
        knife_animation_type = hold(type("UnityEngine.Animation, UnityEngine.AnimationModule"));
    void *animation_type = object(knife_animation_type);
    if (!animation_type || !alive(instance)) return 0;
    void *animation = ((void *(*)(void *, void *, const void *))
        (base + KNIFE_ANIMATION_GET_COMPONENT))(instance, animation_type, NULL);
    if (!alive(animation) || !knife_clips_complete(animation)) return 0;
    uintptr_t animation_handle = hold(animation);
    if (!animation_handle || !knife_collect_renderers(view->renderer)) {
        release(&animation_handle);
        knife_restore();
        return 0;
    }
    void *viewmodel = (void *)view->viewmodel;
    if (!alive(viewmodel)) {
        release(&animation_handle);
        knife_restore();
        return 0;
    }
    void *parent = FN(gameobject_transform, get_fn)(viewmodel, NULL);
    void *child = FN(gameobject_transform, get_fn)(instance, NULL);
    void *viewmodel_native = NULL, *instance_native = NULL;
    void *parent_native = NULL, *child_native = NULL;
    if (!alive(parent) || !alive(child) ||
        !knife_read((uintptr_t)viewmodel + 0x10, &viewmodel_native,
                    sizeof(viewmodel_native)) || !viewmodel_native ||
        !knife_read((uintptr_t)instance + 0x10, &instance_native,
                    sizeof(instance_native)) || !instance_native ||
        !knife_read((uintptr_t)parent + 0x10, &parent_native,
                    sizeof(parent_native)) || !parent_native ||
        !knife_read((uintptr_t)child + 0x10, &child_native,
                    sizeof(child_native)) || !child_native) {
        release(&animation_handle);
        knife_restore();
        return 0;
    }
    ((void (*)(void *, void *, bool, const void *))(base + KNIFE_SET_PARENT))(
        child, parent, false, NULL);
    const float origin[3] = {0.f, 0.f, 0.f};
    const float identity[4] = {0.f, 0.f, 0.f, 1.f};
    const float scale[3] = {1.f, 1.f, 1.f};
    ((void (*)(void *, const float *, const void *))(base + KNIFE_LOCAL_POSITION))(
        child_native, origin, NULL);
    ((void (*)(void *, const float *, const void *))(base + KNIFE_LOCAL_ROTATION))(
        child_native, identity, NULL);
    ((void (*)(void *, const float *, const void *))(base + KNIFE_LOCAL_SCALE))(
        child_native, scale, NULL);
    FN(gameobject_set_active, void (*)(void *, bool, const void *))(
        instance, true, NULL);
    if (!knife_play(animation, knife_clip(view))) {
        release(&animation_handle);
        knife_restore();
        return 0;
    }
    knife_animation_handle = animation_handle;
    knife_actor = view->actor;
    knife_viewmodel = view->viewmodel;
    knife_renderer_owner = view->renderer;
    knife_animation_data = view->animation;
    knife_viewmodel_native = viewmodel_native;
    knife_instance_native = instance_native;
    knife_last_state = view->state;
    knife_last_attack = view->attack_index;
    knife_last_alternative = view->alternative_attack;
    knife_last_enter_time = view->state_enter_time;
    for (size_t i = 0; i < knife_renderer_count; ++i) {
        void *renderer = object(knife_renderers[i].handle);
        FN(renderer_set_enabled, void (*)(void *, bool, const void *))(
            renderer, false, NULL);
    }
    knife_visible = 1;
    report(SO2_BUNDLE_ACTIVE, "CS2 Butterfly bound to local first-person knife");
    return 1;
}

void so2_knife_game_tick(void) {
    so2_knife_import_tick();
    if (!atomic_load(&ready)) return;
    if (!knife_profile_valid()) return;
    if (!atomic_load(&knife_bridge_connected) || knife_cleanup_pending) {
        if (knife_visible || knife_renderer_count) knife_restore();
        return;
    }
    void *instance = object(instance_handle);
    so2_knife_view view;
    if (!alive(instance) || !so2_skin_local_knife_view(&view)) {
        if (knife_visible || knife_renderer_count) {
            knife_restore();
            if (instance_handle)
                report(SO2_BUNDLE_ACTIVE, "Butterfly loaded; waiting for local first-person knife");
        }
        return;
    }
    if (knife_visible &&
        (knife_actor != view.actor || knife_viewmodel != view.viewmodel ||
         knife_renderer_owner != view.renderer ||
         knife_animation_data != view.animation ||
         !knife_native_matches((void *)view.viewmodel, knife_viewmodel_native) ||
         !knife_native_matches(instance, knife_instance_native))) {
        knife_restore();
    }
    if (!knife_visible) {
        (void)knife_attach(instance, &view);
        return;
    }
    void *animation = object(knife_animation_handle);
    if (!alive(animation)) { knife_restore(); return; }
    if (knife_last_state != view.state ||
        knife_last_enter_time != view.state_enter_time ||
        (view.state == 1 && (knife_last_attack != view.attack_index ||
                             knife_last_alternative != view.alternative_attack))) {
        if (!knife_play(animation, knife_clip(&view))) {
            knife_restore();
            report(SO2_BUNDLE_ACTIVE, "Knife clip unavailable; native Butterfly restored");
            return;
        }
        knife_last_state = view.state;
        knife_last_enter_time = view.state_enter_time;
        knife_last_attack = view.attack_index;
        knife_last_alternative = view.alternative_attack;
    }
    for (size_t i = 0; i < knife_renderer_count; ++i) {
        void *renderer = object(knife_renderers[i].handle);
        if (!knife_native_matches(renderer, knife_renderers[i].native)) {
            knife_restore();
            return;
        }
        if (FN(renderer_enabled, bool (*)(void *, const void *))(renderer, NULL))
            FN(renderer_set_enabled, void (*)(void *, bool, const void *))(
                renderer, false, NULL);
    }
}
