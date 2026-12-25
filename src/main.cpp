#include <Geode/Geode.hpp>
#include <Geode/binding/FMODAudioEngine.hpp>
#include <Geode/modify/CCEGLView.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Windows.h>
#include <shellapi.h>
#include <chrono>
#include <deque>
#include <algorithm>
#include <fstream>
#include <sstream>
#include <iomanip>
#include <cmath>
#include <memory>

#include "Encoder.hpp"

using namespace geode::prelude;
using Clock = std::chrono::steady_clock;

namespace {
    // Intentionally process-lifetime: Encoder owns a writer thread which may
    // still be draining while Geometry Dash is shutting down.
    auto& encoder = *new Encoder;

    bool recording = false;
    bool toggleRequested = false;
    bool autoStartPending = false;
    bool captureErrorReported = false;
    int width = 0, height = 0, fps = 60;
    int64_t framesSent = 0;
    int currentLevelId = 0;
    int bestPercent = 0;
    PlayLayer* currentPlayLayer = nullptr; // PlayLayer::get() is unreliable on some 2.2091 Windows builds.
    CCLabelBMFont* overlayLabel = nullptr;
    FMOD::DSP* tap = nullptr;
    Clock::time_point startTime;
    Clock::time_point lastSwap{};
    std::deque<double> recentSwapIntervals;
    double measuredGameFps = 60.0;

    struct SavePolicy {
        std::filesystem::path output;
        std::filesystem::path folder;
        bool keepBest = false;
        int levelId = 0;
        int percent = 0;
    };

    std::shared_ptr<SavePolicy> recordingPolicy;

    void notify(char const* text, NotificationIcon icon) {
        Notification::create(text, icon)->show();
    }

    void updateGameFrameRate() {
        auto now = Clock::now();
        if (lastSwap.time_since_epoch().count() != 0) {
            double interval = std::chrono::duration<double>(now - lastSwap).count();
            // Ignore long pauses such as loading, menu changes, and breakpoints.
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

    bool isFile(std::filesystem::path const& path) {
        std::error_code ec;
        return !path.empty() && std::filesystem::is_regular_file(path, ec) && !ec;
    }

    std::filesystem::path findFFmpegOnPath() {
        DWORD needed = GetEnvironmentVariableW(L"PATH", nullptr, 0);
        if (!needed) return {};
        std::wstring value(static_cast<size_t>(needed), L'\0');
        DWORD written = GetEnvironmentVariableW(L"PATH", value.data(), needed);
        if (!written || written >= needed) return {};
        value.resize(written);

        size_t start = 0;
        while (start <= value.size()) {
            size_t end = value.find(L';', start);
            if (end == std::wstring::npos) end = value.size();
            auto part = value.substr(start, end - start);
            if (part.size() >= 2 && part.front() == L'"' && part.back() == L'"')
                part = part.substr(1, part.size() - 2);
            if (!part.empty()) {
                auto candidate = std::filesystem::path(part) / L"ffmpeg.exe";
                if (isFile(candidate)) return candidate;
            }
            if (end == value.size()) break;
            start = end + 1;
        }
        return {};
    }

    std::filesystem::path resolveFFmpeg() {
        auto configured = Mod::get()->getSettingValue<asp::fs::Path>("ffmpeg-path").native();
        if (isFile(configured)) return configured;

        std::vector<std::filesystem::path> candidates;
        candidates.push_back(std::filesystem::path(Mod::get()->getSaveDir().native()) / "ffmpeg.exe");
        candidates.push_back(std::filesystem::current_path() / "ffmpeg.exe");
        candidates.push_back(std::filesystem::current_path() / "ffmpeg" / "bin" / "ffmpeg.exe");

        std::vector<wchar_t> exePath(32768, L'\0');
        DWORD exeLength = GetModuleFileNameW(nullptr, exePath.data(), static_cast<DWORD>(exePath.size()));
        if (exeLength && exeLength < exePath.size()) {
            auto gameFolder = std::filesystem::path(std::wstring(exePath.data(), exeLength)).parent_path();
            candidates.push_back(gameFolder / "ffmpeg.exe");
            candidates.push_back(gameFolder / "ffmpeg" / "bin" / "ffmpeg.exe");
        }

        for (auto const& candidate : candidates)
            if (isFile(candidate)) return candidate;

        return findFFmpegOnPath();
    }

    void openRecordingsFolder() {
        auto folder = recordingsFolder();
        std::error_code error;
        std::filesystem::create_directories(folder, error);
        if (!error) ShellExecuteW(nullptr, L"open", folder.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        else notify("Could not open recordings folder", NotificationIcon::Error);
    }

    int selectedOutputHeight() {
        auto resolution = Mod::get()->getSettingValue<std::string>("resolution");
        if (resolution == "720p") return 720;
        if (resolution == "1080p") return 1080;
        if (resolution == "1440p") return 1440;
        if (resolution == "4K (2160p)") return 2160;
        return 0; // Source resolution
    }

    void updateBestPercent() {
        if (!currentPlayLayer) return;
        auto percent = static_cast<int>(std::floor(currentPlayLayer->getCurrentPercent() + 0.5f));
        bestPercent = std::clamp(std::max(bestPercent, percent), 0, 100);
    }

    std::filesystem::path uniqueRecordingPath(std::filesystem::path const& folder, bool temporary) {
        auto stamp = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        auto name = temporary
            ? std::format(".recordable-pending-{}.mp4", stamp)
            : std::format("recording-{}.mp4", stamp);
        return folder / name;
    }

    int readBestScore(std::filesystem::path const& scoreFile) {
        std::ifstream input(scoreFile);
        int value = -1;
        if (input >> value) return value;
        return -1;
    }

    void finishSave(SavePolicy policy, bool ok) {
        queueInMainThread([policy = std::move(policy), ok]() mutable {
            if (!ok) {
                log::error("Record-able: FFmpeg failed. Check {}/ffmpeg.log", policy.folder.string());
                notify("Recording failed; check ffmpeg.log", NotificationIcon::Error);
                return;
            }

            if (!policy.keepBest || policy.levelId == 0) {
                notify("Recording saved", NotificationIcon::Success);
                return;
            }

            auto bestFolder = policy.folder / "best-runs";
            std::error_code ec;
            std::filesystem::create_directories(bestFolder, ec);
            if (ec) {
                log::error("Record-able: could not create best-runs folder: {}", ec.message());
                notify("Could not save best run", NotificationIcon::Error);
                return;
            }

            auto id = std::to_string(policy.levelId);
            auto scoreFile = bestFolder / ("level-" + id + ".score");
            int previous = readBestScore(scoreFile);
            if (policy.percent <= previous) {
                std::filesystem::remove(policy.output, ec);
                notify("Run was not a new best; previous best kept", NotificationIcon::Info);
                return;
            }

            auto bestVideo = bestFolder / ("level-" + id + "-best.mp4");
            std::filesystem::copy_file(policy.output, bestVideo,
                std::filesystem::copy_options::overwrite_existing, ec);
            if (ec) {
                log::error("Record-able: could not update best-run video: {}", ec.message());
                notify("Could not replace best-run video", NotificationIcon::Error);
                return;
            }
            std::filesystem::remove(policy.output, ec);
            {
                std::ofstream output(scoreFile, std::ios::trunc);
                output << policy.percent << '\n';
            }
            notify("New best run saved", NotificationIcon::Success);
        });
    }

    std::pair<int, int> windowSize() {
        HDC dc = wglGetCurrentDC();
        HWND window = dc ? WindowFromDC(dc) : nullptr;
        if (!window) window = GetForegroundWindow();
        RECT rect{};
        if (!window || !GetClientRect(window, &rect)) return {0, 0};
        return {rect.right & ~1, rect.bottom & ~1};
    }

    FMOD_RESULT F_CALL captureAudio(FMOD_DSP_STATE*, float* in, float* out,
        unsigned int length, int channels, int* outChannels) {
        if (!in || !out || !outChannels || channels <= 0) return FMOD_ERR_INVALID_PARAM;
        std::copy_n(in, length * channels, out);
        *outChannels = channels;

        std::vector<float> stereo(static_cast<size_t>(length) * 2);
        for (unsigned int i = 0; i < length; i++) {
            stereo[i * 2] = in[i * channels];
            stereo[i * 2 + 1] = in[i * channels + (channels > 1 ? 1 : 0)];
        }
        encoder.audio(stereo.data(), stereo.size());
        return FMOD_OK;
    }

    FMOD::ChannelGroup* masterGroup() {
        auto engine = FMODAudioEngine::sharedEngine();
        if (!engine || !engine->m_system) return nullptr;
        FMOD::ChannelGroup* group = nullptr;
        if (engine->m_system->getMasterChannelGroup(&group) != FMOD_OK) return nullptr;
        return group;
    }

    bool attachAudio() {
        auto engine = FMODAudioEngine::sharedEngine();
        auto group = masterGroup();
        if (!engine || !engine->m_system || !group) return false;

        FMOD_DSP_DESCRIPTION description{};
        description.pluginsdkversion = FMOD_PLUGIN_SDK_VERSION;
        description.numinputbuffers = 1;
        description.numoutputbuffers = 1;
        description.read = captureAudio;

        auto result = engine->m_system->createDSP(&description, &tap);
        if (result != FMOD_OK || !tap) {
            log::error("Record-able: FMOD createDSP failed ({})", static_cast<int>(result));
            tap = nullptr;
            return false;
        }
        result = group->addDSP(FMOD_CHANNELCONTROL_DSP_HEAD, tap);
        if (result != FMOD_OK) {
            log::error("Record-able: FMOD addDSP failed ({})", static_cast<int>(result));
            tap->release();
            tap = nullptr;
            return false;
        }
        return true;
    }

    void detachAudio() {
        if (!tap) return;
        if (auto group = masterGroup()) group->removeDSP(tap);
        tap->release();
        tap = nullptr;
    }

    void stop();

    void start() {
        auto mod = Mod::get();
        auto ffmpeg = resolveFFmpeg();
        if (!isFile(ffmpeg)) {
            log::error("Record-able: ffmpeg.exe was not configured and could not be found in the game folder or PATH");
            return notify("Select ffmpeg.exe in settings or add it to PATH", NotificationIcon::Error);
        }
        if (encoder.busy())
            return notify("Still saving the previous recording", NotificationIcon::Warning);

        auto folder = recordingsFolder();
        std::error_code error;
        std::filesystem::create_directories(folder, error);
        if (error) {
            log::error("Record-able: cannot create recordings folder {}: {}", folder.string(), error.message());
            return notify("Could not create recording folder", NotificationIcon::Error);
        }

        std::tie(width, height) = windowSize();
        if (width <= 0 || height <= 0)
            return notify("Could not read the game window size", NotificationIcon::Error);

        auto fpsText = mod->getSettingValue<std::string>("fps");
        int requestedFps = 60;
        try { requestedFps = std::stoi(fpsText); } catch (...) {}
        requestedFps = std::clamp(requestedFps, 30, 480);
        fps = std::max(1, std::min(requestedFps, static_cast<int>(measuredGameFps + 0.5)));
        int bitrate = static_cast<int>(mod->getSettingValue<int64_t>("bitrate"));
        auto codecText = mod->getSettingValue<std::string>("encoder");
        std::wstring codec(codecText.begin(), codecText.end());
        int sampleRate = 48000;
        auto engine = FMODAudioEngine::sharedEngine();
        if (!engine || !engine->m_system || engine->m_system->getSoftwareFormat(&sampleRate, nullptr, nullptr) != FMOD_OK) {
            log::error("Record-able: could not query FMOD sample rate");
            return notify("Could not initialize game audio capture", NotificationIcon::Error);
        }

        int outputHeight = selectedOutputHeight();
        bool keepBest = currentPlayLayer && mod->getSettingValue<bool>("keep-best-runs");
        int levelId = keepBest ? currentLevelId : 0;
        auto output = uniqueRecordingPath(folder, keepBest && levelId != 0);
        EncoderSettings settings{ffmpeg, output, codec, width, height, outputHeight, fps, bitrate, sampleRate};
        auto policy = std::make_shared<SavePolicy>(SavePolicy{output, folder, keepBest && levelId != 0, levelId, bestPercent});

        bool started = encoder.start(settings, [policy](bool ok) {
            finishSave(*policy, ok);
        });
        if (!started) {
            log::error("Record-able: Encoder::start failed; ffmpeg={}, output={}", ffmpeg.string(), output.string());
            return notify("Could not start FFmpeg; check ffmpeg.log", NotificationIcon::Error);
        }

        if (!attachAudio()) {
            log::error("Record-able: unable to attach FMOD audio tap; aborting recording start");
            encoder.finish();
            return notify("Could not attach game audio capture", NotificationIcon::Error);
        }

        // Always bind no pixel-pack buffer: this is a synchronous CPU readback.
        while (glGetError() != GL_NO_ERROR) {}
        glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
        GLenum bindError = glGetError();
        if (bindError != GL_NO_ERROR) {
            log::error("Record-able: cannot unbind pixel pack buffer (OpenGL error 0x{:04X})", bindError);
            detachAudio();
            encoder.finish();
            return notify("OpenGL capture is unavailable; see Geode log", NotificationIcon::Error);
        }

        recordingPolicy = std::move(policy);
        framesSent = 0;
        startTime = Clock::now();
        captureErrorReported = false;
        recording = true;
        log::info("Record-able: recording started; {}x{} at {} FPS, encoder={}, FFmpeg={}",
            width, height, fps, codecText, ffmpeg.string());
        notify("Recording", NotificationIcon::Info);
    }

    void stop() {
        if (!recording) return;
        detachAudio();
        encoder.finish();
        recording = false;
        if (recordingPolicy) recordingPolicy->percent = bestPercent;
        log::info("Record-able: recording stopped after {} output frames; best progress={} %", framesSent, bestPercent);
        notify("Saving recording", NotificationIcon::Info);
    }

    void capture() {
        if (!wglGetCurrentContext()) return;
        auto elapsed = std::chrono::duration<double>(Clock::now() - startTime).count();
        int due = static_cast<int>(static_cast<int64_t>(elapsed * fps) - framesSent);
        if (due <= 0) return;

        // Avoid PBO-offset interpretation of the destination pointer.
        while (glGetError() != GL_NO_ERROR) {}
        glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
        GLenum bindError = glGetError();
        if (bindError != GL_NO_ERROR) {
            log::error("Record-able: glBindBuffer(PBO, 0) failed (0x{:04X})", bindError);
            if (!captureErrorReported) {
                captureErrorReported = true;
                notify("Video capture failed; see Geode log", NotificationIcon::Error);
            }
            stop();
            return;
        }

        GLint oldAlignment = 4;
        glGetIntegerv(GL_PACK_ALIGNMENT, &oldAlignment);
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        std::vector<uint8_t> pixels(static_cast<size_t>(width) * static_cast<size_t>(height) * 4);
        glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
        GLenum captureError = glGetError();
        glPixelStorei(GL_PACK_ALIGNMENT, oldAlignment);

        if (captureError != GL_NO_ERROR) {
            if (!captureErrorReported) {
                captureErrorReported = true;
                log::error("Record-able: glReadPixels failed (OpenGL error 0x{:04X}); recording aborted to prevent audio-only output", captureError);
                notify("Video frame capture failed; recording stopped", NotificationIcon::Error);
            }
            stop();
            return;
        }

        static bool loggedFirstFrame = false;
        if (!loggedFirstFrame) {
            loggedFirstFrame = true;
            log::info("Record-able: first video frame captured successfully ({} bytes)", pixels.size());
        }
        encoder.video(std::move(pixels), due);
        framesSent += due;
        updateBestPercent();
    }
}

class $modify(RecordAblePlayLayer, PlayLayer) {
    bool init(GJGameLevel* level, bool dontCreateObjects) {
        if (!PlayLayer::init(level, dontCreateObjects)) return false;
        currentPlayLayer = this;
        currentLevelId = level ? level->m_levelID : 0;
        bestPercent = 0;
        if (Mod::get()->getSettingValue<bool>("show-overlay")) {
            auto win = CCDirector::sharedDirector()->getWinSize();
            auto label = CCLabelBMFont::create("REC", "bigFont.fnt");
            if (label) {
                label->setScale(0.45f);
                auto button = CCMenuItemSpriteExtra::create(
                    label, this, menu_selector(RecordAblePlayLayer::onOverlayButton)
                );
                auto menu = CCMenu::create();
                menu->addChild(button);
                menu->setPosition({win.width - 55.f, win.height - 34.f});
                this->addChild(menu, 10000);
                overlayLabel = label;
            }
        }
        autoStartPending = Mod::get()->getSettingValue<bool>("auto-record");
        log::info("Record-able: entered gameplay for level id {} (auto-record={})", currentLevelId, autoStartPending);
        return true;
    }

    void onOverlayButton(CCObject*) {
        toggleRequested = true;
    }

    void destroyPlayer(PlayerObject* player, GameObject* object) {
        if (this == currentPlayLayer) updateBestPercent();
        PlayLayer::destroyPlayer(player, object);
        if (this == currentPlayLayer && recording) stop();
    }

    void levelComplete() {
        // Set this before the original function: the game may call onQuit()
        // internally while completing the level.
        if (this == currentPlayLayer) bestPercent = 100;
        PlayLayer::levelComplete();
        if (this == currentPlayLayer && recording) stop();
    }

    void resetLevel() {
        PlayLayer::resetLevel();
        if (this == currentPlayLayer && Mod::get()->getSettingValue<bool>("auto-record")) {
            bestPercent = 0;
            autoStartPending = true; // start the next attempt after the reset has completed
        }
    }

    void onQuit() {
        if (this == currentPlayLayer) {
            updateBestPercent();
            if (recording) stop();
            currentPlayLayer = nullptr;
            currentLevelId = 0;
            overlayLabel = nullptr;
            autoStartPending = false;
        }
        PlayLayer::onQuit();
    }
};

class $modify(CCEGLView) {
    void swapBuffers() {
        updateGameFrameRate();
        if (currentPlayLayer) updateBestPercent();
        if (autoStartPending && currentPlayLayer && !recording) {
            autoStartPending = false;
            start();
        }
        if (std::exchange(toggleRequested, false)) {
            if (recording) stop();
            else start();
        }
        if (recording) {
            if (windowSize() != std::pair{width, height}) stop();
            else capture();
        }
        if (overlayLabel) {
            overlayLabel->setString(recording ? "STOP" : "REC");
            overlayLabel->setColor(recording ? ccc3(255, 70, 70) : ccc3(80, 255, 100));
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
