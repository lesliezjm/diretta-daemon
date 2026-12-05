#include "DirettaStatus.h"

#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

namespace {

int failures = 0;

constexpr const char* kTestDaemonVersion = "g1-test-daemon-0.0.1";
constexpr const char* kTestSdkPackage = "g1-test-sdk-149-8";
constexpr int kTestSdkRelease = 9149;

void expect(bool condition, const std::string& message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        ++failures;
    }
}

std::size_t countOccurrences(const std::string& text, const std::string& needle) {
    std::size_t count = 0;
    std::size_t offset = 0;
    while ((offset = text.find(needle, offset)) != std::string::npos) {
        ++count;
        offset += needle.size();
    }
    return count;
}

void testSchema() {
    const std::string schema = buildConfigSchemaJson();
    expect(schema.rfind("{\"schemaVersion\":1", 0) == 0,
           "config_schema starts with schemaVersion 1");
    expect(schema.find("\"daemonVersion\":\"g1-test-daemon-0.0.1\"") != std::string::npos,
           "config_schema contains injected daemon version");
    expect(schema.find("\"package\":\"g1-test-sdk-149-8\"") != std::string::npos,
           "config_schema contains injected SDK package");
    expect(schema.find("\"release\":9149") != std::string::npos,
           "config_schema contains injected SDK release");

    const std::vector<std::string> canonicalKeys = {
        "THREAD_MODE", "CYCLE_TIME", "CYCLE_MIN_TIME", "MTU",
        "TRANSFER_MODE", "PCM_OUTPUT_MODE", "TARGET_PROFILE_LIMIT",
        "INFO_CYCLE", "MS_MODE_REQUEST", "TRANSFER_FRAGMENTS",
        "CPU_AUDIO", "CPU_OTHER", "CPU_OTHER_RANGE", "RENDERER_NAME",
    };
    for (const std::string& key : canonicalKeys) {
        expect(schema.find("\"" + key + "\"") != std::string::npos,
               "config_schema contains canonical key " + key);
    }
    expect(schema.find("\"MS_MODE\"") == std::string::npos,
           "config_schema does not expose legacy MS_MODE key");
    expect(schema.find("\"min\":333") != std::string::npos,
           "config_schema contains cycle-time range");
    expect(schema.find("microseconds") != std::string::npos,
           "config_schema contains units");
    expect(schema.find("\"restartRequired\":false") == std::string::npos,
           "every config_schema parameter requires daemon restart");
    expect(countOccurrences(schema, "\"restartRequired\":true") == canonicalKeys.size(),
           "config_schema has restartRequired=true for every parameter");
}

void testOfflineStatusAndEscaping() {
    DirettaConfig config;
    config.rendererName = "host\"\\name\nline";
    config.msModeRequest = MsModeRequest::MS3;

    const DirettaStatusSnapshot offline = makeStartupStatus(config);
    const std::string offlineJson = buildConfigStatusJson(offline);
    expect(offline.daemonVersion == kTestDaemonVersion,
           "status snapshot carries injected daemon version");
    expect(offline.sdkPackage == kTestSdkPackage,
           "status snapshot carries injected SDK package");
    expect(offline.sdkRelease == kTestSdkRelease,
           "status snapshot carries injected SDK release");
    expect(offlineJson.find("\"daemonVersion\":\"g1-test-daemon-0.0.1\"") != std::string::npos,
           "config_status contains injected daemon version");
    expect(offlineJson.find("\"package\":\"g1-test-sdk-149-8\"") != std::string::npos,
           "config_status contains injected SDK package");
    expect(offlineJson.find("\"release\":9149") != std::string::npos,
           "config_status contains injected SDK release");
    expect(offlineJson.find("\"schemaVersion\":1") != std::string::npos,
           "offline config_status contains schema version");
    expect(offlineJson.find("\"online\":false") != std::string::npos,
           "offline config_status reports offline");
    expect(offlineJson.find("\"requested\":\"ms3\"") != std::string::npos,
           "offline config_status preserves MS_MODE_REQUEST requested value");
    expect(offlineJson.find("\"effective\":\"unavailable\"") != std::string::npos,
           "offline config_status does not claim effective values");
    expect(offlineJson.find("host\\\"\\\\name\\nline") != std::string::npos,
           "config_status escapes hostile renderer name");
    expect(offlineJson.find("\"MS_MODE\"") == std::string::npos,
           "config_status does not expose legacy MS_MODE key");
}

void testOnlineFixture() {
    DirettaConfig config;
    config.threadMode = 272;
    config.cycleTimeAuto = false;
    config.cycleTimeUs = 10000;
    config.msModeRequest = MsModeRequest::AUTO;

    DirettaStatusSnapshot online = makeStartupStatus(config);
    online.parameters["THREAD_MODE"] = makeParameterStatus(
        "272", "272", "sdk_target", ParameterState::EFFECTIVE,
        "SDK currentWorkMode()");
    online.parameters["MS_MODE_REQUEST"] = makeParameterStatus(
        "auto", "none", "daemon_default", ParameterState::ADJUSTED,
        "SDK is_MSmode() while online");
    online.parameters["MS_MODE_EFFECTIVE"] = makeParameterStatus(
        "read_only", "none", "sdk_target", ParameterState::EFFECTIVE,
        "SDK is_MSmode() while online");
    online.runtime.online = true;
    online.runtime.cycleTimeUs = 10000;
    online.runtime.cycleMinTimeUs = 333;
    online.runtime.cycleSizeBytes = 8192;
    online.runtime.cyclePackets = 6;
    online.runtime.transferMode = "varmax";
    online.runtime.msModeEffective = "none";
    online.runtime.latencyUs = 12500;

    const std::string json = buildConfigStatusJson(online);
    expect(json.find("\"online\":true") != std::string::npos,
           "online config_status reports online");
    expect(json.find("\"cyclePackets\":6") != std::string::npos,
           "online config_status contains runtime SDK readback");
    expect(json.find("\"transferMode\":\"varmax\"") != std::string::npos,
           "online config_status contains effective transfer mode");
    expect(json.find("\"msModeEffective\":\"none\"") != std::string::npos,
           "online config_status contains effective MS mode");
}

}  // namespace

int main() {
    testSchema();
    testOfflineStatusAndEscaping();
    testOnlineFixture();

    if (failures != 0) {
        std::cerr << failures << " test assertion(s) failed\n";
        return EXIT_FAILURE;
    }
    std::cout << "IPC config tests passed\n";
    return EXIT_SUCCESS;
}
