// Copyright 2026 Lime3DS Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

#if defined(_WIN32) && defined(ENABLE_OPENGL)

#include <memory>
#include <string>
#include "core/frontend/emu_window.h"

namespace LimeQA {

class WglPbuffer final : public Frontend::GraphicsContext {
public:
    WglPbuffer();
    ~WglPbuffer() override;

    void MakeCurrent() override;
    void DoneCurrent() override;

    std::unique_ptr<Frontend::GraphicsContext> CreateSharedContext() const;
    const std::string& Renderer() const;
    const std::string& Version() const;

private:
    struct Impl;
    explicit WglPbuffer(std::unique_ptr<Impl> impl_);

    std::unique_ptr<Impl> impl;
};

} // namespace LimeQA

#endif
