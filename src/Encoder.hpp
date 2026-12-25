#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

struct EncoderSettings {
    std::filesystem::path ffmpeg;
    std::filesystem::path output;
    std::wstring codec;
    int width, height, outputHeight, fps, bitrate, sampleRate;
};

class Encoder {
public:
    using Callback = std::function<void(bool)>;

    bool start(EncoderSettings settings, Callback done);
    void video(std::vector<uint8_t> pixels, int copies);
    void audio(float const* samples, size_t count);
    void finish();
    bool busy() const { return m_busy.load(); }

private:
    struct Frame {
        std::vector<uint8_t> pixels;
        int copies;
    };

    void run();

    EncoderSettings m_settings;
    Callback m_done;
    std::deque<Frame> m_queue;
    std::mutex m_queueLock, m_audioLock;
    std::condition_variable m_ready;
    std::atomic<bool> m_busy = false;
    std::atomic<uint64_t> m_videoFrames = 0;
    bool m_finishing = false;
    FILE* m_audio = nullptr;
    void* m_process = nullptr;
    void* m_pipe = nullptr;
};
