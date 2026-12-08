#include "IPCServer.h"
#include "LogLevel.h"

#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>

LogLevel g_logLevel = LogLevel::ERROR;

// Contract tests for discover_targets: consumers (PureAlbum's ALSA hint) tell
// "the scan failed" apart from "the scan succeeded and found nothing", so the
// IPC response must keep those two apart, keep the legacy success shape
// byte-for-byte, and keep the not-available error when no callback is wired.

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

std::string discoverOnce(const std::string& name,
                         const IPCServer::DiscoverResult& result,
                         bool registerCallback) {
    const std::string socketPath = "/tmp/diretta-g3-discover-contract-" + name + ".sock";
    unlink(socketPath.c_str());

    IPCServer server;
    if (registerCallback) {
        IPCServer::Callbacks callbacks;
        callbacks.onDiscoverTargets = [result]() { return result; };
        server.setCallbacks(callbacks);
    }
    IPCServer::StatusSnapshot status;
    status.transport = "stopped";
    if (!server.start(socketPath, [&status]() { return status; })) {
        std::cerr << "FAIL: discover contract server failed to start\n";
        ++failures;
        return {};
    }

    std::string response;
    const int client = connectClient(socketPath);
    if (client >= 0) {
        if (sendLine(client, R"({"cmd":"discover_targets"})")) {
            response = readLine(client);
        }
        close(client);
    } else {
        expect(false, "discover contract client connects");
    }
    server.stop();
    unlink(socketPath.c_str());
    return response;
}

}  // namespace

int main() {
    {
        IPCServer::DiscoverResult result;
        result.ok = false;
        result.error_code = "find_open_failed";
        result.error = "find open failed";
        const std::string r = discoverOnce("open-failed", result, true);
        expect(r.find("\"ok\":false") != std::string::npos,
               "find open failure reports ok:false");
        expect(r.find("\"errorCode\":\"find_open_failed\"") != std::string::npos,
               "find open failure carries the stable error code");
    }
    {
        IPCServer::DiscoverResult result;
        result.ok = false;
        result.error_code = "find_failed";
        result.error = "findOutput failed";
        const std::string r = discoverOnce("find-failed", result, true);
        expect(r.find("\"ok\":false") != std::string::npos,
               "findOutput failure reports ok:false");
        expect(r.find("\"errorCode\":\"find_failed\"") != std::string::npos,
               "findOutput failure carries the stable error code");
    }
    {
        IPCServer::DiscoverResult result;
        result.ok = true;
        const std::string r = discoverOnce("ok-empty", result, true);
        expect(r.find("\"ok\":true") != std::string::npos,
               "successful empty scan reports ok:true");
        expect(r.find("\"targets\":[]") != std::string::npos,
               "successful empty scan has an empty target list");
        expect(r.find("\"count\":0") != std::string::npos,
               "successful empty scan reports count 0");
    }
    {
        IPCServer::DiscoverResult result;
        result.ok = true;
        IPCServer::TargetInfo target;
        target.index = 1;
        target.name = "Fixture";
        target.output = "USB";
        target.portIn = 19646;
        target.portOut = 19646;
        target.multiport = false;
        target.config = "";
        target.version = 6;
        target.productId = 0x6573;
        result.targets.push_back(target);
        const std::string r = discoverOnce("ok-one", result, true);
        expect(r.find("\"ok\":true") != std::string::npos,
               "successful scan with a target reports ok:true");
        expect(r.find("\"index\":1") != std::string::npos &&
                   r.find("\"name\":\"Fixture\"") != std::string::npos &&
                   r.find("\"output\":\"USB\"") != std::string::npos,
               "target fields keep the legacy shape");
        expect(r.find("\"count\":1") != std::string::npos,
               "successful scan reports count 1");
    }
    {
        const std::string r =
            discoverOnce("absent-callback", IPCServer::DiscoverResult{}, false);
        expect(r.find("discover_targets not available") != std::string::npos,
               "missing callback keeps the legacy not-available error");
    }

    if (failures != 0) {
        std::cerr << failures << " test assertion(s) failed\n";
        return EXIT_FAILURE;
    }
    std::cout << "Discover contract IPC tests passed\n";
    return EXIT_SUCCESS;
}
