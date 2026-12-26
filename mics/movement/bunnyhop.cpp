#include "mics/movement/bunnyhop.hpp"
#include "game/nerest_engine.hpp"
#include "visuals/render/renderer.hpp"
#include "core/common.hpp"
#include "tools/bunnyhop/keyboard_state.hpp"
#include <atomic>
#include <mutex>
#include <utility>

namespace so2 {
namespace {
constexpr int kHoldKey = VK_XBUTTON2;
constexpr int kJumpKey = VK_SPACE;
constexpr bunnyhop::Settings kPulseSettings{24, 24, 60, 2};
struct Request { bool enabled = false, permitted = false; float gain = 35, limit = 18; ULONGLONG ms = 0; };
std::mutex request_mutex, lifecycle_mutex;
Request request;
HANDLE worker = nullptr;
std::atomic<bool> stopping{false}, paused{false};
std::atomic<nerest::bhop::State> status{nerest::bhop::State::off};
std::atomic<float> measured_speed{0};
std::atomic<unsigned> impulses{0};
bool physical_space = false, released_space = false; // Only the message-pump thread.

LRESULT CALLBACK keyboard_observer(int code, WPARAM message, LPARAM param) {
    if (code == HC_ACTION) {
        const auto& key = *reinterpret_cast<const KBDLLHOOKSTRUCT*>(param);
        if (!(key.flags & LLKHF_INJECTED)) {
            const bool down = message == WM_KEYDOWN || message == WM_SYSKEYDOWN;
            const bool up = message == WM_KEYUP || message == WM_SYSKEYUP;
            if (key.vkCode == kJumpKey && (up || down)) {
                physical_space = down;
                if (up) released_space = true;
            }
            if (down && (key.vkCode == VK_RETURN || key.vkCode == VK_ESCAPE)) paused.store(true);
        }
    }
    return CallNextHookEx(nullptr, code, message, param);
}
void pump() {
    MSG message{};
    for (int n = 0; n < 128 && PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE); ++n) {
        TranslateMessage(&message); DispatchMessageW(&message);
    }
}
bool emit(std::size_t index, bool down) {
    if (index != 0) return false;
    INPUT input{};
    input.type = INPUT_KEYBOARD;
    input.ki.wScan = static_cast<WORD>(MapVirtualKeyW(kJumpKey, MAPVK_VK_TO_VSC));
    input.ki.dwFlags = KEYEVENTF_SCANCODE | (down ? 0 : KEYEVENTF_KEYUP);
    return input.ki.wScan && SendInput(1, &input, sizeof(input)) == 1;
}
void run() {
    HMODULE module = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(&keyboard_observer), &module);
    physical_space = (GetAsyncKeyState(kJumpKey) & 0x8000) != 0;
    const HHOOK hook = SetWindowsHookExW(WH_KEYBOARD_LL, keyboard_observer, module, 0);
    if (!hook) {
        LOG("[bhop] keyboard observer failed: %lu", GetLastError());
        status.store(nerest::bhop::State::input_error); return;
    }
    bunnyhop::KeyboardState keyboard;
    bunnyhop::Controller pulse;
    bool released_hold = false;
    auto apply_keys = [&](const bunnyhop::Output& output) {
        return keyboard.apply(output, {physical_space, false, false},
            {std::exchange(released_space, false), false, false}, emit);
    };
    while (!stopping.load() && !nerest::g_stop) {
        pump();
        Request current;
        { std::lock_guard<std::mutex> lock(request_mutex); current = request; }
        const auto now = GetTickCount64();
        const bool held = (GetAsyncKeyState(kHoldKey) & 0x8000) != 0;
        if (!current.enabled) paused.store(false);
        const bool allowed = current.enabled && current.permitted && !paused.load() &&
            now >= current.ms && now - current.ms <= 200 && render_window_focused();
        if (!allowed) released_hold = false;
        else if (!held) released_hold = true;
        const bool active = allowed && released_hold && held;
        const auto result = nerest::g_engine.bunnyhop_tick(active, current.gain, current.limit);
        status.store(current.enabled && !active ? nerest::bhop::State::waiting : result.state);
        measured_speed.store(result.valid ? result.speed : 0);
        if (result.state == nerest::bhop::State::boosted) impulses.fetch_add(1);
        bunnyhop::Input input{};
        input.now_ms = now;
        input.active = active && result.valid && result.grounded;
        input.physical_jump = physical_space;
        if (!apply_keys(pulse.step(input, kPulseSettings))) {
            paused.store(true);
            status.store(nerest::bhop::State::input_error);
            LOG("[bhop] SendInput failed; paused until toggle off/on");
        }
        Sleep(nerest::bhop::kTickMs);
    }
    // Keep ownership after a failed release. Generation acknowledgement waits
    // for this thread, so two DLLs cannot both believe they own the Space key.
    while (!keyboard.idle()) { pump(); apply_keys({}); Sleep(nerest::bhop::kTickMs); }
    UnhookWindowsHookEx(hook);
    status.store(nerest::bhop::State::off);
}
}

void publish_bunnyhop(bool enabled, bool permitted, float gain, float limit) {
    if (nerest::g_stop || stopping.load()) return;
    { std::lock_guard<std::mutex> lock(request_mutex);
      request = {enabled, permitted, gain, limit, GetTickCount64()}; }
    nerest::g_engine.set_bunnyhop(enabled);
    if (!enabled) {
        std::lock_guard<std::mutex> lock(lifecycle_mutex);
        if (worker && WaitForSingleObject(worker, 0) == WAIT_OBJECT_0) {
            CloseHandle(worker); worker = nullptr;
        }
    }
    // No observer or worker is installed until explicitly enabled.
    if (enabled) {
        std::lock_guard<std::mutex> lock(lifecycle_mutex);
        if (!stopping.load() && !worker) {
            worker = CreateThread(nullptr, 0, [](LPVOID) -> DWORD { run(); return 0; }, nullptr, 0, nullptr);
            if (!worker) status.store(nerest::bhop::State::input_error);
        }
    }
}
void stop_bunnyhop() {
    stopping.store(true);
    std::lock_guard<std::mutex> lock(lifecycle_mutex);
    if (worker) { WaitForSingleObject(worker, INFINITE); CloseHandle(worker); worker = nullptr; }
}
nerest::bhop::State bunnyhop_status() { return status.load(); }
float bunnyhop_speed() { return measured_speed.load(); }
unsigned bunnyhop_impulses() { return impulses.load(); }
bool bunnyhop_paused() { return paused.load(); }
}
