#include "DirettaSync.h"
#include "LogLevel.h"

#include <cstdlib>
#include <iostream>

LogRing* g_logRing = nullptr;
bool g_verbose = false;
int g_rtPriority = 50;
LogLevel g_logLevel = LogLevel::ERROR;

namespace {

int failures = 0;

void expect(bool condition, const char* message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        ++failures;
    }
}

class TestDirettaSync final : public DirettaSync {
public:
    bool invokeGetNewStream(diretta_stream& stream) {
        return getNewStream(stream);
    }
};

void testEarlyCallbackAndLifecyclePersistence() {
    TestDirettaSync sync;
    sync.diagnosticsTestConfigurePcm(64, 8);
    sync.diagnosticsTestSetPrefillComplete(false);
    sync.diagnosticsTestSetOnline(false, 0);

    diretta_stream stream{};
    expect(sync.invokeGetNewStream(stream), "early getNewStream path returns silence");

    const DiagnosticCounters before = sync.diagnosticCounters();
    expect(before.streamCallbacks == 1,
           "RAII guard records an early getNewStream invocation");
    expect(before.sequence == 1, "early callback advances diagnostics sequence once");

    expect(!sync.open(AudioFormat{}), "disabled sync rejects open without SDK work");
    sync.close();
    sync.dumpStats();
    sync.disable();

    const DiagnosticCounters after = sync.diagnosticCounters();
    expect(after.sequence == before.sequence,
           "open/close/dumpStats/disable do not reset diagnostics sequence");
    expect(after.streamCallbacks == before.streamCallbacks,
           "lifecycle/stat operations do not reset callback counters");
}

void testRuntimeSnapshotDoesNotAdvanceSequence() {
    TestDirettaSync sync;
    sync.diagnosticsTestConfigurePcm(128, 16);
    sync.diagnosticsTestSetEnabled(true);
    sync.diagnosticsTestSetOnline(true, 4321);
    sync.diagnosticsTestFillBuffer(32);

    const DiagnosticCounters first = sync.diagnosticCounters();
    const DiagnosticCounters second = sync.diagnosticCounters();

    expect(first.sequence == 0, "runtime-only fixture starts without mutations");
    expect(second.sequence == first.sequence,
           "runtime composition does not advance sequence on IPC-style reads");
    expect(second.latencyUs == 4321, "runtime snapshot reads fresh latency");
    expect(second.bufferLevelPermille == 250,
           "runtime snapshot composes the current buffer level in permille");
    expect(second.online, "runtime snapshot reads current online state");
}

void testPartialPushRecordsAcceptedBytesOnce() {
    TestDirettaSync sync;
    sync.diagnosticsTestConfigurePcm(16, 8);
    sync.diagnosticsTestSetOnline(true, 0);

    const uint8_t audio[16] = {};
    const size_t written = sync.sendAudio(audio, 4);
    expect(written == 15, "partial PCM push reports the accepted input bytes");

    const DiagnosticCounters first = sync.diagnosticCounters();
    expect(first.pushes == 1, "one successful sendAudio call records one push");
    expect(first.bytesSent == 15, "bytesSent records the actual accepted bytes");

    expect(sync.sendAudio(audio, 4) == 0, "full ring rejects the next push");
    const DiagnosticCounters second = sync.diagnosticCounters();
    expect(second.pushes == first.pushes,
           "unsuccessful sendAudio does not add a second push");
    expect(second.bytesSent == first.bytesSent,
           "unsuccessful sendAudio does not add bytes");
}

void testUnderrunAndRebufferTransitions() {
    TestDirettaSync sync;
    sync.diagnosticsTestConfigurePcm(64, 16);
    sync.diagnosticsTestSetOnline(false, 0);

    diretta_stream stream{};
    expect(sync.invokeGetNewStream(stream), "first empty buffer callback returns silence");
    expect(sync.invokeGetNewStream(stream), "continued rebuffer callback returns silence");

    sync.diagnosticsTestFillBuffer(16);
    expect(sync.invokeGetNewStream(stream), "buffer recovery callback resumes output");
    expect(sync.invokeGetNewStream(stream), "new empty buffer callback returns silence");

    const DiagnosticCounters snapshot = sync.diagnosticCounters();
    expect(snapshot.streamCallbacks == 4, "all rebuffer callbacks are counted");
    expect(snapshot.underruns == 3,
           "each insufficient-buffer callback increments monotonic underruns");
    expect(snapshot.rebufferEntries == 2,
           "rebuffer entries count only false-to-true transitions");

    sync.stopPlayback(true);
    const DiagnosticCounters afterSessionReset = sync.diagnosticCounters();
    expect(afterSessionReset.underruns == snapshot.underruns,
           "resettable session underrun logging does not reset diagnostics");
}

}  // namespace

int main() {
    testEarlyCallbackAndLifecyclePersistence();
    testRuntimeSnapshotDoesNotAdvanceSequence();
    testPartialPushRecordsAcceptedBytesOnce();
    testUnderrunAndRebufferTransitions();

    if (failures != 0) {
        std::cerr << failures << " test assertion(s) failed\n";
        return EXIT_FAILURE;
    }
    std::cout << "DirettaSync diagnostics tests passed\n";
    return EXIT_SUCCESS;
}
