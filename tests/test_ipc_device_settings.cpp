#include "IPCServer.h"
#include "DirettaDeviceSettings.h"
#include "LogLevel.h"

#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

LogLevel g_logLevel = LogLevel::ERROR;

namespace {

int failures = 0;

void expect(bool condition, const std::string& message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        ++failures;
    }
}

int connectClient(const std::string& path) {
    const int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    std::strncpy(address.sun_path, path.c_str(), sizeof(address.sun_path) - 1);
    if (connect(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

bool sendLine(int fd, const std::string& line) {
    const std::string message = line + "\n";
    std::size_t sent = 0;
    while (sent < message.size()) {
        const ssize_t count = send(fd, message.data() + sent, message.size() - sent, 0);
        if (count <= 0) return false;
        sent += static_cast<std::size_t>(count);
    }
    return true;
}

std::string readLine(int fd) {
    std::string response;
    char ch = 0;
    while (true) {
        const ssize_t count = recv(fd, &ch, 1, 0);
        if (count <= 0) return {};
        if (ch == '\n') return response;
        response.push_back(ch);
    }
}

DeviceSetting makeStringSetting() {
    DeviceSetting setting;
    setting.index = 1;
    setting.type = DeviceSettingType::STRING;
    setting.sdkType = 1;
    setting.stringValue = "old-device-name";
    setting.stringValueIsCurrent = true;
    setting.writable = true;
    return setting;
}

DeviceSettingsReadResult makeReadResult(DeviceSettingScope scope) {
    DeviceSettingsReadResult result;
    result.ok = true;
    result.scope = scope;
    result.target = {true, "Target fixture", "USB", "10.0.0.20"};
    result.settings = {makeStringSetting()};
    result.baselineHash = hashDeviceSettings(scope, result.target, result.settings);
    return result;
}

void testDeviceSettingsCommands() {
    const std::string socketPath = "/tmp/diretta-g3-device-settings-ipc-test.sock";
    unlink(socketPath.c_str());

    IPCServer server;
    std::string transport = "stopped";
    int readCount = 0;
    int applyCount = 0;
    DeviceSettingScope lastReadScope = DeviceSettingScope::TARGET;
    bool lastReadDefaults = false;
    DeviceSettingsApplyRequest lastApply;

    IPCServer::Callbacks callbacks;
    callbacks.onReadDeviceSettings = [&](DeviceSettingScope scope, bool defaults) {
        ++readCount;
        lastReadScope = scope;
        lastReadDefaults = defaults;
        return makeReadResult(scope);
    };
    callbacks.onApplyDeviceSettings = [&](DeviceSettingScope scope,
                                          const std::string& baselineHash,
                                          const std::vector<DeviceSettingChange>& changes) {
        ++applyCount;
        lastApply.scope = scope;
        lastApply.baselineHash = baselineHash;
        lastApply.changes = changes;
        auto result = makeReadResult(scope);
        result.settings[0].stringValue = changes.front().stringValue.value_or("unchanged");
        DeviceSettingsApplyResult applied;
        applied.ok = true;
        applied.scope = scope;
        applied.target = result.target;
        applied.baselineHash = hashDeviceSettings(scope, result.target, result.settings);
        applied.settings = result.settings;
        applied.rollbackOk = true;
        return applied;
    };
    server.setCallbacks(callbacks);

    expect(server.start(socketPath, [&]() {
        IPCServer::StatusSnapshot status;
        status.transport = transport;
        return status;
    }), "IPC server starts for device settings fixture");
    const int client = connectClient(socketPath);
    expect(client >= 0, "device settings fixture connects to daemon IPC");
    if (client < 0) {
        server.stop();
        return;
    }

    expect(sendLine(client, R"({"cmd":"device_settings","scope":"target","defaults":false})"),
           "target read request is sent");
    const std::string targetResponse = readLine(client);
    expect(targetResponse.find("\"ok\":true") != std::string::npos,
           "target read response is successful");
    expect(targetResponse.find("\"scope\":\"target\"") != std::string::npos,
           "target read response includes target scope");
    expect(targetResponse.find("old-device-name") != std::string::npos,
           "target fixture preserves string current payload");
    expect(readCount == 1 && lastReadScope == DeviceSettingScope::TARGET &&
               !lastReadDefaults,
           "target read callback receives exact scope and defaults flag");

    expect(sendLine(client, R"({"cmd":"device_settings","scope":"sink","defaults":true})"),
           "sink read request is sent");
    const std::string sinkResponse = readLine(client);
    expect(sinkResponse.find("\"scope\":\"sink\"") != std::string::npos,
           "sink read fixture includes sink scope");
    expect(readCount == 2 && lastReadScope == DeviceSettingScope::SINK && lastReadDefaults,
           "sink read callback receives exact scope and defaults flag");

    expect(sendLine(client, R"({"cmd":"acquire_control"})"),
           "control acquisition request is sent");
    expect(readLine(client).find("\"ok\":true") != std::string::npos,
           "control acquisition succeeds");

    const auto baseline = makeReadResult(DeviceSettingScope::TARGET).baselineHash;
    const std::string applyRequest =
        "{\"cmd\":\"apply_device_settings\",\"scope\":\"target\",\"baseline_hash\":\"" +
        baseline + "\",\"changes\":[{\"index\":1,\"stringValue\":\"new-device-name\"}]}";
    expect(sendLine(client, applyRequest), "target apply request is sent");
    const std::string applyResponse = readLine(client);
    expect(applyResponse.find("\"ok\":true") != std::string::npos,
           "target apply response is successful");
    expect(applyResponse.find("\"rollback_ok\":true") != std::string::npos,
           "apply response reports rollback_ok separately");
    expect(applyCount == 1 && lastApply.scope == DeviceSettingScope::TARGET &&
               lastApply.baselineHash == baseline && lastApply.changes.size() == 1 &&
               lastApply.changes[0].stringValue == "new-device-name",
           "apply callback receives baseline and typed string change");

    transport = "playing";
    expect(sendLine(client, applyRequest), "active-playback apply request is sent");
    const std::string activeResponse = readLine(client);
    expect(activeResponse.find("\"errorCode\":\"playback_active\"") != std::string::npos,
           "daemon rejects apply while playback is active");
    expect(applyCount == 1, "active-playback guard runs before apply callback");

    expect(sendLine(client, R"({"cmd":"device_settings","scope":"unsupported"})"),
           "invalid scope request is sent");
    const std::string invalidResponse = readLine(client);
    expect(invalidResponse.find("\"errorCode\":\"invalid_request\"") != std::string::npos,
           "invalid scope returns structured IPC request error");

    close(client);
    server.stop();
}

}  // namespace

int main() {
    testDeviceSettingsCommands();
    if (failures != 0) {
        std::cerr << failures << " test assertion(s) failed\n";
        return EXIT_FAILURE;
    }
    std::cout << "Device settings IPC tests passed\n";
    return EXIT_SUCCESS;
}
