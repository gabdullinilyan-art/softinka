#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <commdlg.h>
#include <shellapi.h>
#include <d3d11.h>
#include <dxgi.h>
#include <wincodec.h>
#include <wrl/client.h>

#include "imgui.h"
#include "imgui_impl_win32.h"
#include "imgui_impl_dx11.h"
#include "loader/backend.hpp"
#include "visuals/ui/skeet_assets.hpp"

#include <algorithm>
#include <cfloat>
#include <cstdint>
#include <cstdio>
#include <cwchar>
#include <deque>
#include <exception>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#ifdef _MSC_VER
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "comdlg32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "windowscodecs.lib")
#endif

using Microsoft::WRL::ComPtr;

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hwnd, UINT message,
                                                              WPARAM wp, LPARAM lp);

namespace {

constexpr ImU32 color(int r, int g, int b, int a = 255) {
    return IM_COL32(r, g, b, a);
}
constexpr ImU32 kLime = color(141, 188, 0);
constexpr ImU32 kText = color(234, 235, 232);
constexpr ImU32 kMuted = color(132, 137, 131);
constexpr ImU32 kPanel = color(23, 23, 23);
constexpr ImU32 kRed = color(222, 97, 92);

ID3D11Device* g_device = nullptr;
ID3D11DeviceContext* g_context = nullptr;
IDXGISwapChain* g_swapchain = nullptr;
ID3D11RenderTargetView* g_render_target = nullptr;
ID3D11ShaderResourceView* g_background = nullptr;
UINT g_resize_width = 0;
UINT g_resize_height = 0;
ImFont* g_font_regular = nullptr;
ImFont* g_font_bold = nullptr;
ImFont* g_font_icon = nullptr;

std::string utf8(const std::wstring& value) {
    if (value.empty()) return {};
    const int size = WideCharToMultiByte(CP_UTF8, 0, value.c_str(),
                                        static_cast<int>(value.size()), nullptr, 0,
                                        nullptr, nullptr);
    if (size <= 0) return {};
    std::string result(static_cast<std::size_t>(size), '\0');
    WideCharToMultiByte(CP_UTF8, 0, value.c_str(), static_cast<int>(value.size()),
                        result.data(), size, nullptr, nullptr);
    return result;
}

std::wstring wide(const std::string& value) {
    if (value.empty()) return {};
    const int size = MultiByteToWideChar(CP_UTF8, 0, value.c_str(),
                                        static_cast<int>(value.size()), nullptr, 0);
    if (size <= 0) return {};
    std::wstring result(static_cast<std::size_t>(size), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, value.c_str(), static_cast<int>(value.size()),
                        result.data(), size);
    return result;
}

std::wstring select_file(HWND hwnd, const std::wstring& current, bool helper) {
    std::vector<wchar_t> buffer(32768, L'\0');
    if (current.size() < buffer.size())
        std::copy(current.begin(), current.end(), buffer.begin());
    static const wchar_t dll_filter[] = L"DLL (*.dll)\0*.dll\0Все файлы (*.*)\0*.*\0\0";
    static const wchar_t so_filter[] = L"ARM64 helper (*.so)\0*.so\0Все файлы (*.*)\0*.*\0\0";
    OPENFILENAMEW dialog{};
    dialog.lStructSize = sizeof(dialog);
    dialog.hwndOwner = hwnd;
    dialog.lpstrFilter = helper ? so_filter : dll_filter;
    dialog.lpstrFile = buffer.data();
    dialog.nMaxFile = static_cast<DWORD>(buffer.size());
    dialog.lpstrTitle = helper ? L"Выбрать ARM64 helper" : L"Выбрать host DLL";
    dialog.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_EXPLORER;
    if (!GetOpenFileNameW(&dialog)) return {};
    return buffer.data();
}

void open_folder(HWND hwnd, const std::wstring& selected_path) {
    std::filesystem::path folder;
    if (!selected_path.empty()) folder = std::filesystem::path(selected_path).parent_path();
    if (folder.empty()) {
        wchar_t module_path[32768]{};
        const DWORD count = GetModuleFileNameW(nullptr, module_path, 32768);
        if (count != 0 && count < 32768)
            folder = std::filesystem::path(module_path).parent_path();
    }
    if (!folder.empty())
        ShellExecuteW(hwnd, L"open", folder.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

bool create_render_target() {
    if (!g_swapchain || !g_device) return false;
    ComPtr<ID3D11Texture2D> back_buffer;
    if (FAILED(g_swapchain->GetBuffer(0, IID_PPV_ARGS(back_buffer.GetAddressOf()))))
        return false;
    return SUCCEEDED(g_device->CreateRenderTargetView(back_buffer.Get(), nullptr,
                                                       &g_render_target));
}

bool create_device(HWND hwnd) {
    DXGI_SWAP_CHAIN_DESC desc{};
    desc.BufferCount = 2;
    desc.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.OutputWindow = hwnd;
    desc.SampleDesc.Count = 1;
    desc.Windowed = TRUE;
    desc.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
    constexpr D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0,
                                            D3D_FEATURE_LEVEL_10_0};
    D3D_FEATURE_LEVEL actual{};
    for (D3D_DRIVER_TYPE driver : {D3D_DRIVER_TYPE_HARDWARE, D3D_DRIVER_TYPE_WARP}) {
        if (SUCCEEDED(D3D11CreateDeviceAndSwapChain(nullptr, driver, nullptr, 0,
                levels, ARRAYSIZE(levels), D3D11_SDK_VERSION, &desc, &g_swapchain,
                &g_device, &actual, &g_context)))
            return create_render_target();
    }
    return false;
}

void cleanup_device() {
    if (g_background) { g_background->Release(); g_background = nullptr; }
    if (g_render_target) { g_render_target->Release(); g_render_target = nullptr; }
    if (g_swapchain) { g_swapchain->Release(); g_swapchain = nullptr; }
    if (g_context) { g_context->Release(); g_context = nullptr; }
    if (g_device) { g_device->Release(); g_device = nullptr; }
}

void create_background_texture() {
    ComPtr<IWICImagingFactory> factory;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(factory.GetAddressOf())))) return;
    ComPtr<IWICStream> stream;
    if (FAILED(factory->CreateStream(stream.GetAddressOf()))) return;
    if (FAILED(stream->InitializeFromMemory(
            const_cast<BYTE*>(skeet_assets::background_png),
            static_cast<DWORD>(skeet_assets::background_png_size)))) return;
    ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(factory->CreateDecoderFromStream(stream.Get(), nullptr,
            WICDecodeMetadataCacheOnLoad, decoder.GetAddressOf()))) return;
    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, frame.GetAddressOf()))) return;
    UINT width = 0, height = 0;
    if (FAILED(frame->GetSize(&width, &height)) || width == 0 || height == 0 ||
        width > 8192 || height > 8192) return;
    ComPtr<IWICFormatConverter> converter;
    if (FAILED(factory->CreateFormatConverter(converter.GetAddressOf()))) return;
    if (FAILED(converter->Initialize(frame.Get(), GUID_WICPixelFormat32bppRGBA,
            WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom))) return;
    std::vector<BYTE> pixels(static_cast<std::size_t>(width) * height * 4);
    if (FAILED(converter->CopyPixels(nullptr, width * 4,
                                     static_cast<UINT>(pixels.size()), pixels.data()))) return;
    D3D11_TEXTURE2D_DESC texture_desc{};
    texture_desc.Width = width;
    texture_desc.Height = height;
    texture_desc.MipLevels = 1;
    texture_desc.ArraySize = 1;
    texture_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    texture_desc.SampleDesc.Count = 1;
    texture_desc.Usage = D3D11_USAGE_IMMUTABLE;
    texture_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA data{};
    data.pSysMem = pixels.data();
    data.SysMemPitch = width * 4;
    ComPtr<ID3D11Texture2D> texture;
    if (FAILED(g_device->CreateTexture2D(&texture_desc, &data,
                                         texture.GetAddressOf()))) return;
    g_device->CreateShaderResourceView(texture.Get(), nullptr, &g_background);
}

void add_text(ImDrawList* draw, ImVec2 at, const char* value, ImU32 ink,
              ImFont* font = nullptr, float size = 0, float max_x = 0) {
    if (!value) return;
    ImFont* chosen = font ? font : g_font_regular;
    if (!chosen) chosen = ImGui::GetFont();
    const float height = size > 0 ? size : chosen->FontSize;
    if (max_x > 0) {
        const ImVec4 clip(at.x, at.y - 2, max_x, at.y + height + 3);
        draw->AddText(chosen, height, at, ink, value, nullptr, 0, &clip);
    } else {
        draw->AddText(chosen, height, at, ink, value);
    }
}

void panel(ImDrawList* draw, ImVec2 at, ImVec2 size, const char* title) {
    const ImVec2 end(at.x + size.x, at.y + size.y);
    draw->AddRectFilled(at, end, kPanel);
    draw->AddRect(at, end, color(0, 0, 0, 130));
    draw->AddRect(ImVec2(at.x + 1, at.y + 1), ImVec2(end.x - 1, end.y - 1),
                  color(255, 255, 255, 25));
    if (title && *title) {
        ImFont* font = g_font_bold ? g_font_bold : ImGui::GetFont();
        const ImVec2 width = font->CalcTextSizeA(13, FLT_MAX, 0, title);
        draw->AddLine(ImVec2(at.x + 11, at.y),
                      ImVec2(at.x + 22 + width.x, at.y), kPanel, 3);
        add_text(draw, ImVec2(at.x + 16, at.y - 7), title, kText, font, 13);
    }
}

bool button(const char* id, const char* label, ImVec2 at, ImVec2 size,
            bool primary = false, bool enabled = true) {
    ImGui::SetCursorScreenPos(at);
    ImGui::PushID(id);
    ImGui::InvisibleButton("##button", size);
    const bool hover = enabled && ImGui::IsItemHovered();
    const bool held = enabled && ImGui::IsItemActive();
    const bool pressed = enabled && ImGui::IsItemClicked();
    ImGui::PopID();
    auto* draw = ImGui::GetWindowDrawList();
    const ImVec2 end(at.x + size.x, at.y + size.y);
    if (primary) {
        const ImU32 top = enabled ? (held ? color(104, 142, 0) :
                                    hover ? color(170, 211, 29) : color(144, 190, 5)) :
                                    color(53, 62, 38);
        const ImU32 bottom = enabled ? (held ? color(83, 112, 0) :
                                       hover ? color(119, 161, 0) : color(105, 145, 0)) :
                                       color(43, 49, 37);
        draw->AddRectFilledMultiColor(at, end, top, top, bottom, bottom);
    } else {
        const int lift = held ? 0 : hover ? 12 : 0;
        draw->AddRectFilledMultiColor(at, end, color(42 + lift, 42 + lift, 42 + lift),
            color(42 + lift, 42 + lift, 42 + lift), color(28 + lift, 28 + lift, 28 + lift),
            color(28 + lift, 28 + lift, 28 + lift));
    }
    draw->AddRect(at, end, color(0, 0, 0, 170));
    draw->AddRect(ImVec2(at.x + 1, at.y + 1), ImVec2(end.x - 1, end.y - 1),
                  color(255, 255, 255, primary && enabled ? 30 : 18));
    ImFont* font = g_font_bold ? g_font_bold : ImGui::GetFont();
    const ImVec2 label_size = font->CalcTextSizeA(13, FLT_MAX, 0, label);
    add_text(draw, ImVec2(at.x + (size.x - label_size.x) * .5f,
                           at.y + (size.y - 13) * .5f - 1), label,
             enabled ? (primary ? color(13, 20, 0) : kText) : kMuted, font, 13);
    return pressed;
}

struct Completion {
    bool was_install = false;
    bool was_build = false;
    bool has_status = false;
    loader::Status status;
    loader::Result result;
};

enum class TaskKind { None, Refresh, Build, Install };

struct AppState {
    loader::Status status;
    std::wstring dll_path;
    std::wstring helper_path;
    std::deque<std::string> log;
    int page = 0;
    bool busy = false;
    bool have_status = false;
    bool installed_once = false;
    bool paths_modified = false;
    TaskKind task = TaskKind::None;
    std::mutex completion_mutex;
    std::optional<Completion> completion;
    std::thread worker;
};

void log_line(AppState& state, const std::wstring& line) {
    SYSTEMTIME now{};
    GetLocalTime(&now);
    char prefix[16]{};
    std::snprintf(prefix, sizeof(prefix), "%02u:%02u:%02u  ",
                  now.wHour, now.wMinute, now.wSecond);
    state.log.push_back(std::string(prefix) + utf8(line));
    while (state.log.size() > 120) state.log.pop_front();
}

void start_refresh(AppState& state) {
    if (state.busy) return;
    if (state.worker.joinable()) state.worker.join();
    state.busy = true;
    state.task = TaskKind::Refresh;
    state.worker = std::thread([&state] {
        Completion completion;
        try {
            completion.status = loader::refresh_status();
            completion.has_status = true;
            completion.result = {true, L"Состояние обновлено"};
        } catch (const std::exception& error) {
            completion.result = {false, L"Ошибка проверки: " + wide(error.what())};
        } catch (...) {
            completion.result = {false, L"Не удалось проверить состояние"};
        }
        std::lock_guard<std::mutex> lock(state.completion_mutex);
        state.completion = std::move(completion);
    });
}

void start_build(AppState& state) {
    if (state.busy) return;
    if (state.worker.joinable()) state.worker.join();
    state.busy = true;
    state.task = TaskKind::Build;
    log_line(state, L"Обновление host DLL и ARM64 helper запущено");
    state.worker = std::thread([&state] {
        Completion completion;
        completion.was_build = true;
        try {
            completion.result = loader::build();
            if (completion.result.ok) {
                try {
                    completion.status = loader::refresh_status();
                    completion.has_status = true;
                } catch (...) {
                    completion.result.message += L"; состояние файлов нужно обновить вручную";
                }
            }
        } catch (const std::exception& error) {
            completion.result = {false, L"Ошибка сборки: " + wide(error.what())};
        } catch (...) {
            completion.result = {false, L"Сборка завершилась с ошибкой"};
        }
        std::lock_guard<std::mutex> lock(state.completion_mutex);
        state.completion = std::move(completion);
    });
}

void start_install(AppState& state) {
    if (state.busy) return;
    if (state.worker.joinable()) state.worker.join();
    const std::wstring dll = state.dll_path;
    const std::wstring helper = state.helper_path;
    state.busy = true;
    state.task = TaskKind::Install;
    log_line(state, L"Запущена установка выбранной сборки");
    state.worker = std::thread([&state, dll, helper] {
        Completion completion;
        completion.was_install = true;
        try {
            completion.result = loader::install(dll, helper);
            try {
                completion.status = loader::refresh_status();
                completion.has_status = true;
            } catch (...) {
                completion.result.message += L"; состояние нужно обновить вручную";
            }
        } catch (const std::exception& error) {
            completion.result = {false, L"Ошибка установки: " + wide(error.what())};
        } catch (...) {
            completion.result = {false, L"Установка завершилась с ошибкой"};
        }
        std::lock_guard<std::mutex> lock(state.completion_mutex);
        state.completion = std::move(completion);
    });
}

void collect_completion(AppState& state) {
    std::optional<Completion> result;
    {
        std::lock_guard<std::mutex> lock(state.completion_mutex);
        if (state.completion) {
            result = std::move(state.completion);
            state.completion.reset();
        }
    }
    if (!result) return;
    if (state.worker.joinable()) state.worker.join();
    state.busy = false;
    state.task = TaskKind::None;
    if (result->has_status) {
        state.status = std::move(result->status);
        state.have_status = true;
        if (!state.paths_modified || result->was_build) {
            if (!state.status.dll_path.empty()) state.dll_path = state.status.dll_path;
            if (!state.status.helper_path.empty()) state.helper_path = state.status.helper_path;
            if (result->was_build) state.paths_modified = false;
        }
    }
    if (result->was_install && result->result.ok) state.installed_once = true;
    log_line(state, result->result.message.empty() ?
             (result->result.ok ? L"Операция завершена" : L"Операция не завершена") :
             result->result.message);
}

void draw_status(ImDrawList* draw, ImVec2 pos, ImVec2 size, const char* caption,
                 const std::wstring& value, const std::wstring& detail, bool good,
                 bool known) {
    panel(draw, pos, size, "");
    draw->AddCircleFilled(ImVec2(pos.x + 23, pos.y + 33), 4.5f,
                          !known ? kMuted : good ? kLime : kRed);
    add_text(draw, ImVec2(pos.x + 38, pos.y + 23), caption, kMuted,
             g_font_bold, 12);
    const std::string state_text = utf8(value.empty() ? L"—" : value);
    add_text(draw, ImVec2(pos.x + 18, pos.y + 57), state_text.c_str(), kText,
             g_font_bold, 14, pos.x + size.x - 14);
    const std::string hint = utf8(detail);
    add_text(draw, ImVec2(pos.x + 18, pos.y + 82), hint.c_str(), kMuted,
             nullptr, 12, pos.x + size.x - 14);
}

void draw_field(AppState& state, HWND hwnd, ImDrawList* draw,
                ImVec2 pos, float width, const char* title,
                std::wstring& value, bool helper, bool enabled) {
    add_text(draw, pos, title, kMuted, g_font_bold, 12);
    const ImVec2 box(pos.x, pos.y + 19);
    draw->AddRectFilled(box, ImVec2(box.x + width, box.y + 38), color(31, 31, 31));
    draw->AddRect(box, ImVec2(box.x + width, box.y + 38), color(0, 0, 0, 175));
    draw->AddRect(ImVec2(box.x + 1, box.y + 1),
                  ImVec2(box.x + width - 1, box.y + 37), color(255, 255, 255, 17));
    const std::string name = utf8(value.empty() ? L"Файл не выбран" : value);
    add_text(draw, ImVec2(box.x + 12, box.y + 12), name.c_str(),
             value.empty() ? kMuted : kText, nullptr, 12, box.x + width - 104);
    ImGui::SetCursorScreenPos(box);
    ImGui::PushID(helper ? "helper_path" : "dll_path");
    ImGui::InvisibleButton("##file_hint", ImVec2(width - 97, 38));
    if (ImGui::IsItemHovered() && !value.empty())
        ImGui::SetTooltip("%s", name.c_str());
    ImGui::PopID();
    if (button(helper ? "choose_helper" : "choose_dll", "ОБЗОР",
               ImVec2(box.x + width - 92, box.y + 5), ImVec2(86, 28),
               false, enabled)) {
        const std::wstring selected = select_file(hwnd, value, helper);
        if (!selected.empty()) {
            value = selected;
            state.paths_modified = true;
            log_line(state, helper ? L"Выбран ARM64 helper" : L"Выбрана host DLL");
        }
    }
}

void draw_recent_log(ImDrawList* draw, ImVec2 pos, ImVec2 size,
                     const std::deque<std::string>& log, int count) {
    panel(draw, pos, size, "ЖУРНАЛ");
    const int available = std::max(0, static_cast<int>((size.y - 33) / 22));
    const int show = std::min({available, count, static_cast<int>(log.size())});
    const int begin = static_cast<int>(log.size()) - show;
    for (int i = 0; i < show; ++i)
        add_text(draw, ImVec2(pos.x + 15, pos.y + 23 + i * 22),
                 log[static_cast<std::size_t>(begin + i)].c_str(),
                 i == show - 1 ? kText : kMuted, nullptr, 12, pos.x + size.x - 16);
}

void draw_shell(ImDrawList* draw, ImVec2 view) {
    draw->AddRectFilled(ImVec2(0, 0), view, color(16, 16, 16));
    if (g_background) {
    draw->AddImage(static_cast<ImTextureID>(reinterpret_cast<std::uintptr_t>(g_background)),
                       ImVec2(5, 5), ImVec2(view.x - 5, view.y - 5),
                       ImVec2(0, 0), ImVec2(1, 1), color(255, 255, 255, 115));
    }
    draw->AddRectFilled(ImVec2(1, 1), ImVec2(view.x - 1, view.y - 1),
                        color(28, 28, 28, 45));
    draw->AddRect(ImVec2(1, 1), ImVec2(view.x - 1, view.y - 1), color(0, 0, 0));
    draw->AddRect(ImVec2(5, 5), ImVec2(view.x - 5, view.y - 5),
                  color(255, 255, 255, 23));
    draw->AddRectFilledMultiColor(ImVec2(7, 7), ImVec2(view.x - 7, 11),
        color(55, 177, 218), color(204, 227, 54),
        color(55, 177, 218), color(204, 227, 54));
    draw->AddRectFilled(ImVec2(7, 7), ImVec2(view.x - 7, 11),
                        color(0, 0, 0, 105));
    draw->AddRectFilled(ImVec2(7, 75), ImVec2(79, view.y - 7), color(16, 16, 16, 235));
    draw->AddLine(ImVec2(80, 75), ImVec2(80, view.y - 7), color(255, 255, 255, 25));
    draw->AddLine(ImVec2(8, 75), ImVec2(view.x - 8, 75), color(255, 255, 255, 23));
    add_text(draw, ImVec2(105, 25), "SO2  /  LOADER", kText, g_font_bold, 22);
    add_text(draw, ImVec2(106, 53), "LOCAL BUILD   •   BLUESTACKS   •   ARM64",
             kMuted, g_font_bold, 11);
    draw->AddCircleFilled(ImVec2(39, 39), 21, color(35, 38, 29));
    draw->AddCircle(ImVec2(39, 39), 20.5f, kLime, 32, 2);
    add_text(draw, ImVec2(26, 28), "S2", kText, g_font_bold, 19);
}

void draw_navigation(AppState& state, ImDrawList* draw) {
    static constexpr const char* icons[] = {"C", "E", "F"};
    static constexpr const char* names[] = {"СЕССИЯ", "ФАЙЛЫ", "ЖУРНАЛ"};
    for (int i = 0; i < 3; ++i) {
        const float y = 93.f + i * 75.f;
        const ImVec2 at(13, y);
        const ImVec2 size(61, 62);
        ImGui::SetCursorScreenPos(at);
        ImGui::PushID(i);
        ImGui::InvisibleButton("##nav", size);
        const bool hovered = ImGui::IsItemHovered();
        if (ImGui::IsItemClicked()) state.page = i;
        if (hovered) ImGui::SetTooltip("%s", names[i]);
        ImGui::PopID();
        if (state.page == i) {
            draw->AddRectFilled(at, ImVec2(at.x + size.x, at.y + size.y),
                                color(36, 44, 22));
            draw->AddRectFilled(ImVec2(9, y), ImVec2(12, y + 62), kLime);
            draw->AddRect(at, ImVec2(at.x + size.x, at.y + size.y),
                          color(255, 255, 255, 21));
        } else if (hovered) {
            draw->AddRectFilled(at, ImVec2(at.x + size.x, at.y + size.y),
                                color(39, 39, 39));
        }
        add_text(draw, ImVec2(27, y + 10), icons[i],
                 state.page == i ? kLime : hovered ? kText : kMuted,
                 g_font_icon ? g_font_icon : g_font_bold, 37);
    }
}

bool install_ready(const AppState& state) {
    return state.have_status && state.status.ready &&
           state.status.host_running && state.status.game_running &&
           !state.status.module_loaded && !state.dll_path.empty() &&
           !state.helper_path.empty() && !state.busy;
}

void draw_dashboard(AppState& state, HWND hwnd, ImDrawList* draw, ImVec2 view) {
    const float left = 105;
    const float right = view.x - 18;
    const float width = right - left;
    const float gap = 10;
    const float card_width = (width - gap * 2) / 3;
    std::wstring host = state.status.host_label;
    if (host.empty()) host = state.have_status && state.status.host_running ? L"BlueStacks запущен" : L"Не найден";
    std::wstring game = state.status.game_label;
    if (game.empty()) game = state.have_status && state.status.game_running ? L"Игра запущена" : L"Не найдена";
    std::wstring helper = state.status.helper_label;
    if (helper.empty()) helper = state.have_status && state.status.helper_present ?
                                 L"ARM64 файл готов" : L"Файл не найден";
    const std::wstring pid = state.status.host_pid ?
        L"PID " + std::to_wstring(state.status.host_pid) : L"Ожидание процесса";
    draw_status(draw, ImVec2(left, 98), ImVec2(card_width, 107), "BLUESTACKS",
                host, pid, state.status.host_running, state.have_status);
    draw_status(draw, ImVec2(left + card_width + gap, 98),
                ImVec2(card_width, 107), "STANDOFF 2", game,
                state.status.game_running ? L"Процесс игры обнаружен" : L"Проверь запуск игры",
                state.status.game_running, state.have_status);
    draw_status(draw, ImVec2(left + (card_width + gap) * 2, 98),
                ImVec2(card_width, 107), "ARM64 HELPER", helper,
                state.status.helper_present ? L"Локальный файл проверен" :
                                              L"Собери или выбери .so",
                state.status.helper_present, state.have_status);

    const float log_top = std::max(412.f, view.y - 176);
    const float middle_top = 219;
    const float middle_height = std::max(180.f, log_top - middle_top - 14);
    const float action_width = std::max(252.f, width * .34f);
    const float file_width = width - action_width - 13;
    const ImVec2 file_pos(left, middle_top);
    const ImVec2 action_pos(left + file_width + 13, middle_top);
    panel(draw, file_pos, ImVec2(file_width, middle_height), "СБОРКА");
    panel(draw, action_pos, ImVec2(action_width, middle_height), "УСТАНОВКА");
    draw_field(state, hwnd, draw, ImVec2(file_pos.x + 15, file_pos.y + 29),
               file_width - 30, "HOST DLL", state.dll_path, false, !state.busy);
    draw_field(state, hwnd, draw, ImVec2(file_pos.x + 15, file_pos.y + 100),
               file_width - 30, "ARM64 HELPER", state.helper_path, true, !state.busy);
    if (button("folder_dashboard", "ОТКРЫТЬ ПАПКУ",
               ImVec2(file_pos.x + 15, file_pos.y + middle_height - 35),
               ImVec2(147, 26), false, true))
        open_folder(hwnd, state.dll_path);
    const std::string version = utf8(state.status.version.empty() ? L"Локальная сборка" :
                                                                state.status.version);
    add_text(draw, ImVec2(file_pos.x + 175, file_pos.y + middle_height - 28),
             version.c_str(), kMuted, nullptr, 12, file_pos.x + file_width - 13);

    const ImVec2 action_text(action_pos.x + 16, action_pos.y + 28);
    const bool blocked = state.have_status && state.status.module_loaded;
    if (blocked) {
        add_text(draw, action_text, "Модуль уже загружен.", kRed,
                 g_font_bold, 12, action_pos.x + action_width - 12);
        add_text(draw, ImVec2(action_text.x, action_text.y + 22),
                 "Полностью перезапусти BlueStacks", kText, nullptr, 12,
                 action_pos.x + action_width - 12);
        add_text(draw, ImVec2(action_text.x, action_text.y + 41),
                 "перед новой установкой.", kText, nullptr, 12,
                 action_pos.x + action_width - 12);
        if (!state.status.module_label.empty()) {
            const std::string module = utf8(state.status.module_label);
            add_text(draw, ImVec2(action_text.x, action_text.y + 63),
                     module.c_str(), kMuted, nullptr, 11,
                     action_pos.x + action_width - 12);
        }
    } else if (state.have_status && !state.status.ready) {
        add_text(draw, action_text, "УСТАНОВКА ПОКА НЕДОСТУПНА", kRed,
                 g_font_bold, 12, action_pos.x + action_width - 12);
        const std::string blocker = utf8(state.status.blocker_label.empty() ?
            L"Проверь состояние процесса и файлов." : state.status.blocker_label);
        add_text(draw, ImVec2(action_text.x, action_text.y + 24),
                 blocker.c_str(), kText, nullptr, 12,
                 action_pos.x + action_width - 12);
    } else {
        add_text(draw, action_text, "01   Выбери DLL и helper", kText, nullptr, 12,
                 action_pos.x + action_width - 12);
        add_text(draw, ImVec2(action_text.x, action_text.y + 20),
                 "02   Проверь статус BlueStacks", kText, nullptr, 12,
                 action_pos.x + action_width - 12);
        add_text(draw, ImVec2(action_text.x, action_text.y + 40),
                 "03   Нажми «Установить»", kText, nullptr, 12,
                 action_pos.x + action_width - 12);
    }
    if (button("build_dashboard", state.busy && state.task == TaskKind::Build ?
               "ОБНОВЛЕНИЕ..." : "ОБНОВИТЬ СБОРКИ",
               ImVec2(action_pos.x + 16, action_pos.y + middle_height - 97),
               ImVec2(action_width - 32, 35), false, !state.busy))
        start_build(state);
    if (button("install_dashboard", state.busy && state.task == TaskKind::Install ?
               "УСТАНОВКА..." : "УСТАНОВИТЬ",
               ImVec2(action_pos.x + 16, action_pos.y + middle_height - 54),
               ImVec2(action_width - 32, 38), true, install_ready(state)))
        ImGui::OpenPopup("##confirm_install");

    draw_recent_log(draw, ImVec2(left, log_top), ImVec2(width, view.y - log_top - 18),
                    state.log, 6);
}

void draw_files(AppState& state, HWND hwnd, ImDrawList* draw, ImVec2 view) {
    const float left = 105;
    const float width = view.x - left - 18;
    panel(draw, ImVec2(left, 99), ImVec2(width, 300), "ЛОКАЛЬНЫЕ ФАЙЛЫ");
    add_text(draw, ImVec2(left + 18, 124),
             "Выбранные файлы используются только после нажатия «Установить».",
             kMuted, nullptr, 12, left + width - 20);
    draw_field(state, hwnd, draw, ImVec2(left + 18, 160), width - 36,
               "HOST DLL  /  WINDOWS X64", state.dll_path, false, !state.busy);
    draw_field(state, hwnd, draw, ImVec2(left + 18, 242), width - 36,
               "ARM HELPER  /  ANDROID ARM64", state.helper_path, true, !state.busy);
    if (button("folder_files", "ОТКРЫТЬ ПАПКУ",
               ImVec2(left + 18, 351), ImVec2(154, 28)))
        open_folder(hwnd, state.dll_path);
    panel(draw, ImVec2(left, 414), ImVec2(width, view.y - 432), "ПРОВЕРКА");
    const bool blocked = state.have_status && state.status.module_loaded;
    const char* title = blocked ? "ТРЕБУЕТСЯ ПЕРЕЗАПУСК BLUESTACKS" :
                        !state.have_status ? "ИДЁТ ПРОВЕРКА" :
                        !state.status.ready ? "ПОКА НЕ ГОТОВО" :
                        "ГОТОВО К РУЧНОЙ УСТАНОВКЕ";
    add_text(draw, ImVec2(left + 19, 442), title,
             blocked || (state.have_status && !state.status.ready) ? kRed : kLime,
             g_font_bold, 13, left + width - 20);
    const std::string blocker = utf8(state.status.blocker_label);
    add_text(draw, ImVec2(left + 19, 466),
             blocked ? "Модуль уже в процессе. Закрой все процессы BlueStacks и запусти снова." :
             !state.status.ready && !blocker.empty() ? blocker.c_str() :
             "После выбора файлов вернись на вкладку «Сессия».",
             kText, nullptr, 12, left + width - 20);
    add_text(draw, ImVec2(left + 19, view.y - 465 + 414),
             "Проверка повторной загрузки не гарантирует защиту от блокировки аккаунта.",
             kMuted, nullptr, 12, left + width - 20);
}

void draw_activity(const AppState& state, ImDrawList* draw, ImVec2 view) {
    const float left = 105;
    const float width = view.x - left - 18;
    const float height = view.y - 117;
    panel(draw, ImVec2(left, 99), ImVec2(width, height), "ЖУРНАЛ ДЕЙСТВИЙ");
    const int lines = std::max(0, static_cast<int>((height - 42) / 23));
    const int shown = std::min(lines, static_cast<int>(state.log.size()));
    const int first = static_cast<int>(state.log.size()) - shown;
    for (int i = 0; i < shown; ++i) {
        const float y = 127.f + 23.f * i;
        if (i % 2 == 1)
            draw->AddRectFilled(ImVec2(left + 9, y - 3),
                                ImVec2(left + width - 9, y + 17), color(255, 255, 255, 5));
        add_text(draw, ImVec2(left + 18, y),
                 state.log[static_cast<std::size_t>(first + i)].c_str(),
                 i == shown - 1 ? kText : kMuted, nullptr, 12, left + width - 18);
    }
    if (state.log.empty())
        add_text(draw, ImVec2(left + 18, 128), "Журнал пока пуст.", kMuted);
}

void draw_app(AppState& state, HWND hwnd) {
    const ImVec2 view = ImGui::GetIO().DisplaySize;
    ImGui::SetNextWindowPos(ImVec2(0, 0));
    ImGui::SetNextWindowSize(view);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0);
    ImGui::Begin("##loader", nullptr, ImGuiWindowFlags_NoTitleBar |
                 ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize |
                 ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoSavedSettings);
    auto* draw = ImGui::GetWindowDrawList();
    draw_shell(draw, view);
    draw_navigation(state, draw);
    if (button("refresh", state.busy && state.task == TaskKind::Refresh ?
               "ПРОВЕРКА..." : "ОБНОВИТЬ",
               ImVec2(view.x - 133, 29), ImVec2(113, 30), false, !state.busy)) {
        log_line(state, L"Проверка состояния BlueStacks");
        start_refresh(state);
    }
    if (state.page == 0) draw_dashboard(state, hwnd, draw, view);
    else if (state.page == 1) draw_files(state, hwnd, draw, view);
    else draw_activity(state, draw, view);
    ImGui::SetNextWindowSize(ImVec2(420, 170), ImGuiCond_Appearing);
    if (ImGui::BeginPopupModal("##confirm_install", nullptr,
                              ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoTitleBar)) {
        ImGui::SetCursorPos(ImVec2(20, 20));
        ImGui::TextUnformatted("ПОДТВЕРДИ УСТАНОВКУ");
        ImGui::SetCursorPos(ImVec2(20, 50));
        ImGui::TextWrapped("В текущие процессы будет загружена одна DLL и один ARM64-хелпер. Повторная установка потребует перезапуска BlueStacks.");
        ImGui::SetCursorPos(ImVec2(20, 119));
        if (ImGui::Button("ОТМЕНА", ImVec2(180, 32))) ImGui::CloseCurrentPopup();
        ImGui::SameLine(214);
        if (ImGui::Button("УСТАНОВИТЬ", ImVec2(180, 32))) {
            if (install_ready(state)) start_install(state);
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
    ImGui::End();
    ImGui::PopStyleVar(2);
}

LRESULT CALLBACK window_proc(HWND hwnd, UINT message, WPARAM wp, LPARAM lp) {
    if (ImGui::GetCurrentContext() && ImGui_ImplWin32_WndProcHandler(hwnd, message, wp, lp))
        return TRUE;
    switch (message) {
    case WM_SIZE:
        if (wp != SIZE_MINIMIZED) {
            g_resize_width = LOWORD(lp);
            g_resize_height = HIWORD(lp);
        }
        return 0;
    case WM_GETMINMAXINFO: {
        auto* limits = reinterpret_cast<MINMAXINFO*>(lp);
        limits->ptMinTrackSize = POINT{920, 660};
        return 0;
    }
    case WM_SYSCOMMAND:
        if ((wp & 0xfff0) == SC_KEYMENU) return 0;
        break;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, message, wp, lp);
}

} // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show) {
    const HRESULT apartment = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_CLASSDC;
    wc.lpfnWndProc = window_proc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
    wc.lpszClassName = L"SO2LoaderWindow";
    if (!RegisterClassExW(&wc)) return 1;
    RECT rect{0, 0, 980, 640};
    AdjustWindowRect(&rect, WS_OVERLAPPEDWINDOW, FALSE);
    const int width = rect.right - rect.left;
    const int height = rect.bottom - rect.top;
    const int x = (GetSystemMetrics(SM_CXSCREEN) - width) / 2;
    const int y = (GetSystemMetrics(SM_CYSCREEN) - height) / 2;
    HWND hwnd = CreateWindowW(wc.lpszClassName, L"SO2 Loader",
                              WS_OVERLAPPEDWINDOW, x, y, width, height,
                              nullptr, nullptr, instance, nullptr);
    if (!hwnd || !create_device(hwnd)) {
        cleanup_device();
        if (hwnd) DestroyWindow(hwnd);
        UnregisterClassW(wc.lpszClassName, instance);
        if (SUCCEEDED(apartment)) CoUninitialize();
        return 2;
    }

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    ImGuiStyle& style = ImGui::GetStyle();
    style.WindowRounding = 0;
    style.FrameRounding = 0;
    style.PopupRounding = 0;
    style.WindowPadding = ImVec2(0, 0);
    style.Colors[ImGuiCol_WindowBg] = ImVec4(.07f, .07f, .07f, 1);
    style.Colors[ImGuiCol_PopupBg] = ImVec4(.10f, .10f, .10f, 1);
    style.Colors[ImGuiCol_Border] = ImVec4(.27f, .27f, .27f, 1);
    ImFontConfig font_config{};
    font_config.OversampleH = 4;
    font_config.OversampleV = 4;
    font_config.RasterizerMultiply = 1.2f;
    const ImWchar* glyphs = io.Fonts->GetGlyphRangesCyrillic();
    g_font_regular = io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\verdana.ttf",
                                                 13, &font_config, glyphs);
    g_font_bold = io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\verdanab.ttf",
                                              13, &font_config, glyphs);
    ImFontConfig icon_config{};
    icon_config.FontDataOwnedByAtlas = false;
    static const ImWchar icon_range[] = {0x42, 0x49, 0};
    g_font_icon = io.Fonts->AddFontFromMemoryTTF(
        const_cast<unsigned char*>(skeet_assets::icons_ttf),
        static_cast<int>(skeet_assets::icons_ttf_size), 37,
        &icon_config, icon_range);
    if (!g_font_regular) g_font_regular = io.Fonts->AddFontDefault();
    if (!g_font_bold) g_font_bold = g_font_regular;
    io.FontDefault = g_font_regular;
    ImGui_ImplWin32_Init(hwnd);
    ImGui_ImplDX11_Init(g_device, g_context);
    create_background_texture();
    ShowWindow(hwnd, show);
    UpdateWindow(hwnd);

    AppState state;
    log_line(state, L"Лоадер запущен. Установка начнётся только по нажатию кнопки.");
    start_refresh(state);
    bool done = false;
    while (!done) {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
            if (msg.message == WM_QUIT) done = true;
        }
        if (done) break;
        if (IsIconic(hwnd)) { Sleep(35); continue; }
        if (g_resize_width && g_resize_height) {
            if (g_render_target) { g_render_target->Release(); g_render_target = nullptr; }
            g_swapchain->ResizeBuffers(0, g_resize_width, g_resize_height,
                                       DXGI_FORMAT_UNKNOWN, 0);
            g_resize_width = g_resize_height = 0;
            create_render_target();
        }
        collect_completion(state);
        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();
        draw_app(state, hwnd);
        ImGui::Render();
        constexpr float clear[] = {.065f, .065f, .065f, 1};
        g_context->OMSetRenderTargets(1, &g_render_target, nullptr);
        g_context->ClearRenderTargetView(g_render_target, clear);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        g_swapchain->Present(1, 0);
    }
    if (state.worker.joinable()) state.worker.join();
    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();
    cleanup_device();
    DestroyWindow(hwnd);
    UnregisterClassW(wc.lpszClassName, instance);
    if (SUCCEEDED(apartment)) CoUninitialize();
    return 0;
}
