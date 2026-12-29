// Copyright 2026 Lime3DS Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <array>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <stdexcept>
#include <utility>
#include <windows.h>
#include <glad/glad.h>
#include "lime_qa/wgl_pbuffer.h"

namespace LimeQA {
namespace {

// WGL_ARB_pixel_format, WGL_ARB_pbuffer, and WGL_ARB_create_context_profile.
constexpr int wgl_acceleration = 0x2003;
constexpr int wgl_support_opengl = 0x2010;
constexpr int wgl_pixel_type = 0x2013;
constexpr int wgl_full_acceleration = 0x2027;
constexpr int wgl_type_rgba = 0x202B;
constexpr int wgl_draw_to_pbuffer = 0x202D;
constexpr int wgl_context_major_version = 0x2091;
constexpr int wgl_context_minor_version = 0x2092;
constexpr int wgl_context_profile_mask = 0x9126;
constexpr int wgl_context_core_profile_bit = 0x00000001;

DECLARE_HANDLE(HPBUFFERARB);

using ChoosePixelFormat = BOOL(WINAPI*)(HDC, const int*, const FLOAT*, UINT, int*, UINT*);
using CreatePbuffer = HPBUFFERARB(WINAPI*)(HDC, int, int, int, const int*);
using GetPbufferDC = HDC(WINAPI*)(HPBUFFERARB);
using ReleasePbufferDC = int(WINAPI*)(HPBUFFERARB, HDC);
using DestroyPbuffer = BOOL(WINAPI*)(HPBUFFERARB);
using CreateContextAttribs = HGLRC(WINAPI*)(HDC, HGLRC, const int*);

void Require(bool success, const char* operation) {
    if (!success) {
        const DWORD error = GetLastError();
        throw std::runtime_error(std::string{operation} + " failed (Windows error " +
                                 std::to_string(error) + ')');
    }
}

PROC LookupWglFunction(const char* name) {
    const PROC address = wglGetProcAddress(name);
    const auto value = reinterpret_cast<std::uintptr_t>(address);
    return value <= 3 || value == static_cast<std::uintptr_t>(-1) ? nullptr : address;
}

template <typename Function>
Function LoadWglFunction(const char* name) {
    const PROC address = LookupWglFunction(name);
    if (!address) {
        throw std::runtime_error(std::string{"The WGL driver does not provide "} + name);
    }
    return std::bit_cast<Function>(address);
}

void* LoadGlFunction(const char* name) {
    if (const PROC address = LookupWglFunction(name)) {
        return reinterpret_cast<void*>(address);
    }
    return reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"opengl32.dll"), name));
}

bool DetachIfCurrent(HGLRC context) noexcept {
    return !context || wglGetCurrentContext() != context || wglMakeCurrent(nullptr, nullptr);
}

struct SavedBinding {
    const HDC device = wglGetCurrentDC();
    const HGLRC context = wglGetCurrentContext();

    ~SavedBinding() {
        Restore();
    }

    bool Restore() const noexcept {
        return (wglGetCurrentContext() == context && wglGetCurrentDC() == device) ||
               wglMakeCurrent(device, context);
    }
};

struct Bootstrap {
    HWND window = nullptr;
    HDC device = nullptr;
    HGLRC context = nullptr;

    ~Bootstrap() {
        Close();
    }

    void Open() {
        // A message-only window lets the driver discover WGL without a desktop surface.
        window = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 1, 1, HWND_MESSAGE, nullptr, nullptr,
                                 nullptr);
        Require(window != nullptr, "Creating the message-only WGL bootstrap");
        device = GetDC(window);
        Require(device != nullptr, "Getting the WGL bootstrap device context");

        PIXELFORMATDESCRIPTOR descriptor{};
        descriptor.nSize = static_cast<WORD>(sizeof(descriptor));
        descriptor.nVersion = 1;
        descriptor.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER;
        descriptor.iPixelType = PFD_TYPE_RGBA;
        descriptor.cColorBits = 24;
        descriptor.cDepthBits = 24;
        const int format = ::ChoosePixelFormat(device, &descriptor);
        Require(format != 0, "Choosing the WGL bootstrap pixel format");
        Require(SetPixelFormat(device, format, &descriptor), "Setting the WGL bootstrap format");

        context = wglCreateContext(device);
        Require(context != nullptr, "Creating the WGL bootstrap context");
        Require(wglMakeCurrent(device, context), "Binding the WGL bootstrap context");
    }

    bool Close() noexcept {
        bool context_closed = true;
        if (context) {
            context_closed = DetachIfCurrent(context) && wglDeleteContext(context);
            if (context_closed) {
                context = nullptr;
            }
        }
        if (device) {
            ReleaseDC(window, std::exchange(device, nullptr));
        }
        bool window_closed = true;
        if (window) {
            window_closed = DestroyWindow(window) != FALSE;
            if (window_closed) {
                window = nullptr;
            }
        }
        return context_closed && window_closed;
    }
};

struct PbufferFunctions {
    CreatePbuffer create{};
    GetPbufferDC get_dc{};
    ReleasePbufferDC release_dc{};
    DestroyPbuffer destroy{};
    CreateContextAttribs create_context{};

    static PbufferFunctions Load() {
        return {
            LoadWglFunction<CreatePbuffer>("wglCreatePbufferARB"),
            LoadWglFunction<GetPbufferDC>("wglGetPbufferDCARB"),
            LoadWglFunction<ReleasePbufferDC>("wglReleasePbufferDCARB"),
            LoadWglFunction<DestroyPbuffer>("wglDestroyPbufferARB"),
            LoadWglFunction<CreateContextAttribs>("wglCreateContextAttribsARB"),
        };
    }
};

std::string GetGlIdentity(GLenum token) {
    const auto* value = reinterpret_cast<const char*>(glGetString(token));
    if (!value || !*value) {
        throw std::runtime_error("The pbuffer context did not report an OpenGL identity");
    }
    return value;
}

} // namespace

struct WglPbuffer::Impl {
    PbufferFunctions functions;
    int pixel_format = 0;
    HPBUFFERARB surface = nullptr;
    HDC device = nullptr;
    HGLRC context = nullptr;
    std::string renderer;
    std::string version;

    ~Impl() {
        if (context) {
            DetachIfCurrent(context);
            wglDeleteContext(context);
        }
        if (device) {
            functions.release_dc(surface, device);
        }
        if (surface) {
            functions.destroy(surface);
        }
    }

    void Open(HDC source, int format, HGLRC shared_context) {
        constexpr std::array attributes{
            wgl_context_major_version, 4, wgl_context_minor_version, 3,
            wgl_context_profile_mask, wgl_context_core_profile_bit, 0,
        };
        pixel_format = format;
        surface = functions.create(source, pixel_format, 1, 1, nullptr);
        Require(surface != nullptr, "Creating an off-screen WGL pbuffer");
        device = functions.get_dc(surface);
        Require(device != nullptr, "Getting the WGL pbuffer device context");
        context = functions.create_context(device, shared_context, attributes.data());
        Require(context != nullptr, "Creating a WGL OpenGL 4.3 core context");
    }
};

WglPbuffer::WglPbuffer() : impl{std::make_unique<Impl>()} {
    const SavedBinding previous;
    Bootstrap bootstrap;
    bootstrap.Open();

    constexpr std::array pixel_attributes{
        wgl_draw_to_pbuffer, TRUE, wgl_support_opengl, TRUE, wgl_pixel_type, wgl_type_rgba,
        wgl_acceleration, wgl_full_acceleration, 0,
    };
    const auto choose_format = LoadWglFunction<ChoosePixelFormat>("wglChoosePixelFormatARB");
    int format = 0;
    UINT count = 0;
    Require(choose_format(bootstrap.device, pixel_attributes.data(), nullptr, 1, &format, &count),
            "Choosing an accelerated WGL pbuffer pixel format");
    if (count == 0 || format == 0) {
        throw std::runtime_error("The WGL driver has no accelerated pbuffer pixel format");
    }
    impl->functions = PbufferFunctions::Load();
    impl->Open(bootstrap.device, format, nullptr);
    MakeCurrent();

    if (!gladLoadGLLoader(LoadGlFunction) || !GLAD_GL_VERSION_4_3) {
        throw std::runtime_error("The WGL pbuffer requires an OpenGL 4.3 core driver");
    }
    GLint profile_mask = 0;
    glGetIntegerv(GL_CONTEXT_PROFILE_MASK, &profile_mask);
    if (!(profile_mask & GL_CONTEXT_CORE_PROFILE_BIT)) {
        throw std::runtime_error("The WGL driver did not create an OpenGL core context");
    }
    impl->renderer = GetGlIdentity(GL_RENDERER);
    impl->version = GetGlIdentity(GL_VERSION);

    // WGL function addresses can vary by pixel format. Resolve them again for the pbuffer.
    impl->functions = PbufferFunctions::Load();
    Require(bootstrap.Close(), "Destroying the message-only WGL bootstrap");
    Require(previous.Restore(), "Restoring the caller's WGL binding");
}

WglPbuffer::WglPbuffer(std::unique_ptr<Impl> impl_) : impl{std::move(impl_)} {}

WglPbuffer::~WglPbuffer() = default;

void WglPbuffer::MakeCurrent() {
    Require(wglMakeCurrent(impl->device, impl->context), "Binding a WGL pbuffer context");
}

void WglPbuffer::DoneCurrent() {
    if (!DetachIfCurrent(impl->context)) {
        std::fputs("lime-qa: Could not release the current WGL pbuffer context\n", stderr);
    }
}

std::unique_ptr<Frontend::GraphicsContext> WglPbuffer::CreateSharedContext() const {
    auto shared = std::make_unique<Impl>();
    shared->functions = impl->functions;
    shared->Open(impl->device, impl->pixel_format, impl->context);
    return std::unique_ptr<WglPbuffer>{new WglPbuffer(std::move(shared))};
}

const std::string& WglPbuffer::Renderer() const {
    return impl->renderer;
}

const std::string& WglPbuffer::Version() const {
    return impl->version;
}

} // namespace LimeQA
