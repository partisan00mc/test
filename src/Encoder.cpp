#include "Encoder.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <thread>
#include <fstream>
#include <cerrno>

namespace {
    constexpr DWORD ProcessTimeoutMs = 5u * 60u * 1000u;
    constexpr ULONGLONG StalledPipeTimeoutMs = 30u * 1000u;

    std::wstring quote(std::filesystem::path const& path) {
        return L"\"" + path.wstring() + L"\"";
    }

    std::filesystem::path withSuffix(std::filesystem::path path, wchar_t const* suffix) {
        path += suffix;
        return path;
    }

    HANDLE launch(std::wstring command, HANDLE input, std::filesystem::path const& log) {
        SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
        HANDLE out = CreateFileW(log.c_str(), FILE_APPEND_DATA,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            &inherit, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (out == INVALID_HANDLE_VALUE) {
            OutputDebugStringA((std::string("Record-able: could not open FFmpeg log file, Win32 error ") + std::to_string(GetLastError()) + "\n").c_str());
            return nullptr;
        }

        HANDLE nullInput = INVALID_HANDLE_VALUE;
        if (!input) {
            nullInput = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                &inherit, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (nullInput == INVALID_HANDLE_VALUE) {
                CloseHandle(out);
                return nullptr;
            }
            input = nullInput;
        }

        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        startup.dwFlags = STARTF_USESTDHANDLES;
        startup.hStdInput = input;
        startup.hStdOutput = out;
        startup.hStdError = out;

        PROCESS_INFORMATION info{};
        BOOL ok = CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE,
            CREATE_NO_WINDOW, nullptr, nullptr, &startup, &info);
        if (!ok) {
            const DWORD error = GetLastError();
            const std::string message = std::string("Record-able: CreateProcessW failed, Win32 error ") + std::to_string(error) + "\r\n";
            DWORD written = 0;
            WriteFile(out, message.data(), static_cast<DWORD>(message.size()), &written, nullptr);
            OutputDebugStringA(message.c_str());
            if (nullInput != INVALID_HANDLE_VALUE) CloseHandle(nullInput);
            CloseHandle(out);
            return nullptr;
        }

        CloseHandle(info.hThread);
        if (nullInput != INVALID_HANDLE_VALUE) CloseHandle(nullInput);
        CloseHandle(out);
        return info.hProcess;
    }

    bool waitAndClose(HANDLE process, DWORD timeoutMs = ProcessTimeoutMs) {
        if (!process || process == INVALID_HANDLE_VALUE) return false;
        DWORD waitResult = WaitForSingleObject(process, timeoutMs);
        if (waitResult != WAIT_OBJECT_0) {
            // WAIT_FAILED is not success and can otherwise leave FFmpeg alive
            // after the owning Encoder begins tearing down its resources.
            TerminateProcess(process, waitResult == WAIT_TIMEOUT ? ERROR_TIMEOUT : ERROR_PROCESS_ABORTED);
            WaitForSingleObject(process, 10000);
        }
        DWORD code = 1;
        bool gotCode = GetExitCodeProcess(process, &code) != FALSE;
        CloseHandle(process);
        return waitResult == WAIT_OBJECT_0 && gotCode && code == 0;
    }

    void terminateAndClose(HANDLE process) {
        if (!process || process == INVALID_HANDLE_VALUE) return;
        TerminateProcess(process, ERROR_PROCESS_ABORTED);
        WaitForSingleObject(process, 5000);
        CloseHandle(process);
    }
}

bool Encoder::start(EncoderSettings settings, Callback done) {
    if (m_busy.load(std::memory_order_acquire)) return false;
    // run() cannot join its own std::thread. Reap the completed previous
    // session here before assigning a new worker thread.
    if (m_videoThread.joinable()) m_videoThread.join();
    bool expected = false;
    if (!m_busy.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) return false;

    auto failStart = [this]() {
        m_done = {};
        m_busy.store(false, std::memory_order_release);
        return false;
    };

    constexpr uint64_t MaxRawFrameBytes = 64ull * 1024ull * 1024ull;
    const uint64_t frameBytes = settings.width > 0 && settings.height > 0
        ? static_cast<uint64_t>(settings.width) * static_cast<uint64_t>(settings.height) * 4ull : 0ull;
    if (settings.width <= 0 || settings.height <= 0 || frameBytes == 0 || frameBytes > MaxRawFrameBytes ||
        settings.fps <= 0 || settings.sampleRate <= 0 || settings.sampleRate > 192000 ||
        settings.ffmpeg.empty() || settings.output.empty())
        return failStart();

    try {
        m_settings = std::move(settings);
        m_done = std::move(done);
        auto const& s = m_settings;

        {
            std::lock_guard lock(m_queueLock);
            m_queue.clear();
            m_queuedBytes = 0;
            m_finishing = false;
        }
        m_videoFrames.store(0, std::memory_order_relaxed);
        m_forceFailure.store(false, std::memory_order_relaxed);
        m_audioWrite.store(0, std::memory_order_relaxed);
        m_audioRead.store(0, std::memory_order_relaxed);
        m_audioDroppedSamples.store(0, std::memory_order_relaxed);
        m_audioWrittenSamples.store(0, std::memory_order_relaxed);
        // Do not reset the in-flight callback counter: a callback that was
        // already scheduled by FMOD may enter just after a previous stop.
        // It must be allowed to increment/decrement the same counter safely.
        m_audioProducer.clear(std::memory_order_relaxed);
        m_audioFinishing.store(false, std::memory_order_relaxed);
        m_audioFailed.store(false, std::memory_order_relaxed);
        m_acceptAudio.store(false, std::memory_order_relaxed);
        m_watchdogStop.store(false, std::memory_order_relaxed);
        m_pipeWriteActive.store(false, std::memory_order_relaxed);
        m_pipeWriteStartedAt.store(0, std::memory_order_relaxed);

        // Eight seconds of stereo float audio provides tolerance for brief
        // disk scheduling delays without making the FMOD callback block.
        m_audioCapacity = static_cast<size_t>(s.sampleRate) * 2u * 8u;
        m_audioRing.assign(m_audioCapacity, 0.0f);

        std::error_code ec;
        if (!s.logFile.empty()) std::filesystem::remove(s.logFile, ec);

        // Build every path and command before acquiring OS handles or opening
        // files, so allocation/path exceptions cannot leak a process or pipe.
        auto audioPath = withSuffix(s.output, L".audio.raw");
        auto videoPath = withSuffix(s.output, L".video.mp4");
        auto logPath = s.logFile.empty() ? (s.output.parent_path() / L"ffmpeg.log") : s.logFile;
        const bool hardwareEncoder = s.codec != L"libx264";
        const wchar_t* outputPixelFormat = hardwareEncoder ? L"nv12" : L"yuv420p";
        auto filter = s.outputHeight > 0
            ? L"vflip,scale=-2:" + std::to_wstring(s.outputHeight) + L":flags=lanczos"
            : std::wstring(L"vflip");
        auto command = quote(s.ffmpeg)
            + L" -hide_banner -nostdin -nostats -y -loglevel warning -f rawvideo -pixel_format rgba -video_size "
            + std::to_wstring(s.width) + L"x" + std::to_wstring(s.height)
            + L" -framerate " + std::to_wstring(s.fps)
            + L" -i pipe:0 -an -vf " + filter + L" -c:v " + s.codec
            + (s.codec == L"libx264" ? L" -preset veryfast" : L"")
            + L" -b:v " + std::to_wstring(s.bitrate) + L"M -pix_fmt " + outputPixelFormat
            + L" -movflags +faststart " + quote(videoPath);

        m_audio = _wfopen(audioPath.c_str(), L"wb");
        if (!m_audio) {
            const DWORD error = GetLastError();
            std::ofstream diagnostic(logPath, std::ios::app);
            diagnostic << "Record-able: could not open raw audio file " << audioPath.string()
                << " (CRT errno=" << errno << ", Win32 error=" << error << ").\n";
            m_audioRing.clear();
            m_audioCapacity = 0;
            return failStart();
        }

        SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
        HANDLE read = nullptr, write = nullptr;
        if (!CreatePipe(&read, &write, &inherit, 1u << 20)) {
            const DWORD error = GetLastError();
            std::ofstream diagnostic(logPath, std::ios::app);
            diagnostic << "Record-able: CreatePipe failed (Win32 error=" << error << ").\n";
            fclose(m_audio);
            m_audio = nullptr;
            m_audioRing.clear();
            m_audioCapacity = 0;
            return failStart();
        }
        if (!SetHandleInformation(write, HANDLE_FLAG_INHERIT, 0)) {
            const DWORD error = GetLastError();
            std::ofstream diagnostic(logPath, std::ios::app);
            diagnostic << "Record-able: SetHandleInformation failed (Win32 error=" << error << ").\n";
            CloseHandle(read);
            CloseHandle(write);
            fclose(m_audio);
            m_audio = nullptr;
            m_audioRing.clear();
            m_audioCapacity = 0;
            return failStart();
        }

        HANDLE process = launch(std::move(command), read, logPath);
        CloseHandle(read);
        if (!process) {
            std::ofstream diagnostic(logPath, std::ios::app);
            diagnostic << "Record-able: could not launch FFmpeg video encoder. Check the executable and permissions.\n";
            CloseHandle(write);
            fclose(m_audio);
            m_audio = nullptr;
            m_audioRing.clear();
            m_audioCapacity = 0;
            return failStart();
        }

        m_process = process;
        m_pipe = write;
        m_acceptAudio.store(true, std::memory_order_release);

        try {
            m_audioThread = std::thread(&Encoder::audioRun, this);
            m_watchdogThread = std::thread(&Encoder::watchdogRun, this);
            m_videoThread = std::thread(&Encoder::run, this);
        } catch (...) {
            m_acceptAudio.store(false, std::memory_order_release);
            m_audioFinishing.store(true, std::memory_order_release);
            m_watchdogStop.store(true, std::memory_order_release);
            if (m_pipe) {
                CloseHandle(static_cast<HANDLE>(m_pipe));
                m_pipe = nullptr;
            }
            terminateAndClose(static_cast<HANDLE>(m_process));
            m_process = nullptr;
            if (m_audioThread.joinable()) m_audioThread.join();
            if (m_watchdogThread.joinable()) m_watchdogThread.join();
            if (m_audio) {
                fclose(m_audio);
                m_audio = nullptr;
            }
            m_audioRing.clear();
            m_audioCapacity = 0;
            return failStart();
        }

        return true;
    } catch (std::exception const& error) {
        OutputDebugStringA((std::string("Record-able: encoder start exception: ") + error.what() + "\n").c_str());
        // All potentially throwing path/command/ring preparation happens
        // before any worker thread is launched. If a C handle was opened just
        // before an exception, close it defensively.
        if (m_pipe) {
            CloseHandle(static_cast<HANDLE>(m_pipe));
            m_pipe = nullptr;
        }
        if (m_process) {
            terminateAndClose(static_cast<HANDLE>(m_process));
            m_process = nullptr;
        }
        if (m_audio) {
            fclose(m_audio);
            m_audio = nullptr;
        }
        m_audioRing.clear();
        m_audioCapacity = 0;
        return failStart();
    } catch (...) {
        OutputDebugStringW(L"Record-able: encoder start raised an unknown exception.\n");
        if (m_pipe) {
            CloseHandle(static_cast<HANDLE>(m_pipe));
            m_pipe = nullptr;
        }
        if (m_process) {
            terminateAndClose(static_cast<HANDLE>(m_process));
            m_process = nullptr;
        }
        if (m_audio) {
            fclose(m_audio);
            m_audio = nullptr;
        }
        m_audioRing.clear();
        m_audioCapacity = 0;
        return failStart();
    }
}

std::vector<uint8_t> Encoder::acquireVideoBuffer(size_t requiredBytes) {
    std::vector<uint8_t> buffer;
    if (!requiredBytes || requiredBytes > MaxQueuedBytes) return buffer;
    {
        std::lock_guard lock(m_queueLock);
        auto it = std::find_if(m_freeBuffers.begin(), m_freeBuffers.end(),
            [requiredBytes](std::vector<uint8_t> const& candidate) {
                return candidate.capacity() >= requiredBytes;
            });
        if (it != m_freeBuffers.end()) {
            buffer = std::move(*it);
            m_freeBuffers.erase(it);
        } else if (!m_freeBuffers.empty()) {
            // Resolution changed; old smaller buffers cannot be reused.
            m_freeBuffers.clear();
        }
    }
    if (buffer.capacity() < requiredBytes) buffer.reserve(requiredBytes);
    buffer.resize(requiredBytes);
    return buffer;
}

bool Encoder::video(std::vector<uint8_t> pixels, int copies) {
    if (copies <= 0 || pixels.empty() || !m_busy.load(std::memory_order_acquire) || failed()) return false;
    {
        std::lock_guard lock(m_queueLock);
        if (m_finishing) return false;
        const size_t incoming = pixels.size();
        if (incoming > MaxQueuedBytes) return false;
        bool full = m_queue.size() >= MaxQueuedFrames || m_queuedBytes > MaxQueuedBytes - incoming;
        // Never silently duplicate an old frame to hide overload. The caller
        // stops this recording with a clear error if the bounded queue fills.
        if (full) return false;
        try {
            m_queue.push_back({std::move(pixels), static_cast<uint64_t>(copies)});
        } catch (...) {
            return false;
        }
        m_queuedBytes += incoming;
        m_videoFrames.fetch_add(static_cast<uint64_t>(copies), std::memory_order_relaxed);
    }
    m_ready.notify_one();
    return true;
}

void Encoder::audio(float const* samples, unsigned int frames, int channels) noexcept {
    if (!samples || frames == 0 || channels <= 0) return;

    // Count before consulting the acceptance flag. This closes the race where
    // finish() could observe zero callbacks, drain/close the ring, and then a
    // callback that had only read the old flag could increment too late.
    m_audioCallbacksActive.fetch_add(1, std::memory_order_acq_rel);
    if (!m_acceptAudio.load(std::memory_order_acquire)) {
        m_audioCallbacksActive.fetch_sub(1, std::memory_order_release);
        return;
    }

    if (m_audioProducer.test_and_set(std::memory_order_acquire)) {
        m_audioDroppedSamples.fetch_add(static_cast<uint64_t>(frames) * 2u, std::memory_order_relaxed);
        m_audioCallbacksActive.fetch_sub(1, std::memory_order_release);
        return;
    }

    const size_t capacity = m_audioCapacity; // stable while an active callback is counted
    if (capacity == 0) {
        m_audioProducer.clear(std::memory_order_release);
        m_audioCallbacksActive.fetch_sub(1, std::memory_order_release);
        return;
    }
    const uint64_t write = m_audioWrite.load(std::memory_order_relaxed);
    const uint64_t read = m_audioRead.load(std::memory_order_acquire);
    const size_t needed = static_cast<size_t>(frames) * 2u;
    const size_t used = static_cast<size_t>(write - read);
    if (needed > capacity || used > capacity || needed > capacity - used) {
        m_audioDroppedSamples.fetch_add(needed, std::memory_order_relaxed);
        m_audioProducer.clear(std::memory_order_release);
        m_audioCallbacksActive.fetch_sub(1, std::memory_order_release);
        return;
    }

    for (unsigned int i = 0; i < frames; ++i) {
        const size_t base = static_cast<size_t>((write + static_cast<uint64_t>(i) * 2u) % capacity);
        const float left = samples[static_cast<size_t>(i) * channels];
        const float right = channels > 1 ? samples[static_cast<size_t>(i) * channels + 1u] : left;
        m_audioRing[base] = left;
        m_audioRing[(base + 1u) % capacity] = right;
    }
    m_audioWrite.store(write + needed, std::memory_order_release);
    m_audioProducer.clear(std::memory_order_release);
    m_audioCallbacksActive.fetch_sub(1, std::memory_order_release);
}

void Encoder::finish() {
    if (!m_busy.load(std::memory_order_acquire)) return;
    m_acceptAudio.store(false, std::memory_order_release);
    m_audioFinishing.store(true, std::memory_order_release);
    {
        std::lock_guard lock(m_queueLock);
        m_finishing = true;
    }
    m_ready.notify_one();
}

void Encoder::reap() {
    // Only call after busy() becomes false. join() also waits for the worker's
    // final return after it has published that state.
    if (m_videoThread.joinable()) m_videoThread.join();
}

void Encoder::audioRun() {
    std::array<float, AudioWriterChunk> scratch{};
    while (true) {
        uint64_t read = m_audioRead.load(std::memory_order_relaxed);
        uint64_t write = m_audioWrite.load(std::memory_order_acquire);
        if (read != write) {
            size_t count = static_cast<size_t>(std::min<uint64_t>(write - read, scratch.size()));
            for (size_t i = 0; i < count; ++i)
                scratch[i] = m_audioRing[static_cast<size_t>((read + i) % m_audioCapacity)];

            if (m_audio && !m_audioFailed.load(std::memory_order_relaxed)) {
                size_t written = fwrite(scratch.data(), sizeof(float), count, m_audio);
                if (written != count) m_audioFailed.store(true, std::memory_order_release);
                else m_audioWrittenSamples.fetch_add(count, std::memory_order_relaxed);
            }
            m_audioRead.store(read + count, std::memory_order_release);
            continue;
        }

        if (m_audioFinishing.load(std::memory_order_acquire) &&
            m_audioCallbacksActive.load(std::memory_order_acquire) == 0 &&
            m_audioRead.load(std::memory_order_acquire) == m_audioWrite.load(std::memory_order_acquire))
            break;

        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    if (m_audio) {
        if (fflush(m_audio) != 0) m_audioFailed.store(true, std::memory_order_release);
        if (fclose(m_audio) != 0) m_audioFailed.store(true, std::memory_order_release);
        m_audio = nullptr;
    }
}

void Encoder::watchdogRun() {
    while (!m_watchdogStop.load(std::memory_order_acquire)) {
        if (m_pipeWriteActive.load(std::memory_order_acquire)) {
            const ULONGLONG started = m_pipeWriteStartedAt.load(std::memory_order_relaxed);
            if (started && GetTickCount64() - started > StalledPipeTimeoutMs) {
                auto process = static_cast<HANDLE>(m_process);
                if (process) TerminateProcess(process, ERROR_TIMEOUT);
                break;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
}

void Encoder::run() {
    auto const& s = m_settings;
    bool videoOk = true;

    try {
        while (true) {
            std::unique_lock lock(m_queueLock);
            m_ready.wait(lock, [this] { return m_finishing || !m_queue.empty(); });
            if (m_queue.empty() && m_finishing) break;
            if (m_queue.empty()) continue;

            auto frame = std::move(m_queue.front());
            m_queuedBytes -= frame.pixels.size();
            m_queue.pop_front();
            lock.unlock();

            for (uint64_t copy = 0; videoOk && copy < frame.copies; ++copy) {
                size_t offset = 0;
                while (videoOk && offset < frame.pixels.size()) {
                    const size_t remaining = frame.pixels.size() - offset;
                    DWORD chunk = static_cast<DWORD>(std::min<size_t>(remaining, 1u << 20));
                    DWORD written = 0;
                    m_pipeWriteStartedAt.store(GetTickCount64(), std::memory_order_relaxed);
                    m_pipeWriteActive.store(true, std::memory_order_release);
                    BOOL writeOk = WriteFile(static_cast<HANDLE>(m_pipe),
                        frame.pixels.data() + offset, chunk, &written, nullptr);
                    m_pipeWriteActive.store(false, std::memory_order_release);
                    if (!writeOk || written == 0) videoOk = false;
                    else offset += written;
                }
            }
            frame.pixels.clear();
            {
                std::lock_guard recycleLock(m_queueLock);
                if (m_freeBuffers.size() < MaxFreeBuffers) {
                    try { m_freeBuffers.push_back(std::move(frame.pixels)); }
                    catch (...) { /* Drop the reusable buffer rather than terminating the worker. */ }
                }
            }
        }
    } catch (std::exception const& error) {
        videoOk = false;
        OutputDebugStringA((std::string("Record-able: video worker exception: ") + error.what() + "\n").c_str());
    } catch (...) {
        videoOk = false;
        OutputDebugStringW(L"Record-able: video worker raised an unknown exception.\n");
    }
    if (!videoOk) m_forceFailure.store(true, std::memory_order_release);

    // Close the pipe before waiting for FFmpeg so its stdin reaches EOF.
    if (m_pipe) {
        CloseHandle(static_cast<HANDLE>(m_pipe));
        m_pipe = nullptr;
    }
    m_pipeWriteActive.store(false, std::memory_order_release);
    m_watchdogStop.store(true, std::memory_order_release);
    if (m_watchdogThread.joinable()) m_watchdogThread.join();

    bool videoProcessOk = waitAndClose(static_cast<HANDLE>(m_process));
    m_process = nullptr;

    // Stop acceptance before draining the ring. audioRun() waits for in-flight
    // callbacks to leave before closing the raw audio file.
    m_acceptAudio.store(false, std::memory_order_release);
    m_audioFinishing.store(true, std::memory_order_release);
    if (m_audioThread.joinable()) m_audioThread.join();

    const uint64_t dropped = m_audioDroppedSamples.load(std::memory_order_relaxed);
    if ((!videoOk || !videoProcessOk || dropped || m_audioFailed.load(std::memory_order_acquire)) && !s.logFile.empty()) {
        try {
            std::ofstream diagnostic(s.logFile, std::ios::app);
            if (!videoOk) diagnostic << "Record-able: video pipe write failed, stalled, or worker threw.\n";
            if (!videoProcessOk) diagnostic << "Record-able: FFmpeg video process failed or timed out.\n";
            if (dropped) diagnostic << "Record-able: rejected session because audio ring dropped " << dropped << " float samples.\n";
            if (m_audioFailed.load(std::memory_order_acquire)) diagnostic << "Record-able: audio raw file write/flush failed.\n";
        } catch (...) {
            OutputDebugStringW(L"Record-able: could not append session diagnostics.\n");
        }
    }

    bool ok = videoOk && videoProcessOk && m_videoFrames.load(std::memory_order_relaxed) > 0 &&
        !m_forceFailure.load(std::memory_order_acquire) &&
        !m_audioFailed.load(std::memory_order_acquire) &&
        m_audioWrittenSamples.load(std::memory_order_relaxed) > 0 && dropped == 0;

    if (dropped) OutputDebugStringW(L"Record-able: audio ring overflowed; session rejected to avoid out-of-sync audio.\n");

    try {
        auto videoPath = withSuffix(s.output, L".video.mp4");
        auto audioPath = withSuffix(s.output, L".audio.raw");
        auto muxPath = withSuffix(s.output, L".muxing.mp4");

        if (ok) {
            std::error_code videoError, audioError;
            auto videoSize = std::filesystem::file_size(videoPath, videoError);
            auto audioSize = std::filesystem::file_size(audioPath, audioError);
            if (videoError || videoSize <= 1024 || audioError || audioSize == 0) ok = false;
            if (!ok && !s.logFile.empty()) {
                std::ofstream diagnostic(s.logFile, std::ios::app);
                diagnostic << "Record-able: intermediate stream validation failed (video="
                    << (videoError ? 0 : videoSize) << " bytes, audio="
                    << (audioError ? 0 : audioSize) << " bytes).\n";
            }
        }

        if (ok) {
            auto command = quote(s.ffmpeg) + L" -nostdin -hide_banner -nostats -y -loglevel warning -i " + quote(videoPath)
                + L" -f f32le -ar " + std::to_wstring(s.sampleRate) + L" -ac 2 -i " + quote(audioPath)
                + L" -map 0:v:0 -map 1:a:0 -c:v copy -c:a aac -b:a 192k -shortest -movflags +faststart "
                + quote(muxPath);
            HANDLE muxProcess = launch(std::move(command), nullptr, s.logFile.empty()
                ? (s.output.parent_path() / L"ffmpeg.log") : s.logFile);
            ok = muxProcess && waitAndClose(muxProcess);
            if (!ok && !s.logFile.empty()) {
                std::ofstream diagnostic(s.logFile, std::ios::app);
                diagnostic << "Record-able: final audio/video mux process failed.\n";
            }
        }

        if (ok) {
            std::error_code ec;
            auto size = std::filesystem::file_size(muxPath, ec);
            ok = !ec && size > 1024;
            if (ok) {
                if (!MoveFileExW(muxPath.c_str(), s.output.c_str(),
                    MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
                    ok = false;
                    if (!s.logFile.empty()) {
                        std::ofstream diagnostic(s.logFile, std::ios::app);
                        diagnostic << "Record-able: could not atomically move completed MP4 into place; Win32 error "
                            << GetLastError() << ".\n";
                    }
                }
            }
        }

        if (ok) {
            std::error_code error;
            std::filesystem::remove(videoPath, error);
            error.clear();
            std::filesystem::remove(audioPath, error);
        } else {
            OutputDebugStringW(L"Record-able: encoding/mux failed or video/audio stream was empty; intermediates retained.\n");
        }
    } catch (std::exception const& error) {
        ok = false;
        OutputDebugStringA((std::string("Record-able: finalization exception: ") + error.what() + "\n").c_str());
    } catch (...) {
        ok = false;
        OutputDebugStringW(L"Record-able: unknown finalization exception.\n");
    }

    m_audioRing.clear();
    m_audioCapacity = 0;
    auto done = std::move(m_done);
    if (done) {
        try {
            done(ok);
        } catch (std::exception const& error) {
            OutputDebugStringA((std::string("Record-able: completion callback threw: ") + error.what() + "\n").c_str());
        } catch (...) {
            OutputDebugStringW(L"Record-able: completion callback threw an unknown exception.\n");
        }
    }
    m_busy.store(false, std::memory_order_release);
}
