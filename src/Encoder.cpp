#include "Encoder.hpp"

#include <thread>
#include <algorithm>
#include <windows.h>

namespace {
    constexpr size_t MaxQueued = 8;

    std::wstring quote(std::filesystem::path const& path) {
        return L"\"" + path.wstring() + L"\"";
    }

    std::filesystem::path withSuffix(std::filesystem::path path, wchar_t const* suffix) {
        path += suffix;
        return path;
    }

    HANDLE launch(std::wstring command, HANDLE input, std::filesystem::path const& log) {
        SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
        HANDLE out = CreateFileW(log.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
            &inherit, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (out == INVALID_HANDLE_VALUE) {
            OutputDebugStringW(L"Record-able: could not open ffmpeg.log\n");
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
        DWORD error = ok ? ERROR_SUCCESS : GetLastError();
        CloseHandle(out);
        if (nullInput != INVALID_HANDLE_VALUE) CloseHandle(nullInput);
        if (!ok) {
            wchar_t message[128]{};
            swprintf_s(message, L"Record-able: CreateProcessW failed (%lu)\n", error);
            OutputDebugStringW(message);
            return nullptr;
        }

        CloseHandle(info.hThread);
        return info.hProcess;
    }

    bool wait(HANDLE process) {
        if (!process || process == INVALID_HANDLE_VALUE) return false;
        DWORD code = 1;
        WaitForSingleObject(process, INFINITE);
        GetExitCodeProcess(process, &code);
        CloseHandle(process);
        return code == 0;
    }
}

bool Encoder::start(EncoderSettings settings, Callback done) {
    if (m_busy.load()) return false;
    if (settings.width <= 0 || settings.height <= 0 || settings.fps <= 0 || settings.sampleRate <= 0)
        return false;
    if (settings.ffmpeg.empty() || settings.output.empty()) return false;

    m_settings = std::move(settings);
    m_done = std::move(done);
    auto const& s = m_settings;

    SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
    HANDLE read = nullptr, write = nullptr;
    if (!CreatePipe(&read, &write, &inherit, 1u << 20)) return false;
    if (!SetHandleInformation(write, HANDLE_FLAG_INHERIT, 0)) {
        CloseHandle(read);
        CloseHandle(write);
        return false;
    }

    auto videoPath = withSuffix(s.output, L".video.mp4");
    auto logPath = s.output.parent_path() / "ffmpeg.log";
    auto command = quote(s.ffmpeg)
        + L" -hide_banner -nostats -y -loglevel warning -f rawvideo -pixel_format rgba -video_size "
        + std::to_wstring(s.width) + L"x" + std::to_wstring(s.height)
        + L" -framerate " + std::to_wstring(s.fps)
        + L" -i pipe:0 -an -vf " + (s.outputHeight > 0
            ? L"vflip,scale=-2:" + std::to_wstring(s.outputHeight) + L":flags=lanczos"
            : L"vflip") + L" -c:v " + s.codec
        + (s.codec == L"libx264" ? L" -preset veryfast" : L"")
        + L" -b:v " + std::to_wstring(s.bitrate) + L"M -pix_fmt yuv420p -movflags +faststart "
        + quote(videoPath);

    HANDLE process = launch(command, read, logPath);
    CloseHandle(read);
    if (!process) {
        CloseHandle(write);
        return false;
    }

    auto audioPath = withSuffix(s.output, L".audio.raw");
    FILE* audio = _wfopen(audioPath.c_str(), L"wb");
    if (!audio) {
        CloseHandle(write);
        wait(process);
        return false;
    }

    m_process = process;
    m_pipe = write;
    m_audio = audio;
    m_finishing = false;
    m_videoFrames = 0;
    m_busy = true;
    std::thread(&Encoder::run, this).detach();
    return true;
}

void Encoder::video(std::vector<uint8_t> pixels, int copies) {
    if (copies <= 0 || pixels.empty() || !m_busy.load()) return;
    {
        std::lock_guard lock(m_queueLock);
        if (m_finishing) return;
        if (m_queue.size() >= MaxQueued) {
            // Preserve timing without blocking the game thread: repeat the most
            // recently queued complete frame if FFmpeg momentarily falls behind.
            m_queue.back().copies += copies;
        } else {
            m_queue.push_back({std::move(pixels), copies});
        }
        m_videoFrames.fetch_add(static_cast<uint64_t>(copies));
    }
    m_ready.notify_one();
}

void Encoder::audio(float const* samples, size_t count) {
    if (!samples || !count || !m_busy.load()) return;
    std::lock_guard lock(m_audioLock);
    if (m_audio) std::fwrite(samples, sizeof(float), count, m_audio);
}

void Encoder::finish() {
    if (!m_busy.load()) return;
    {
        std::lock_guard lock(m_queueLock);
        m_finishing = true;
    }
    m_ready.notify_one();
}

void Encoder::run() {
    bool ok = true;
    while (true) {
        std::unique_lock lock(m_queueLock);
        m_ready.wait(lock, [this] { return m_finishing || !m_queue.empty(); });
        if (m_queue.empty() && m_finishing) break;
        if (m_queue.empty()) continue;

        auto frame = std::move(m_queue.front());
        m_queue.pop_front();
        lock.unlock();

        for (int copy = 0; ok && copy < frame.copies; ++copy) {
            size_t offset = 0;
            while (ok && offset < frame.pixels.size()) {
                auto remaining = frame.pixels.size() - offset;
                DWORD chunk = static_cast<DWORD>(std::min<size_t>(remaining, 1u << 20));
                DWORD written = 0;
                ok = WriteFile(static_cast<HANDLE>(m_pipe), frame.pixels.data() + offset,
                    chunk, &written, nullptr) && written > 0;
                offset += written;
            }
        }
    }

    if (m_pipe) {
        CloseHandle(static_cast<HANDLE>(m_pipe));
        m_pipe = nullptr;
    }
    bool videoProcessOk = wait(static_cast<HANDLE>(m_process));
    m_process = nullptr;
    ok = ok && videoProcessOk && m_videoFrames.load() > 0;

    {
        std::lock_guard lock(m_audioLock);
        if (m_audio) {
            std::fflush(m_audio);
            std::fclose(m_audio);
            m_audio = nullptr;
        }
    }

    auto const& s = m_settings;
    auto videoPath = withSuffix(s.output, L".video.mp4");
    auto audioPath = withSuffix(s.output, L".audio.raw");
    if (ok) {
        auto command = quote(s.ffmpeg) + L" -nostdin -hide_banner -nostats -y -loglevel warning -i " + quote(videoPath)
            + L" -f f32le -ar " + std::to_wstring(s.sampleRate) + L" -ac 2 -i " + quote(audioPath)
            + L" -map 0:v:0 -map 1:a:0 -c:v copy -c:a aac -b:a 192k -shortest -movflags +faststart "
            + quote(s.output);
        ok = wait(launch(command, nullptr, s.output.parent_path() / "ffmpeg.log"));
    }

    if (ok) {
        std::error_code error;
        std::filesystem::remove(videoPath, error);
        std::filesystem::remove(audioPath, error);
    } else {
        OutputDebugStringW(L"Record-able: FFmpeg failed or no video frames were captured; intermediates retained for diagnosis.\n");
    }

    auto done = std::move(m_done);
    m_busy = false;
    if (done) done(ok);
}
