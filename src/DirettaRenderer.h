/**
 * @file DirettaRenderer.h
 * @brief Diretta Host Daemon - IPC controlled audio renderer
 *
 * Refactored from DirettaRendererUPnP to provide Unix socket IPC interface
 * for external music player integration. Uses unified DirettaSync class.
 */

#pragma once

#include <memory>
#include <string>
#include <thread>
#include <atomic>
#include <mutex>
#include <condition_variable>
#include <chrono>
#include <iostream>

#include "DirettaConfig.h"

// Forward declarations
class AudioEngine;
class DirettaSync;
class DirettaDiagnosticSession;
struct AudioFormat;

#include "IPCServer.h"

class DirettaRenderer {
public:
    using Config = RendererApplicationConfig;

    DirettaRenderer(const Config& config);
    ~DirettaRenderer();

    bool start(std::atomic<bool>* stopSignal = nullptr);
    void stop();

    bool isRunning() const { return m_running; }

    /** @brief Dump runtime statistics (called by SIGUSR1 handler) */
    void dumpStats() const;

#ifdef DIRETTA_SYNC_DIAGNOSTIC_TEST_SEAMS
    void diagnosticsTestRecordSdkError();
    void diagnosticsTestDisableSync();
    IPCServer::StatusSnapshot diagnosticsTestBufferedTargetDisconnect(const std::string& path);
#endif

private:
    // Thread functions
    void audioThreadFunc();
    void positionThreadFunc();
    bool cleanupDisconnectedBufferedTarget();

    // Helper to wait for audio callback completion
    void waitForCallbackComplete();

    // Build status snapshot for IPC queries
    IPCServer::StatusSnapshot buildStatusSnapshot();

    // Select and connect to a Diretta target (disables previous if any)
    bool selectTarget(int targetIndex, std::atomic<bool>* stopSignal = nullptr);

    // Playback helpers. Call with m_mutex held.
    bool playPathLocked(const std::string& path, const std::string& metadata);
    bool setUriLocked(const std::string& path, const std::string& metadata, bool stopIfActive);
    bool queueNextLocked(const std::string& path, const std::string& metadata);
    bool clearNextLocked();
    bool playCurrentLocked();
    std::optional<IPCServer::BufferedCommandResult> bufferedCommand(
        const std::string& command, const std::string& path, const std::string& metadata,
        const std::optional<MemoryPlaybackOptions>& options);
    bool waitForOutputReadyLocked();
    void cleanupFailedPlaybackLocked();
    bool replaceAndPlayLocked(const std::string& path, const std::string& metadata);
    void stopForUriChangeLocked();

    // Configuration
    Config m_config;

    // Components
    std::unique_ptr<IPCServer> m_ipc;
    std::unique_ptr<AudioEngine> m_audioEngine;
    std::unique_ptr<DirettaSync> m_direttaSync;
    std::unique_ptr<DirettaDiagnosticSession> m_diagnosticSession;

    // Threads
    std::thread m_audioThread;
    std::thread m_positionThread;

    // State
    std::atomic<bool> m_running{false};
    std::mutex m_mutex;

    // Current track info
    std::string m_currentURI;
    std::string m_currentMetadata;
    std::string m_lastS24HintKey;
    MemoryPlaybackOptions m_memorySelection;

    // Callback synchronization (lock-free for hot path)
    std::atomic<bool> m_callbackRunning{false};
    std::atomic<bool> m_shutdownRequested{false};

    // DAC stabilization timing
    std::chrono::steady_clock::time_point m_lastStopTime;

    // Auto-release: free Diretta target after idle timeout for coexistence
    std::atomic<bool> m_idleTimerActive{false};
    std::atomic<bool> m_direttaReleased{false};
    // A target failure can coincide with a control command holding m_mutex.
    // Keep retrying cleanup after the one-shot audio callback returns so a
    // stale SDK session can never survive until daemon restart.
    std::atomic<bool> m_disconnectCleanupPending{false};
};
