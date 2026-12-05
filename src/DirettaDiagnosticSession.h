#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

struct DiagnosticFormat final {
    std::string format;
    uint32_t sampleRate = 0;
    uint32_t bitDepth = 0;
    uint32_t channels = 0;
};

struct DiagnosticSessionResult final {
    bool ok = false;
    std::string errorCode;
    std::string error;
};

class DiagnosticRatePlanner final {
public:
    DiagnosticRatePlanner(uint64_t unitsPerSecond, uint64_t ticksPerSecond) noexcept;
    uint64_t next() noexcept;

private:
    uint64_t m_base = 0;
    uint64_t m_remainder = 0;
    uint64_t m_denominator = 1;
    uint64_t m_accumulator = 0;
};

std::vector<uint8_t> buildDiagnosticSilence(const DiagnosticFormat& format,
                                            size_t samples);

class DirettaDiagnosticSession final {
public:
    struct Transport final {
        std::function<bool()> normalPlaybackActive;
        std::function<bool(const DiagnosticFormat&)> open;
        std::function<size_t(const uint8_t*, size_t, size_t)> send;
        std::function<void()> stop;
    };

    explicit DirettaDiagnosticSession(Transport transport);
    ~DirettaDiagnosticSession();

    DirettaDiagnosticSession(const DirettaDiagnosticSession&) = delete;
    DirettaDiagnosticSession& operator=(const DirettaDiagnosticSession&) = delete;

    DiagnosticSessionResult start(const DiagnosticFormat& format);
    void stop() noexcept;
    bool active() const noexcept { return m_active.load(std::memory_order_acquire); }
    std::string lastError() const;

private:
    DiagnosticSessionResult validate(const DiagnosticFormat& format) const;
    void producer(DiagnosticFormat format) noexcept;
    void releaseTransport() noexcept;
    void setError(const std::string& error);

    Transport m_transport;
    std::atomic<bool> m_active{false};
    std::atomic<bool> m_stopRequested{false};
    std::atomic<bool> m_transportOpen{false};
    mutable std::mutex m_mutex;
    std::thread m_thread;
    std::string m_lastError;
};
