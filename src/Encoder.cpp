#include "Encoder.hpp"

#include <thread>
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

        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        startup.dwFlags = STARTF_USESTDHANDLES;
        startup.hStdInput = input;
        startup.hStdOutput = out;
        startup.hStdError = out;

        PROCESS_INFORMATION info{};
        BOOL ok = CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE,
            CREATE_NO_WINDOW, nullptr, nullptr, &startup, &info);
        CloseHandle(out);
        if (!ok) return nullptr;

        CloseHandle(info.hThread);
        return info.hProcess;
    }

    bool wait(HANDLE process) {
        if (!process) return false;
        DWORD code = 1;
        WaitForSingleObject(process, INFINITE);
        GetExitCodeProcess(process, &code);
        CloseHandle(process);
        return code == 0;
    }
}

bool Encoder::start(EncoderSettings settings, Callback done) {
    if (m_busy) return false;
    m_settings = std::move(settings);
    m_done = std::move(done);
    auto const& s = m_settings;

    SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
    HANDLE read, write;
    if (!CreatePipe(&read, &write, &inherit, 0)) return false;
    SetHandleInformation(write, HANDLE_FLAG_INHERIT, 0);

    auto command = quote(s.ffmpeg)
        + L" -y -loglevel error -f rawvideo -pixel_format rgba -video_size "
        + std::to_wstring(s.width) + L"x" + std::to_wstring(s.height)
        + L" -framerate " + std::to_wstring(s.fps)
        + L" -i - -vf " + (s.outputHeight > 0
            ? L"vflip,scale=-2:" + std::to_wstring(s.outputHeight) + L":flags=lanczos"
            : L"vflip") + L" -c:v " + s.codec
        + (s.codec == L"libx264" ? L" -preset veryfast" : L"")
        + L" -b:v " + std::to_wstring(s.bitrate) + L"M -pix_fmt yuv420p "
        + quote(withSuffix(s.output, L".video.mp4"));

    m_process = launch(command, read, s.output.parent_path() / "ffmpeg.log");
    CloseHandle(read);
    if (m_process) m_audio = _wfopen(withSuffix(s.output, L".audio.raw").c_str(), L"wb");

    if (!m_audio) {
        CloseHandle(write);
        if (m_process) wait(m_process);
        return false;
    }

    m_pipe = write;
    m_finishing = false;
    m_busy = true;
    std::thread(&Encoder::run, this).detach();
    return true;
}

void Encoder::video(std::vector<uint8_t> pixels, int copies) {
    {
        std::lock_guard lock(m_queueLock);
        // If FFmpeg falls behind, hold the last frame so audio stays in sync.
        if (m_queue.size() >= MaxQueued) m_queue.back().copies += copies;
        else m_queue.push_back({std::move(pixels), copies});
    }
    m_ready.notify_one();
}

void Encoder::audio(float const* samples, size_t count) {
    std::lock_guard lock(m_audioLock);
    if (m_audio) std::fwrite(samples, sizeof(float), count, m_audio);
}

void Encoder::finish() {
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
        if (m_queue.empty()) break;

        auto frame = std::move(m_queue.front());
        m_queue.pop_front();
        lock.unlock();

        while (ok && frame.copies--) {
            DWORD written = 0;
            auto size = static_cast<DWORD>(frame.pixels.size());
            ok = WriteFile(m_pipe, frame.pixels.data(), size, &written, nullptr) && written == size;
        }
    }

    CloseHandle(m_pipe);
    ok = wait(m_process) && ok;
    {
        std::lock_guard lock(m_audioLock);
        std::fclose(m_audio);
        m_audio = nullptr;
    }

    auto const& s = m_settings;
    auto video = withSuffix(s.output, L".video.mp4");
    auto audio = withSuffix(s.output, L".audio.raw");
    if (ok) {
        // Explicit mapping prevents FFmpeg from silently producing an audio-only
        // MP4 when the intermediate video file contains no video stream.
        auto command = quote(s.ffmpeg) + L" -nostdin -y -loglevel error -i " + quote(video)
            + L" -f f32le -ar " + std::to_wstring(s.sampleRate) + L" -ac 2 -i " + quote(audio)
            + L" -map 0:v:0 -map 1:a:0 -c:v copy -c:a aac -b:a 192k -shortest -movflags +faststart " + quote(s.output);
        ok = wait(launch(command, nullptr, s.output.parent_path() / "ffmpeg.log"));
    }
    if (ok) {
        std::error_code error;
        std::filesystem::remove(video, error);
        std::filesystem::remove(audio, error);
    }

    auto done = std::move(m_done);
    m_busy = false;
    done(ok);
}
