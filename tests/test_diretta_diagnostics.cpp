#include "DirettaDiagnostics.h"

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <thread>
#include <type_traits>
#include <vector>

namespace {

static_assert(std::atomic<uint64_t>::is_always_lock_free,
              "test build requires lock-free atomic<uint64_t>");
static_assert(std::atomic<uint32_t>::is_always_lock_free,
              "test build requires lock-free atomic<uint32_t>");
static_assert(std::atomic<bool>::is_always_lock_free,
              "test build requires lock-free atomic<bool>");
static_assert(std::is_same<decltype(DiagnosticCounters::bufferLevelPermille), uint32_t>::value,
              "bufferLevelPermille is a uint32_t public field");

int failures = 0;

void expect(bool condition, const char* message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        ++failures;
    }
}

void expectSingleDurationBucket(uint64_t durationNs, uint64_t expectedBucketNs) {
    DirettaDiagnostics diagnostics;
    diagnostics.recordStreamCallbackNs(durationNs);

    const DiagnosticCounters snapshot = diagnostics.snapshot();
    expect(snapshot.sequence == 1, "one callback advances sequence once");
    expect(snapshot.streamCallbacks == 1, "one callback increments streamCallbacks");
    expect(snapshot.maxCallbackNs == durationNs, "one callback establishes maxCallbackNs");
    expect(snapshot.p50CallbackNs == expectedBucketNs,
           "p50 reports the inclusive bucket bound");
    expect(snapshot.p95CallbackNs == expectedBucketNs,
           "p95 reports the inclusive bucket bound");
    expect(snapshot.p99CallbackNs == expectedBucketNs,
           "p99 reports the inclusive bucket bound");
}

// The regression this whole change exists for: every candidate the autotuner
// probed on real hardware reported p95 == p99 == 1us, because a sub-microsecond
// callback was truncated to zero before it ever reached the histogram and the
// bottom bucket then reported its 1us upper bound. Distinct sub-microsecond
// durations must land in distinct buckets and stay distinguishable.
void testSubMicrosecondResolution() {
    expect(DirettaDiagnostics::bucketFor(200) != DirettaDiagnostics::bucketFor(400),
           "200ns and 400ns are not the same bucket");
    expect(DirettaDiagnostics::bucketFor(400) != DirettaDiagnostics::bucketFor(900),
           "400ns and 900ns are not the same bucket");

    DirettaDiagnostics fast;
    DirettaDiagnostics slow;
    for (int sample = 0; sample < 1000; ++sample) {
        fast.recordStreamCallbackNs(200);
        slow.recordStreamCallbackNs(800);
    }
    const DiagnosticCounters fastSnapshot = fast.snapshot();
    const DiagnosticCounters slowSnapshot = slow.snapshot();
    expect(fastSnapshot.p99CallbackNs < slowSnapshot.p99CallbackNs,
           "a 200ns callback load scores below an 800ns one");
    expect(fastSnapshot.p99CallbackNs >= 200 && fastSnapshot.p99CallbackNs < 260,
           "200ns p99 stays within one sub-bucket of the true value");
    expect(slowSnapshot.p99CallbackNs >= 800 && slowSnapshot.p99CallbackNs < 1000,
           "800ns p99 stays within one sub-bucket of the true value");

    // Existing microsecond consumers must keep seeing a conservative,
    // never-understated upper bound, so the wire stays compatible.
    expect(fastSnapshot.p99CallbackUs == 1, "sub-microsecond still rounds up to 1us");
    expect(slowSnapshot.p99CallbackUs == 1, "sub-microsecond still rounds up to 1us");
}

void testMicrosecondFieldsRoundUp() {
    DirettaDiagnostics diagnostics;
    diagnostics.recordStreamCallbackNs(2500);
    const DiagnosticCounters snapshot = diagnostics.snapshot();
    expect(snapshot.p99CallbackUs == 3, "2500ns reports as 3us, never truncated to 2us");
    expect(snapshot.maxCallbackUs == 3, "maxCallbackUs rounds the nanosecond maximum up");
    expect(snapshot.maxCallbackNs == 2500, "maxCallbackNs keeps the exact duration");
}

void testEmptySnapshot() {
    DirettaDiagnostics diagnostics;
    const DiagnosticCounters snapshot = diagnostics.snapshot();

    expect(snapshot.sequence == 0, "empty diagnostics starts at sequence zero");
    expect(snapshot.streamCallbacks == 0, "empty diagnostics has no callbacks");
    expect(snapshot.pushes == 0, "empty diagnostics has no pushes");
    expect(snapshot.underruns == 0, "empty diagnostics has no underruns");
    expect(snapshot.rebufferEntries == 0, "empty diagnostics has no rebuffer entries");
    expect(snapshot.reconnects == 0, "empty diagnostics has no reconnects");
    expect(snapshot.sdkErrors == 0, "empty diagnostics has no SDK errors");
    expect(snapshot.bytesSent == 0, "empty diagnostics has no bytes sent");
    expect(snapshot.maxCallbackUs == 0 && snapshot.maxCallbackNs == 0,
           "empty diagnostics has no maximum callback time");
    expect(snapshot.p50CallbackUs == 0 && snapshot.p95CallbackUs == 0 &&
               snapshot.p99CallbackUs == 0 && snapshot.p99CallbackNs == 0,
           "empty histogram reports zero percentiles");
    expect(snapshot.latencyUs == 0, "empty diagnostics has zero runtime latency");
    expect(snapshot.bufferLevelPermille == 0, "empty diagnostics has zero buffer level");
    expect(!snapshot.online, "empty diagnostics is offline");
}

void testExactBucketBoundaries() {
    // Below the first octave every nanosecond is its own exact bucket.
    expectSingleDurationBucket(0, 0);
    expectSingleDurationBucket(1, 1);
    expectSingleDurationBucket(2, 2);
    expectSingleDurationBucket(15, 15);
    // From there each octave is split into eight sub-buckets, so the reported
    // value is the inclusive upper bound of a band at most 12.5 percent wide.
    expectSingleDurationBucket(16, 17);
    expectSingleDurationBucket(17, 17);
    expectSingleDurationBucket(18, 19);
    expectSingleDurationBucket(32, 35);
    expectSingleDurationBucket(1ULL << 34, DirettaDiagnostics::kMaxLatencyBucketNs);
}

void testNearestRankPercentiles() {
    DirettaDiagnostics diagnostics;
    for (uint64_t exponent = 4; exponent < 24; ++exponent) {
        diagnostics.recordStreamCallbackNs(1ULL << exponent);
    }

    const auto boundFor = [](uint64_t ns) {
        return DirettaDiagnostics::bucketUpperBound(DirettaDiagnostics::bucketFor(ns));
    };
    const DiagnosticCounters snapshot = diagnostics.snapshot();
    expect(snapshot.streamCallbacks == 20, "percentile sample count is retained");
    expect(snapshot.p50CallbackNs == boundFor(1ULL << 13), "p50 uses ceil(50 percent of N)");
    expect(snapshot.p95CallbackNs == boundFor(1ULL << 22), "p95 uses ceil(95 percent of N)");
    expect(snapshot.p99CallbackNs == boundFor(1ULL << 23), "p99 uses ceil(99 percent of N)");

    DirettaDiagnostics smallSample;
    smallSample.recordStreamCallbackNs(1);
    smallSample.recordStreamCallbackNs(2);
    smallSample.recordStreamCallbackNs(4);
    const DiagnosticCounters smallSnapshot = smallSample.snapshot();
    expect(smallSnapshot.p50CallbackNs == 2, "p50 rank is at least one and rounds upward");
    expect(smallSnapshot.p95CallbackNs == 4, "p95 rank rounds upward for a small sample");
    expect(smallSnapshot.p99CallbackNs == 4, "p99 rank rounds upward for a small sample");
}

void testFinalBucketSaturationPreservesMaximum() {
    DirettaDiagnostics diagnostics;
    diagnostics.recordStreamCallbackNs(1ULL << 34);
    diagnostics.recordStreamCallbackNs((1ULL << 34) + 1);
    diagnostics.recordStreamCallbackNs(std::numeric_limits<uint64_t>::max());

    const DiagnosticCounters snapshot = diagnostics.snapshot();
    expect(snapshot.p50CallbackNs == DirettaDiagnostics::kMaxLatencyBucketNs,
           "values above the final bound saturate the final histogram bucket");
    expect(snapshot.p95CallbackNs == DirettaDiagnostics::kMaxLatencyBucketNs,
           "p95 remains in the saturated final histogram bucket");
    expect(snapshot.p99CallbackNs == DirettaDiagnostics::kMaxLatencyBucketNs,
           "p99 remains in the saturated final histogram bucket");
    expect(snapshot.maxCallbackNs == std::numeric_limits<uint64_t>::max(),
           "maxCallbackNs preserves the exact unsaturated duration");
    expect(snapshot.maxCallbackUs ==
               std::numeric_limits<uint64_t>::max() / 1000 + 1,
           "the microsecond maximum rounds up without overflowing");
}

void testCountersRuntimeAndMonotonicity() {
    DirettaDiagnostics diagnostics;
    const DiagnosticCounters initial = diagnostics.snapshot();

    diagnostics.recordStreamCallbackNs(100);
    diagnostics.recordPush(512);
    diagnostics.recordUnderrun();
    diagnostics.recordRebufferEntry();
    diagnostics.recordReconnect();
    diagnostics.recordSdkError();
    diagnostics.setRuntime(456, 1200, true);

    const DiagnosticCounters first = diagnostics.snapshot();
    expect(first.sequence == initial.sequence + 7, "each mutation advances sequence once");
    expect(first.streamCallbacks == 1, "callback counter is retained");
    expect(first.pushes == 1, "push counter is retained");
    expect(first.underruns == 1, "underrun counter is retained");
    expect(first.rebufferEntries == 1, "rebuffer counter is retained");
    expect(first.reconnects == 1, "reconnect counter is retained");
    expect(first.sdkErrors == 1, "SDK error counter is retained");
    expect(first.bytesSent == 512, "recordPush accumulates bytesSent exactly once");
    expect(first.maxCallbackNs == 100, "maximum callback time is retained");
    expect(first.maxCallbackUs == 1, "a 100ns maximum rounds up to 1us");
    expect(first.latencyUs == 456, "runtime latency is updated");
    expect(first.bufferLevelPermille == 1000, "buffer level is clamped to one thousand permille");
    expect(first.online, "runtime online state is updated");

    diagnostics.recordStreamCallbackNs(25);
    diagnostics.setRuntime(10, 700, false);
    const DiagnosticCounters second = diagnostics.snapshot();
    expect(second.sequence == first.sequence + 2, "later mutations continue sequence monotonically");
    expect(second.streamCallbacks >= first.streamCallbacks, "streamCallbacks never decrease");
    expect(second.pushes >= first.pushes, "pushes never decrease");
    expect(second.underruns >= first.underruns, "underruns never decrease");
    expect(second.rebufferEntries >= first.rebufferEntries, "rebuffer entries never decrease");
    expect(second.reconnects >= first.reconnects, "reconnects never decrease");
    expect(second.sdkErrors >= first.sdkErrors, "SDK errors never decrease");
    expect(second.bytesSent >= first.bytesSent, "bytesSent never decreases");
    expect(second.maxCallbackNs == first.maxCallbackNs, "maximum callback time does not decrease");
    expect(second.latencyUs == 10, "latest runtime latency is replaceable");
    expect(second.bufferLevelPermille == 700, "runtime buffer level is replaceable");
    expect(!second.online, "runtime online state is replaceable");
}

void testConcurrentSnapshotsAndMutations() {
    constexpr uint64_t workerCount = 4;
    constexpr uint64_t iterations = 10000;

    DirettaDiagnostics diagnostics;
    std::atomic<bool> start{false};
    std::atomic<bool> done{false};
    std::atomic<bool> monotonic{true};

    std::thread reader([&]() {
        while (!start.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }

        DiagnosticCounters previous = diagnostics.snapshot();
        while (!done.load(std::memory_order_acquire)) {
            const DiagnosticCounters current = diagnostics.snapshot();
            if (current.sequence < previous.sequence ||
                current.streamCallbacks < previous.streamCallbacks ||
                current.pushes < previous.pushes ||
                current.underruns < previous.underruns ||
                current.rebufferEntries < previous.rebufferEntries ||
                current.reconnects < previous.reconnects ||
                current.sdkErrors < previous.sdkErrors ||
                current.bytesSent < previous.bytesSent ||
                current.maxCallbackNs < previous.maxCallbackNs) {
                monotonic.store(false, std::memory_order_relaxed);
            }
            previous = current;
        }
        const DiagnosticCounters finalSnapshot = diagnostics.snapshot();
        if (finalSnapshot.sequence < previous.sequence ||
            finalSnapshot.streamCallbacks < previous.streamCallbacks ||
            finalSnapshot.pushes < previous.pushes ||
            finalSnapshot.underruns < previous.underruns ||
            finalSnapshot.rebufferEntries < previous.rebufferEntries ||
            finalSnapshot.reconnects < previous.reconnects ||
            finalSnapshot.sdkErrors < previous.sdkErrors ||
            finalSnapshot.bytesSent < previous.bytesSent ||
            finalSnapshot.maxCallbackNs < previous.maxCallbackNs) {
            monotonic.store(false, std::memory_order_relaxed);
        }
    });

    std::vector<std::thread> workers;
    workers.reserve(workerCount);
    for (uint64_t worker = 0; worker < workerCount; ++worker) {
        workers.emplace_back([&, worker]() {
            while (!start.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }

            for (uint64_t iteration = 0; iteration < iterations; ++iteration) {
                diagnostics.recordStreamCallbackNs(iteration + worker + 1);
                diagnostics.recordPush(64);
                if (iteration % 5 == 0) diagnostics.recordUnderrun();
                if (iteration % 7 == 0) diagnostics.recordRebufferEntry();
                if (iteration % 11 == 0) diagnostics.recordReconnect();
                if (iteration % 13 == 0) diagnostics.recordSdkError();
                if (iteration % 17 == 0) {
                    diagnostics.setRuntime(iteration, iteration % 1201, (iteration % 2) == 0);
                }
            }
        });
    }

    start.store(true, std::memory_order_release);
    for (std::thread& worker : workers) worker.join();
    done.store(true, std::memory_order_release);
    reader.join();

    const DiagnosticCounters snapshot = diagnostics.snapshot();
    const uint64_t expectedCallbacks = workerCount * iterations;
    const uint64_t expectedUnderruns = workerCount * ((iterations + 4) / 5);
    const uint64_t expectedRebuffers = workerCount * ((iterations + 6) / 7);
    const uint64_t expectedReconnects = workerCount * ((iterations + 10) / 11);
    const uint64_t expectedSdkErrors = workerCount * ((iterations + 12) / 13);
    const uint64_t expectedRuntimeUpdates = workerCount * ((iterations + 16) / 17);
    const uint64_t expectedSequence = expectedCallbacks + expectedCallbacks +
        expectedUnderruns + expectedRebuffers + expectedReconnects +
        expectedSdkErrors + expectedRuntimeUpdates;

    expect(monotonic.load(std::memory_order_relaxed),
           "concurrent snapshots observe monotonic counters");
    expect(snapshot.sequence == expectedSequence, "concurrent sequence counts every mutation");
    expect(snapshot.streamCallbacks == expectedCallbacks,
           "concurrent stream callback count is exact");
    expect(snapshot.pushes == expectedCallbacks, "concurrent push count is exact");
    expect(snapshot.underruns == expectedUnderruns, "concurrent underrun count is exact");
    expect(snapshot.rebufferEntries == expectedRebuffers,
           "concurrent rebuffer count is exact");
    expect(snapshot.reconnects == expectedReconnects, "concurrent reconnect count is exact");
    expect(snapshot.sdkErrors == expectedSdkErrors, "concurrent SDK error count is exact");
    expect(snapshot.bytesSent == expectedCallbacks * 64,
           "concurrent bytes sent count is exact");
    expect(snapshot.maxCallbackNs == iterations + workerCount - 1,
           "concurrent maximum callback time is exact");
    expect(snapshot.bufferLevelPermille <= 1000,
           "concurrent runtime buffer level remains clamped");
}

}  // namespace

int main() {
    testEmptySnapshot();
    testSubMicrosecondResolution();
    testMicrosecondFieldsRoundUp();
    testExactBucketBoundaries();
    testNearestRankPercentiles();
    testFinalBucketSaturationPreservesMaximum();
    testCountersRuntimeAndMonotonicity();
    testConcurrentSnapshotsAndMutations();

    if (failures != 0) {
        std::cerr << failures << " test assertion(s) failed\n";
        return EXIT_FAILURE;
    }
    std::cout << "Diretta diagnostics tests passed\n";
    return EXIT_SUCCESS;
}
