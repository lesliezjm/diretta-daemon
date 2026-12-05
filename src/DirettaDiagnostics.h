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

    // Nanoseconds are the measured unit. The microsecond fields are kept for
    // existing consumers and are rounded *up* from the nanosecond value, so a
    // sub-microsecond callback still reports 1us there and never understates.
    uint64_t maxCallbackNs = 0;
    uint64_t p50CallbackNs = 0;
    uint64_t p95CallbackNs = 0;
    uint64_t p99CallbackNs = 0;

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
    // Durations are bucketed in nanoseconds. Below kSubBucketCount * 2 every
    // nanosecond is its own bucket; above that each octave is split into
    // kSubBucketCount linear sub-buckets, bounding the relative error at
    // 1/kSubBucketCount (12.5%). Microsecond power-of-two buckets could not
    // distinguish any two sub-microsecond callbacks at all, which made the
    // autotuner's p99 headroom criterion constant across every candidate.
    static constexpr std::size_t kSubBucketBits = 3;
    static constexpr uint64_t kSubBucketCount = UINT64_C(1) << kSubBucketBits;
    static constexpr std::size_t kLatencyBucketCount = 256;
    // Inclusive upper bound of the saturating final bucket: 2^34 - 1 ns ~ 17s.
    static constexpr uint64_t kMaxLatencyBucketNs = (UINT64_C(1) << 34) - 1;

    DirettaDiagnostics() noexcept;

    // The callback path performs only fixed local arithmetic and atomic
    // operations: no allocation, sorting, or locking. Bucket selection is
    // branch-light and O(1) via a leading-zero count.
    void recordStreamCallbackNs(uint64_t durationNs) noexcept;

    // Exposed for tests so bucket boundaries can be asserted directly.
    static std::size_t bucketFor(uint64_t durationNs) noexcept;
    static uint64_t bucketUpperBound(std::size_t bucket) noexcept;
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
    std::atomic<uint64_t> maxCallbackNs_{0};

    std::atomic<uint64_t> latencyUs_{0};
    std::atomic<uint32_t> bufferLevelPermille_{0};
    std::atomic<bool> online_{false};
    std::array<std::atomic<uint64_t>, kLatencyBucketCount> latencyHistogram_{};
};
