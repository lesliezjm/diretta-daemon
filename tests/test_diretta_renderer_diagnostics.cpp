#include "DirettaRenderer.h"
#include "DirettaSync.h"
#include "LogLevel.h"

#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <thread>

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

int connectClient(const std::string& path) {
    for (int attempt = 0; attempt < 100; ++attempt) {
        const int fd = socket(AF_UNIX, SOCK_STREAM, 0);
        if (fd >= 0) {
            sockaddr_un address{};
            address.sun_family = AF_UNIX;
            std::strncpy(address.sun_path, path.c_str(), sizeof(address.sun_path) - 1);
            if (connect(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0) {
                return fd;
            }
            close(fd);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return -1;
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

std::string readDiagnosticCounters(int fd) {
    expect(sendLine(fd, R"({"cmd":"diagnostic_counters"})"),
           "renderer diagnostic request is sent");
    return readLine(fd);
}

void testRendererProviderWithoutTarget() {
    const std::string socketPath = "/tmp/diretta-g4-renderer-diagnostic-test.sock";
    unlink(socketPath.c_str());

    DirettaRenderer::Config config;
    config.socketPath = socketPath;
    config.targetIndex = -1;

    DirettaRenderer renderer(config);
    expect(renderer.start(), "renderer starts without a selected target");
    if (!renderer.isRunning()) {
        return;
    }

    const int client = connectClient(socketPath);
    expect(client >= 0, "renderer diagnostic IPC client connects without control");
    if (client >= 0) {
        const std::string response = readDiagnosticCounters(client);
        expect(response ==
                   R"({"ok":true,"diagnostic_counters":{"schemaVersion":2,"sequence":0,"streamCallbacks":0,"pushes":0,"underruns":0,"rebufferEntries":0,"reconnects":0,"sdkErrors":0,"bytesSent":0,"maxCallbackNs":0,"p50CallbackNs":0,"p95CallbackNs":0,"p99CallbackNs":0,"maxCallbackUs":0,"p50CallbackUs":0,"p95CallbackUs":0,"p99CallbackUs":0,"latencyUs":0,"bufferLevelPermille":0,"online":false}})",
               "renderer provider returns the zero/offline snapshot without a target");

        renderer.diagnosticsTestRecordSdkError();
        const std::string beforeDisable = readDiagnosticCounters(client);
        expect(beforeDisable ==
                   R"({"ok":true,"diagnostic_counters":{"schemaVersion":2,"sequence":1,"streamCallbacks":0,"pushes":0,"underruns":0,"rebufferEntries":0,"reconnects":0,"sdkErrors":1,"bytesSent":0,"maxCallbackNs":0,"p50CallbackNs":0,"p95CallbackNs":0,"p99CallbackNs":0,"maxCallbackUs":0,"p50CallbackUs":0,"p95CallbackUs":0,"p99CallbackUs":0,"latencyUs":0,"bufferLevelPermille":0,"online":false}})",
               "provider exposes a counter recorded on the persistent disabled sync");

        renderer.diagnosticsTestDisableSync();
        const std::string afterDisable = readDiagnosticCounters(client);
        expect(afterDisable == beforeDisable,
               "disabling the sync preserves the same sequence and counters offline");
        close(client);
    }

    renderer.stop();
    unlink(socketPath.c_str());
}

void testBufferedTargetDisconnectReportsTerminalStatus() {
    DirettaRenderer renderer(DirettaRenderer::Config{});
    const auto status = renderer.diagnosticsTestBufferedTargetDisconnect("/diretta-test/track.wav");
    expect(status.transport == "stopped" && status.generation > 0 && status.path == "/diretta-test/track.wav",
           "disconnected buffered target preserves track identity and reports stopped");
    expect(!status.sinkOnline && status.error == "Diretta Target disconnected" && status.endReason.empty(),
           "disconnected buffered target reports a failure instead of natural completion");
    expect(status.memoryCacheBytes == 0, "disconnected buffered target releases cache");
}

}  // namespace

int main() {
    testRendererProviderWithoutTarget();
    testBufferedTargetDisconnectReportsTerminalStatus();

    if (failures != 0) {
        std::cerr << failures << " test assertion(s) failed\n";
        return EXIT_FAILURE;
    }
    std::cout << "DirettaRenderer diagnostics tests passed\n";
    return EXIT_SUCCESS;
}
