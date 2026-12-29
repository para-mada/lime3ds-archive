// Copyright 2026 Lime3DS Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

#include "common/common_paths.h"
#include "core/rpc/udp_server.h"
#include "core/rpc/sm_scene.h"
#include "common/detached_tasks.h"
#include "common/file_util.h"
#include "common/logging/backend.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/frontend/emu_window.h"
#include "core/frontend/input.h"
#include "core/hle/service/service.h"
#include "network/network.h"
#include "lime_qa/pc_slot_probe.h"
#include "video_core/gpu.h"
#include "video_core/renderer_base.h"
#include "video_core/renderer_software/renderer_software.h"

#if defined(_WIN32) && defined(ENABLE_OPENGL)
#include "lime_qa/wgl_pbuffer.h"
#endif

namespace {

namespace fs = std::filesystem;
using namespace std::chrono_literals;

constexpr char continue_engine[] = "lime_qa_continue";
constexpr std::uint32_t tap_period_frames = 90;
constexpr std::uint32_t tap_duration_frames = 3;
constexpr std::uint32_t last_tap_frame = 3600;
constexpr std::uint32_t progress_interval_frames = 300;

using Button = Settings::NativeButton::Values;
constexpr auto no_button = Button::NumButtons;

struct NamedButton {
    std::string_view name;
    Button button;
};

constexpr std::array named_buttons{
    NamedButton{"A", Button::A},         NamedButton{"B", Button::B},
    NamedButton{"X", Button::X},         NamedButton{"Y", Button::Y},
    NamedButton{"UP", Button::Up},
    NamedButton{"DOWN", Button::Down},   NamedButton{"LEFT", Button::Left},
    NamedButton{"RIGHT", Button::Right}, NamedButton{"NONE", no_button},
};

enum class CirclePad { Neutral, Up, Down, Left, Right };
enum class StateAction { Save, Load };

struct NamedCirclePad {
    std::string_view name;
    CirclePad direction;
};
constexpr std::array named_circle_pad{
    NamedCirclePad{"CPUP", CirclePad::Up}, NamedCirclePad{"CPDOWN", CirclePad::Down},
    NamedCirclePad{"CPLEFT", CirclePad::Left}, NamedCirclePad{"CPRIGHT", CirclePad::Right},
};

struct FrameStep {
    std::uint64_t frame;
    std::optional<Button> button;
    std::optional<CirclePad> circle_pad;
    std::optional<StateAction> state_action;
    bool capture = false;
    bool observe_scene = false;
    bool observe_coach = false;
    bool end = false;
    bool wait = false;
};

using FramePlan = std::vector<FrameStep>;

std::string Utf8Path(const fs::path& path) {
    const auto utf8 = path.generic_u8string();
    return {utf8.begin(), utf8.end()};
}

bool IsFilesystemLink(const fs::path& path) {
#ifdef _WIN32
    const auto attributes = GetFileAttributesW(path.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES) {
        throw std::runtime_error("Cannot inspect filesystem attributes for " + Utf8Path(path));
    }
    return (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
#else
    return fs::is_symlink(fs::symlink_status(path));
#endif
}

std::optional<FramePlan> ReadFramePlan(const fs::path& plan_path) {
    const auto status = fs::symlink_status(plan_path);
    if (status.type() == fs::file_type::not_found) {
        return std::nullopt;
    }
    if (!fs::is_regular_file(status) || IsFilesystemLink(plan_path)) {
        throw std::runtime_error("frames.txt must be a regular file in the run root");
    }
    std::ifstream input{plan_path};
    if (!input) {
        throw std::runtime_error("Cannot read frames.txt");
    }

    FramePlan plan;
    std::size_t line_number = 0;
    const auto fail = [&](std::string_view reason) {
        throw std::runtime_error("frames.txt line " + std::to_string(line_number) + ": " +
                                 std::string{reason});
    };
    for (std::string line; std::getline(input, line);) {
        ++line_number;
        std::istringstream row{line};
        std::string number;
        std::string action;
        std::string extra;
        if (!(row >> number)) {
            continue;
        }
        if (!(row >> action) || row >> extra) {
            fail("expected a frame number and action");
        }

        std::uint64_t frame{};
        const auto* number_end = number.data() + number.size();
        const auto parsed = std::from_chars(number.data(), number_end, frame);
        if (parsed.ec != std::errc{} || parsed.ptr != number_end || frame == 0) {
            fail("frame must be a positive integer");
        }
        if (!plan.empty() && frame < plan.back().frame) {
            fail("frame numbers must be in ascending order");
        }
        if (plan.empty() || frame > plan.back().frame) {
            if (!plan.empty() && (plan.back().end || plan.back().wait)) {
                fail("END or WAIT must be on the last frame");
            }
            plan.push_back(FrameStep{.frame = frame, .button = std::nullopt});
        }

        auto& step = plan.back();
        if (action == "CAPTURE" && !step.capture) {
            step.capture = true;
        } else if (action == "SCENE" && !step.observe_scene) {
            step.observe_scene = true;
        } else if (action == "COACH" && !step.observe_coach) {
            step.observe_coach = true;
        } else if (action == "END" && !step.end && !step.wait) {
            step.end = true;
        } else if (action == "WAIT" && !step.wait && !step.end) {
            step.wait = true;
        } else if ((action == "SAVE1" || action == "LOAD1") && !step.state_action) {
            step.state_action = action == "SAVE1" ? StateAction::Save : StateAction::Load;
        } else {
            const auto button = std::ranges::find(named_buttons, action, &NamedButton::name);
            const auto direction = std::ranges::find(named_circle_pad, action, &NamedCirclePad::name);
            if (step.button || step.circle_pad ||
                (button == named_buttons.end() && direction == named_circle_pad.end())) {
            fail("unknown action or duplicate input, state action, CAPTURE, SCENE, COACH, END, or WAIT on this frame");
            }
            if (button != named_buttons.end()) {
                step.button = button->button;
            } else {
                step.circle_pad = direction->direction;
            }
        }
    }
    if (!input.eof()) {
        throw std::runtime_error("An error occurred while reading frames.txt");
    }
    if (!plan.empty() && plan.back().wait && !plan.back().capture && !plan.back().observe_scene &&
        !plan.back().observe_coach) {
        fail("WAIT requires a CAPTURE, SCENE, or COACH at the same frame");
    }
    return plan;
}

std::string_view ButtonName(Button button) {
    return std::ranges::find(named_buttons, button, &NamedButton::button)->name;
}

std::vector<std::uint8_t> SoftwareScreenRgb(const SwRenderer::ScreenInfo& screen,
                                           std::uint32_t width, std::uint32_t height) {
    // The software renderer already transposes the LCD framebuffer into landscape RGBA rows.
    const std::size_t area = static_cast<std::size_t>(width) * height;
    if (screen.height != width || screen.width != height || screen.pixels.size() != area * 4) {
        throw std::runtime_error("Unexpected software framebuffer size for " +
                                 std::to_string(width) + "x" + std::to_string(height) + " capture");
    }
    std::vector<std::uint8_t> rgb(area * 3);
    for (std::size_t pixel = 0; pixel < area; ++pixel) {
        std::copy_n(screen.pixels.data() + pixel * 4, 3, rgb.data() + pixel * 3);
    }
    return rgb;
}

void WriteScreen(const fs::path& path, const std::vector<std::uint8_t>& rgb,
                 std::uint32_t width, std::uint32_t height) {
    std::ofstream output{path, std::ios::binary};
    output << "P6\n" << width << ' ' << height << "\n255\n";
    output.write(reinterpret_cast<const char*>(rgb.data()),
                 static_cast<std::streamsize>(rgb.size()));
    output.close();
    if (!output) {
        throw std::runtime_error("Cannot write capture " + Utf8Path(path));
    }
}

void PublishCapture(const fs::path& captures, std::uint64_t frame,
                    const std::vector<std::uint8_t>& top_rgb,
                    const std::vector<std::uint8_t>& bottom_rgb) {
    fs::create_directory(captures);
    if (IsFilesystemLink(captures)) {
        throw std::runtime_error("captures must be a real directory in the run root");
    }

    const auto number = std::to_string(frame);
    const auto top = captures / (number + "-top.ppm");
    const auto bottom = captures / (number + "-bottom.ppm");
    const auto staging = captures / ("." + number + ".tmp");
    const auto staging_top = staging / top.filename();
    const auto staging_bottom = staging / bottom.filename();
    if (!fs::create_directory(staging)) {
        throw std::runtime_error("Capture staging already exists for frame " + number);
    }
    bool top_only = false;
    SCOPE_EXIT({
        std::error_code ignored;
        if (top_only) {
            fs::remove(top, ignored);
        }
        fs::remove(staging_top, ignored);
        fs::remove(staging_bottom, ignored);
        fs::remove(staging, ignored);
    });
    if (fs::exists(fs::symlink_status(top)) || fs::exists(fs::symlink_status(bottom))) {
        throw std::runtime_error("Capture already exists for frame " + number);
    }

    WriteScreen(staging_top, top_rgb, Core::kScreenTopWidth, Core::kScreenTopHeight);
    WriteScreen(staging_bottom, bottom_rgb, Core::kScreenBottomWidth, Core::kScreenBottomHeight);

    // Consumers can open both files once the bottom capture is visible.
    fs::rename(staging_top, top);
    top_only = true;
    fs::rename(staging_bottom, bottom);
    top_only = false;
}

void CaptureSoftwareFrame(const fs::path& captures, std::uint64_t frame) {
    const auto& renderer = static_cast<const SwRenderer::RendererSoftware&>(
        Core::System::GetInstance().GPU().Renderer());
    using VideoCore::ScreenId;
    const auto top = SoftwareScreenRgb(renderer.Screen(ScreenId::TopLeft), Core::kScreenTopWidth,
                                       Core::kScreenTopHeight);
    const auto bottom = SoftwareScreenRgb(renderer.Screen(ScreenId::Bottom),
                                          Core::kScreenBottomWidth, Core::kScreenBottomHeight);
    PublishCapture(captures, frame, top, bottom);
}

#if defined(_WIN32) && defined(ENABLE_OPENGL)
struct OpenGLScreenshot {
    explicit OpenGLScreenshot(std::uint64_t frame_) : frame{frame_} {}

    std::vector<std::uint8_t> CropRgb(const Common::Rectangle<u32>& screen, u32 width,
                                     u32 height) const {
        if (screen.right > layout.width || screen.bottom > layout.height ||
            screen.GetWidth() != width || screen.GetHeight() != height) {
            throw std::runtime_error("Unexpected screen bounds in the OpenGL screenshot");
        }
        std::vector<std::uint8_t> rgb(static_cast<std::size_t>(width) * height * 3);
        for (u32 y = 0; y < height; ++y) {
            const u32 screen_y = screen.top + y;
            const u32 read_y = *invert_y ? layout.height - 1 - screen_y : screen_y;
            const auto* source =
                pixels.data() + (static_cast<std::size_t>(read_y) * layout.width + screen.left) * 4;
            auto* destination = rgb.data() + static_cast<std::size_t>(y) * width * 3;
            for (u32 x = 0; x < width; ++x) {
                // OpenGL reads BGRA into memory on Windows. PPM stores RGB.
                destination[0] = source[2];
                destination[1] = source[1];
                destination[2] = source[0];
                destination += 3;
                source += 4;
            }
        }
        return rgb;
    }

    const std::uint64_t frame;
    const Layout::FramebufferLayout layout = Layout::DefaultFrameLayout(
        Core::kScreenTopWidth, Core::kScreenTopHeight + Core::kScreenBottomHeight, false, false);
    std::vector<std::uint8_t> pixels =
        std::vector<std::uint8_t>(static_cast<std::size_t>(layout.width) * layout.height * 4);
    std::optional<bool> invert_y;
};
#endif

void CheckProfile(const fs::path& profile) {
    if (!fs::is_directory(profile) || IsFilesystemLink(profile)) {
        throw std::runtime_error("The run root must contain a real, precreated user directory");
    }
    for (const auto& entry : fs::recursive_directory_iterator(profile)) {
        if (IsFilesystemLink(entry.path()) ||
            (!entry.is_directory() &&
             (!entry.is_regular_file() || fs::hard_link_count(entry.path()) != 1))) {
            throw std::runtime_error("The QA profile contains a linked or special file: " +
                                     Utf8Path(entry.path()));
        }
    }
}

void CheckCorePaths(const std::string& user_path) {
    using FileUtil::UserPath;
    constexpr std::array profile_paths{
        UserPath::CacheDir,  UserPath::CheatsDir, UserPath::ConfigDir, UserPath::DLLDir,
        UserPath::DumpDir,   UserPath::IconsDir,  UserPath::LoadDir,   UserPath::LogDir,
        UserPath::NANDDir,   UserPath::PlayTimeDir, UserPath::SDMCDir, UserPath::ShaderDir,
        UserPath::StatesDir, UserPath::SysDataDir,
    };
    if (FileUtil::GetUserPath(UserPath::UserDir) != user_path) {
        throw std::runtime_error("The emulator core did not select the QA profile");
    }
    for (const auto profile_path : profile_paths) {
        if (!FileUtil::GetUserPath(profile_path).starts_with(user_path)) {
            throw std::runtime_error("The emulator core selected a path outside the QA profile");
        }
    }
}

class QaButton final : public Input::ButtonDevice {
public:
    QaButton(const std::atomic<Button>& pressed_, Button button_)
        : pressed{pressed_}, button{button_} {}

    bool GetStatus() const override {
        return pressed.load(std::memory_order_relaxed) == button;
    }

private:
    const std::atomic<Button>& pressed;
    const Button button;
};

class QaButtonFactory final : public Input::Factory<Input::ButtonDevice> {
public:
    explicit QaButtonFactory(const std::atomic<Button>& pressed_) : pressed{pressed_} {}

    std::unique_ptr<Input::ButtonDevice> Create(const Common::ParamPackage& params) override {
        const auto button = static_cast<Button>(params.Get("button", Button::A));
        return std::make_unique<QaButton>(pressed, button);
    }

private:
    const std::atomic<Button>& pressed;
};

class QaAnalog final : public Input::AnalogDevice {
public:
    explicit QaAnalog(const std::atomic<CirclePad>& direction_) : direction{direction_} {}

    std::tuple<float, float> GetStatus() const override {
        switch (direction.load(std::memory_order_relaxed)) {
        case CirclePad::Up: return {0.0f, 1.0f};
        case CirclePad::Down: return {0.0f, -1.0f};
        case CirclePad::Left: return {-1.0f, 0.0f};
        case CirclePad::Right: return {1.0f, 0.0f};
        default: return {0.0f, 0.0f};
        }
    }
private:
    const std::atomic<CirclePad>& direction;
};

class QaAnalogFactory final : public Input::Factory<Input::AnalogDevice> {
public:
    explicit QaAnalogFactory(const std::atomic<CirclePad>& direction_) : direction{direction_} {}
    std::unique_ptr<Input::AnalogDevice> Create(const Common::ParamPackage&) override {
        return std::make_unique<QaAnalog>(direction);
    }
private:
    const std::atomic<CirclePad>& direction;
};

class HeadlessWindow final : public Frontend::EmuWindow {
public:
    HeadlessWindow(std::optional<FramePlan> plan_, fs::path captures_,
                   [[maybe_unused]] Settings::GraphicsAPI renderer)
        : plan{std::move(plan_)}, captures{std::move(captures_)} {
        UpdateCurrentFramebufferLayout(Core::kScreenTopWidth,
                                       Core::kScreenTopHeight + Core::kScreenBottomHeight);
#if defined(_WIN32) && defined(ENABLE_OPENGL)
        if (renderer == Settings::GraphicsAPI::OpenGL) {
            gl_context = std::make_unique<LimeQA::WglPbuffer>();
            std::cout << "gl-surface=wgl-pbuffer\n"
                      << "gl-renderer=" << gl_context->Renderer() << '\n'
                      << "gl-version=" << gl_context->Version() << '\n'
                      << std::flush;
        }
#endif
    }

    std::unique_ptr<Frontend::GraphicsContext> CreateSharedContext() const override {
#if defined(_WIN32) && defined(ENABLE_OPENGL)
        if (gl_context) {
            return gl_context->CreateSharedContext();
        }
#endif
        return std::make_unique<Frontend::GraphicsContext>();
    }

#if defined(_WIN32) && defined(ENABLE_OPENGL)
    void MakeCurrent() override {
        if (gl_context) {
            gl_context->MakeCurrent();
        }
    }

    void DoneCurrent() override {
        if (gl_context) {
            gl_context->DoneCurrent();
        }
    }
#endif

    void PrepareNextFrameCapture() {
#if defined(_WIN32) && defined(ENABLE_OPENGL)
        if (!gl_context || !plan || next_step == plan->size()) {
            return;
        }
        const auto& step = (*plan)[next_step];
        if (!step.capture || step.frame != frames + 1) {
            return;
        }

        // OpenGL draws the screenshot before PollEvents on the next VBlank.
        auto& renderer = Core::System::GetInstance().GPU().Renderer();
        if (screenshot || renderer.IsScreenshotPending()) {
            throw std::runtime_error("An OpenGL screenshot is already scheduled");
        }
        auto& pending = screenshot.emplace(step.frame);
        renderer.RequestScreenshot(
            pending.pixels.data(), [this](bool invert_y) { screenshot->invert_y = invert_y; },
            pending.layout);
#endif
    }

    void PollEvents() override {
        // Both renderers call this at VBlank after preparing the completed frame.
        ++frames;
        if (plan) {
            ReplayFrame();
            PrepareNextFrameCapture();
        } else {
            const auto tap_phase = frames % tap_period_frames;
            const bool tap = !input_neutral && frames >= tap_period_frames &&
                             frames < last_tap_frame + tap_duration_frames &&
                             tap_phase < tap_duration_frames;
            pressed.store(tap ? Button::A : no_button, std::memory_order_relaxed);
            if (tap && tap_phase == 0) {
                ++taps;
            }
        }
        if (frames % progress_interval_frames == 0) {
            ReportProgress();
        }
    }

    void ReportProgress() const {
        std::cout << "frames=" << frames << " a-taps=" << taps << '\n' << std::flush;
    }

    void NeutralizeInput() {
        input_neutral = true;
        pressed.store(no_button, std::memory_order_relaxed);
        circle_pad.store(CirclePad::Neutral, std::memory_order_relaxed);
    }

    const std::atomic<CirclePad>& CirclePadDirection() const { return circle_pad; }

    std::optional<StateAction> TakeStateAction() { return std::exchange(pending_state_action, std::nullopt); }
    bool TakeSceneObservation() { return std::exchange(observe_scene, false); }
    bool TakeCoachObservation() { return std::exchange(observe_coach, false); }

    const std::atomic<Button>& PressedButton() const {
        return pressed;
    }

    bool PlanEnded() const {
        return plan_ended;
    }

    bool IsWaiting() const { return waiting; }
    std::uint64_t Frame() const { return frames; }

    // The supervisor publishes a relative plan by atomic rename. Adopt it between
    // RunLoop calls so the guest keeps running while the supervisor observes it.
    void AcceptLivePlan(const fs::path& path) {
        auto next = ReadFramePlan(path);
        if (!next) return;
        if (next->empty() || !next->back().end ||
            std::ranges::any_of(*next, [](const FrameStep& step) {
                return step.wait || step.state_action.has_value() || step.capture;
            })) {
            throw std::runtime_error("Live input plan requires input, SCENE, or COACH steps followed by END");
        }
        for (auto& step : *next) {
            if (step.frame > UINT64_MAX - frames) {
                throw std::runtime_error("Live input plan exceeds the frame counter");
            }
            step.frame += frames;
        }
        pressed.store(no_button, std::memory_order_relaxed);
        circle_pad.store(CirclePad::Neutral, std::memory_order_relaxed);
        plan = std::move(next);
        next_step = 0;
        fs::remove(path);
        std::cout << "live-plan frame=" << frames << " first=" << plan->front().frame
                  << " steps=" << plan->size() << '\n' << std::flush;
    }

    bool AwaitContinuation(const fs::path& root) {
        if (!waiting) {
            return true;
        }
        const auto path = root / ("continue-" + std::to_string(frames) + ".txt");
        auto next = ReadFramePlan(path);
        if (!next) {
            return false;
        }
        if (next->empty() || next->front().frame <= frames ||
            !(next->back().end || next->back().wait)) {
            throw std::runtime_error("Continuation must start after the checkpoint and end with WAIT or END");
        }
        plan = std::move(next);
        next_step = 0;
        waiting = false;
        PrepareNextFrameCapture();
        std::cout << "continue frame=" << frames << " plan=" << path.filename().string()
                  << '\n' << std::flush;
        return true;
    }

private:
    void CaptureCurrentFrame() {
#if defined(_WIN32) && defined(ENABLE_OPENGL)
        if (gl_context) {
            if (!screenshot || screenshot->frame != frames || !screenshot->invert_y.has_value()) {
                throw std::runtime_error("OpenGL screenshot did not complete on frame " +
                                         std::to_string(frames));
            }
            const auto top = screenshot->CropRgb(screenshot->layout.top_screen,
                                                 Core::kScreenTopWidth, Core::kScreenTopHeight);
            const auto bottom = screenshot->CropRgb(screenshot->layout.bottom_screen,
                                                    Core::kScreenBottomWidth,
                                                    Core::kScreenBottomHeight);
            PublishCapture(captures, frames, top, bottom);
            screenshot.reset();
            return;
        }
#endif
        CaptureSoftwareFrame(captures, frames);
    }

    void ReplayFrame() {
        if (next_step == plan->size() || (*plan)[next_step].frame != frames) {
            return;
        }
        const auto& step = (*plan)[next_step++];
        const auto prior = pressed.load(std::memory_order_relaxed);
        if (step.button) {
            const auto applied = input_neutral ? no_button : *step.button;
            pressed.store(applied, std::memory_order_relaxed);
            circle_pad.store(CirclePad::Neutral, std::memory_order_relaxed);
            if (applied == Button::A && prior != Button::A) {
                ++taps;
            }
            std::cout << "plan-action frame=" << frames
                      << " requested-input=" << ButtonName(*step.button)
                      << " applied-input=" << ButtonName(applied) << '\n' << std::flush;
        }
        if (step.circle_pad) {
            pressed.store(no_button, std::memory_order_relaxed);
            const auto applied = input_neutral ? CirclePad::Neutral : *step.circle_pad;
            circle_pad.store(applied, std::memory_order_relaxed);
            const auto requested = std::ranges::find(named_circle_pad, *step.circle_pad,
                                                     &NamedCirclePad::direction)->name;
            std::cout << "plan-action frame=" << frames << " requested-input=" << requested
                      << " applied-input=" << (input_neutral ? "NONE" : requested) << '\n' << std::flush;
        }
        if (step.state_action) {
            pending_state_action = step.state_action;
        }
        if (step.capture) {
            CaptureCurrentFrame();
            std::cout << "capture frame=" << frames << " prior-input=" << ButtonName(prior)
                      << " applied-input=" << ButtonName(pressed.load(std::memory_order_relaxed))
                      << '\n' << std::flush;
        }
        observe_scene |= step.observe_scene;
        observe_coach |= step.observe_coach;
        plan_ended = step.end;
        if (step.wait) {
            waiting = true;
            std::cout << "wait frame=" << frames << '\n' << std::flush;
        }
    }

    std::optional<FramePlan> plan;
    const fs::path captures;
#if defined(_WIN32) && defined(ENABLE_OPENGL)
    std::unique_ptr<LimeQA::WglPbuffer> gl_context;
    std::optional<OpenGLScreenshot> screenshot;
#endif
    std::atomic<Button> pressed{no_button};
    std::atomic<CirclePad> circle_pad{CirclePad::Neutral};
    std::optional<StateAction> pending_state_action;
    bool observe_scene = false;
    bool observe_coach = false;
    std::size_t next_step = 0;
    std::uint64_t frames = 0;
    std::uint32_t taps = 0;
    bool input_neutral = false;
    bool plan_ended = false;
    bool waiting = false;
};

void ConfigureSettings(bool has_frame_plan, Settings::GraphicsAPI renderer) {
    auto& settings = Settings::values;
    settings.graphics_api.SetValue(renderer);
    settings.is_new_3ds.SetValue(true);
    settings.region_value.SetValue(Settings::REGION_VALUE_AUTO_SELECT);
    settings.use_cpu_jit.SetValue(true);
    settings.enable_gamemode.SetValue(false);
    settings.use_gdbstub.SetValue(false);
    settings.allow_plugin_loader.SetValue(false);
    settings.enable_audio_stretching.SetValue(false);
    settings.output_type.SetValue(AudioCore::SinkType::Null);
    settings.input_type.SetValue(AudioCore::InputType::Null);
    settings.camera_name.fill("blank");
    for (const auto& service_module : Service::service_module_map) {
        settings.lle_modules.emplace(service_module.name, false);
    }
    settings.current_input_profile.buttons[Settings::NativeButton::A] =
        Common::ParamPackage{{"engine", continue_engine}}.Serialize();
    if (has_frame_plan) {
        settings.current_input_profile.analogs[Settings::NativeAnalog::CirclePad] =
            Common::ParamPackage{{"engine", continue_engine}}.Serialize();
        for (const auto& binding : named_buttons) {
            if (binding.button != no_button) {
                Common::ParamPackage params{{"engine", continue_engine}};
                params.Set("button", binding.button);
                settings.current_input_profile.buttons[binding.button] = params.Serialize();
            }
        }
    }
}

std::string_view PcSlotResultName(LimeQA::PcSlotProbeResult result) {
    using Result = LimeQA::PcSlotProbeResult;
    switch (result) {
    case Result::Ok: return "Ok";
    case Result::InvalidRuntime: return "InvalidRuntime";
    case Result::InvalidAddress: return "InvalidAddress";
    case Result::InvalidMapping: return "InvalidMapping";
    case Result::InvalidExpected: return "InvalidExpected";
    case Result::InvalidPk7: return "InvalidPk7";
    case Result::Mismatch: return "Mismatch";
    case Result::ReadbackMismatch: return "ReadbackMismatch";
    case Result::PcOpen: return "PcOpen";
    case Result::Unknown: return "Unknown";
    }
    throw std::runtime_error("Unknown PC slot probe result");
}

void TryPcSlotProbe(const fs::path& root, std::uint64_t frame, Core::System& system,
                    bool& probe_done, bool live = false) {
    const auto stem = live ? "pc-slot-live" : "pc-slot-" + std::to_string(frame);
    const auto request_path = root / (stem + ".bin");
    if (probe_done || !fs::exists(fs::symlink_status(request_path))) return;
    const auto response_path = root / (stem + ".result");
    const auto temporary_path = root / (stem + ".result.tmp");
    if (!fs::is_regular_file(fs::symlink_status(request_path)) || IsFilesystemLink(request_path) ||
        fs::hard_link_count(request_path) != 1 || fs::exists(fs::symlink_status(response_path)) ||
        fs::exists(fs::symlink_status(temporary_path))) {
        throw std::runtime_error("Invalid PC slot probe request or response path");
    }
    constexpr std::uintmax_t request_size = 4 + LimeQA::PcBoxesSize + LimeQA::PcSlotSize;
    if (fs::file_size(request_path) != request_size) {
        throw std::runtime_error("Invalid PC slot probe request size");
    }
    auto request = std::make_unique<LimeQA::PcSlotProbeRequest>();
    std::ifstream input{request_path, std::ios::binary};
    std::array<unsigned char, 4> base{};
    input.read(reinterpret_cast<char*>(base.data()), base.size());
    input.read(reinterpret_cast<char*>(request->expected.data()), request->expected.size());
    input.read(reinterpret_cast<char*>(request->pk7.data()), request->pk7.size());
    if (!input || input.peek() != std::char_traits<char>::eof()) {
        throw std::runtime_error("Cannot read complete PC slot probe request");
    }
    request->base = u32{base[0]} | (u32{base[1]} << 8) | (u32{base[2]} << 16) |
                    (u32{base[3]} << 24);
    probe_done = true;
    std::string evidence;
    const auto result = PcSlotResultName(LimeQA::ProbePcSlot(system, *request, evidence));
    {
        std::ofstream output{temporary_path};
        if (live) output << "mode=live\nframe=" << frame << "\nresult=";
        output << result << '\n';
        if (live) output << "modules=" << evidence << '\n';
        output.close();
        if (!output) throw std::runtime_error("Cannot write PC slot probe response");
    }
    fs::rename(temporary_path, response_path);
    std::cout << "pc-slot mode=" << (live ? "live" : "WAIT") << " frame=" << frame
              << " result=" << result << " modules=" << evidence << '\n' << std::flush;
}

int RunCore(const fs::path& run_root, const fs::path& rom, std::optional<FramePlan> plan,
            Settings::GraphicsAPI renderer) {
    const auto stop_path = run_root / "stop";
    const auto neutral_path = run_root / "input-neutral";
    const auto live_plan_path = run_root / "input-next.txt";
    const bool enable_live_input = fs::is_regular_file(run_root / "live-input-enabled");
    const auto record_path = run_root / "record-input";
    const auto movie_path = run_root / "inputs.ctm";
    const bool record_input = fs::exists(fs::symlink_status(record_path));
    if (record_input &&
        (!plan || !fs::is_regular_file(fs::symlink_status(record_path)) ||
         IsFilesystemLink(record_path) || fs::exists(fs::symlink_status(movie_path)))) {
        throw std::runtime_error("Input recording needs a frame plan and a fresh movie path");
    }
    if (fs::exists(stop_path)) {
        std::cout << "shutdown=stop\n" << std::flush;
        return 0;
    }

    HeadlessWindow window{std::move(plan), run_root / "captures", renderer};
    SCOPE_EXIT({ window.ReportProgress(); });
    const auto context = window.Acquire();
    Input::RegisterFactory<Input::ButtonDevice>(
        continue_engine, std::make_shared<QaButtonFactory>(window.PressedButton()));
    Input::RegisterFactory<Input::AnalogDevice>(
        continue_engine, std::make_shared<QaAnalogFactory>(window.CirclePadDirection()));
    SCOPE_EXIT({
        Input::UnregisterFactory<Input::AnalogDevice>(continue_engine);
        Input::UnregisterFactory<Input::ButtonDevice>(continue_engine);
    });

    auto& system = Core::System::GetInstance();
    SCOPE_EXIT({
        system.Movie().Shutdown();
        system.Shutdown();
        // The window's OpenGL mailbox needs the context current through destruction.
        window.mailbox.reset();
    });
    if (record_input) {
        system.Movie().PrepareForRecording();
    }
    const auto load_result = system.Load(window, Utf8Path(rom));
    if (load_result != Core::System::ResultStatus::Success) {
        std::cerr << "Loading the ROM failed with status " << static_cast<unsigned>(load_result)
                  << '\n';
        return 1;
    }
    if (record_input) {
        system.Movie().StartRecording(Utf8Path(movie_path), "LimoMadaTesting");
    }
    std::cout << "core=loaded\n" << std::flush;
    window.PrepareNextFrameCapture();

    bool neutral = false;
    bool probe_done = false;
    auto next_signal_check = std::chrono::steady_clock::now();
    auto next_live_check = next_signal_check;
    VAddr coach_adapter{};
    for (;;) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= next_signal_check) {
            if (fs::exists(stop_path)) {
                std::cout << "shutdown=stop\n" << std::flush;
                return 0;
            }
            if (!neutral && fs::exists(neutral_path)) {
                window.NeutralizeInput();
                neutral = true;
                std::cout << "input=neutral\n" << std::flush;
            }
            if (enable_live_input && !neutral && !window.IsWaiting()) {
                window.AcceptLivePlan(live_plan_path);
            }
            next_signal_check = now + 25ms;
        }

        if (window.IsWaiting()) {
            TryPcSlotProbe(run_root, window.Frame(), system, probe_done);
        }
        if (!window.AwaitContinuation(run_root)) {
            std::this_thread::sleep_for(10ms);
            continue;
        }

        const auto result = system.RunLoop();
        if (result == Core::System::ResultStatus::ShutdownRequested) {
            std::cout << "shutdown=guest\n" << std::flush;
            return 0;
        }
        if (result != Core::System::ResultStatus::Success) {
            std::cerr << "Emulation failed with status " << static_cast<unsigned>(result) << " ("
                      << system.GetStatusDetails() << ")\n";
            return 1;
        }
        if (window.TakeSceneObservation()) {
            constexpr std::array scenes{"unknown", "field", "battle"};
            constexpr std::array menus{"unknown", "closed", "transition", "ready"};
            const auto snapshot = system.ObserveSmScene(true);
            std::cout << "scene frame=" << window.Frame()
                      << " state=" << scenes[static_cast<std::size_t>(snapshot.scene)]
                      << " party_menu=" << menus[static_cast<std::size_t>(snapshot.menu)]
                      << '\n' << std::flush;
        }
        if (window.TakeCoachObservation()) {
            const auto sample = Core::RPC::InspectSmCoachTurn(system, coach_adapter);
            coach_adapter = sample ? sample->adapter : 0;
            std::cout << "coach frame=" << window.Frame() << " sample=" << (sample ? "ok" : "unknown");
            if (sample) {
                const auto value = [](std::optional<u8> field) { return field ? int{*field} : -1; };
                std::cout << std::hex
                          << " adapter=0x" << sample->adapter << " selector=0x" << sample->selector
                          << " owner=0x" << sample->owner << " menu=0x" << sample->frame
                          << " callback=0x" << sample->callback_offset << std::dec
                          << " substate=" << sample->callback_state
                          << " player=" << unsigned{sample->player_id}
                          << " actor=" << unsigned{sample->actor_index}
                          << " floor=" << unsigned{sample->actor_floor}
                          << " required=" << unsigned{sample->actor_count}
                          << " frame-phase=" << value(sample->frame_phase)
                          << " core-phase=" << value(sample->core_phase)
                          << " menu-result=" << value(sample->menu_result)
                          << " payload-type=" << sample->payload_type
                          << " payload-count=" << unsigned{sample->payload_count}
                          << " action-payload=" << sample->action_payload
                          << " action-kinds=";
                if (sample->action_kinds) {
                    for (std::size_t i = 0; i < sample->payload_count; ++i) {
                        if (i != 0) std::cout << ',';
                        std::cout << unsigned{(*sample->action_kinds)[i]};
                    }
                } else {
                    std::cout << '-';
                }
            }
            std::cout << '\n' << std::flush;
        }
        // Poll on the normal signal cadence, on the emulation thread between RunLoop calls.
        if (!probe_done && now >= next_live_check) {
            TryPcSlotProbe(run_root, window.Frame(), system, probe_done, true);
            next_live_check = now + 25ms;
        }
        if (const auto action = window.TakeStateAction()) {
            if (*action == StateAction::Save) {
                system.SaveState(1);
                std::cout << "state-action=SAVE1 completed\n" << std::flush;
            } else {
                system.LoadState(1);
                coach_adapter = 0;
                std::cout << "state-action=LOAD1 completed\n" << std::flush;
            }
        }
        if (window.PlanEnded()) {
            std::cout << "shutdown=frame-plan\n" << std::flush;
            return 0;
        }
    }
}

int Run(const fs::path& root_path, const fs::path& rom_path, Settings::GraphicsAPI renderer) {
    if (!root_path.is_absolute() || !rom_path.is_absolute() || !fs::is_directory(root_path) ||
        IsFilesystemLink(root_path) || !fs::is_regular_file(rom_path)) {
        throw std::runtime_error("Use an absolute, real run directory and an absolute ROM file");
    }
    const auto run_root = fs::canonical(root_path);
    const auto rom = fs::canonical(rom_path);
    const auto profile = run_root / USERDATA_DIR;
    CheckProfile(profile);
    auto plan = ReadFramePlan(run_root / "frames.txt");
    fs::current_path(run_root);

    const auto user_path = Utf8Path(profile) + DIR_SEP;
    // FileUtil logs while setting its paths. Suppress those messages until the logger can use
    // the QA profile instead of initializing FileUtil's normal profile fallback.
    Common::Log::DisableLoggingInTests();
    if (!FileUtil::IsDirectory(user_path)) {
        throw std::runtime_error("The QA profile cannot be opened by the emulator core");
    }
    FileUtil::SetUserPath(user_path);
    CheckCorePaths(user_path);

    Common::Log::Initialize();
    Common::Log::Start();
    SCOPE_EXIT({ Common::Log::Stop(); });
    Common::DetachedTasks detached_tasks;
    SCOPE_EXIT({ detached_tasks.WaitForAllTasks(); });

    if (!Network::Init()) {
        throw std::runtime_error("Network initialization failed");
    }
    SCOPE_EXIT({ Network::Shutdown(); });
    ConfigureSettings(plan.has_value(), renderer);
    std::cout << "renderer=" << (renderer == Settings::GraphicsAPI::OpenGL ? "opengl" : "software")
              << '\n'
              << "profile=new3ds\n"
              << "run-root=" << Utf8Path(run_root) << '\n'
              << "user-dir=" << user_path << '\n'
              << "rom=" << Utf8Path(rom) << '\n'
              << "log=" << FileUtil::GetUserPath(FileUtil::UserPath::LogDir) << LOG_FILE << '\n'
              << std::flush;
    if (plan) {
        std::cout << "frame-plan=loaded steps=" << plan->size() << '\n' << std::flush;
    }
    return RunCore(run_root, rom, std::move(plan), renderer);
}

} // namespace

#ifdef _WIN32
int wmain(int argc, wchar_t* argv[]) {
#else
int main(int argc, char* argv[]) {
#endif
    if ((argc != 5 && argc != 7) || fs::path{argv[1]} != "--run-root" ||
        fs::path{argv[3]} != "--rom" || (argc == 7 && fs::path{argv[5]} != "--renderer")) {
        std::cerr << "Usage: lime-qa --run-root <absolute directory> --rom <absolute file> "
                     "[--renderer software|opengl]\n";
        return 2;
    }
    try {
        // Reject malformed ports before creating a private emulation profile.
        Core::RPC::ReadLoopbackPortForTesting();
        auto renderer = Settings::GraphicsAPI::Software;
        if (argc == 7) {
            const fs::path renderer_arg{argv[6]};
            if (renderer_arg == "opengl") {
#if defined(_WIN32) && defined(ENABLE_OPENGL)
                renderer = Settings::GraphicsAPI::OpenGL;
#else
                std::cerr << "lime-qa: --renderer opengl requires a Windows build with OpenGL\n";
                return 2;
#endif
            } else if (renderer_arg != "software") {
                std::cerr << "lime-qa: renderer must be software or opengl\n";
                return 2;
            }
        }
        return Run(fs::path{argv[2]}, fs::path{argv[4]}, renderer);
    } catch (const std::exception& error) {
        std::cerr << "lime-qa: " << error.what() << '\n';
        return 1;
    }
}
