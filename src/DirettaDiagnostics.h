#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

static_assert(std::atomic<uint64_t>::is_always_lock_free,
              "DirettaDiagnostics requires lock-free atomic<uint64_t>");
static_assert(std::atomic<uint32_t>::is_always_lock_free,
              "DirettaDiagnostics requires lock-free atomic<uint32_t>");
static_assert(std::atomic<bool>::is_always_lock_free,
              "DirettaDiagnostics requires lock-free atomic<bool>");

struct DiagnosticCounters final {
    uint64_t sequence = 0;
    uint64_t streamCallbacks = 0;
    uint64_t pushes = 0;
    uint64_t underruns = 0;
    uint64_t rebufferEntries = 0;
    uint64_t reconnects = 0;
    uint64_t sdkErrors = 0;
    uint64_t bytesSent = 0;
    uint64_t maxCallbackUs = 0;

    uint64_t p50CallbackUs = 0;
    uint64_t p95CallbackUs = 0;
    uint64_t p99CallbackUs = 0;
    uint64_t latencyUs = 0;
    uint32_t bufferLevelPermille = 0;
    bool online = false;
};

class DirettaDiagnostics final {
public:
    static constexpr std::size_t kLatencyBucketCount = 32;
    static constexpr uint64_t kMaxLatencyBucketUs = UINT64_C(1) << 31;

    DirettaDiagnostics() noexcept;

    // The callback path performs only fixed local arithmetic and atomic
    // operations: no allocation, sorting, or locking.
    void recordStreamCallback(uint64_t durationUs) noexcept;
    void recordPush(uint64_t bytes) noexcept;
    void recordUnderrun() noexcept;
    void recordRebufferEntry() noexcept;
    void recordReconnect() noexcept;
    void recordSdkError() noexcept;
    void setRuntime(uint64_t latencyUs, uint32_t bufferLevelPermille,
                    bool online) noexcept;

    // Every field is loaded atomically. sequence is a monotonic mutation
    // marker for interpreting successive snapshots, not a transactional
    // multi-counter snapshot boundary.
    DiagnosticCounters snapshot() const noexcept;

private:
    static std::size_t bucketFor(uint64_t durationUs) noexcept;
    static uint64_t bucketUpperBound(std::size_t bucket) noexcept;
    static uint64_t nearestRank(uint64_t sampleCount,
                                uint64_t percentile) noexcept;
    static uint64_t percentile(
        const std::array<uint64_t, kLatencyBucketCount>& buckets,
        uint64_t sampleCount, uint64_t percentile) noexcept;

    void advanceSequence() noexcept;

    std::atomic<uint64_t> sequence_{0};
    std::atomic<uint64_t> streamCallbacks_{0};
    std::atomic<uint64_t> pushes_{0};
    std::atomic<uint64_t> underruns_{0};
    std::atomic<uint64_t> rebufferEntries_{0};
    std::atomic<uint64_t> reconnects_{0};
    std::atomic<uint64_t> sdkErrors_{0};
    std::atomic<uint64_t> bytesSent_{0};
    std::atomic<uint64_t> maxCallbackUs_{0};

    std::atomic<uint64_t> latencyUs_{0};
    std::atomic<uint32_t> bufferLevelPermille_{0};
    std::atomic<bool> online_{false};
    std::array<std::atomic<uint64_t>, kLatencyBucketCount> latencyHistogram_{};
};
