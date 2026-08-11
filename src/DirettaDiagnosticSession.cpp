#include "DirettaDiagnosticSession.h"

#include <algorithm>
#include <chrono>
#include <limits>

namespace {

constexpr uint64_t kTicksPerSecond = 100;
constexpr auto kTickDuration = std::chrono::milliseconds(10);
constexpr auto kRetryDelay = std::chrono::microseconds(250);
constexpr unsigned int kMaxSendRetries = 2000;

size_t checkedSize(uint64_t value) {
    if (value > std::numeric_limits<size_t>::max()) return 0;
    return static_cast<size_t>(value);
}

} // namespace

DiagnosticRatePlanner::DiagnosticRatePlanner(uint64_t unitsPerSecond,
                                             uint64_t ticksPerSecond) noexcept
    : m_base(ticksPerSecond == 0 ? 0 : unitsPerSecond / ticksPerSecond),
      m_remainder(ticksPerSecond == 0 ? 0 : unitsPerSecond % ticksPerSecond),
      m_denominator(ticksPerSecond == 0 ? 1 : ticksPerSecond) {}

uint64_t DiagnosticRatePlanner::next() noexcept {
    uint64_t result = m_base;
    m_accumulator += m_remainder;
    if (m_accumulator >= m_denominator) {
        m_accumulator -= m_denominator;
        ++result;
    }
    return result;
}

std::vector<uint8_t> buildDiagnosticSilence(const DiagnosticFormat& format,
                                            size_t samples) {
    uint64_t byteCount = 0;
    uint8_t value = 0;
    if (format.format == "dsd") {
        byteCount = static_cast<uint64_t>(samples) * format.channels / 8U;
        value = 0x69;
    } else {
        const uint64_t bytesPerSample = format.bitDepth == 24
            ? 4U : static_cast<uint64_t>(format.bitDepth / 8U);
        byteCount = static_cast<uint64_t>(samples) * format.channels * bytesPerSample;
    }
    const size_t size = checkedSize(byteCount);
    if (size == 0 && byteCount != 0) return {};
    return std::vector<uint8_t>(size, value);
}

DirettaDiagnosticSession::DirettaDiagnosticSession(Transport transport)
    : m_transport(std::move(transport)) {}

DirettaDiagnosticSession::~DirettaDiagnosticSession() {
    stop();
}

DiagnosticSessionResult DirettaDiagnosticSession::validate(const DiagnosticFormat& format) const {
    if (format.sampleRate == 0 || format.sampleRate > 50000000 ||
        format.channels == 0 || format.channels > 8) {
        return {false, "invalid_format", "sample rate or channel count is invalid"};
    }
    if (format.format == "pcm") {
        if (format.bitDepth != 16 && format.bitDepth != 24 && format.bitDepth != 32) {
            return {false, "invalid_format", "PCM bit depth must be 16, 24, or 32"};
        }
    } else if (format.format == "dsd") {
        if (format.bitDepth != 1) {
            return {false, "invalid_format", "DSD bit depth must be 1"};
        }
    } else {
        return {false, "invalid_format", "format must be pcm or dsd"};
    }
    if (!m_transport.normalPlaybackActive || !m_transport.open ||
        !m_transport.send || !m_transport.stop) {
        return {false, "unavailable", "diagnostic transport is incomplete"};
    }
    return {true, {}, {}};
}

DiagnosticSessionResult DirettaDiagnosticSession::start(const DiagnosticFormat& format) {
    const DiagnosticSessionResult validation = validate(format);
    if (!validation.ok) return validation;

    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_active.load(std::memory_order_acquire) || m_thread.joinable()) {
        return {false, "diagnostic_active", "a diagnostic session is already active"};
    }
    if (m_transport.normalPlaybackActive()) {
        return {false, "playback_active", "normal playback must be stopped first"};
    }

    m_stopRequested.store(false, std::memory_order_release);
    m_lastError.clear();
    if (!m_transport.open(format)) {
        return {false, "unsupported_format", "target rejected the diagnostic format"};
    }
    m_transportOpen.store(true, std::memory_order_release);
    m_active.store(true, std::memory_order_release);
    try {
        m_thread = std::thread(&DirettaDiagnosticSession::producer, this, format);
    } catch (...) {
        m_active.store(false, std::memory_order_release);
        releaseTransport();
        return {false, "start_failed", "unable to start diagnostic producer"};
    }
    return {true, {}, {}};
}

void DirettaDiagnosticSession::stop() noexcept {
    m_stopRequested.store(true, std::memory_order_release);
    std::thread thread;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_thread.joinable()) thread = std::move(m_thread);
    }
    if (thread.joinable() && thread.get_id() != std::this_thread::get_id()) {
        thread.join();
    }
    releaseTransport();
    m_active.store(false, std::memory_order_release);
}

std::string DirettaDiagnosticSession::lastError() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_lastError;
}

void DirettaDiagnosticSession::producer(DiagnosticFormat format) noexcept {
    DiagnosticRatePlanner planner(format.sampleRate, kTicksPerSecond);
    auto deadline = std::chrono::steady_clock::now();
    while (!m_stopRequested.load(std::memory_order_acquire)) {
        const size_t samples = checkedSize(planner.next());
        const std::vector<uint8_t> silence = buildDiagnosticSilence(format, samples);
        if (samples == 0 || silence.empty()) {
            setError("unable to allocate diagnostic silence buffer");
            break;
        }

        unsigned int retries = 0;
        size_t sent = 0;
        while (!m_stopRequested.load(std::memory_order_acquire) && sent == 0 &&
               retries < kMaxSendRetries) {
            sent = m_transport.send(silence.data(), silence.size(), samples);
            if (sent == 0) {
                ++retries;
                std::this_thread::sleep_for(kRetryDelay);
            }
        }
        if (!m_stopRequested.load(std::memory_order_acquire) && sent == 0) {
            setError("diagnostic transport remained backpressured");
            break;
        }

        deadline += kTickDuration;
        std::this_thread::sleep_until(deadline);
    }
    releaseTransport();
    m_active.store(false, std::memory_order_release);
}

void DirettaDiagnosticSession::releaseTransport() noexcept {
    bool expected = true;
    if (m_transportOpen.compare_exchange_strong(expected, false,
                                                std::memory_order_acq_rel)) {
        try {
            m_transport.stop();
        } catch (...) {
            setError("diagnostic transport stop failed");
        }
    }
}

void DirettaDiagnosticSession::setError(const std::string& error) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_lastError = error;
}
