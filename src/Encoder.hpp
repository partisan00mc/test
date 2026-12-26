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
#include <thread>
#include <vector>

struct EncoderSettings {
    std::filesystem::path ffmpeg;
    std::filesystem::path output;
    std::filesystem::path logFile;
    std::wstring codec;
    int width = 0;
    int height = 0;
    int outputHeight = 0;
    int fps = 60;
    int bitrate = 12;
    int sampleRate = 48000;
};

class Encoder {
public:
    using Callback = std::function<void(bool)>;

    bool start(EncoderSettings settings, Callback done);
    std::vector<uint8_t> acquireVideoBuffer(size_t requiredBytes);
    bool video(std::vector<uint8_t> pixels, int copies);
    // Real-time FMOD callback entry point. This function performs no allocation,
    // file I/O, mutex acquisition, or waiting.
    void audio(float const* interleaved, unsigned int frames, int channels) noexcept;
    void finish();
    // Join the completed worker thread before the owning session is destroyed.
    void reap();
    void markFailed() { m_forceFailure.store(true, std::memory_order_release); }
    bool busy() const { return m_busy.load(std::memory_order_acquire); }
    bool failed() const {
        return m_forceFailure.load(std::memory_order_acquire) ||
            m_audioFailed.load(std::memory_order_acquire) ||
            m_audioDroppedSamples.load(std::memory_order_acquire) != 0;
    }

private:
    struct Frame {
        std::vector<uint8_t> pixels;
        uint64_t copies = 1;
    };

    void run();
    void audioRun();
    void watchdogRun();

    static constexpr size_t MaxQueuedFrames = 6;
    static constexpr size_t MaxQueuedBytes = 64ull * 1024ull * 1024ull;
    static constexpr size_t MaxFreeBuffers = 2;
    static constexpr size_t AudioWriterChunk = 8192;

    EncoderSettings m_settings;
    Callback m_done;
    std::deque<Frame> m_queue;
    std::vector<std::vector<uint8_t>> m_freeBuffers;
    size_t m_queuedBytes = 0;
    std::mutex m_queueLock;
    std::condition_variable m_ready;
    std::atomic<bool> m_busy = false;
    std::atomic<uint64_t> m_videoFrames = 0;
    std::atomic<bool> m_forceFailure = false;
    bool m_finishing = false;

    // Single-producer (FMOD mixer callback), single-consumer (audio writer)
    // ring. Monotonic indexes allow wraparound without a mutex.
    std::vector<float> m_audioRing;
    size_t m_audioCapacity = 0;
    std::atomic<uint64_t> m_audioWrite = 0;
    std::atomic<uint64_t> m_audioRead = 0;
    std::atomic<uint64_t> m_audioDroppedSamples = 0;
    std::atomic<uint64_t> m_audioWrittenSamples = 0;
    std::atomic<unsigned int> m_audioCallbacksActive = 0;
    std::atomic_flag m_audioProducer = ATOMIC_FLAG_INIT;
    std::atomic<bool> m_acceptAudio = false;
    std::atomic<bool> m_audioFinishing = false;
    std::atomic<bool> m_audioFailed = false;
    FILE* m_audio = nullptr; // owned exclusively by audioRun after thread start

    void* m_process = nullptr;
    void* m_pipe = nullptr;
    std::thread m_videoThread;
    std::thread m_audioThread;
    std::thread m_watchdogThread;
    std::atomic<bool> m_watchdogStop = false;
    std::atomic<bool> m_pipeWriteActive = false;
    std::atomic<uint64_t> m_pipeWriteStartedAt = 0;
};
