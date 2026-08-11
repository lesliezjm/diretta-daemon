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

void expectSingleDurationBucket(uint64_t durationUs, uint64_t expectedBucketUs) {
    DirettaDiagnostics diagnostics;
    diagnostics.recordStreamCallback(durationUs);

    const DiagnosticCounters snapshot = diagnostics.snapshot();
    expect(snapshot.sequence == 1, "one callback advances sequence once");
    expect(snapshot.streamCallbacks == 1, "one callback increments streamCallbacks");
    expect(snapshot.maxCallbackUs == durationUs, "one callback establishes maxCallbackUs");
    expect(snapshot.p50CallbackUs == expectedBucketUs,
           "p50 reports the inclusive bucket bound");
    expect(snapshot.p95CallbackUs == expectedBucketUs,
           "p95 reports the inclusive bucket bound");
    expect(snapshot.p99CallbackUs == expectedBucketUs,
           "p99 reports the inclusive bucket bound");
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
    expect(snapshot.maxCallbackUs == 0, "empty diagnostics has no maximum callback time");
    expect(snapshot.p50CallbackUs == 0 && snapshot.p95CallbackUs == 0 &&
               snapshot.p99CallbackUs == 0,
           "empty histogram reports zero percentiles");
    expect(snapshot.latencyUs == 0, "empty diagnostics has zero runtime latency");
    expect(snapshot.bufferLevelPermille == 0, "empty diagnostics has zero buffer level");
    expect(!snapshot.online, "empty diagnostics is offline");
}

void testExactBucketBoundaries() {
    expectSingleDurationBucket(0, 1);
    expectSingleDurationBucket(1, 1);
    expectSingleDurationBucket(2, 2);
    expectSingleDurationBucket(3, 4);
    expectSingleDurationBucket(4, 4);
    expectSingleDurationBucket(5, 8);
    expectSingleDurationBucket(8, 8);
    expectSingleDurationBucket(9, 16);
    expectSingleDurationBucket(1ULL << 31, 1ULL << 31);
    expectSingleDurationBucket((1ULL << 31) + 1, 1ULL << 31);
}

void testNearestRankPercentiles() {
    DirettaDiagnostics diagnostics;
    for (uint64_t exponent = 0; exponent < 20; ++exponent) {
        diagnostics.recordStreamCallback(1ULL << exponent);
    }

    const DiagnosticCounters snapshot = diagnostics.snapshot();
    expect(snapshot.streamCallbacks == 20, "percentile sample count is retained");
    expect(snapshot.p50CallbackUs == (1ULL << 9), "p50 uses ceil(50 percent of N)");
    expect(snapshot.p95CallbackUs == (1ULL << 18), "p95 uses ceil(95 percent of N)");
    expect(snapshot.p99CallbackUs == (1ULL << 19), "p99 uses ceil(99 percent of N)");

    DirettaDiagnostics smallSample;
    smallSample.recordStreamCallback(1);
    smallSample.recordStreamCallback(2);
    smallSample.recordStreamCallback(4);
    const DiagnosticCounters smallSnapshot = smallSample.snapshot();
    expect(smallSnapshot.p50CallbackUs == 2, "p50 rank is at least one and rounds upward");
    expect(smallSnapshot.p95CallbackUs == 4, "p95 rank rounds upward for a small sample");
    expect(smallSnapshot.p99CallbackUs == 4, "p99 rank rounds upward for a small sample");
}

void testFinalBucketSaturationPreservesMaximum() {
    DirettaDiagnostics diagnostics;
    diagnostics.recordStreamCallback(1ULL << 31);
    diagnostics.recordStreamCallback((1ULL << 31) + 1);
    diagnostics.recordStreamCallback(std::numeric_limits<uint64_t>::max());

    const DiagnosticCounters snapshot = diagnostics.snapshot();
    expect(snapshot.p50CallbackUs == (1ULL << 31),
           "values above 2^31 saturate the final histogram bucket");
    expect(snapshot.p95CallbackUs == (1ULL << 31),
           "p95 remains in the saturated final histogram bucket");
    expect(snapshot.p99CallbackUs == (1ULL << 31),
           "p99 remains in the saturated final histogram bucket");
    expect(snapshot.maxCallbackUs == std::numeric_limits<uint64_t>::max(),
           "maxCallbackUs preserves the exact unsaturated duration");
}

void testCountersRuntimeAndMonotonicity() {
    DirettaDiagnostics diagnostics;
    const DiagnosticCounters initial = diagnostics.snapshot();

    diagnostics.recordStreamCallback(100);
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
    expect(first.maxCallbackUs == 100, "maximum callback time is retained");
    expect(first.latencyUs == 456, "runtime latency is updated");
    expect(first.bufferLevelPermille == 1000, "buffer level is clamped to one thousand permille");
    expect(first.online, "runtime online state is updated");

    diagnostics.recordStreamCallback(25);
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
    expect(second.maxCallbackUs == first.maxCallbackUs, "maximum callback time does not decrease");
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
                current.maxCallbackUs < previous.maxCallbackUs) {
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
            finalSnapshot.maxCallbackUs < previous.maxCallbackUs) {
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
                diagnostics.recordStreamCallback(iteration + worker + 1);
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
    expect(snapshot.maxCallbackUs == iterations + workerCount - 1,
           "concurrent maximum callback time is exact");
    expect(snapshot.bufferLevelPermille <= 1000,
           "concurrent runtime buffer level remains clamped");
}

}  // namespace

int main() {
    testEmptySnapshot();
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
