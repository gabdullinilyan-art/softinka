#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "visuals/ui/skeet_background.hpp"

#include "visuals/ui/skeet_assets.hpp"

#include <windows.h>
#include <wincodec.h>
#include <GL/gl.h>

#include <cstdint>
#include <limits>
#include <mutex>
#include <utility>
#include <vector>

#ifdef _MSC_VER
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "windowscodecs.lib")
#endif

namespace {

template<class T> struct ComObject {
    T* value = nullptr;
    ~ComObject() { if (value) value->Release(); }
    T* operator->() const { return value; }
    T** out() { return &value; }
    ComObject(const ComObject&) = delete;
    ComObject& operator=(const ComObject&) = delete;
    ComObject() = default;
};

struct ComApartment {
    HRESULT result = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ~ComApartment() { if (SUCCEEDED(result)) CoUninitialize(); }
    bool available() const { return SUCCEEDED(result) || result == RPC_E_CHANGED_MODE; }
};

std::mutex g_mutex;
std::vector<unsigned char> g_rgba;
UINT g_width = 0;
UINT g_height = 0;
GLuint g_gl_texture = 0;
ID3D11Device* g_dx_device = nullptr;
ID3D11ShaderResourceView* g_dx_view = nullptr;
enum class Backend { none, gl, dx11 };
Backend g_backend = Backend::none;

bool decode_png() {
    if (!g_rgba.empty()) return true;
    if (skeet_assets::background_png_size > std::numeric_limits<DWORD>::max()) return false;

    ComApartment apartment;
    if (!apartment.available()) return false;

    ComObject<IWICImagingFactory> factory;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr,
                                CLSCTX_INPROC_SERVER, IID_PPV_ARGS(factory.out())))) return false;

    ComObject<IWICStream> stream;
    if (FAILED(factory->CreateStream(stream.out()))) return false;
    if (FAILED(stream->InitializeFromMemory(
            const_cast<BYTE*>(skeet_assets::background_png),
            static_cast<DWORD>(skeet_assets::background_png_size)))) return false;

    ComObject<IWICBitmapDecoder> decoder;
    if (FAILED(factory->CreateDecoderFromStream(stream.value, nullptr,
                                               WICDecodeMetadataCacheOnLoad,
                                               decoder.out()))) return false;

    ComObject<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, frame.out()))) return false;

    UINT width = 0, height = 0;
    if (FAILED(frame->GetSize(&width, &height)) || width == 0 || height == 0 ||
        width > 8192 || height > 8192) return false;

    ComObject<IWICFormatConverter> converter;
    if (FAILED(factory->CreateFormatConverter(converter.out()))) return false;
    if (FAILED(converter->Initialize(frame.value, GUID_WICPixelFormat32bppRGBA,
                                     WICBitmapDitherTypeNone, nullptr, 0,
                                     WICBitmapPaletteTypeCustom))) return false;

    const std::size_t byte_count = static_cast<std::size_t>(width) * height * 4;
    if (byte_count > std::numeric_limits<UINT>::max()) return false;
    std::vector<unsigned char> rgba(byte_count);
    if (FAILED(converter->CopyPixels(nullptr, width * 4,
                                     static_cast<UINT>(byte_count), rgba.data()))) return false;

    g_width = width;
    g_height = height;
    g_rgba = std::move(rgba);
    return true;
}

void clear_dx11() {
    if (g_dx_view) { g_dx_view->Release(); g_dx_view = nullptr; }
    if (g_dx_device) { g_dx_device->Release(); g_dx_device = nullptr; }
}

} // namespace

namespace skeet_background {

bool init_gl() {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!wglGetCurrentContext()) return false;
    if (g_gl_texture) { g_backend = Backend::gl; return true; }
    if (!decode_png()) return false;

    GLint bound = 0, unpack = 4;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &bound);
    glGetIntegerv(GL_UNPACK_ALIGNMENT, &unpack);

    GLuint texture = 0;
    glGenTextures(1, &texture);
    if (!texture) return false;
    glBindTexture(GL_TEXTURE_2D, texture);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, 0x812F); // GL_CLAMP_TO_EDGE
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, 0x812F);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, static_cast<GLsizei>(g_width),
                 static_cast<GLsizei>(g_height), 0, GL_RGBA, GL_UNSIGNED_BYTE,
                 g_rgba.data());
    glPixelStorei(GL_UNPACK_ALIGNMENT, unpack);
    glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(bound));

    g_gl_texture = texture;
    g_backend = Backend::gl;
    return true;
}

bool init_dx11(ID3D11Device* device) {
    if (!device) return false;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_dx_view && g_dx_device == device) { g_backend = Backend::dx11; return true; }
    if (!decode_png()) return false;

    clear_dx11();
    D3D11_TEXTURE2D_DESC desc = {};
    desc.Width = g_width;
    desc.Height = g_height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_IMMUTABLE;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA data = {};
    data.pSysMem = g_rgba.data();
    data.SysMemPitch = g_width * 4;

    ComObject<ID3D11Texture2D> texture;
    if (FAILED(device->CreateTexture2D(&desc, &data, texture.out()))) return false;
    if (FAILED(device->CreateShaderResourceView(texture.value, nullptr, &g_dx_view))) return false;
    g_dx_device = device;
    g_dx_device->AddRef();
    g_backend = Backend::dx11;
    return true;
}

ImTextureID texture_gl() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return static_cast<ImTextureID>(g_gl_texture);
}

ImTextureID texture_dx11() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return static_cast<ImTextureID>(reinterpret_cast<std::uintptr_t>(g_dx_view));
}

ImTextureID texture() {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_backend == Backend::gl) return static_cast<ImTextureID>(g_gl_texture);
    if (g_backend == Backend::dx11)
        return static_cast<ImTextureID>(reinterpret_cast<std::uintptr_t>(g_dx_view));
    return 0;
}

ImVec2 size() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return ImVec2(static_cast<float>(g_width ? g_width : 648),
                  static_cast<float>(g_height ? g_height : 548));
}

void shutdown_gl() {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_gl_texture && wglGetCurrentContext()) glDeleteTextures(1, &g_gl_texture);
    g_gl_texture = 0;
    if (g_backend == Backend::gl)
        g_backend = g_dx_view ? Backend::dx11 : Backend::none;
}

void shutdown_dx11() {
    std::lock_guard<std::mutex> lock(g_mutex);
    clear_dx11();
    if (g_backend == Backend::dx11)
        g_backend = g_gl_texture ? Backend::gl : Backend::none;
}

} // namespace skeet_background
