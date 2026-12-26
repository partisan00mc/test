#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Geode/Geode.hpp>
#include <Geode/binding/FMODAudioEngine.hpp>
#include <Geode/modify/CCEGLView.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Windows.h>
#include <shellapi.h>
#include <chrono>
#include <array>
#include <algorithm>
#include <fstream>
#include <format>
#include <sstream>
#include <iomanip>
#include <cmath>
#include <memory>
#include <optional>
#include <cstdint>
#include <string>
#include <vector>
#include <exception>
#include <stdexcept>
#include <tuple>
#include <utility>
#include <thread>
#include <new>
#include <mutex>
#include <atomic>

#include "Encoder.hpp"

using namespace geode::prelude;
using Clock = std::chrono::steady_clock;

namespace {
    // Deliberately process-lifetime: encoder worker threads may still be
    // draining during Geode shutdown. The OS reclaims this object at exit.
    // A previous attempt may still be muxing while the next attempt begins.
    // Retire finished sessions independently instead of delaying automatic
    // recording until the prior MP4 has completed finalization.
    Encoder* encoder = new Encoder;
    std::vector<Encoder*> retiringEncoders;
    constexpr size_t MaxRetiringEncoders = 3;
    std::atomic<Encoder*> audioTargetEncoder{nullptr};
    std::atomic<unsigned int> audioCallbacksInFlight{0};
    bool audioTapRemovalFailed = false;
    std::mutex bestRunFileMutex;
    std::atomic<uint64_t> recordingSequence{0};

    // Windows only exports OpenGL 1.1 entry points directly. Buffer/FBO APIs
    // must be resolved from the active WGL context, and may be absent on an
    // older implementation. In that case the recorder still uses CPU memory
    // readback without touching an unsupported PBO target.
    using BindBufferProc = void (APIENTRY *)(GLenum, GLuint);
    using BindFramebufferProc = void (APIENTRY *)(GLenum, GLuint);

    PROC resolveWglProc(char const* name, char const* fallback = nullptr) {
        PROC proc = wglGetProcAddress(name);
        auto invalid = [](PROC value) {
            auto address = reinterpret_cast<intptr_t>(value);
            return !value || address == 1 || address == 2 || address == 3 || address == -1;
        };
        if (invalid(proc) && fallback) proc = wglGetProcAddress(fallback);
        return invalid(proc) ? nullptr : proc;
    }

    BindBufferProc pixelPackBindProc() {
        static auto proc = reinterpret_cast<BindBufferProc>(resolveWglProc("glBindBuffer", "glBindBufferARB"));
        return proc;
    }

    BindFramebufferProc framebufferBindProc() {
        static auto proc = reinterpret_cast<BindFramebufferProc>(resolveWglProc("glBindFramebuffer", "glBindFramebufferEXT"));
        return proc;
    }

    constexpr GLenum PixelPackBufferTarget = 0x88EB;
    constexpr GLenum PixelPackBufferBinding = 0x88ED;
    constexpr GLenum FramebufferTarget = 0x8D40;
    constexpr GLenum FramebufferBinding = 0x8CA6;

    enum class StartResult { Started, Busy, Failed };

    bool recording = false;
    bool toggleRequested = false;
    bool autoStartPending = false;
    bool captureErrorReported = false;
    bool captureContextReported = false;
    bool firstFrameReported = false;
    bool blankFrameReported = false;
    int blankFrameStreak = 0;
    int width = 0, height = 0, captureX = 0, captureY = 0, fps = 60;
    int64_t framesSent = 0;
    int bestPercent = 0;
    std::string currentLevelKey;
    PlayLayer* currentPlayLayer = nullptr; // PlayLayer::get() is unreliable on some 2.2091 Windows builds.
    CCLabelBMFont* overlayLabel = nullptr;
    bool overlayStateKnown = false;
    bool overlayWasRecording = false;
    FMOD::DSP* tap = nullptr;
    FMOD::ChannelGroup* attachedAudioGroup = nullptr;
    Clock::time_point startTime;
    Clock::time_point lastSwap{};
    // Fixed-size ring avoids allocating/copying a heap vector on every game
    // frame just to calculate the median refresh interval.
    std::array<double, 90> recentSwapIntervals{};
    size_t swapIntervalCount = 0;
    size_t swapIntervalWrite = 0;
    double measuredGameFps = 60.0;

    struct SavePolicy {
        std::filesystem::path output;
        std::filesystem::path folder;
        std::filesystem::path logFile;
        bool keepBest = false;
        std::string levelKey;
        int percent = 0;
    };

    std::shared_ptr<SavePolicy> recordingPolicy;

    void notify(char const* text, NotificationIcon icon) {
        Notification::create(text, icon)->show();
    }

    void notifyOnMain(std::string text, NotificationIcon icon) {
        queueInMainThread([text = std::move(text), icon]() {
            notify(text.c_str(), icon);
        });
    }

    void reapRetiringEncoders() {
        auto it = retiringEncoders.begin();
        while (it != retiringEncoders.end()) {
            Encoder* session = *it;
            if (!session->busy()) {
                session->reap();
                delete session;
                it = retiringEncoders.erase(it);
            } else {
                ++it;
            }
        }
    }

    bool waitForAudioCallbacksToQuiesce() {
        // Called only after removing our FMOD DSP from the master group.
        // The callback itself remains lock-free and never waits on this thread.
        for (int attempt = 0; attempt < 500; ++attempt) {
            if (audioCallbacksInFlight.load(std::memory_order_acquire) == 0) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return audioCallbacksInFlight.load(std::memory_order_acquire) == 0;
    }

    void updateGameFrameRate() {
        auto now = Clock::now();
        if (lastSwap.time_since_epoch().count() != 0) {
            double interval = std::chrono::duration<double>(now - lastSwap).count();
            // Ignore long pauses such as loading, menu changes, and breakpoints.
            if (interval >= 1.0 / 1000.0 && interval <= 0.25) {
                recentSwapIntervals[swapIntervalWrite] = interval;
                swapIntervalWrite = (swapIntervalWrite + 1) % recentSwapIntervals.size();
                swapIntervalCount = std::min(swapIntervalCount + 1, recentSwapIntervals.size());
                std::array<double, 90> sorted{};
                std::copy_n(recentSwapIntervals.begin(), swapIntervalCount, sorted.begin());
                auto middle = sorted.begin() + swapIntervalCount / 2;
                std::nth_element(sorted.begin(), middle, sorted.begin() + swapIntervalCount);
                measuredGameFps = 1.0 / *middle;
            }
        }
        lastSwap = now;
    }

    std::filesystem::path recordingsFolder() {
        auto mod = Mod::get();
        auto configured = mod->getSettingValue<std::string>("recording-folder");
        if (configured.empty()) return std::filesystem::path(mod->getSaveDir().native()) / "recordings";
        // Geode string settings are UTF-8; use u8path so non-ASCII Windows
        // usernames and custom recording folder names remain valid.
        std::u8string configuredUtf8;
        configuredUtf8.reserve(configured.size());
        for (unsigned char ch : configured) configuredUtf8.push_back(static_cast<char8_t>(ch));
        std::filesystem::path path(configuredUtf8);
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
        std::error_code currentPathError;
        auto current = std::filesystem::current_path(currentPathError);
        if (!currentPathError) {
            candidates.push_back(current / "ffmpeg.exe");
            candidates.push_back(current / "ffmpeg" / "bin" / "ffmpeg.exe");
        }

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

    uint64_t fnv1a(std::string const& value) {
        uint64_t hash = 14695981039346656037ull;
        for (unsigned char ch : value) {
            hash ^= ch;
            hash *= 1099511628211ull;
        }
        return hash;
    }

    std::string makeLevelKey(GJGameLevel* level) {
        if (!level) return {};
        if (level->m_levelID != 0) return "online-" + std::to_string(level->m_levelID);

        // Local/editor levels commonly have ID 0. Hash both the name and level
        // data so two locally saved levels with the same title remain distinct.
        std::string identity = level->m_levelName;
        identity.push_back('\0');
        identity += level->m_levelString;
        if (identity.size() == 1) return {};
        std::ostringstream key;
        key << "local-" << std::hex << std::setw(16) << std::setfill('0') << fnv1a(identity);
        return key.str();
    }

    void updateBestPercent() {
        if (!currentPlayLayer) return;
        auto percent = static_cast<int>(std::floor(currentPlayLayer->getCurrentPercent() + 0.5f));
        bestPercent = std::clamp(std::max(bestPercent, percent), 0, 100);
    }

    std::filesystem::path uniqueRecordingPath(std::filesystem::path const& folder, bool temporary) {
        const auto stamp = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        // A monotonic process sequence prevents collisions when an attempt is
        // restarted several times within the same millisecond.
        for (unsigned int attempt = 0; attempt < 1000; ++attempt) {
            const auto sequence = recordingSequence.fetch_add(1, std::memory_order_relaxed);
            auto name = temporary
                ? std::format(".recordable-pending-{}-{}.mp4", stamp, sequence)
                : std::format("recording-{}-{}.mp4", stamp, sequence);
            auto candidate = folder / name;
            std::error_code ec;
            const bool exists = std::filesystem::exists(candidate, ec);
            if (!ec && !exists) return candidate;
        }
        throw std::runtime_error("could not allocate a unique recording filename");
    }

    std::optional<int> readBestScore(std::filesystem::path const& scoreFile) {
        std::error_code ec;
        if (!std::filesystem::exists(scoreFile, ec)) {
            if (ec) return std::nullopt;
            return -1;
        }
        std::ifstream input(scoreFile);
        int value = -1;
        if (!(input >> value) || value < 0 || value > 100) return std::nullopt;
        return value;
    }

    bool writeScoreTemp(std::filesystem::path const& path, int percent) {
        HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
            FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) return false;
        std::string contents = std::to_string(percent) + "\n";
        DWORD written = 0;
        bool ok = WriteFile(file, contents.data(), static_cast<DWORD>(contents.size()), &written, nullptr) &&
            written == contents.size() && FlushFileBuffers(file);
        CloseHandle(file);
        return ok;
    }

    bool updateBestRunFiles(std::filesystem::path const& output,
        std::filesystem::path const& bestVideo, std::filesystem::path const& scoreFile, int percent) {
        const auto transaction = std::to_wstring(recordingSequence.fetch_add(1, std::memory_order_relaxed));
        auto tempVideo = bestVideo; tempVideo += L".tmp-" + transaction;
        auto backupVideo = bestVideo; backupVideo += L".bak-" + transaction;
        auto tempScore = scoreFile; tempScore += L".tmp-" + transaction;

        std::error_code ec;

        std::filesystem::copy_file(output, tempVideo, std::filesystem::copy_options::overwrite_existing, ec);
        if (ec) return false;
        if (!writeScoreTemp(tempScore, percent)) {
            std::filesystem::remove(tempVideo, ec);
            return false;
        }

        bool hadOldVideo = std::filesystem::exists(bestVideo, ec);
        if (ec) {
            std::filesystem::remove(tempVideo, ec);
            std::filesystem::remove(tempScore, ec);
            return false;
        }
        if (hadOldVideo) {
            std::filesystem::copy_file(bestVideo, backupVideo,
                std::filesystem::copy_options::overwrite_existing, ec);
            if (ec) {
                std::filesystem::remove(tempVideo, ec);
                std::filesystem::remove(tempScore, ec);
                return false;
            }
        }

        if (!MoveFileExW(tempVideo.c_str(), bestVideo.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            std::filesystem::remove(tempVideo, ec);
            std::filesystem::remove(tempScore, ec);
            std::filesystem::remove(backupVideo, ec);
            return false;
        }

        if (!MoveFileExW(tempScore.c_str(), scoreFile.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            bool rolledBack = true;
            if (hadOldVideo) {
                rolledBack = MoveFileExW(backupVideo.c_str(), bestVideo.c_str(),
                    MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE;
            } else {
                std::filesystem::remove(bestVideo, ec);
                rolledBack = !ec;
            }
            std::filesystem::remove(tempScore, ec);
            if (!rolledBack) log::error("Record-able: best-run rollback failed; backup retained at {}", backupVideo.string());
            return false;
        }

        std::filesystem::remove(backupVideo, ec);
        return true;
    }

    std::filesystem::path promotePendingRecording(std::filesystem::path const& pending,
        std::filesystem::path const& folder) {
        auto fallback = uniqueRecordingPath(folder, false);
        if (MoveFileExW(pending.c_str(), fallback.c_str(), MOVEFILE_WRITE_THROUGH)) return fallback;
        log::error("Record-able: could not promote pending clip {} (Win32 error {})",
            pending.string(), GetLastError());
        return {};
    }

    void finishSave(SavePolicy policy, bool ok) {
        // Encoder invokes this on its worker thread. Keep filesystem copies and
        // atomic best-run updates off Geometry Dash's render/main thread.
        if (!ok) {
            log::error("Record-able: FFmpeg/capture pipeline failed. Session log: {}", policy.logFile.string());
            notifyOnMain("Recording failed; check the session FFmpeg log", NotificationIcon::Error);
            return;
        }

        if (!policy.keepBest || policy.levelKey.empty()) {
            notifyOnMain("Recording saved", NotificationIcon::Success);
            return;
        }

        auto bestFolder = policy.folder / "best-runs";
        std::error_code ec;
        std::filesystem::create_directories(bestFolder, ec);
        if (ec) {
            log::error("Record-able: could not create best-runs folder: {}", ec.message());
            auto fallback = promotePendingRecording(policy.output, policy.folder);
            notifyOnMain(fallback.empty() ? "Could not save best run; pending clip retained" : "Best-run folder unavailable; clip saved as a regular recording", NotificationIcon::Warning);
            return;
        }

        // Concurrent finalizers can finish in a different order than attempts
        // were played. Serialize the score read/check/video+score transaction.
        std::lock_guard bestRunLock(bestRunFileMutex);
        auto scoreFile = bestFolder / (policy.levelKey + ".score");
        auto bestVideo = bestFolder / (policy.levelKey + "-best.mp4");
        auto previous = readBestScore(scoreFile);
        std::error_code bestVideoError;
        const bool bestVideoExists = std::filesystem::is_regular_file(bestVideo, bestVideoError) && !bestVideoError;
        if (!bestVideoExists && previous && *previous >= 0) previous = -1;
        if (!previous) {
            log::error("Record-able: best-run score file is invalid or unreadable: {}", scoreFile.string());
            auto fallback = promotePendingRecording(policy.output, policy.folder);
            notifyOnMain(fallback.empty() ? "Best-run index is invalid; pending clip retained" : "Best-run index is invalid; clip saved as a regular recording", NotificationIcon::Warning);
            return;
        }
        if (policy.percent <= 0) {
            std::filesystem::remove(policy.output, ec);
            notifyOnMain("No progress in this run; no best-run clip saved", NotificationIcon::Info);
            return;
        }
        if (policy.percent <= *previous) {
            std::filesystem::remove(policy.output, ec);
            notifyOnMain("Run was not a new best; previous best kept", NotificationIcon::Info);
            return;
        }

        if (!updateBestRunFiles(policy.output, bestVideo, scoreFile, policy.percent)) {
            log::error("Record-able: best-run video/score transaction failed for {}", policy.levelKey);
            auto fallback = promotePendingRecording(policy.output, policy.folder);
            notifyOnMain(fallback.empty() ? "Best-run update failed; pending clip retained" : "Best-run update failed; clip saved as a regular recording", NotificationIcon::Error);
            return;
        }
        std::filesystem::remove(policy.output, ec);
        notifyOnMain("New best run saved", NotificationIcon::Success);
    }

    std::pair<int, int> captureViewport() {
        // Do not mistake unrelated errors left by the game for a viewport query
        // failure. Drain a bounded number and report if the driver keeps errors.
        int drained = 0;
        for (; drained < 32 && glGetError() != GL_NO_ERROR; ++drained) {}
        if (drained == 32) log::warn("Record-able: many stale OpenGL errors before viewport query");
        GLint viewport[4]{};
        glGetIntegerv(GL_VIEWPORT, viewport);
        if (glGetError() != GL_NO_ERROR || viewport[2] <= 0 || viewport[3] <= 0) return {0, 0};
        captureX = viewport[0];
        captureY = viewport[1];
        return {viewport[2] & ~1, viewport[3] & ~1};
    }

    bool sampledFrameHasVisiblePixels(std::vector<uint8_t> const& pixels) {
        if (width <= 0 || height <= 0) return false;
        for (int gy = 0; gy < 16; ++gy) {
            for (int gx = 0; gx < 16; ++gx) {
                size_t x = static_cast<size_t>(gx * (width - 1) / 15);
                size_t y = static_cast<size_t>(gy * (height - 1) / 15);
                size_t offset = (y * static_cast<size_t>(width) + x) * 4;
                if (pixels[offset] > 4 || pixels[offset + 1] > 4 || pixels[offset + 2] > 4)
                    return true;
            }
        }
        return false;
    }

    FMOD_RESULT F_CALL captureAudio(FMOD_DSP_STATE*, float* in, float* out,
        unsigned int length, int channels, int* outChannels) {
        if (!in || !out || !outChannels || channels <= 0) return FMOD_ERR_INVALID_PARAM;
        // Count the whole callback, including buffer passthrough. detachAudio()
        // must not release the DSP while a callback is still executing.
        audioCallbacksInFlight.fetch_add(1, std::memory_order_acq_rel);
        std::copy_n(in, static_cast<size_t>(length) * static_cast<size_t>(channels), out);
        *outChannels = channels;
        if (auto* target = audioTargetEncoder.load(std::memory_order_acquire))
            target->audio(in, length, channels);
        audioCallbacksInFlight.fetch_sub(1, std::memory_order_release);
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
        audioTargetEncoder.store(encoder, std::memory_order_release);
        result = group->addDSP(FMOD_CHANNELCONTROL_DSP_HEAD, tap);
        if (result != FMOD_OK) {
            audioTargetEncoder.store(nullptr, std::memory_order_release);
            log::error("Record-able: FMOD addDSP failed ({})", static_cast<int>(result));
            tap->release();
            tap = nullptr;
            return false;
        }
        attachedAudioGroup = group;
        return true;
    }

    bool detachAudio() {
        // Stop dispatch first. Callbacks that already took the old pointer are
        // counted below and allowed to finish before a new session is attached.
        audioTargetEncoder.store(nullptr, std::memory_order_release);
        if (!tap) return waitForAudioCallbacksToQuiesce();
        if (attachedAudioGroup) {
            auto result = attachedAudioGroup->removeDSP(tap);
            if (result != FMOD_OK) {
                audioTapRemovalFailed = true;
                log::error("Record-able: FMOD removeDSP failed ({}); keeping the DSP object alive and refusing future recordings to avoid a dangling callback", static_cast<int>(result));
                return false;
            }
        }
        if (!waitForAudioCallbacksToQuiesce()) {
            // Keep the removed DSP object alive rather than risk destroying it
            // while FMOD is still executing its callback. Future recordings
            // remain disabled until Geometry Dash is restarted.
            audioTapRemovalFailed = true;
            log::error("Record-able: FMOD audio callback did not quiesce within 500 ms; DSP retained for safety");
            return false;
        }
        tap->release();
        tap = nullptr;
        attachedAudioGroup = nullptr;
        return true;
    }

    void stop(bool keepPartialRecording = true);

    StartResult start(bool automatic = false) {
        bool encoderStartedHere = false;
        try {
        reapRetiringEncoders();
        if (audioTapRemovalFailed) {
            if (!automatic) notify("Audio capture could not be detached safely; restart Geometry Dash", NotificationIcon::Error);
            return StartResult::Failed;
        }
        if (audioCallbacksInFlight.load(std::memory_order_acquire) != 0) {
            if (!automatic) notify("Waiting for the previous audio callback to finish", NotificationIcon::Warning);
            return StartResult::Busy;
        }
        if (encoder->busy()) {
            if (retiringEncoders.size() >= MaxRetiringEncoders) {
                if (!automatic) notify("Recorder is finalizing several clips; please wait", NotificationIcon::Warning);
                return StartResult::Busy;
            }
            Encoder* next = new (std::nothrow) Encoder;
            if (!next) {
                if (!automatic) notify("Could not allocate a new recording session", NotificationIcon::Error);
                return StartResult::Failed;
            }
            try {
                retiringEncoders.push_back(encoder);
            } catch (...) {
                delete next;
                if (!automatic) notify("Could not queue the previous recording for finalization", NotificationIcon::Error);
                return StartResult::Failed;
            }
            encoder = next;
        }

        auto mod = Mod::get();
        auto ffmpeg = resolveFFmpeg();
        if (!isFile(ffmpeg)) {
            log::error("Record-able: ffmpeg.exe was not configured and could not be found in the game folder or PATH");
            notify("Select ffmpeg.exe in settings or add it to PATH", NotificationIcon::Error);
            return StartResult::Failed;
        }

        std::error_code error;
        auto folder = recordingsFolder();
        std::filesystem::create_directories(folder, error);
        if (error) {
            log::error("Record-able: cannot create recordings folder {}: {}", folder.string(), error.message());
            notify("Could not create recording folder", NotificationIcon::Error);
            return StartResult::Failed;
        }

        if (!wglGetCurrentContext()) {
            log::error("Record-able: no current WGL context when start was requested");
            notify("Video capture requires an active game OpenGL context", NotificationIcon::Error);
            return StartResult::Failed;
        }
        std::tie(width, height) = captureViewport();
        if (width <= 0 || height <= 0) {
            log::error("Record-able: invalid OpenGL viewport dimensions {}x{}", width, height);
            notify("Could not read the game framebuffer size", NotificationIcon::Error);
            return StartResult::Failed;
        }

        auto fpsText = mod->getSettingValue<std::string>("fps");
        int requestedFps = 60;
        try { requestedFps = std::stoi(fpsText); } catch (...) {}
        requestedFps = std::clamp(requestedFps, 30, 480);
        fps = std::max(1, std::min(requestedFps, static_cast<int>(measuredGameFps + 0.5)));
        int bitrate = std::clamp(static_cast<int>(mod->getSettingValue<int64_t>("bitrate")), 2, 60);
        auto codecText = mod->getSettingValue<std::string>("encoder");
        const std::vector<std::string> validCodecs = {"libx264", "h264_nvenc", "h264_amf", "h264_qsv"};
        if (std::find(validCodecs.begin(), validCodecs.end(), codecText) == validCodecs.end()) {
            log::error("Record-able: unsupported encoder setting '{}'; falling back to libx264", codecText);
            codecText = "libx264";
        }
        std::wstring codec(codecText.begin(), codecText.end());

        int sampleRate = 48000;
        auto engine = FMODAudioEngine::sharedEngine();
        if (!engine || !engine->m_system || engine->m_system->getSoftwareFormat(&sampleRate, nullptr, nullptr) != FMOD_OK || sampleRate <= 0) {
            log::error("Record-able: could not query FMOD sample rate");
            notify("Could not initialize game audio capture", NotificationIcon::Error);
            return StartResult::Failed;
        }

        int outputHeight = selectedOutputHeight();
        bool keepBest = currentPlayLayer && mod->getSettingValue<bool>("keep-best-runs");
        std::string levelKey = keepBest ? currentLevelKey : std::string{};
        if (keepBest && levelKey.empty()) {
            log::warn("Record-able: Keep My Best Runs enabled but this level has no stable key; saving a regular recording instead");
            keepBest = false;
        }
        auto output = uniqueRecordingPath(folder, keepBest);
        auto logFile = output.parent_path() / (output.stem().wstring() + L".ffmpeg.log");
        EncoderSettings settings{ffmpeg, output, logFile, codec, width, height, outputHeight, fps, bitrate, sampleRate};
        auto policy = std::make_shared<SavePolicy>(SavePolicy{output, folder, logFile, keepBest, levelKey, bestPercent});

        if (!encoder->start(settings, [policy](bool ok) {
            finishSave(*policy, ok);
        })) {
            log::error("Record-able: Encoder::start failed; ffmpeg={}, output={}", ffmpeg.string(), output.string());
            notify("Could not start FFmpeg; check the session FFmpeg log", NotificationIcon::Error);
            return StartResult::Failed;
        }
        encoderStartedHere = true;

        if (!attachAudio()) {
            log::error("Record-able: unable to attach FMOD audio tap; aborting recording start");
            encoder->markFailed();
            encoder->finish();
            notify("Could not attach game audio capture", NotificationIcon::Error);
            return StartResult::Failed;
        }

        recordingPolicy = std::move(policy);
        framesSent = 0;
        startTime = Clock::now();
        captureErrorReported = false;
        captureContextReported = false;
        firstFrameReported = false;
        blankFrameReported = false;
        blankFrameStreak = 0;
        recording = true;
        log::info("Record-able: recording started; viewport={}x{} at {} FPS, encoder={}, FFmpeg={}, log={}",
            width, height, fps, codecText, ffmpeg.string(), logFile.string());
        notify("Recording", NotificationIcon::Info);
        return StartResult::Started;
        } catch (std::exception const& error) {
            log::error("Record-able: recording start threw an exception: {}", error.what());
            if (encoderStartedHere) {
                if (tap) detachAudio();
                if (recordingPolicy) recordingPolicy->percent = bestPercent;
                recording = false;
                if (encoder->busy()) {
                    encoder->markFailed();
                    encoder->finish();
                }
                recordingPolicy.reset();
            }
            try { notify("Could not start recording; see Geode log", NotificationIcon::Error); } catch (...) {}
            return StartResult::Failed;
        } catch (...) {
            log::error("Record-able: recording start threw an unknown exception");
            if (encoderStartedHere) {
                if (tap) detachAudio();
                if (recordingPolicy) recordingPolicy->percent = bestPercent;
                recording = false;
                if (encoder->busy()) {
                    encoder->markFailed();
                    encoder->finish();
                }
                recordingPolicy.reset();
            }
            try { notify("Could not start recording; see Geode log", NotificationIcon::Error); } catch (...) {}
            return StartResult::Failed;
        }
    }

    void stop(bool keepPartialRecording) {
        if (!recording) return;
        bool audioDetached = detachAudio();
        // Publish the final attempt score before waking the encoder worker:
        // its completion callback reads this shared policy on that worker.
        auto completedPolicy = std::move(recordingPolicy);
        if (completedPolicy) completedPolicy->percent = bestPercent;
        if (!keepPartialRecording || !audioDetached) encoder->markFailed();
        recording = false;
        encoder->finish();
        log::info("Record-able: recording stopped after {} output frames; best progress={} %", framesSent, bestPercent);
        notify("Saving recording", NotificationIcon::Info);
    }

    void capture() {
        if (encoder->failed()) {
            log::error("Record-able: encoder worker or audio writer reported a failure; stopping capture");
            notify("Recording pipeline failed; see session FFmpeg log", NotificationIcon::Error);
            stop(false);
            return;
        }
        if (!wglGetCurrentContext()) {
            if (!captureContextReported) {
                captureContextReported = true;
                log::error("Record-able: no current WGL context in pre-swap capture hook");
                notify("No OpenGL context for video capture", NotificationIcon::Error);
            }
            stop(false);
            return;
        }

        // The game can leave an unrelated GL error pending. Clear it before
        // querying our own viewport, otherwise capture would abort spuriously.
        for (int i = 0; i < 32 && glGetError() != GL_NO_ERROR; ++i) {}
        GLint viewport[4]{};
        glGetIntegerv(GL_VIEWPORT, viewport);
        GLenum queryError = glGetError();
        if (queryError != GL_NO_ERROR || (viewport[2] & ~1) != width || (viewport[3] & ~1) != height ||
            viewport[0] != captureX || viewport[1] != captureY) {
            log::error("Record-able: game viewport changed or could not be queried; expected {}x{} at {},{}, got {}x{} at {},{} (GL error 0x{:04X})",
                width, height, captureX, captureY, viewport[2], viewport[3], viewport[0], viewport[1], queryError);
            notify("Game framebuffer changed; recording stopped", NotificationIcon::Warning);
            stop(false);
            return;
        }

        const double elapsed = std::chrono::duration<double>(Clock::now() - startTime).count();
        const int64_t targetFrames = static_cast<int64_t>(std::max(1.0, std::floor(elapsed * fps) + 1.0));
        int64_t due64 = targetFrames - framesSent;
        if (due64 <= 0) return;
        if (due64 > static_cast<int64_t>(fps) * 5) {
            // Dropping elapsed time would desynchronize the constant-FPS video
            // stream from the continuously captured audio. Fail explicitly
            // after an unusually long stall rather than silently time-warping.
            log::error("Record-able: game/render thread stalled for about {:.2f}s; refusing to create an out-of-sync clip",
                static_cast<double>(due64) / static_cast<double>(fps));
            notify("Recording stopped after a long game freeze", NotificationIcon::Warning);
            stop(false);
            return;
        }
        int due = static_cast<int>(due64);

        // Drain and report stale errors instead of silently consuming them as
        // if they were produced by this capture call.
        int staleErrors = 0;
        for (; staleErrors < 16 && glGetError() != GL_NO_ERROR; ++staleErrors) {}
        if (staleErrors) log::debug("Record-able: cleared {} pre-existing OpenGL error(s) before capture", staleErrors);

        auto bindPackBuffer = pixelPackBindProc();
        auto bindFramebuffer = framebufferBindProc();
        GLint oldAlignment = 4, oldReadBuffer = GL_BACK;
        GLint oldRowLength = 0, oldSkipRows = 0, oldSkipPixels = 0;
        GLint oldPackBuffer = 0, oldFramebuffer = 0;
        glGetIntegerv(GL_PACK_ALIGNMENT, &oldAlignment);
        glGetIntegerv(GL_READ_BUFFER, &oldReadBuffer);
        glGetIntegerv(GL_PACK_ROW_LENGTH, &oldRowLength);
        glGetIntegerv(GL_PACK_SKIP_ROWS, &oldSkipRows);
        glGetIntegerv(GL_PACK_SKIP_PIXELS, &oldSkipPixels);
        if (bindPackBuffer) glGetIntegerv(PixelPackBufferBinding, &oldPackBuffer);
        if (bindFramebuffer) glGetIntegerv(FramebufferBinding, &oldFramebuffer);
        GLenum stateError = glGetError();
        if (stateError != GL_NO_ERROR) {
            log::error("Record-able: could not query OpenGL pixel-pack state (0x{:04X})", stateError);
            stop(false);
            return;
        }

        const size_t frameBytes = static_cast<size_t>(width) * static_cast<size_t>(height) * 4u;
        std::vector<uint8_t> pixels;
        try {
            pixels = encoder->acquireVideoBuffer(frameBytes);
        } catch (std::exception const& error) {
            log::error("Record-able: could not allocate a {}-byte capture buffer: {}", frameBytes, error.what());
            stop(false);
            return;
        }
        if (pixels.size() != frameBytes) {
            log::error("Record-able: requested frame buffer is too large or unavailable ({} bytes)", frameBytes);
            stop(false);
            return;
        }

        if (bindPackBuffer) bindPackBuffer(PixelPackBufferTarget, 0);
        // If another mod left an FBO bound, temporarily read the actual window
        // back buffer. Restore the exact previous FBO before returning.
        if (bindFramebuffer) bindFramebuffer(FramebufferTarget, 0);
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glPixelStorei(GL_PACK_ROW_LENGTH, 0);
        glPixelStorei(GL_PACK_SKIP_ROWS, 0);
        glPixelStorei(GL_PACK_SKIP_PIXELS, 0);
        GLenum setupError = glGetError();

        GLenum captureError = setupError;
        if (captureError == GL_NO_ERROR) {
            // Capture before the native swap from GL_BACK: this is the completed
            // frame rendered by Geometry Dash. Do not silently substitute the
            // previous GL_FRONT image if the back-buffer read fails.
            glReadBuffer(GL_BACK);
            captureError = glGetError();
            if (captureError == GL_NO_ERROR) {
                glReadPixels(captureX, captureY, width, height, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
                captureError = glGetError();
            }
        }

        // Restore every state item changed by the capture, including a PBO that
        // may have belonged to another graphics mod.
        for (int i = 0; i < 16 && glGetError() != GL_NO_ERROR; ++i) {}
        if (bindFramebuffer) bindFramebuffer(FramebufferTarget, static_cast<GLuint>(oldFramebuffer));
        glReadBuffer(static_cast<GLenum>(oldReadBuffer));
        if (bindPackBuffer) bindPackBuffer(PixelPackBufferTarget, static_cast<GLuint>(oldPackBuffer));
        glPixelStorei(GL_PACK_ALIGNMENT, oldAlignment);
        glPixelStorei(GL_PACK_ROW_LENGTH, oldRowLength);
        glPixelStorei(GL_PACK_SKIP_ROWS, oldSkipRows);
        glPixelStorei(GL_PACK_SKIP_PIXELS, oldSkipPixels);
        GLenum restoreError = glGetError();
        if (restoreError != GL_NO_ERROR) {
            log::error("Record-able: restoring OpenGL capture state failed (0x{:04X}); recording aborted", restoreError);
            notify("OpenGL state restore failed; recording stopped", NotificationIcon::Error);
            stop(false);
            return;
        }

        if (captureError != GL_NO_ERROR) {
            if (!captureErrorReported) {
                captureErrorReported = true;
                log::error("Record-able: GL_BACK readback failed (OpenGL error 0x{:04X}); recording aborted", captureError);
                notify("Video frame capture failed; see Geode log", NotificationIcon::Error);
            }
            stop(false);
            return;
        }

        if (pixels.size() != static_cast<size_t>(width) * static_cast<size_t>(height) * 4u) {
            log::error("Record-able: unexpected captured frame size {}", pixels.size());
            stop(false);
            return;
        }

        if (!sampledFrameHasVisiblePixels(pixels)) {
            ++blankFrameStreak;
            if (!blankFrameReported) {
                blankFrameReported = true;
                log::warn("Record-able: sampled framebuffer pixels are all near black (source buffer GL_BACK); frames will still be submitted for diagnosis");
            }
            if (blankFrameStreak == 120) {
                log::warn("Record-able: 120 consecutive frames sampled near black. Continuing because black scenes/fades can be legitimate; inspect the captured MP4 if this persists.");
            }
        } else {
            blankFrameStreak = 0;
        }

        if (!encoder->video(std::move(pixels), due)) {
            log::error("Record-able: encoder rejected a captured frame (busy={}, frames={})", encoder->busy(), framesSent);
            notify("Video encoder queue is full; recording stopped to avoid corrupt frames", NotificationIcon::Error);
            stop(false);
            return;
        }

        framesSent += due;
        if (!firstFrameReported) {
            firstFrameReported = true;
            log::info("Record-able: first video frame queued from GL_BACK ({}x{}, {} bytes, {} copies)",
                width, height,
                static_cast<size_t>(width) * static_cast<size_t>(height) * 4u, due);
        }
        updateBestPercent();
    }
}

class $modify(RecordAblePlayLayer, PlayLayer) {
    bool init(GJGameLevel* level, bool dontCreateObjects) {
        if (!PlayLayer::init(level, dontCreateObjects)) return false;
        currentPlayLayer = this;
        currentLevelKey = makeLevelKey(level);
        bestPercent = 0;
        overlayLabel = nullptr;
        overlayStateKnown = false;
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
                overlayStateKnown = false;
            }
        }
        autoStartPending = Mod::get()->getSettingValue<bool>("auto-record");
        log::info("Record-able: entered gameplay for level key {} (auto-record={})", currentLevelKey, autoStartPending);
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
        if (this == currentPlayLayer) bestPercent = 100;
        PlayLayer::levelComplete();
        if (this == currentPlayLayer && recording) stop();
    }

    void resetLevel() {
        bool isCurrent = this == currentPlayLayer;
        // A manual reset also ends the current attempt's clip. Never combine
        // two attempts into one "best run" recording.
        if (isCurrent && recording) stop();
        PlayLayer::resetLevel();
        if (isCurrent) {
            // Progress belongs to one attempt, independent of recording mode.
            bestPercent = 0;
            autoStartPending = Mod::get()->getSettingValue<bool>("auto-record");
        }
    }

    void onQuit() {
        if (this == currentPlayLayer) {
            updateBestPercent();
            if (recording) stop();
            currentPlayLayer = nullptr;
            currentLevelKey.clear();
            overlayLabel = nullptr;
            overlayStateKnown = false;
            autoStartPending = false;
        }
        PlayLayer::onQuit();
    }
};

class $modify(CCEGLView) {
    void swapBuffers() {
        reapRetiringEncoders();
        updateGameFrameRate();
        if (currentPlayLayer) updateBestPercent();

        bool manualToggle = std::exchange(toggleRequested, false);
        if (manualToggle) {
            if (recording) {
                stop();
            } else {
                auto result = start(false);
                if (result == StartResult::Started) autoStartPending = false;
            }
        }

        if (!manualToggle && autoStartPending && currentPlayLayer && !recording) {
            // Retain the pending start while the prior encoder is draining. A
            // permanent configuration failure clears it to avoid retry spam.
            auto result = start(true);
            if (result == StartResult::Started || result == StartResult::Failed)
                autoStartPending = false;
        }

        if (recording) capture(); // pre-swap GL_BACK contains the completed game frame

        // Update the BMFont only on state transitions; rebuilding it every
        // swap can cause avoidable allocations and frame-time spikes.
        if (overlayLabel && (!overlayStateKnown || overlayWasRecording != recording)) {
            overlayLabel->setString(recording ? "STOP" : "REC");
            overlayLabel->setColor(recording ? ccc3(255, 70, 70) : ccc3(80, 255, 100));
            overlayWasRecording = recording;
            overlayStateKnown = true;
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
