#include "DirettaDiagnosticSession.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <mutex>
#include <thread>
#include <vector>

namespace {

void expect(bool condition, const char* message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        std::exit(1);
    }
}

void testRatePlannerHasNoCumulativeDrift() {
    DiagnosticRatePlanner pcm(44100, 100);
    uint64_t frames = 0;
    for (int i = 0; i < 100; ++i) frames += pcm.next();
    expect(frames == 44100, "44100 Hz planner emits exactly one second of frames");

    DiagnosticRatePlanner dsd(2822400, 100);
    uint64_t samples = 0;
    for (int i = 0; i < 100; ++i) samples += dsd.next();
    expect(samples == 2822400, "DSD planner emits exactly one second of one-bit samples");
}

void testSilencePatternsAndExactBufferSizing() {
    DiagnosticFormat pcm{"pcm", 192000, 24, 2};
    const auto pcmData = buildDiagnosticSilence(pcm, 1920);
    expect(pcmData.size() == 1920U * 2U * 4U,
           "24-bit PCM uses the daemon's 32-bit input container");
    expect(std::all_of(pcmData.begin(), pcmData.end(), [](uint8_t value) { return value == 0; }),
           "PCM diagnostic data is zero silence");

    DiagnosticFormat dsd{"dsd", 2822400, 1, 2};
    const auto dsdData = buildDiagnosticSilence(dsd, 28224);
    expect(dsdData.size() == 28224U * 2U / 8U,
           "DSD diagnostic bytes match one-bit sample rate and channels");
    expect(std::all_of(dsdData.begin(), dsdData.end(), [](uint8_t value) { return value == 0x69; }),
           "DSD diagnostic data uses the established 0x69 silence pattern");
}

void testSessionMutualExclusionAndIdempotentStop() {
    std::atomic<bool> playback{true};
    std::atomic<int> opens{0};
    std::atomic<int> stops{0};
    std::atomic<int> sends{0};
    std::mutex dataMutex;
    std::vector<uint8_t> firstBuffer;
    size_t firstSamples = 0;

    DirettaDiagnosticSession session({
        [&]() { return playback.load(); },
        [&](const DiagnosticFormat&) { ++opens; return true; },
        [&](const uint8_t* data, size_t size, size_t samples) {
            if (sends.fetch_add(1) == 0) {
                std::lock_guard<std::mutex> lock(dataMutex);
                firstBuffer.assign(data, data + size);
                firstSamples = samples;
            }
            return size;
        },
        [&]() { ++stops; }
    });

    const DiagnosticFormat request{"pcm", 44100, 16, 2};
    auto rejected = session.start(request);
    expect(!rejected.ok && rejected.errorCode == "playback_active",
           "diagnostic start rejects normal playback");
    expect(opens == 0, "rejected start does not open the transport");

    playback = false;
    auto started = session.start(request);
    expect(started.ok, "diagnostic session starts while playback is stopped");
    expect(session.active(), "session reports active after start");
    auto duplicate = session.start(request);
    expect(!duplicate.ok && duplicate.errorCode == "diagnostic_active",
           "only one diagnostic session can run");

    for (int i = 0; i < 200 && sends.load() == 0; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    expect(sends.load() > 0, "producer sends a silence chunk");
    {
        std::lock_guard<std::mutex> lock(dataMutex);
        expect(firstSamples == 441, "first 44.1 kHz chunk contains 10 ms of frames");
        expect(firstBuffer.size() == 441U * 2U * 2U, "PCM chunk has exact byte count");
    }

    session.stop();
    session.stop();
    expect(!session.active(), "stop reaches inactive state");
    expect(stops == 1, "idempotent stop releases the transport exactly once");
}

void testUnsupportedAndInvalidFormatsFailClosed() {
    DirettaDiagnosticSession session({
        []() { return false; },
        [](const DiagnosticFormat&) { return false; },
        [](const uint8_t*, size_t, size_t) { return size_t{0}; },
        []() {}
    });
    auto unsupported = session.start({"dsd", 2822400, 1, 2});
    expect(!unsupported.ok && unsupported.errorCode == "unsupported_format",
           "transport rejection is reported as unsupported format");
    auto invalid = session.start({"pcm", 0, 16, 2});
    expect(!invalid.ok && invalid.errorCode == "invalid_format",
           "invalid format is rejected before opening the transport");
}

} // namespace

int main() {
    testRatePlannerHasNoCumulativeDrift();
    testSilencePatternsAndExactBufferSizing();
    testSessionMutualExclusionAndIdempotentStop();
    testUnsupportedAndInvalidFormatsFailClosed();
    std::cout << "Diretta diagnostic session tests passed\n";
    return 0;
}
