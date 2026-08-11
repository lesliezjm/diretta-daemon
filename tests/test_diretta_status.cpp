#include "DirettaStatus.h"

#include <cstdlib>
#include <iostream>
#include <string>

namespace {

int failures = 0;

void expect(bool condition, const std::string& message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        ++failures;
    }
}

void testStartupIsUnavailableUntilReadback() {
    DirettaConfig config;
    config.threadMode = 272;
    config.cycleTimeAuto = false;
    config.cycleTimeUs = 10000;
    config.msModeRequest = MsModeRequest::MS2;
    config.rendererName = "Host\\\"name";
    config.valueSources["THREAD_MODE"] = ConfigValueSource::OVERRIDE;

    const DirettaStatusSnapshot snapshot = makeStartupStatus(config);
    expect(snapshot.schemaVersion == 1, "startup status has schema version 1");
    expect(snapshot.parameters.at("THREAD_MODE").requested == "272",
           "startup status preserves requested thread mode");
    expect(snapshot.parameters.at("THREAD_MODE").effective == "unavailable",
           "startup status does not claim an effective thread mode");
    expect(snapshot.parameters.at("THREAD_MODE").state == ParameterState::UNAVAILABLE,
           "startup thread mode is unavailable");
    expect(snapshot.parameters.at("THREAD_MODE").source == "override",
           "startup status preserves override source");
    expect(snapshot.parameters.at("MS_MODE_REQUEST").requested == "ms2",
           "startup status uses canonical MS_MODE_REQUEST key");
    expect(snapshot.parameters.find("MS_MODE") == snapshot.parameters.end(),
           "startup status does not expose legacy MS_MODE map key");
    expect(!snapshot.runtime.online, "startup runtime is offline");
}

void testStateTransitions() {
    DirettaStatusStore store;
    DirettaStatusSnapshot snapshot;
    snapshot.parameters["THREAD_MODE"] = makeParameterStatus(
        "272", "272", "sdk_target", ParameterState::EFFECTIVE,
        "SDK currentWorkMode()");
    snapshot.runtime.online = true;
    snapshot.runtime.cycleTimeUs = 10000;
    snapshot.runtime.cycleMinTimeUs = 333;
    snapshot.runtime.cycleSizeBytes = 8192;
    snapshot.runtime.cyclePackets = 6;
    snapshot.runtime.transferMode = "varmax";
    snapshot.runtime.msModeEffective = "none";
    snapshot.runtime.latencyUs = 12500;
    store.replace(snapshot);

    DirettaStatusSnapshot connected = store.snapshot();
    expect(connected.runtime.online, "connected snapshot is online");
    expect(connected.runtime.cyclePackets == 6, "connected snapshot has SDK packet readback");
    expect(connected.parameters.at("THREAD_MODE").state == ParameterState::EFFECTIVE,
           "exact SDK readback is effective");

    store.setParameter("CYCLE_TIME", makeParameterStatus(
        "auto", "10000", "daemon_default", ParameterState::ADJUSTED,
        "SDK selected cycle for format"));
    store.setParameter("INFO_CYCLE", makeParameterStatus(
        "100000", "unavailable", "override", ParameterState::UNSUPPORTED,
        "SDK149.8 has no info-cycle getter"));
    store.setParameter("MTU", makeParameterStatus(
        "9000", "unavailable", "override", ParameterState::ERROR,
        "setSink rejected MTU"));

    const DirettaStatusSnapshot adjusted = store.snapshot();
    expect(adjusted.parameters.at("CYCLE_TIME").state == ParameterState::ADJUSTED,
           "auto-adjusted state is retained");
    expect(adjusted.parameters.at("INFO_CYCLE").state == ParameterState::UNSUPPORTED,
           "unsupported state is retained");
    expect(adjusted.parameters.at("MTU").state == ParameterState::ERROR,
           "configuration error state is retained");

    DirettaRuntimeStatus offline = adjusted.runtime;
    offline.online = false;
    offline.msModeEffective = "unavailable";
    store.setRuntime(offline);
    store.setParameter("MS_MODE_EFFECTIVE", makeParameterStatus(
        "read_only", "unavailable", "sdk_target", ParameterState::UNAVAILABLE,
        "SDK is_MSmode() is unavailable while offline"));

    const DirettaStatusSnapshot disconnected = store.snapshot();
    expect(!disconnected.runtime.online, "disconnected snapshot is offline");
    expect(disconnected.parameters.at("MS_MODE_EFFECTIVE").effective == "unavailable",
           "offline MS readback is unavailable rather than none");
}

}  // namespace

int main() {
    testStartupIsUnavailableUntilReadback();
    testStateTransitions();

    if (failures != 0) {
        std::cerr << failures << " test assertion(s) failed\n";
        return EXIT_FAILURE;
    }
    std::cout << "Diretta status tests passed\n";
    return EXIT_SUCCESS;
}
