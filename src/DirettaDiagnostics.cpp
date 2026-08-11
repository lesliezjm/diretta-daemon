#include "DirettaDiagnostics.h"

namespace {

// Rounds up so the microsecond view of a nanosecond measurement is always a
// conservative upper bound. Computed without adding 999 first, which would
// overflow for a maximum near UINT64_MAX.
uint64_t microsecondsCeil(uint64_t nanoseconds) noexcept {
    return nanoseconds / 1000 + (nanoseconds % 1000 != 0 ? 1 : 0);
}

}  // namespace

DirettaDiagnostics::DirettaDiagnostics() noexcept {
    for (std::atomic<uint64_t>& bucket : latencyHistogram_) {
        bucket.store(0, std::memory_order_relaxed);
    }
}

void DirettaDiagnostics::recordStreamCallbackNs(uint64_t durationNs) noexcept {
    streamCallbacks_.fetch_add(1, std::memory_order_relaxed);
    latencyHistogram_[bucketFor(durationNs)].fetch_add(1, std::memory_order_relaxed);

    // The common case is a callback no slower than one already seen, so the
    // load is read once and the compare-exchange is entered only when this
    // sample actually raises the maximum.
    uint64_t currentMaximum = maxCallbackNs_.load(std::memory_order_relaxed);
    while (currentMaximum < durationNs &&
           !maxCallbackNs_.compare_exchange_weak(
               currentMaximum, durationNs, std::memory_order_relaxed,
               std::memory_order_relaxed)) {
    }

    advanceSequence();
}

void DirettaDiagnostics::recordPush(uint64_t bytes) noexcept {
    pushes_.fetch_add(1, std::memory_order_relaxed);
    bytesSent_.fetch_add(bytes, std::memory_order_relaxed);
    advanceSequence();
}

void DirettaDiagnostics::recordUnderrun() noexcept {
    underruns_.fetch_add(1, std::memory_order_relaxed);
    advanceSequence();
}

void DirettaDiagnostics::recordRebufferEntry() noexcept {
    rebufferEntries_.fetch_add(1, std::memory_order_relaxed);
    advanceSequence();
}

void DirettaDiagnostics::recordReconnect() noexcept {
    reconnects_.fetch_add(1, std::memory_order_relaxed);
    advanceSequence();
}

void DirettaDiagnostics::recordSdkError() noexcept {
    sdkErrors_.fetch_add(1, std::memory_order_relaxed);
    advanceSequence();
}

void DirettaDiagnostics::setRuntime(uint64_t latencyUs,
                                    uint32_t bufferLevelPermille,
                                    bool online) noexcept {
    if (bufferLevelPermille > 1000) {
        bufferLevelPermille = 1000;
    }

    latencyUs_.store(latencyUs, std::memory_order_relaxed);
    bufferLevelPermille_.store(bufferLevelPermille, std::memory_order_relaxed);
    online_.store(online, std::memory_order_relaxed);
    advanceSequence();
}

DiagnosticCounters DirettaDiagnostics::snapshot() const noexcept {
    DiagnosticCounters result;
    result.streamCallbacks = streamCallbacks_.load(std::memory_order_relaxed);
    result.pushes = pushes_.load(std::memory_order_relaxed);
    result.underruns = underruns_.load(std::memory_order_relaxed);
    result.rebufferEntries = rebufferEntries_.load(std::memory_order_relaxed);
    result.reconnects = reconnects_.load(std::memory_order_relaxed);
    result.sdkErrors = sdkErrors_.load(std::memory_order_relaxed);
    result.bytesSent = bytesSent_.load(std::memory_order_relaxed);
    result.maxCallbackNs = maxCallbackNs_.load(std::memory_order_relaxed);
    result.maxCallbackUs = microsecondsCeil(result.maxCallbackNs);
    result.latencyUs = latencyUs_.load(std::memory_order_relaxed);
    result.bufferLevelPermille = bufferLevelPermille_.load(std::memory_order_relaxed);
    result.online = online_.load(std::memory_order_relaxed);

    std::array<uint64_t, kLatencyBucketCount> buckets{};
    uint64_t sampleCount = 0;
    for (std::size_t bucket = 0; bucket < kLatencyBucketCount; ++bucket) {
        buckets[bucket] = latencyHistogram_[bucket].load(std::memory_order_relaxed);
        sampleCount += buckets[bucket];
    }

    result.p50CallbackNs = percentile(buckets, sampleCount, 50);
    result.p95CallbackNs = percentile(buckets, sampleCount, 95);
    result.p99CallbackNs = percentile(buckets, sampleCount, 99);
    result.p50CallbackUs = microsecondsCeil(result.p50CallbackNs);
    result.p95CallbackUs = microsecondsCeil(result.p95CallbackNs);
    result.p99CallbackUs = microsecondsCeil(result.p99CallbackNs);
    result.sequence = sequence_.load(std::memory_order_acquire);
    return result;
}

std::size_t DirettaDiagnostics::bucketFor(uint64_t durationNs) noexcept {
    // Linear region: every nanosecond below the second octave is exact, which
    // also keeps the leading-zero count below well-defined (it is never 0).
    if (durationNs < kSubBucketCount * 2) {
        return static_cast<std::size_t>(durationNs);
    }

    // floor(log2(durationNs)); >= 4 here, so the shift below cannot underflow.
    const auto exponent =
        static_cast<std::size_t>(63 - __builtin_clzll(durationNs));
    const std::size_t bucket =
        ((exponent - kSubBucketBits + 1) << kSubBucketBits) +
        static_cast<std::size_t>((durationNs >> (exponent - kSubBucketBits)) &
                                 (kSubBucketCount - 1));
    return bucket < kLatencyBucketCount ? bucket : kLatencyBucketCount - 1;
}

uint64_t DirettaDiagnostics::bucketUpperBound(std::size_t bucket) noexcept {
    if (bucket >= kLatencyBucketCount - 1) {
        return kMaxLatencyBucketNs;
    }
    if (bucket < kSubBucketCount * 2) {
        return bucket;
    }
    const std::size_t shift = (bucket >> kSubBucketBits) - 1;
    const uint64_t sub = bucket & (kSubBucketCount - 1);
    return ((kSubBucketCount + sub + 1) << shift) - 1;
}

uint64_t DirettaDiagnostics::nearestRank(uint64_t sampleCount,
                                         uint64_t percentile) noexcept {
    if (sampleCount == 0) {
        return 0;
    }

    // Compute ceil(percentile * sampleCount / 100) without overflowing the
    // 64-bit sample count for the largest supported counter value.
    const uint64_t quotient = sampleCount / 100;
    const uint64_t remainder = sampleCount % 100;
    const uint64_t remainderProduct = remainder * percentile;
    const uint64_t floorProduct = quotient * percentile + remainderProduct / 100;
    return floorProduct + (remainderProduct % 100 != 0 ? 1 : 0);
}

uint64_t DirettaDiagnostics::percentile(
    const std::array<uint64_t, kLatencyBucketCount>& buckets,
    uint64_t sampleCount, uint64_t percentileValue) noexcept {
    const uint64_t rank = nearestRank(sampleCount, percentileValue);
    if (rank == 0) {
        return 0;
    }

    uint64_t cumulative = 0;
    for (std::size_t bucket = 0; bucket < kLatencyBucketCount; ++bucket) {
        cumulative += buckets[bucket];
        if (cumulative >= rank) {
            return bucketUpperBound(bucket);
        }
    }

    return kMaxLatencyBucketNs;
}

void DirettaDiagnostics::advanceSequence() noexcept {
    sequence_.fetch_add(1, std::memory_order_release);
}
