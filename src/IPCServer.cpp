/**
 * @file IPCServer.cpp
 * @brief Unix domain socket IPC server implementation
 *
 * epoll-based event loop with line-buffered JSON protocol.
 * Supports multiple status (read-only) connections and a single control connection.
 */

#include "IPCServer.h"
#include "LogLevel.h"

#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <fcntl.h>
#include <cerrno>
#include <cstring>
#include <sstream>
#include <cstdio>
#include <algorithm>
#include <cmath>

namespace {
std::string quotedJson(const std::string& value) {
    std::string result = "\"";
    for (const unsigned char character : value) {
        if (character == '"' || character == '\\') result += '\\';
        if (character < 0x20) {
            char escaped[7];
            std::snprintf(escaped, sizeof(escaped), "\\u%04x", character);
            result += escaped;
        } else {
            result += static_cast<char>(character);
        }
    }
    return result + '"';
}

std::string bufferedIdentity(const IPCServer::StatusSnapshot& status) {
    std::string fields = ",\"generation\":" + std::to_string(status.generation);
    if (!status.error.empty()) fields += ",\"error\":" + quotedJson(status.error);
    if (!status.endReason.empty()) fields += ",\"endReason\":" + quotedJson(status.endReason);
    return fields;
}
}

//=============================================================================
// Constants
//=============================================================================

static constexpr int MAX_EVENTS = 64;
static constexpr int READ_BUF_SIZE = 4096;
static constexpr char CMD_ACQUIRE_CONTROL[] = "acquire_control";
static constexpr char CMD_RELEASE_CONTROL[] = "release_control";
static constexpr char CMD_PLAY[] = "play";
static constexpr char CMD_SET_URI[] = "set_uri";
static constexpr char CMD_QUEUE_NEXT[] = "queue_next";
static constexpr char CMD_CLEAR_NEXT[] = "clear_next";
static constexpr char CMD_PLAY_NOW[] = "play_now";
static constexpr char CMD_PAUSE[] = "pause";
static constexpr char CMD_STOP[] = "stop";
static constexpr char CMD_SEEK[] = "seek";
static constexpr char CMD_STATUS[] = "status";
static constexpr char CMD_DIAGNOSTIC_COUNTERS[] = "diagnostic_counters";
static constexpr char CMD_DIAGNOSTIC_START[] = "diagnostic_start";
static constexpr char CMD_DIAGNOSTIC_STOP[] = "diagnostic_stop";
static constexpr char CMD_CONFIG_SCHEMA[] = "config_schema";
static constexpr char CMD_CONFIG_STATUS[] = "config_status";
static constexpr char CMD_SHUTDOWN[] = "shutdown";
static constexpr char CMD_DISCOVER_TARGETS[] = "discover_targets";
static constexpr char CMD_SELECT_TARGET[] = "select_target";
static constexpr char CMD_DEVICE_SETTINGS[] = "device_settings";
static constexpr char CMD_APPLY_DEVICE_SETTINGS[] = "apply_device_settings";

//=============================================================================
// Helpers
//=============================================================================

static void setNonBlocking(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) {
        fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }
}

//=============================================================================
// Constructor / Destructor
//=============================================================================

IPCServer::IPCServer() = default;

IPCServer::~IPCServer() {
    stop();
}

//=============================================================================
// Lifecycle
//=============================================================================

bool IPCServer::start(const std::string& socketPath, StatusProvider provider) {
    if (m_running) {
        LOG_WARN("[IPCServer] Already running");
        return false;
    }

    m_socketPath = socketPath;
    m_statusProvider = std::move(provider);

    // Clean up any stale socket file
    unlink(m_socketPath.c_str());

    // Create listening socket
    m_listenFd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (m_listenFd < 0) {
        LOG_ERROR("[IPCServer] socket() failed: " << strerror(errno));
        return false;
    }

    // Allow address reuse
    int opt = 1;
    setsockopt(m_listenFd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    // Bind
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, m_socketPath.c_str(), sizeof(addr.sun_path) - 1);

    if (bind(m_listenFd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0) {
        LOG_ERROR("[IPCServer] bind() failed: " << strerror(errno));
        close(m_listenFd);
        m_listenFd = -1;
        return false;
    }

    // Listen
    if (listen(m_listenFd, 8) < 0) {
        LOG_ERROR("[IPCServer] listen() failed: " << strerror(errno));
        close(m_listenFd);
        m_listenFd = -1;
        unlink(m_socketPath.c_str());
        return false;
    }

    setNonBlocking(m_listenFd);

    // Create epoll instance
    m_epollFd = epoll_create1(0);
    if (m_epollFd < 0) {
        LOG_ERROR("[IPCServer] epoll_create1() failed: " << strerror(errno));
        close(m_listenFd);
        m_listenFd = -1;
        unlink(m_socketPath.c_str());
        return false;
    }

    // Add listen socket to epoll
    struct epoll_event ev;
    ev.events = EPOLLIN;
    ev.data.fd = m_listenFd;
    if (epoll_ctl(m_epollFd, EPOLL_CTL_ADD, m_listenFd, &ev) < 0) {
        LOG_ERROR("[IPCServer] epoll_ctl() failed: " << strerror(errno));
        close(m_epollFd);
        m_epollFd = -1;
        close(m_listenFd);
        m_listenFd = -1;
        unlink(m_socketPath.c_str());
        return false;
    }

    m_running = true;
    m_thread = std::thread(&IPCServer::eventLoop, this);

    std::cout << "[IPCServer] Listening on " << m_socketPath << std::endl;
    return true;
}

void IPCServer::stop() {
    if (!m_running) return;

    m_running = false;

    // Wake epoll by closing the epoll fd (causes epoll_wait to return)
    if (m_epollFd >= 0) {
        close(m_epollFd);
        m_epollFd = -1;
    }

    if (m_thread.joinable()) {
        m_thread.join();
    }

    // Close all connections
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (auto& [fd, conn] : m_connections) {
            close(fd);
        }
        m_connections.clear();
        m_controlFd = -1;
    }

    if (m_listenFd >= 0) {
        close(m_listenFd);
        m_listenFd = -1;
    }

    if (!m_socketPath.empty()) {
        unlink(m_socketPath.c_str());
    }

    std::cout << "[IPCServer] Stopped" << std::endl;
}

//=============================================================================
// Event Loop
//=============================================================================

void IPCServer::eventLoop() {
    struct epoll_event events[MAX_EVENTS];

    while (m_running) {
        int nfds = epoll_wait(m_epollFd, events, MAX_EVENTS, 500 /* 500ms timeout */);

        if (nfds < 0) {
            if (errno == EINTR) continue;
            if (!m_running) break;  // epoll_fd closed during stop()
            LOG_ERROR("[IPCServer] epoll_wait() failed: " << strerror(errno));
            break;
        }

        for (int i = 0; i < nfds; i++) {
            if (events[i].data.fd == m_listenFd) {
                acceptClient();
            } else {
                handleReadable(events[i].data.fd);
            }
        }
    }
}

void IPCServer::acceptClient() {
    while (true) {
        int clientFd = accept(m_listenFd, nullptr, nullptr);
        if (clientFd < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            LOG_ERROR("[IPCServer] accept() failed: " << strerror(errno));
            break;
        }

        setNonBlocking(clientFd);

        auto conn = std::make_shared<Connection>(clientFd);

        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_connections[clientFd] = conn;
        }

        // Add to epoll
        struct epoll_event ev;
        ev.events = EPOLLIN | EPOLLRDHUP;
        ev.data.fd = clientFd;
        if (epoll_ctl(m_epollFd, EPOLL_CTL_ADD, clientFd, &ev) < 0) {
            LOG_ERROR("[IPCServer] epoll_ctl add client failed: " << strerror(errno));
            close(clientFd);
            std::lock_guard<std::mutex> lock(m_mutex);
            m_connections.erase(clientFd);
        }

        LOG_DEBUG("[IPCServer] Client connected (fd=" << clientFd << ")");
    }
}

void IPCServer::handleReadable(int fd) {
    char buf[READ_BUF_SIZE];
    ssize_t n = read(fd, buf, sizeof(buf));

    if (n <= 0) {
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
        // Connection closed or error
        removeConnection(fd);
        return;
    }

    std::shared_ptr<Connection> conn;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_connections.find(fd);
        if (it == m_connections.end()) return;
        conn = it->second;
    }

    conn->buffer.append(buf, n);

    // Process complete lines
    size_t pos;
    while ((pos = conn->buffer.find('\n')) != std::string::npos) {
        std::string line = conn->buffer.substr(0, pos);
        conn->buffer.erase(0, pos + 1);

        // Trim trailing \r
        if (!line.empty() && line.back() == '\r') line.pop_back();

        if (!line.empty()) {
            processLine(fd, line);
        }
    }

    // Safety: prevent unbounded buffer growth from malformed clients
    if (conn->buffer.size() > 65536) {
        LOG_WARN("[IPCServer] Client fd=" << fd << " buffer overflow, disconnecting");
        removeConnection(fd);
    }
}

void IPCServer::removeConnection(int fd) {
    std::lock_guard<std::mutex> lock(m_mutex);

    auto it = m_connections.find(fd);
    if (it != m_connections.end()) {
        if (it->second->isControl) {
            m_controlFd = -1;
            LOG_DEBUG("[IPCServer] Control connection released (fd=" << fd << ")");
        }
        m_connections.erase(it);
    }

    epoll_ctl(m_epollFd, EPOLL_CTL_DEL, fd, nullptr);
    close(fd);

    LOG_DEBUG("[IPCServer] Client disconnected (fd=" << fd << ")");
}

//=============================================================================
// Command Processing
//=============================================================================

void IPCServer::processLine(int fd, const std::string& line) {
    // Extract command
    std::string cmd = jsonGetString(line, "cmd");

    if (cmd.empty()) {
        sendJson(fd, buildError("missing 'cmd' field"));
        return;
    }

    // Status command: available to all connections
    if (cmd == CMD_STATUS) {
        sendStatus(fd);
        return;
    }

    // Diagnostic counters are read-only and available to every connection.
    if (cmd == CMD_DIAGNOSTIC_COUNTERS) {
        sendDiagnosticCounters(fd);
        return;
    }

    // Configuration schema/status are read-only and available to every
    // connection.  They are rendered from the cached snapshot; neither path
    // invokes the SDK from this IPC thread.
    if (cmd == CMD_CONFIG_SCHEMA) {
        sendConfigSchema(fd);
        return;
    }

    if (cmd == CMD_CONFIG_STATUS) {
        sendConfigStatus(fd);
        return;
    }

    // Discover targets: available to all connections
    if (cmd == CMD_DISCOVER_TARGETS) {
        if (m_callbacks.onDiscoverTargets) {
            auto result = m_callbacks.onDiscoverTargets();
            if (result.ok) {
                sendJson(fd, buildTargetsJson(result.targets));
            } else {
                sendJson(fd, buildErrorWithCode(result.error_code, result.error));
            }
        } else {
            sendJson(fd, buildError("discover_targets not available"));
        }
        return;
    }

    // Device settings reads are explicitly read-only and available to every
    // connection.  The callback owns target selection and SDK access.
    if (cmd == CMD_DEVICE_SETTINGS) {
        if (!m_callbacks.onReadDeviceSettings) {
            sendJson(fd, buildErrorWithCode("device_settings_unavailable",
                                           "device settings read is not available"));
            return;
        }
        DeviceSettingsReadRequest request;
        std::string parseError;
        if (!parseDeviceSettingsReadRequest(line, request, parseError)) {
            sendJson(fd, buildErrorWithCode("invalid_request", parseError));
            return;
        }
        sendJson(fd, buildDeviceSettingsReadJson(
                           m_callbacks.onReadDeviceSettings(request.scope, request.defaults)));
        return;
    }

    // Control commands: require control role
    if (cmd == CMD_ACQUIRE_CONTROL) {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_controlFd >= 0 && m_controlFd != fd) {
            sendJson(fd, buildError("control already held by another connection"));
            return;
        }
        m_controlFd = fd;
        auto it = m_connections.find(fd);
        if (it != m_connections.end()) {
            it->second->isControl = true;
        }
        sendJson(fd, buildOk());
        LOG_INFO("[IPCServer] Control acquired by fd=" << fd);
        return;
    }

    if (cmd == CMD_RELEASE_CONTROL) {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_controlFd == fd) {
            m_controlFd = -1;
            auto it = m_connections.find(fd);
            if (it != m_connections.end()) {
                it->second->isControl = false;
            }
        }
        sendJson(fd, buildOk());
        return;
    }

    // Check control permission
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_controlFd != fd) {
            sendJson(fd, buildError("not a control connection (send acquire_control first)"));
            return;
        }
    }

    // Dispatch control commands
    if (m_maintenanceProvider && m_maintenanceProvider() &&
        cmd != CMD_DIAGNOSTIC_STOP && cmd != CMD_SHUTDOWN) {
        sendJson(fd, buildErrorWithCode("maintenance_active",
                                       "diagnostic maintenance is active"));
        return;
    }

    if (m_callbacks.onBufferedCommand && (cmd == CMD_PLAY || cmd == CMD_SET_URI || cmd == CMD_PLAY_NOW || cmd == CMD_QUEUE_NEXT)) {
        std::optional<MemoryPlaybackOptions> options;
        if (line.find("memoryPlayback") != std::string::npos && !parseMemoryPlaybackOptions(line, options)) {
            sendJson(fd, buildErrorWithCode("invalid_request", "invalid memoryPlayback settings"));
            return;
        }
        const auto result = m_callbacks.onBufferedCommand(cmd, jsonGetString(line, "path"),
                                                        jsonGetString(line, "metadata"), options);
        if (result) {
            if (!result->ok) sendJson(fd, buildError("buffered playback command rejected"));
            else if (result->generation == 0) sendJson(fd, buildOk());
            else sendJson(fd, "{\"ok\":true,\"generation\":" + std::to_string(result->generation) + "}");
            return;
        }
    }

    if (cmd == CMD_PLAY) {
        std::string path = jsonGetString(line, "path");
        std::string metadata = jsonGetString(line, "metadata");
        if (!path.empty()) {
            if (m_callbacks.onPlay) {
                if (m_callbacks.onPlay(path, metadata)) {
                    sendJson(fd, buildOk());
                } else {
                    sendJson(fd, buildError("play failed: target offline or output unavailable"));
                }
            } else {
                sendJson(fd, buildError("play not available"));
            }
        } else {
            // No path = resume from pause
            if (m_callbacks.onResume) {
                if (m_callbacks.onResume()) {
                    sendJson(fd, buildOk());
                } else {
                    sendJson(fd, buildError("resume failed: target offline or output unavailable"));
                }
            } else {
                sendJson(fd, buildError("resume not available"));
            }
        }
    } else if (cmd == CMD_SET_URI) {
        std::string path = jsonGetString(line, "path");
        std::string metadata = jsonGetString(line, "metadata");
        if (path.empty()) {
            sendJson(fd, buildError("missing 'path' field"));
            return;
        }
        if (m_callbacks.onSetUri) {
            if (m_callbacks.onSetUri(path, metadata)) {
                sendJson(fd, buildOk());
            } else {
                sendJson(fd, buildError("set_uri failed"));
            }
        } else {
            sendJson(fd, buildError("set_uri not available"));
        }
    } else if (cmd == CMD_QUEUE_NEXT) {
        std::string path = jsonGetString(line, "path");
        std::string metadata = jsonGetString(line, "metadata");
        if (path.empty()) {
            sendJson(fd, buildError("missing 'path' field"));
            return;
        }
        if (m_callbacks.onQueueNext) {
            if (m_callbacks.onQueueNext(path, metadata)) {
                sendJson(fd, buildOk());
            } else {
                sendJson(fd, buildError("queue_next failed"));
            }
        } else {
            sendJson(fd, buildError("queue_next not available"));
        }
    } else if (cmd == CMD_CLEAR_NEXT) {
        if (m_callbacks.onClearNext) {
            if (m_callbacks.onClearNext()) {
                sendJson(fd, buildOk());
            } else {
                sendJson(fd, buildError("clear_next failed"));
            }
        } else {
            sendJson(fd, buildError("clear_next not available"));
        }
    } else if (cmd == CMD_PLAY_NOW) {
        std::string path = jsonGetString(line, "path");
        std::string metadata = jsonGetString(line, "metadata");
        if (path.empty()) {
            sendJson(fd, buildError("missing 'path' field"));
            return;
        }
        if (m_callbacks.onPlayNow) {
            if (m_callbacks.onPlayNow(path, metadata)) {
                sendJson(fd, buildOk());
            } else {
                sendJson(fd, buildError("play_now failed: target offline or output unavailable"));
            }
        } else {
            sendJson(fd, buildError("play_now not available"));
        }
    } else if (cmd == CMD_PAUSE) {
        if (m_callbacks.onPause) {
            sendJson(fd, buildOk());
            m_callbacks.onPause();
        } else {
            sendJson(fd, buildError("pause not available"));
        }
    } else if (cmd == CMD_STOP) {
        if (m_callbacks.onStop) {
            sendJson(fd, m_callbacks.onStop() ? buildOk() : buildError("stop failed: session not released"));
        } else {
            sendJson(fd, buildError("stop not available"));
        }
    } else if (cmd == CMD_SEEK) {
        double position = jsonGetNumber(line, "position", -1.0);
        if (position < 0) {
            sendJson(fd, buildError("missing or invalid 'position' field"));
            return;
        }
        if (m_callbacks.onSeek) {
            if (m_callbacks.onSeek(position)) {
                sendJson(fd, buildOk());
            } else {
                sendJson(fd, buildError("seek rejected"));
            }
        } else {
            sendJson(fd, buildError("seek not available"));
        }
    } else if (cmd == CMD_SHUTDOWN) {
        sendJson(fd, buildOk());
        if (m_callbacks.onShutdown) {
            m_callbacks.onShutdown();
        }
    } else if (cmd == CMD_SELECT_TARGET) {
        std::string indexStr = jsonGetString(line, "target");
        if (indexStr.empty()) {
            sendJson(fd, buildError("missing 'target' field (1-based index)"));
            return;
        }
        int targetIndex = std::atoi(indexStr.c_str()) - 1;
        if (targetIndex < 0) {
            sendJson(fd, buildError("invalid target index (must be >= 1)"));
            return;
        }
        if (m_callbacks.onSelectTarget) {
            if (m_callbacks.onSelectTarget(targetIndex)) {
                sendJson(fd, buildOk());
            } else {
                sendJson(fd, buildError("Failed to enable target #" + std::to_string(targetIndex + 1)));
            }
        } else {
            sendJson(fd, buildError("select_target not available"));
        }
    } else if (cmd == CMD_APPLY_DEVICE_SETTINGS) {
        if (!m_callbacks.onApplyDeviceSettings) {
            sendJson(fd, buildErrorWithCode("device_settings_unavailable",
                                           "device settings apply is not available"));
            return;
        }

        DeviceSettingsApplyRequest request;
        std::string parseError;
        if (!parseDeviceSettingsApplyRequest(line, request, parseError)) {
            sendJson(fd, buildErrorWithCode("invalid_request", parseError));
            return;
        }

        DeviceSettingsApplyResult rejected;
        rejected.scope = request.scope;
        rejected.baselineHash = request.baselineHash;
        if (!m_statusProvider) {
            rejected.errorCode = "playback_state_unavailable";
            rejected.error = "playback state is unavailable; refusing device settings apply";
            sendJson(fd, buildDeviceSettingsApplyJson(rejected));
            return;
        }
        const StatusSnapshot status = m_statusProvider();
        if (status.transport != "stopped") {
            rejected.errorCode = "playback_active";
            rejected.error = "device settings can only be applied while stopped";
            sendJson(fd, buildDeviceSettingsApplyJson(rejected));
            return;
        }

        sendJson(fd, buildDeviceSettingsApplyJson(m_callbacks.onApplyDeviceSettings(
                           request.scope, request.baselineHash, request.changes)));
    } else if (cmd == CMD_DIAGNOSTIC_START) {
        if (!m_callbacks.onDiagnosticStart) {
            sendJson(fd, buildErrorWithCode("diagnostic_unavailable",
                                           "diagnostic start is not available"));
            return;
        }
        DiagnosticFormat format;
        format.format = jsonGetString(line, "format");
        const double sampleRate = jsonGetNumber(line, "sample_rate", -1.0);
        const double bitDepth = jsonGetNumber(line, "bit_depth", -1.0);
        const double channels = jsonGetNumber(line, "channels", -1.0);
        const bool integral = std::floor(sampleRate) == sampleRate &&
                              std::floor(bitDepth) == bitDepth &&
                              std::floor(channels) == channels;
        if ((format.format != "pcm" && format.format != "dsd") || !integral ||
            sampleRate <= 0 || sampleRate > 50000000 ||
            channels <= 0 || channels > 8 ||
            (format.format == "pcm" &&
             bitDepth != 16 && bitDepth != 24 && bitDepth != 32) ||
            (format.format == "dsd" && bitDepth != 1)) {
            sendJson(fd, buildErrorWithCode("invalid_request",
                                           "invalid diagnostic format"));
            return;
        }
        format.sampleRate = static_cast<uint32_t>(sampleRate);
        format.bitDepth = static_cast<uint32_t>(bitDepth);
        format.channels = static_cast<uint32_t>(channels);
        sendJson(fd, buildDiagnosticCommandJson(
                         m_callbacks.onDiagnosticStart(format), true, &format));
    } else if (cmd == CMD_DIAGNOSTIC_STOP) {
        if (!m_callbacks.onDiagnosticStop) {
            sendJson(fd, buildErrorWithCode("diagnostic_unavailable",
                                           "diagnostic stop is not available"));
            return;
        }
        sendJson(fd, buildDiagnosticCommandJson(m_callbacks.onDiagnosticStop(), false));
    } else {
        sendJson(fd, buildError("unknown command: " + cmd));
    }
}

std::string IPCServer::buildDiagnosticCommandJson(const DiagnosticSessionResult& result,
                                                  bool active,
                                                  const DiagnosticFormat* format) {
    if (!result.ok) {
        return buildErrorWithCode(result.errorCode.empty() ? "diagnostic_failed" : result.errorCode,
                                  result.error.empty() ? "diagnostic command failed" : result.error);
    }
    std::ostringstream json;
    json << "{\"ok\":true,\"diagnostic\":{\"active\":"
         << (active ? "true" : "false");
    if (active && format) {
        json << ",\"format\":\"" << format->format
             << "\",\"sampleRate\":" << format->sampleRate
             << ",\"bitDepth\":" << format->bitDepth
             << ",\"channels\":" << format->channels;
    }
    json << "}}";
    return json.str();
}

//=============================================================================
// Notifications
//=============================================================================

void IPCServer::notifyStateChange(const std::string& state) {
    std::string json = buildEvent("state_change", "\"transport\":\"" + state + "\"");
    broadcast(json);
}

void IPCServer::notifyBufferedState(const StatusSnapshot& status) {
    broadcastBestEffort(buildEvent("state_change", "\"transport\":" + quotedJson(status.transport) +
        ",\"path\":" + quotedJson(status.path) + bufferedIdentity(status)));
}

void IPCServer::notifyTrackChange(const std::string& path, uint32_t sampleRate, uint32_t bitDepth,
                                   uint32_t channels, const std::string& format, double duration, uint64_t generation) {
    char fields[1024];
    snprintf(fields, sizeof(fields),
        "\"sampleRate\":%u,\"bitDepth\":%u,\"channels\":%u,\"format\":\"%s\",\"duration\":%.1f",
        sampleRate, bitDepth, channels, format.c_str(), duration);
    auto message = std::string(fields) + ",\"path\":" + quotedJson(path);
    if (generation) message += ",\"generation\":" + std::to_string(generation);
    broadcastBestEffort(buildEvent("track_change", message));
}

void IPCServer::notifyPosition(double position, double duration) {
    // Use try_lock to avoid blocking the audio thread
    std::unique_lock<std::mutex> lock(m_mutex, std::try_to_lock);
    if (!lock.owns_lock()) return;  // Drop notification on contention (best-effort)

    if (m_connections.empty()) return;

    char buf[256];
    snprintf(buf, sizeof(buf),
        "{\"event\":\"position\",\"position\":%.1f,\"duration\":%.1f}", position, duration);
    std::string json(buf);

    for (auto& [fd, conn] : m_connections) {
        ::send(fd, json.c_str(), json.size(), MSG_NOSIGNAL | MSG_DONTWAIT);
        ::send(fd, "\n", 1, MSG_NOSIGNAL | MSG_DONTWAIT);
    }
}

void IPCServer::notifySeekComplete(double position, bool ok) {
    char fields[160];
    snprintf(fields, sizeof(fields),
        "\"position\":%.1f,\"ok\":%s", position, ok ? "true" : "false");
    broadcastBestEffort(buildEvent("seek_complete", fields));
}

void IPCServer::setCallbacks(const Callbacks& callbacks) {
    m_callbacks = callbacks;
}

void IPCServer::setDiagnosticCountersProvider(DiagnosticCountersProvider provider) {
    m_diagnosticCountersProvider = std::move(provider);
}

void IPCServer::setMaintenanceProvider(MaintenanceProvider provider) {
    m_maintenanceProvider = std::move(provider);
}

//=============================================================================
// Internal Helpers
//=============================================================================

void IPCServer::sendJson(int fd, const std::string& json) {
    std::string msg = json + "\n";
    ::send(fd, msg.c_str(), msg.size(), MSG_NOSIGNAL);
}

void IPCServer::broadcast(const std::string& json) {
    std::lock_guard<std::mutex> lock(m_mutex);

    if (m_connections.empty()) return;

    std::string msg = json + "\n";
    for (auto& [fd, conn] : m_connections) {
        ::send(fd, msg.c_str(), msg.size(), MSG_NOSIGNAL | MSG_DONTWAIT);
    }
}

void IPCServer::broadcastBestEffort(const std::string& json) {
    std::unique_lock<std::mutex> lock(m_mutex, std::try_to_lock);
    if (!lock.owns_lock()) return;

    if (m_connections.empty()) return;

    std::string msg = json + "\n";
    for (auto& [fd, conn] : m_connections) {
        ::send(fd, msg.c_str(), msg.size(), MSG_NOSIGNAL | MSG_DONTWAIT);
    }
}

void IPCServer::sendStatus(int fd) {
    if (!m_statusProvider) {
        sendJson(fd, buildError("status not available"));
        return;
    }

    StatusSnapshot snapshot = m_statusProvider();
    sendJson(fd, buildOkWithStatus(snapshot));
}

void IPCServer::sendDiagnosticCounters(int fd) {
    if (!m_diagnosticCountersProvider) {
        sendJson(fd, buildError("diagnostic_counters not available"));
        return;
    }

    const DiagnosticCounters counters = m_diagnosticCountersProvider();
    sendJson(fd, "{\"ok\":true,\"diagnostic_counters\":" +
                     buildDiagnosticCountersJson(counters) + "}");
}

void IPCServer::sendConfigSchema(int fd) {
    sendJson(fd, "{\"ok\":true,\"config_schema\":" +
                     buildConfigSchemaJson() + "}");
}

void IPCServer::sendConfigStatus(int fd) {
    if (!m_statusProvider) {
        sendJson(fd, buildError("config status not available"));
        return;
    }

    const StatusSnapshot snapshot = m_statusProvider();
    if (!snapshot.hasConfigStatus) {
        sendJson(fd, buildError("config status not available"));
        return;
    }
    sendJson(fd, "{\"ok\":true,\"config_status\":" +
                     buildConfigStatusJson(snapshot.configStatus) + "}");
}

//=============================================================================
// JSON Helpers
//=============================================================================

std::string IPCServer::buildStatusJson(const StatusSnapshot& s) {
    char buf[1024];
    snprintf(buf, sizeof(buf),
        "{\"transport\":\"%s\",\"position\":%.1f,\"duration\":%.1f,"
        "\"sampleRate\":%u,\"bitDepth\":%u,\"channels\":%u,\"format\":\"%s\","
        "\"dsdRate\":%d,\"bufferLevel\":%.2f,\"trackNumber\":%d,"
        "\"sinkOnline\":%s,\"sinkBitDepth\":%d,\"configSchemaVersion\":1",
        s.transport.c_str(), s.position, s.duration,
        s.sampleRate, s.bitDepth, s.channels, s.format.c_str(),
        s.dsdRate, s.bufferLevel, s.trackNumber,
        s.sinkOnline ? "true" : "false", s.sinkBitDepth);
    std::string result = std::string(buf) + ",\"path\":" + quotedJson(s.path);
    if (s.memoryPlaybackVersion) result += ",\"memoryPlaybackVersion\":" + std::to_string(s.memoryPlaybackVersion);
    if (s.generation) {
        result += bufferedIdentity(s);
        result += ",\"memoryCacheBytes\":" + std::to_string(s.memoryCacheBytes);
        result += ",\"memoryCachePeakBytes\":" + std::to_string(s.memoryCachePeakBytes);
    }
    return result + '}';
}

std::string IPCServer::buildDiagnosticCountersJson(const DiagnosticCounters& counters) {
    // schemaVersion 2 adds the nanosecond percentiles. The microsecond fields
    // are still emitted, rounded up, so a schema 1 consumer keeps working.
    return std::string("{\"schemaVersion\":2,\"sequence\":")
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
        + ",\"bufferLevelPermille\":" +
          std::to_string(counters.bufferLevelPermille)
        + ",\"online\":" + (counters.online ? "true" : "false")
        + "}";
}

std::string IPCServer::buildTargetsJson(const std::vector<TargetInfo>& targets) {
    // Build: {"ok":true,"targets":[...],"count":N}
    std::string json = "{\"ok\":true,\"targets\":[";

    for (size_t i = 0; i < targets.size(); i++) {
        const auto& t = targets[i];
        if (i > 0) json += ",";

        char buf[512];
        snprintf(buf, sizeof(buf),
            "{\"index\":%d,\"name\":\"%s\",\"output\":\"%s\","
            "\"portIn\":%u,\"portOut\":%u,\"multiport\":%s,"
            "\"config\":\"%s\",\"version\":%u,\"productId\":\"0x%lx\"}",
            t.index,
            t.name.c_str(),
            t.output.c_str(),
            t.portIn, t.portOut,
            t.multiport ? "true" : "false",
            t.config.c_str(),
            t.version,
            (unsigned long)t.productId);
        json += buf;
    }

    char tail[64];
    snprintf(tail, sizeof(tail), "],\"count\":%zu}", targets.size());
    json += tail;

    return json;
}

std::string IPCServer::buildOk() {
    return "{\"ok\":true}";
}

std::string IPCServer::buildOkWithStatus(const StatusSnapshot& s) {
    return "{\"ok\":true,\"status\":" + buildStatusJson(s) + "}";
}

std::string IPCServer::buildError(const std::string& message) {
    // Escape any quotes in the message (simple approach: replace " with ')
    std::string safe = message;
    std::replace(safe.begin(), safe.end(), '"', '\'');
    return "{\"ok\":false,\"error\":\"" + safe + "\"}";
}

std::string IPCServer::buildErrorWithCode(const std::string& code,
                                           const std::string& message) {
    std::string safeCode = code;
    std::string safeMessage = message;
    std::replace(safeCode.begin(), safeCode.end(), '"', '\'');
    std::replace(safeMessage.begin(), safeMessage.end(), '"', '\'');
    return "{\"ok\":false,\"errorCode\":\"" + safeCode +
           "\",\"error\":\"" + safeMessage + "\"}";
}

std::string IPCServer::buildEvent(const std::string& eventName, const std::string& fields) {
    return "{\"event\":\"" + eventName + "\"," + fields + "}";
}

//=============================================================================
// Minimal JSON Field Extractors
//=============================================================================

std::string IPCServer::jsonGetString(const std::string& json, const std::string& key) {
    // Find "key":"value" pattern
    std::string searchKey = "\"" + key + "\"";
    size_t keyPos = json.find(searchKey);
    if (keyPos == std::string::npos) return "";

    // Find the colon after the key
    size_t colonPos = json.find(':', keyPos + searchKey.size());
    if (colonPos == std::string::npos) return "";

    // Skip whitespace after colon
    size_t valueStart = colonPos + 1;
    while (valueStart < json.size() && (json[valueStart] == ' ' || json[valueStart] == '\t')) {
        valueStart++;
    }

    if (valueStart >= json.size()) return "";

    // String value
    if (json[valueStart] == '"') {
        size_t valueEnd = json.find('"', valueStart + 1);
        if (valueEnd == std::string::npos) return "";
        return json.substr(valueStart + 1, valueEnd - valueStart - 1);
    }

    // Non-string value (true, false, null, number) — return as string
    size_t valueEnd = valueStart;
    while (valueEnd < json.size() && json[valueEnd] != ',' && json[valueEnd] != '}') {
        valueEnd++;
    }
    std::string val = json.substr(valueStart, valueEnd - valueStart);
    // Trim whitespace
    while (!val.empty() && val.back() == ' ') val.pop_back();
    return val;
}

double IPCServer::jsonGetNumber(const std::string& json, const std::string& key, double defaultVal) {
    std::string val = jsonGetString(json, key);
    if (val.empty()) return defaultVal;
    try {
        return std::stod(val);
    } catch (...) {
        return defaultVal;
    }
}

bool IPCServer::jsonHasKey(const std::string& json, const std::string& key) {
    return json.find("\"" + key + "\"") != std::string::npos;
}
