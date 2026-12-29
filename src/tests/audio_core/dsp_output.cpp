// Copyright 2026 Lime3DS Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <algorithm>
#include <array>
#include <chrono>
#include <functional>
#include <memory>
#include <vector>
#include <catch2/catch_test_macros.hpp>
#include "audio_core/dsp_interface.h"
#include "audio_core/sink.h"
#include "core/core.h"

namespace {

// Drive the actual output callback without opening a host audio device.
class ManualSink final : public AudioCore::Sink {
public:
    unsigned int GetNativeSampleRate() const override {
        return AudioCore::native_sample_rate;
    }
    void SetCallback(std::function<void(s16*, std::size_t)> cb) override {
        callback = std::move(cb);
    }
    std::vector<s16> Render(std::size_t frames) {
        std::vector<s16> result(frames * 2, -30000);
        callback(result.data(), frames);
        return result;
    }

private:
    std::function<void(s16*, std::size_t)> callback;
};

class OutputDsp final : public AudioCore::DspInterface {
public:
    using DspInterface::DspInterface;
    using DspInterface::OutputFrame;

    u16 RecvData(u32) override {
        return 0;
    }
    bool RecvDataIsReady(u32) const override {
        return false;
    }
    void SetSemaphore(u16) override {}
    std::vector<u8> PipeRead(AudioCore::DspPipe, std::size_t) override {
        return {};
    }
    std::size_t GetPipeReadableSize(AudioCore::DspPipe) const override {
        return 0;
    }
    void PipeWrite(AudioCore::DspPipe, std::span<const u8>) override {}
    std::array<u8, Memory::DSP_RAM_SIZE>& GetDspMemory() override {
        return memory;
    }
    void SetInterruptHandler(
        std::function<void(Service::DSP::InterruptType, AudioCore::DspPipe)>) override {}
    void LoadComponent(std::span<const u8>) override {}
    void UnloadComponent() override {}

private:
    std::array<u8, Memory::DSP_RAM_SIZE> memory{};
};

} // namespace

TEST_CASE("Audio output transitions preserve stereo samples", "[audio_core][performance]") {
    using namespace std::chrono_literals;
    Core::System system;
    system.perf_stats = std::make_unique<Core::PerfStats>(0);
    auto now = Core::PerfStats::Clock::now();
    auto emulated = 0us;
    system.perf_stats->GetAndResetStats(emulated, now);
    const auto set_speed = [&](int percent) {
        now += 1s;
        emulated += std::chrono::microseconds{percent * 10000};
        system.perf_stats->GetAndResetStats(emulated, now);
    };

    auto dsp = std::make_unique<OutputDsp>(system);
    auto sink = std::make_unique<ManualSink>();
    auto& output = *sink;
    dsp->SetSink(std::move(sink));
    dsp->EnableStretching(true);

    AudioCore::StereoFrame16 quiet{};
    quiet.fill({1000, -1000});
    AudioCore::StereoFrame16 loud{};
    loud.fill({5000, -5000});

    // At normal speed the callback must bypass the stretcher and have no startup latency.
    set_speed(100);
    dsp->OutputFrame(quiet);
    auto rendered = output.Render(quiet.size());
    for (std::size_t i = 0; i < quiet.size(); ++i) {
        REQUIRE(rendered[2 * i] == quiet[i][0]);
        REQUIRE(rendered[2 * i + 1] == quiet[i][1]);
    }

    // Leave pending samples in SoundTouch, then resume normal output with a different signal.
    set_speed(50);
    for (int i = 0; i < 2; ++i) {
        dsp->OutputFrame(quiet);
        output.Render(64);
    }
    set_speed(100);
    dsp->OutputFrame(loud);
    rendered = output.Render(4096);
    REQUIRE(rendered.front() != loud.front()[0]);
    REQUIRE(rendered[rendered.size() - 2] == loud.back()[0]);
    REQUIRE(rendered.back() == loud.back()[1]);
    REQUIRE(std::find(rendered.begin(), rendered.end(), s16{-30000}) == rendered.end());

    // Fast forward also bypasses stretching; empty callbacks must not disturb its state.
    set_speed(400);
    REQUIRE(output.Render(0).empty());
    dsp->OutputFrame(quiet);
    rendered = output.Render(quiet.size());
    for (std::size_t i = 0; i < quiet.size(); ++i) {
        REQUIRE(rendered[2 * i] == quiet[i][0]);
        REQUIRE(rendered[2 * i + 1] == quiet[i][1]);
    }

    set_speed(50);
    dsp->OutputFrame(quiet);
    output.Render(64);
    dsp->EnableStretching(false);
    dsp->OutputFrame(loud);
    rendered = output.Render(4096);
    REQUIRE(rendered.back() == loud.back()[1]);
}
