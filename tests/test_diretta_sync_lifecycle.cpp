#include "DirettaSync.h"
#include "LogLevel.h"
#include <atomic>
#include <cstdlib>
#include <iostream>
#include <vector>

LogRing* g_logRing = nullptr;
bool g_verbose = false;
int g_rtPriority = 0;
LogLevel g_logLevel = LogLevel::ERROR;

struct DirettaSyncLifecycleTestAccess {
    static bool start(DirettaSync& sync, std::atomic<int>& sdkStarts, bool result) {
        sync.m_config.cpuAudio = -1;
        sync.m_testStartSdkWorker = [&sdkStarts, result] { ++sdkStarts; return result; };
        return sync.startSyncWorker();
    }
    static void closeFixture(DirettaSync& sync, std::vector<int>& events) {
        sync.m_open = true;
        sync.m_sdkOpen = true;
        sync.m_enabled = true;
        sync.m_testStopSdk = [&] { events.push_back(1); };
        sync.m_testDisconnectSdk = [&](bool wait) { events.push_back(wait ? 2 : -2); };
        sync.m_testCloseSdk = [&] { events.push_back(3); };
    }
    static void partialFixture(DirettaSync& sync, std::vector<int>& events) {
        closeFixture(sync, events);
        sync.m_open = false;
    }
    static bool sdkOpen(DirettaSync& sync) { return sync.m_sdkOpen; }
    static void failWarmup(DirettaSync& sync, std::vector<int>& events) {
        partialFixture(sync, events);
        sync.m_testConnectSdk = [&](int) {
            events.push_back(4);
            return sync.startSyncWorker();
        };
        sync.m_testStartSdkWorker = [&] {
            events.push_back(5);
            return true;
        };
        sync.resetFailedConnection("online timeout");
        sync.m_testConnectSdk = {};
        sync.m_testStartSdkWorker = {};
    }
    static int connectCpuArgument(DirettaSync& sync) {
        int selected = -99;
        sync.m_config.cpuAudio = 1;
        sync.m_testConnectSdk = [&](int cpu) { selected = cpu; return true; };
        sync.connectSdk();
        sync.m_testConnectSdk = {};
        return selected;
    }
    static bool failFormatReopen(DirettaSync& sync, std::vector<int>& events) {
        closeFixture(sync, events);
        sync.m_testOpenSdk = [] { return false; };
        sync.m_config.formatSwitchDelayMs = 0;
        sync.m_openAbortRequested = false;
        return sync.reopenForFormatChange();
    }
};

int main() {
    std::atomic<int> sdkStarts{0};
    DirettaSync sync;
    const bool started = DirettaSyncLifecycleTestAccess::start(sync, sdkStarts, true);
    if (!started || sdkStarts != 1) {
        std::cerr << "FAIL: start must delegate exactly once to the SDK thread owner\n";
        return EXIT_FAILURE;
    }
    const bool rejected = DirettaSyncLifecycleTestAccess::start(sync, sdkStarts, false);
    if (rejected || sdkStarts != 2) {
        std::cerr << "FAIL: failed SDK thread creation must reach the caller\n";
        return EXIT_FAILURE;
    }
    std::vector<int> events;
    DirettaSyncLifecycleTestAccess::closeFixture(sync, events);
    sync.close();
    sync.close();
    if (events != std::vector<int>{1, 2, 3} || sync.isOpen() || DirettaSyncLifecycleTestAccess::sdkOpen(sync)) {
        std::cerr << "FAIL: normal close must wait for SDK-owned sender before SDK close, exactly once\n";
        return EXIT_FAILURE;
    }
    events.clear();
    DirettaSyncLifecycleTestAccess::partialFixture(sync, events);
    sync.disable();
    if (events != std::vector<int>{3} || sync.isEnabled() || DirettaSyncLifecycleTestAccess::sdkOpen(sync)) {
        std::cerr << "FAIL: partial session disable must use SDK close to reclaim its internal thread\n";
        return EXIT_FAILURE;
    }
    int failures = 0;
    if (DirettaSyncLifecycleTestAccess::connectCpuArgument(sync) != -1) {
        std::cerr << "FAIL: connect must preserve SDK cpuMain rather than overwrite it with CPU0\n";
        ++failures;
    }
    events.clear();
    const bool reopened = DirettaSyncLifecycleTestAccess::failFormatReopen(sync, events);
    if (reopened || sync.isOpen() || DirettaSyncLifecycleTestAccess::sdkOpen(sync)) {
        std::cerr << "FAIL: failed format reopen retained ownership flags for the closed SDK\n";
        ++failures;
    }
    events.clear();
    DirettaSyncLifecycleTestAccess::failWarmup(sync, events);
#if DIRETTA_SDK_RELEASE_NO == 160
    if (events != std::vector<int>{1, 2, 4, 3} || sync.isOpen() || DirettaSyncLifecycleTestAccess::sdkOpen(sync)) {
        std::cerr << "FAIL: SDK 160 timeout cleanup must join the sender before closing the connection\n";
        ++failures;
    }
#endif
    sync.disable();
#if DIRETTA_SDK_RELEASE_NO == 160
    for (const auto scope : {DeviceSettingScope::TARGET, DeviceSettingScope::SINK}) {
        const auto readResult = sync.readDeviceSettings(scope, false);
        const auto applyResult = sync.applyDeviceSettings(scope, "", {});
        if (readResult.ok || readResult.scope != scope ||
            readResult.errorCode != "device_settings_unavailable" ||
            readResult.error.find("SDK 160") == std::string::npos ||
            applyResult.ok || applyResult.scope != scope ||
            applyResult.errorCode != "device_settings_unavailable" ||
            applyResult.rollbackAttempted || applyResult.error != readResult.error) {
            std::cerr << "FAIL: SDK 160 device settings must report unavailable without attempting a write\n";
            ++failures;
        }
    }
#endif
    if (failures) return EXIT_FAILURE;
    std::cout << "SDK-owned lifecycle tests passed\n";
}
