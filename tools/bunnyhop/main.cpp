// External keyboard input helper. Game movement physics remains authoritative.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <mmsystem.h>

#include "tools/bunnyhop/controller.hpp"
#include "tools/bunnyhop/keyboard_state.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <utility>

namespace {
// BlueStacks keyboard mapping: Space = jump, W/A/S/D = movement.
constexpr wchar_t kTargetProcess[] = L"HD-Player.exe";
constexpr int kToggleKey = VK_F6;
constexpr int kStrafeToggleKey = VK_F7;
constexpr int kHoldKey = VK_XBUTTON2;
constexpr int kExitKey = VK_END;
constexpr int kJumpKey = VK_SPACE;
constexpr int kLeftKey = 'A';
constexpr int kRightKey = 'D';
constexpr int kBackKey = 'S';
constexpr DWORD kTickMs = 4;
constexpr so2::bunnyhop::Settings kSettings{24, 24, 60, 2};

std::array<bool, 256> physical{};
std::array<bool, 256> physical_pressed{}, physical_released{};
unsigned toggle_requests = 0, strafe_requests = 0;
bool pause_requested = false;
int mouse_dx = 0;
std::atomic<bool> quit_requested{false};
HANDLE shutdown_done = nullptr;

// This hook only observes physical keys; it always forwards the event.
// LLKHF_INJECTED prevents our SendInput presses from becoming manual input.
LRESULT CALLBACK keyboard_proc(int code, WPARAM message, LPARAM param) {
    if (code == HC_ACTION) {
        const auto& key = *reinterpret_cast<const KBDLLHOOKSTRUCT*>(param);
        if (!(key.flags & LLKHF_INJECTED) && key.vkCode < physical.size()) {
            const bool down = message == WM_KEYDOWN || message == WM_SYSKEYDOWN;
            const bool up = message == WM_KEYUP || message == WM_SYSKEYUP;
            if (down && !physical[key.vkCode]) {
                physical_pressed[key.vkCode] = true;
                if (key.vkCode == kToggleKey) ++toggle_requests;
                if (key.vkCode == kStrafeToggleKey) ++strafe_requests;
                if (key.vkCode == kExitKey) quit_requested.store(true);
                // Opening chat/menu stops the helper until explicitly enabled.
                if (key.vkCode == VK_RETURN || key.vkCode == VK_ESCAPE ||
                    key.vkCode == VK_INSERT) pause_requested = true;
            }
            if (up) physical_released[key.vkCode] = true;
            if (down || up) physical[key.vkCode] = down;
        }
    }
    return CallNextHookEx(nullptr, code, message, param);
}

LRESULT CALLBACK window_proc(HWND window, UINT message, WPARAM wp, LPARAM lp) {
    if (message == WM_INPUT) {
        RAWINPUT input{};
        UINT bytes = sizeof(input);
        if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lp), RID_INPUT,
                &input, &bytes, sizeof(RAWINPUTHEADER)) != UINT(-1) &&
            input.header.dwType == RIM_TYPEMOUSE && input.header.hDevice &&
            !(input.data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE)) {
            const auto sum = static_cast<long long>(mouse_dx) + input.data.mouse.lLastX;
            mouse_dx = static_cast<int>(std::clamp(sum, -10000LL, 10000LL));
        }
        // DefWindowProc performs the foreground WM_INPUT cleanup.
    }
    return DefWindowProcW(window, message, wp, lp);
}

BOOL WINAPI console_handler(DWORD reason) {
    if (reason != CTRL_C_EVENT && reason != CTRL_BREAK_EVENT &&
        reason != CTRL_CLOSE_EVENT && reason != CTRL_SHUTDOWN_EVENT) return FALSE;
    quit_requested.store(true);
    if ((reason == CTRL_CLOSE_EVENT || reason == CTRL_SHUTDOWN_EVENT) && shutdown_done)
        WaitForSingleObject(shutdown_done, 1500);
    return TRUE;
}

class TargetWindow {
    HWND previous_ = nullptr;
    DWORD pid_ = 0;
    bool matches_ = false;
public:
    bool focused() {
        const HWND current = GetForegroundWindow();
        DWORD pid = 0;
        if (current) GetWindowThreadProcessId(current, &pid);
        if (current == previous_ && pid == pid_) return matches_;
        previous_ = current;
        pid_ = pid;
        matches_ = false;
        if (!pid) return false;
        const HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (!process) return false;
        wchar_t path[32768];
        DWORD size = static_cast<DWORD>(std::size(path));
        if (QueryFullProcessImageNameW(process, 0, path, &size)) {
            const wchar_t* name = wcsrchr(path, L'\\');
            matches_ = _wcsicmp(name ? name + 1 : path, kTargetProcess) == 0;
        }
        CloseHandle(process);
        return matches_;
    }
};

class KeyboardOutput {
    static constexpr std::array<int, 3> keys{kJumpKey, kLeftKey, kRightKey};
    so2::bunnyhop::KeyboardState state_;

    static bool emit(int key, bool down) {
        const UINT scan = MapVirtualKeyW(key, MAPVK_VK_TO_VSC);
        if (!scan) return false;
        INPUT event{};
        event.type = INPUT_KEYBOARD;
        event.ki.wScan = static_cast<WORD>(scan);
        event.ki.dwFlags = KEYEVENTF_SCANCODE | (down ? 0 : KEYEVENTF_KEYUP);
        return SendInput(1, &event, sizeof(event)) == 1;
    }
public:
    bool apply(const so2::bunnyhop::Output& output) {
        std::array<bool, 3> held{}, released{};
        for (std::size_t i = 0; i < keys.size(); ++i) {
            held[i] = physical[keys[i]];
            released[i] = std::exchange(physical_released[keys[i]], false);
        }
        return state_.apply(output, held, released,
            [](std::size_t index, bool down) { return emit(keys[index], down); });
    }
    bool idle() const { return state_.idle(); }
};

void pump_messages() {
    MSG message{};
    // Bound a noisy device's queue so releases and exit still get a turn.
    for (int count = 0; count < 256 && PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE); ++count) {
        if (message.message == WM_QUIT) quit_requested.store(true);
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
}

void print_state(bool enabled, bool strafe) {
    std::printf("Bunnyhop: %s | strafe assist: %s\n", enabled ? "ON" : "OFF", strafe ? "ON" : "OFF");
    std::fflush(stdout);
}

int run(bool check_only) {
    const HINSTANCE instance = GetModuleHandleW(nullptr);
    WNDCLASSW klass{};
    klass.lpfnWndProc = window_proc;
    klass.hInstance = instance;
    klass.lpszClassName = L"SO2ExternalBunnyhopInput";
    if (!RegisterClassW(&klass)) return 1;
    const HWND window = CreateWindowExW(0, klass.lpszClassName, L"", 0,
        0, 0, 0, 0, HWND_MESSAGE, nullptr, instance, nullptr);
    if (!window) { UnregisterClassW(klass.lpszClassName, instance); return 1; }

    for (int key = 0; key < 256; ++key) physical[key] = (GetAsyncKeyState(key) & 0x8000) != 0;
    const HHOOK hook = SetWindowsHookExW(WH_KEYBOARD_LL, keyboard_proc, instance, 0);
    RAWINPUTDEVICE mouse{0x01, 0x02, RIDEV_INPUTSINK, window};
    const bool raw_ready = RegisterRawInputDevices(&mouse, 1, sizeof(mouse)) != FALSE;
    if (!hook || !raw_ready) {
        std::fprintf(stderr, "Input initialization failed (Windows error %lu).\n", GetLastError());
        if (hook) UnhookWindowsHookEx(hook);
        if (raw_ready) {
            mouse.dwFlags = RIDEV_REMOVE; mouse.hwndTarget = nullptr;
            RegisterRawInputDevices(&mouse, 1, sizeof(mouse));
        }
        DestroyWindow(window);
        UnregisterClassW(klass.lpszClassName, instance);
        return 1;
    }
    const bool precise_timer = timeBeginPeriod(1) == TIMERR_NOERROR;
    KeyboardOutput keyboard;
    so2::bunnyhop::Controller controller;
    TargetWindow target;
    bool enabled = false, strafe = false, hold_ready = false;
    int exit_code = 0;
    if (check_only) {
        std::printf("PASS: keyboard observer and raw mouse initialized; no input sent.\n");
    } else {
        std::printf("F6: enable | hold Mouse5: jump | F7: mouse-directed A/D | End: exit\n"
                    "Target: HD-Player.exe | Space = jump | W/A/S/D = movement\n"
                    "Enter/Escape/Insert: disable. Focus change requires releasing Mouse5.\n"
                    "Timed pulses; acceleration and speed caps are controlled by the game.\n");
        print_state(enabled, strafe);
        while (!quit_requested.load()) {
            pump_messages();
            if (quit_requested.load()) break;
            const bool focus = target.focused();
            bool changed = false;
            if (toggle_requests & 1) { enabled = !enabled; hold_ready = false; changed = true; }
            if (strafe_requests & 1) { strafe = !strafe; changed = true; }
            toggle_requests = strafe_requests = 0;
            if (pause_requested) {
                changed = changed || enabled;
                enabled = false;
                pause_requested = false;
            }
            const bool held = (GetAsyncKeyState(kHoldKey) & 0x8000) != 0;
            if (!enabled || !focus) hold_ready = false;
            else if (!held) hold_ready = true;

            so2::bunnyhop::Input input{};
            input.now_ms = GetTickCount64();
            input.active = enabled && focus && held && hold_ready;
            input.strafe_enabled = strafe;
            // Preserve a complete physical tap that arrived between two ticks.
            const auto manual = [](int key) {
                const bool pressed = std::exchange(physical_pressed[key], false);
                return physical[key] || pressed;
            };
            input.physical_jump = manual(kJumpKey);
            input.physical_left = manual(kLeftKey);
            input.physical_right = manual(kRightKey);
            input.physical_back = manual(kBackKey);
            input.mouse_dx = mouse_dx;
            mouse_dx = 0;
            if (!keyboard.apply(controller.step(input, kSettings))) {
                if (enabled) std::fprintf(stderr,
                    "SendInput failed; disabled. Check that helper and emulator use the same privilege level.\n");
                changed = changed || enabled;
                enabled = false;
                hold_ready = false;
                controller.reset();
            }
            if (changed) print_state(enabled, strafe);
            Sleep(kTickMs);
        }
    }

    // Release only synthetic keys still owned by this helper.
    for (int attempt = 0; attempt < 25 && !keyboard.idle(); ++attempt) {
        pump_messages();
        keyboard.apply({});
        if (!keyboard.idle()) Sleep(kTickMs);
    }
    if (!keyboard.idle()) {
        std::fprintf(stderr, "Windows rejected key release; press and release Space/A/D manually.\n");
        exit_code = 1;
    }
    if (precise_timer) timeEndPeriod(1);
    UnhookWindowsHookEx(hook);
    mouse.dwFlags = RIDEV_REMOVE;
    mouse.hwndTarget = nullptr;
    RegisterRawInputDevices(&mouse, 1, sizeof(mouse));
    DestroyWindow(window);
    UnregisterClassW(klass.lpszClassName, instance);
    return exit_code;
}
} // namespace

int main(int argc, char** argv) {
    if (argc > 2 || (argc == 2 && std::strcmp(argv[1], "--check") != 0)) {
        std::printf("Usage: so2_bunnyhop.exe [--check]\n"
                    "--check initializes and removes input observers without sending input.\n");
        return argc == 2 && std::strcmp(argv[1], "--help") == 0 ? 0 : 1;
    }
    const HANDLE single = CreateMutexW(nullptr, FALSE, L"Local\\SO2ExternalBunnyhopInput");
    if (!single || GetLastError() == ERROR_ALREADY_EXISTS) {
        std::fprintf(stderr, "Bunnyhop helper is already running or its lock is unavailable.\n");
        if (single) CloseHandle(single);
        return 1;
    }
    shutdown_done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!shutdown_done || !SetConsoleCtrlHandler(console_handler, TRUE)) {
        std::fprintf(stderr, "Unable to install clean shutdown handler.\n");
        if (shutdown_done) CloseHandle(shutdown_done);
        CloseHandle(single);
        return 1;
    }
    const int result = run(argc == 2);
    SetEvent(shutdown_done);
    SetConsoleCtrlHandler(console_handler, FALSE);
    // shutdown_done stays valid for an already-running console handler until process exit.
    CloseHandle(single);
    return result;
}
