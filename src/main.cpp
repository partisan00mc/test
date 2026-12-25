#include <Geode/Geode.hpp>
#include <Geode/binding/FMODAudioEngine.hpp>
#include <Geode/modify/CCEGLView.hpp>
#include <Windows.h>
#include <shellapi.h>
#include <chrono>
#include <deque>
#include <algorithm>

#include "Encoder.hpp"

using namespace geode::prelude;
using Clock = std::chrono::steady_clock;

namespace {
    // Never destroyed: the writer thread may still be using it when the game closes.
    auto& encoder = *new Encoder;

    bool recording = false;
    bool toggleRequested = false;
    int width, height, fps;
    int64_t framesSent;
    Clock::time_point startTime;
    FMOD::DSP* tap = nullptr;
    Clock::time_point lastSwap{};
    std::deque<double> recentSwapIntervals;
    double measuredGameFps = 60.0;

    void updateGameFrameRate() {
        auto now = Clock::now();
        if (lastSwap.time_since_epoch().count() != 0) {
            double interval = std::chrono::duration<double>(now - lastSwap).count();
            // Ignore long pauses (menus, breakpoints, loading) when estimating refresh.
            if (interval >= 1.0 / 1000.0 && interval <= 0.25) {
                recentSwapIntervals.push_back(interval);
                if (recentSwapIntervals.size() > 90) recentSwapIntervals.pop_front();
                auto sorted = std::vector<double>(recentSwapIntervals.begin(), recentSwapIntervals.end());
                auto middle = sorted.begin() + sorted.size() / 2;
                std::nth_element(sorted.begin(), middle, sorted.end());
                measuredGameFps = 1.0 / *middle;
            }
        }
        lastSwap = now;
    }

    std::filesystem::path recordingsFolder() {
        auto mod = Mod::get();
        auto configured = mod->getSettingValue<std::string>("recording-folder");
        if (configured.empty()) return std::filesystem::path(mod->getSaveDir().native()) / "recordings";
        std::filesystem::path path = configured;
        if (path.is_relative()) path = std::filesystem::path(mod->getSaveDir().native()) / path;
        return path.lexically_normal();
    }

    void openRecordingsFolder() {
        auto folder = recordingsFolder();
        std::error_code error;
        std::filesystem::create_directories(folder, error);
        if (!error) ShellExecuteW(nullptr, L"open", folder.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }

    int selectedOutputHeight() {
        auto resolution = Mod::get()->getSettingValue<std::string>("resolution");
        if (resolution == "720p") return 720;
        if (resolution == "1080p") return 1080;
        if (resolution == "1440p") return 1440;
        if (resolution == "4K (2160p)") return 2160;
        return 0;
    }

    void notify(char const* text, NotificationIcon icon) {
        Notification::create(text, icon)->show();
    }

    std::pair<int, int> windowSize() {
        RECT rect{};
        GetClientRect(WindowFromDC(wglGetCurrentDC()), &rect);
        return {rect.right & ~1, rect.bottom & ~1};
    }

    FMOD_RESULT F_CALL captureAudio(FMOD_DSP_STATE*, float* in, float* out,
        unsigned int length, int channels, int* outChannels) {
        std::copy_n(in, length * channels, out);
        *outChannels = channels;

        std::vector<float> stereo(length * 2);
        for (unsigned int i = 0; i < length; i++) {
            stereo[i * 2] = in[i * channels];
            stereo[i * 2 + 1] = in[i * channels + (channels > 1 ? 1 : 0)];
        }
        encoder.audio(stereo.data(), stereo.size());
        return FMOD_OK;
    }

    FMOD::ChannelGroup* masterGroup() {
        FMOD::ChannelGroup* group = nullptr;
        FMODAudioEngine::sharedEngine()->m_system->getMasterChannelGroup(&group);
        return group;
    }

    void attachAudio() {
        FMOD_DSP_DESCRIPTION description{};
        description.pluginsdkversion = FMOD_PLUGIN_SDK_VERSION;
        description.numinputbuffers = 1;
        description.numoutputbuffers = 1;
        description.read = captureAudio;

        FMODAudioEngine::sharedEngine()->m_system->createDSP(&description, &tap);
        masterGroup()->addDSP(FMOD_CHANNELCONTROL_DSP_HEAD, tap);
    }

    void start() {
        auto mod = Mod::get();
        std::filesystem::path ffmpeg = mod->getSettingValue<asp::fs::Path>("ffmpeg-path").native();
        std::error_code error;
        if (!std::filesystem::is_regular_file(ffmpeg, error))
            return notify("Choose ffmpeg.exe in the mod settings", NotificationIcon::Error);
        if (encoder.busy())
            return notify("Still saving the last recording", NotificationIcon::Warning);

        auto folder = recordingsFolder();
        std::filesystem::create_directories(folder, error);
        if (error) return notify("Could not create recording folder", NotificationIcon::Error);
        auto now = std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now());
        auto name = std::format("{:%Y-%m-%d_%H-%M-%S}.mp4", now);

        std::tie(width, height) = windowSize();
        if (width <= 0 || height <= 0)
            return notify("Could not read the game window size", NotificationIcon::Error);

        int requestedFps = static_cast<int>(mod->getSettingValue<int64_t>("fps"));
        // Do not synthesize hundreds of duplicate frames when the game refreshes more slowly.
        fps = std::max(1, std::min(requestedFps, static_cast<int>(measuredGameFps + 0.5)));
        int bitrate = mod->getSettingValue<int64_t>("bitrate");
        auto codec = mod->getSettingValue<std::string>("encoder");
        int sampleRate = 48000;
        FMODAudioEngine::sharedEngine()->m_system->getSoftwareFormat(&sampleRate, nullptr, nullptr);

        int outputHeight = selectedOutputHeight();
        EncoderSettings settings{ffmpeg, folder / name, {codec.begin(), codec.end()},
            width, height, outputHeight, fps, bitrate, sampleRate};
        bool started = encoder.start(settings, [](bool ok) {
            queueInMainThread([ok] {
                if (ok) notify("Recording saved", NotificationIcon::Success);
                else notify("Recording failed, check ffmpeg.log", NotificationIcon::Error);
            });
        });
        if (!started) return notify("Could not start FFmpeg", NotificationIcon::Error);

        // Use direct CPU readback on Windows. Some driver/context combinations
        // advertise PBO support but fail when mapping pixel-pack buffers; that
        // silently produced audio-only MP4s. Keeping the pack buffer unbound
        // guarantees that glReadPixels writes into our CPU-owned frame buffer.
        glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
        while (glGetError() != GL_NO_ERROR) {}
        log::info("Record-able: using synchronous framebuffer capture ({}x{} @ {} FPS)", width, height, fps);

        attachAudio();
        framesSent = 0;
        startTime = Clock::now();
        recording = true;
        notify("Recording", NotificationIcon::Info);
    }

    void stop() {
        masterGroup()->removeDSP(tap);
        tap->release();
        encoder.finish();
        recording = false;
        notify("Saving recording", NotificationIcon::Info);
    }

    void capture() {
        auto elapsed = std::chrono::duration<double>(Clock::now() - startTime).count();
        int due = static_cast<int>(static_cast<int64_t>(elapsed * fps) - framesSent);
        if (due <= 0) return;

        // Ensure glReadPixels receives a regular CPU pointer, not a PBO offset.
        glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
        // Clear any error from the unbind on older contexts where the PBO target
        // is not implemented; in that case no pixel-pack buffer can be bound.
        while (glGetError() != GL_NO_ERROR) {}
        GLint previousPackAlignment = 4;
        glGetIntegerv(GL_PACK_ALIGNMENT, &previousPackAlignment);
        glPixelStorei(GL_PACK_ALIGNMENT, 1);

        std::vector<uint8_t> pixels(static_cast<size_t>(width) * height * 4);
        glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
        GLenum captureError = glGetError();
        glPixelStorei(GL_PACK_ALIGNMENT, previousPackAlignment);

        if (captureError != GL_NO_ERROR) {
            static bool reportedCaptureError = false;
            if (!reportedCaptureError) {
                log::error("Record-able: glReadPixels failed (OpenGL error 0x{:04X}); skipping frames", captureError);
                notify("Video capture failed; see Geode log", NotificationIcon::Error);
                reportedCaptureError = true;
            }
            // Do not accumulate a large backlog after a failed readback.
            framesSent += due;
            return;
        }

        static bool reportedFirstFrame = false;
        if (!reportedFirstFrame) {
            log::info("Record-able: first video frame captured successfully");
            reportedFirstFrame = true;
        }
        encoder.video(std::move(pixels), due);
        framesSent += due;
    }
}

class $modify(CCEGLView) {
    void swapBuffers() {
        updateGameFrameRate();
        if (std::exchange(toggleRequested, false)) {
            if (recording) stop();
            else start();
        }
        if (recording) {
            if (windowSize() != std::pair{width, height}) stop();
            else capture();
        }
        CCEGLView::swapBuffers();
    }
};

$on_mod(Loaded) {
    listenForKeybindSettingPresses("record-key", [](Keybind const&, bool down, bool repeat, double) {
        if (down && !repeat) toggleRequested = true;
    });
    listenForKeybindSettingPresses("folder-key", [](Keybind const&, bool down, bool repeat, double) {
        if (down && !repeat) openRecordingsFolder();
    });
}
