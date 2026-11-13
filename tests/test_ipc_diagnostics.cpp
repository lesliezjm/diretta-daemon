#include "IPCServer.h"
#include "DirettaDiagnostics.h"
#include "LogLevel.h"

#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <string>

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

std::string readFixture(const char* path) {
    std::ifstream input(path);
    std::string line;
    std::getline(input, line);
    return line;
}

std::string expectedResponse(const DiagnosticCounters& counters) {
    return std::string("{\"ok\":true,\"diagnostic_counters\":{\"schemaVersion\":2,\"sequence\":")
        + std::to_string(counters.sequence)
        + ",\"streamCallbacks\":" + std::to_string(counters.streamCallbacks)
        + ",\"pushes\":" + std::to_string(counters.pushes)
        + ",\"underruns\":" + std::to_string(counters.underruns)
        + ",\"rebufferEntries\":" + std::to_string(counters.rebufferEntries)
        + ",\"reconnects\":" + std::to_string(counters.reconnects)
        + ",\"sdkErrors\":" + std::to_string(counters.sdkErrors)
        + ",\"bytesSent\":" + std::to_string(counters.bytesSent)
        + ",\"maxCallbackNs\":" + std::to_string(counters.maxCallbackNs)
        + ",\"p50CallbackNs\":" + std::to_string(counters.p50CallbackNs)
        + ",\"p95CallbackNs\":" + std::to_string(counters.p95CallbackNs)
        + ",\"p99CallbackNs\":" + std::to_string(counters.p99CallbackNs)
        + ",\"maxCallbackUs\":" + std::to_string(counters.maxCallbackUs)
        + ",\"p50CallbackUs\":" + std::to_string(counters.p50CallbackUs)
        + ",\"p95CallbackUs\":" + std::to_string(counters.p95CallbackUs)
        + ",\"p99CallbackUs\":" + std::to_string(counters.p99CallbackUs)
        + ",\"latencyUs\":" + std::to_string(counters.latencyUs)
        + ",\"bufferLevelPermille\":" + std::to_string(counters.bufferLevelPermille)
        + ",\"online\":" + (counters.online ? "true" : "false")
        + "}}";
}

void testReadOnlyDiagnosticCountersWithoutControl() {
    const std::string socketPath = "/tmp/diretta-g4-diagnostic-counters-ipc-test.sock";
    unlink(socketPath.c_str());

    DiagnosticCounters fixture;
    fixture.sequence = 41;
    fixture.streamCallbacks = 1001;
    fixture.pushes = 997;
    fixture.underruns = 11;
    fixture.rebufferEntries = 3;
    fixture.reconnects = 4;
    fixture.sdkErrors = 5;
    fixture.bytesSent = 123456789;
    fixture.maxCallbackNs = 2048000;
    fixture.p50CallbackNs = 7500;
    fixture.p95CallbackNs = 15500;
    fixture.p99CallbackNs = 31500;
    fixture.maxCallbackUs = 2048;
    fixture.p50CallbackUs = 8;
    fixture.p95CallbackUs = 16;
    fixture.p99CallbackUs = 32;
    fixture.latencyUs = 7;
    fixture.bufferLevelPermille = 875;
    fixture.online = true;

    IPCServer server;
    int providerReads = 0;
    server.setDiagnosticCountersProvider([&]() {
        ++providerReads;
        return fixture;
    });

    expect(server.start(socketPath, []() {
        IPCServer::StatusSnapshot status;
        status.transport = "stopped";
        return status;
    }), "diagnostic counters IPC server starts");

    const int client = connectClient(socketPath);
    expect(client >= 0, "diagnostic counters fixture connects without control");
    if (client < 0) {
        server.stop();
        return;
    }

    const std::string request = readFixture("tests/fixtures/diagnostic_counters_request.json");
    expect(request == R"({"cmd":"diagnostic_counters"})",
           "diagnostic counters fixture has the exact read-only request");
    expect(sendLine(client, request), "diagnostic counters request is sent");
    const std::string response = readLine(client);
    expect(response == expectedResponse(fixture),
           "diagnostic counters response matches the exact schema and fixture");
    expect(providerReads == 1, "diagnostic counters provider is called once per read");

    expect(sendLine(client, request), "second diagnostic counters request is sent");
    expect(readLine(client) == expectedResponse(fixture),
           "second read returns the supplied counters without resetting them");
    expect(providerReads == 2, "second read calls the provider again");

    expect(sendLine(client, R"({"cmd":"play"})"),
           "control command is sent without acquiring control");
    const std::string controlResponse = readLine(client);
    expect(controlResponse.find("not a control connection") != std::string::npos,
           "diagnostic counters command does not grant control access");

    close(client);
    server.stop();
}

void testDiagnosticSessionCommandsRequireControlAndValidatePayload() {
    const std::string socketPath = "/tmp/diretta-g4-diagnostic-session-ipc-test.sock";
    unlink(socketPath.c_str());

    IPCServer server;
    IPCServer::Callbacks callbacks;
    DiagnosticFormat captured;
    int starts = 0;
    int stops = 0;
    bool maintenance = false;
    callbacks.onDiagnosticStart = [&](const DiagnosticFormat& format) {
        ++starts;
        captured = format;
        maintenance = true;
        return DiagnosticSessionResult{true, {}, {}};
    };
    callbacks.onDiagnosticStop = [&]() {
        ++stops;
        maintenance = false;
        return DiagnosticSessionResult{true, {}, {}};
    };
    server.setCallbacks(callbacks);
    server.setMaintenanceProvider([&]() { return maintenance; });
    expect(server.start(socketPath, []() {
        IPCServer::StatusSnapshot status;
        status.transport = "stopped";
        return status;
    }), "diagnostic session IPC server starts");

    const int client = connectClient(socketPath);
    expect(client >= 0, "diagnostic session client connects");
    if (client < 0) {
        server.stop();
        return;
    }

    expect(sendLine(client, R"({"cmd":"diagnostic_start","format":"pcm","sample_rate":192000,"bit_depth":24,"channels":2})"),
           "diagnostic start is sent without control");
    expect(readLine(client).find("not a control connection") != std::string::npos,
           "diagnostic start requires control");

    expect(sendLine(client, R"({"cmd":"acquire_control"})"), "control request is sent");
    expect(readLine(client) == R"({"ok":true})", "control is acquired");

    expect(sendLine(client, R"({"cmd":"diagnostic_start","format":"pcm","sample_rate":0,"bit_depth":16,"channels":2})"),
           "invalid diagnostic start is sent");
    expect(readLine(client).find(R"("errorCode":"invalid_request")") != std::string::npos,
           "invalid diagnostic format fails before callback");
    expect(starts == 0, "invalid request does not call diagnostic start");

    expect(sendLine(client, R"({"cmd":"diagnostic_start","format":"pcm","sample_rate":192000,"bit_depth":24,"channels":2})"),
           "valid diagnostic start is sent");
    expect(readLine(client) == R"({"ok":true,"diagnostic":{"active":true,"format":"pcm","sampleRate":192000,"bitDepth":24,"channels":2}})",
           "valid diagnostic start returns canonical format");
    expect(starts == 1 && captured.format == "pcm" && captured.sampleRate == 192000 &&
               captured.bitDepth == 24 && captured.channels == 2,
           "diagnostic start callback receives the exact request");

    expect(sendLine(client, R"({"cmd":"play","path":"/music/forbidden.flac"})"),
           "normal playback is attempted during maintenance");
    expect(readLine(client).find(R"("errorCode":"maintenance_active")") != std::string::npos,
           "normal playback is rejected while diagnostics are active");

    expect(sendLine(client, R"({"cmd":"diagnostic_stop"})"), "diagnostic stop is sent");
    expect(readLine(client) == R"({"ok":true,"diagnostic":{"active":false}})",
           "diagnostic stop returns inactive state");
    expect(stops == 1, "diagnostic stop callback is called once");

    close(client);
    server.stop();
}

void testStopResponseFollowsCleanupResult() {
    const std::string socketPath = "/tmp/diretta-stop-lifecycle-ipc-test.sock";
    IPCServer server;
    IPCServer::Callbacks callbacks;
    bool released = false;
    bool finished = false;
    callbacks.onStop = [&] { finished = true; return released; };
    server.setCallbacks(callbacks);
    expect(server.start(socketPath, [] { return IPCServer::StatusSnapshot{}; }), "stop IPC starts");
    const int client = connectClient(socketPath);
    if (client < 0) { expect(false, "stop client connects"); server.stop(); return; }
    sendLine(client, R"({"cmd":"acquire_control"})");
    readLine(client);
    sendLine(client, R"({"cmd":"stop"})");
    expect(readLine(client).find(R"("ok":false)") != std::string::npos,
           "stop reports failure when session resources remain owned");
    expect(finished, "stop callback completes before response");
    released = true;
    sendLine(client, R"({"cmd":"stop"})");
    expect(readLine(client) == R"({"ok":true})", "stop succeeds after release completes");
    close(client);
    server.stop();
}

}  // namespace

int main() {
    testReadOnlyDiagnosticCountersWithoutControl();
    testDiagnosticSessionCommandsRequireControlAndValidatePayload();
    testStopResponseFollowsCleanupResult();

    if (failures != 0) {
        std::cerr << failures << " test assertion(s) failed\n";
        return EXIT_FAILURE;
    }
    std::cout << "Diagnostic counters IPC tests passed\n";
    return EXIT_SUCCESS;
}
