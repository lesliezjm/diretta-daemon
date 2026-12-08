/**
 * @file DirettaRenderer.cpp
 * @brief Diretta Host Daemon - IPC controlled audio renderer
 *
 * Refactored from DirettaRendererUPnP. UPnP layer replaced with Unix socket IPC.
 * Audio callback, DirettaSync lifecycle, and flow control preserved exactly.
 */

#include "DirettaRenderer.h"
#include "DirettaSync.h"
#include "IPCServer.h"
#include "AudioEngine.h"
#include "DirettaDiagnosticSession.h"
#include <chrono>
#include <ctime>
#include <iomanip>
#include <sstream>
#include <fstream>
#include <functional>
#include <unistd.h>
#include <cstring>
#include <pthread.h>
#include <sched.h>

// Logging: uses centralized LogLevel system from LogLevel.h (included via DirettaSync.h)
// DEBUG_LOG kept as alias for backward compatibility within this file
#define DEBUG_LOG(x) LOG_DEBUG(x)

static bool pinThreadToCore(int core, const char* threadName) {
    cpu_set_t cpuset;
    CPU_ZERO(&cpuset);
    CPU_SET(core, &cpuset);
    int ret = pthread_setaffinity_np(pthread_self(), sizeof(cpu_set_t), &cpuset);
    if (ret != 0) {
        std::cerr << "[" << threadName << "] Failed to set CPU affinity to core "
                  << core << ": " << strerror(ret) << std::endl;
        return false;
    }
    std::cout << "[" << threadName << "] Pinned to CPU core " << core << std::endl;
    return true;
}

//=============================================================================
// Hybrid Flow Control Constants
//=============================================================================

namespace FlowControl {
    constexpr int MICROSLEEP_US = 500;                                    // 500µs micro-sleep (was 10ms)
    constexpr int MAX_WAIT_MS = 20;                                       // Max total wait time
    constexpr int MAX_RETRIES = MAX_WAIT_MS * 1000 / MICROSLEEP_US;       // 40 retries
}

//=============================================================================
// Auto-release: free Diretta target after idle for coexistence
//=============================================================================

static constexpr int IDLE_RELEASE_TIMEOUT_S = 5;

namespace {
size_t effectivePreloadBytes(int requestedMiB) {
    std::ifstream memory("/proc/meminfo");
    std::string line;
    uint64_t totalMiB = 0;
    uint64_t availableMiB = 0;
    bool haveTotal = false;
    bool haveAvailable = false;
    while (std::getline(memory, line)) {
        std::istringstream entry(line);
        std::string name;
        uint64_t kibibytes = 0;
        if (!(entry >> name >> kibibytes)) continue;
        if (name == "MemTotal:") {
            haveTotal = true;
            totalMiB = kibibytes / 1024;
        } else if (name == "MemAvailable:") {
            haveAvailable = true;
            availableMiB = kibibytes / 1024;
        }
    }
    uint64_t limitMiB = requestedMiB;
    if (haveTotal && haveAvailable) {
        const auto totalHeadroom = totalMiB > 1024 ? totalMiB - 1024 : 0;
        const auto availableHeadroom = availableMiB > 512 ? availableMiB - 512 : 0;
        const auto hostLimit = std::max<uint64_t>(256, std::min(totalHeadroom, availableHeadroom));
        limitMiB = std::min(limitMiB, hostLimit / 256 * 256);
    }
    return static_cast<size_t>(std::min<uint64_t>(limitMiB, SIZE_MAX / (1024 * 1024))) * 1024 * 1024;
}
}

//=============================================================================
// Constructor / Destructor
//=============================================================================

DirettaRenderer::DirettaRenderer(const Config& config)
    : m_config(config)
{
    DEBUG_LOG("[DirettaRenderer] Created");
}

DirettaRenderer::~DirettaRenderer() {
    stop();
    DEBUG_LOG("[DirettaRenderer] Destroyed");
}

void DirettaRenderer::waitForCallbackComplete() {
    m_shutdownRequested.store(true, std::memory_order_release);

    auto start = std::chrono::steady_clock::now();
    while (m_callbackRunning.load(std::memory_order_acquire) ||
           (m_audioEngine && m_audioEngine->bufferedOutputInFlight())) {
        std::this_thread::yield();
        auto elapsed = std::chrono::steady_clock::now() - start;
        if (elapsed > std::chrono::seconds(5)) {
            std::cerr << "[DirettaRenderer] CRITICAL: Callback timeout!" << std::endl;
            break;
        }
    }

    m_shutdownRequested.store(false, std::memory_order_release);
}

//=============================================================================
// Status Snapshot
//=============================================================================

IPCServer::StatusSnapshot DirettaRenderer::buildStatusSnapshot() {
    IPCServer::StatusSnapshot s;
    s.memoryPlaybackVersion = 1;

    if (m_direttaSync) {
        s.configStatus = m_direttaSync->getStatusSnapshot();
        s.hasConfigStatus = true;
    }

    if (!m_audioEngine) {
        s.transport = "stopped";
        return s;
    }

    auto state = m_audioEngine->getState();
    s.transport = (state == AudioEngine::State::PLAYING) ? "playing" :
                  (state == AudioEngine::State::PAUSED) ? "paused" : "stopped";

    const auto buffered = m_audioEngine->bufferedStatus();
    const auto& info = buffered.generation ? buffered.format : m_audioEngine->getCurrentTrackInfo();
    s.path = buffered.generation ? buffered.path : info.uri;
    s.position = buffered.generation ? buffered.position : m_audioEngine->getPosition();
    if (buffered.generation) {
        s.generation = buffered.generation;
        s.memoryCacheBytes = buffered.cacheBytes;
        s.memoryCachePeakBytes = buffered.peakCacheBytes;
        if (!buffered.ready && state == AudioEngine::State::PLAYING) s.transport = "buffering";
        if (buffered.finalizing) s.transport = "playing";
        if (buffered.eof && state == AudioEngine::State::STOPPED) s.endReason = "eof";
        s.error = buffered.error;
    }
    s.duration = (info.sampleRate > 0) ? static_cast<double>(info.duration) / info.sampleRate : 0.0;
    s.sampleRate = info.sampleRate;
    s.bitDepth = info.bitDepth;
    s.channels = info.channels;
    s.format = info.isDSD ? "DSD" : "PCM";
    s.dsdRate = info.isDSD ? info.dsdRate : 0;
    s.trackNumber = m_audioEngine->getTrackNumber();
    s.sinkOnline = s.hasConfigStatus && s.configStatus.runtime.online;
    s.sinkBitDepth = s.sinkOnline ? m_direttaSync->getSinkBitDepth() : 0;
    s.bufferLevel = s.sinkOnline ? m_direttaSync->getBufferLevel() : 0.0f;

    return s;
}

//=============================================================================
// Playback Helpers
//=============================================================================

void DirettaRenderer::stopForUriChangeLocked() {
    auto currentState = m_audioEngine->getState();
    if (currentState != AudioEngine::State::PLAYING &&
        currentState != AudioEngine::State::PAUSED) {
        return;
    }

    std::cout << "[DirettaRenderer] Auto-STOP before URI change" << std::endl;
    m_lastStopTime = std::chrono::steady_clock::now();

    m_audioEngine->stop();
    waitForCallbackComplete();

    if (m_direttaSync && m_direttaSync->isOpen()) {
        m_direttaSync->sendPreTransitionSilence();
        m_direttaSync->stopPlayback(true);
    }

    if (m_ipc) m_ipc->notifyStateChange("stopped");
}

bool DirettaRenderer::setUriLocked(const std::string& path, const std::string& metadata, bool stopIfActive) {
    if (!m_audioEngine || path.empty()) {
        return false;
    }

    if (stopIfActive) {
        stopForUriChangeLocked();
    }

    m_currentURI = path;
    m_currentMetadata = metadata;
    m_audioEngine->setCurrentURI(path, metadata);
    return true;
}

bool DirettaRenderer::queueNextLocked(const std::string& path, const std::string& metadata) {
    if (!m_audioEngine || path.empty()) {
        return false;
    }

    if (!m_currentURI.empty() && path == m_currentURI) {
        DEBUG_LOG("[DirettaRenderer] Next URI same as current, ignoring");
        return true;
    }

    std::cout << "[DirettaRenderer] Queue next: " << path << std::endl;
    m_audioEngine->setNextURI(path, metadata);
    return true;
}

bool DirettaRenderer::clearNextLocked() {
    if (!m_audioEngine) {
        return false;
    }
    std::cout << "[DirettaRenderer] Clear queued next track" << std::endl;
    m_audioEngine->clearNextURI();
    return true;
}

bool DirettaRenderer::playCurrentLocked() {
    if (!m_audioEngine || !m_direttaSync || m_currentURI.empty()) {
        return false;
    }

    if (!m_direttaSync->isEnabled()) {
        std::cerr << "[DirettaRenderer] No Diretta target selected" << std::endl;
        return false;
    }

    // A target reboot invalidates the SDK session without changing the IPC
    // connection to this daemon. Re-discover the same physical target identity
    // so playback recovers without restarting the host process.
    bool reconnected = false;
    bool reopenDecoderAfterReconnect = false;
    if (!m_direttaSync->isOnline()) {
        std::cout << "[DirettaRenderer] Target offline - rediscovering and reconnecting" << std::endl;

        auto engineState = m_audioEngine->getState();
        reopenDecoderAfterReconnect = engineState == AudioEngine::State::PLAYING ||
                                      engineState == AudioEngine::State::PAUSED;
        if (reopenDecoderAfterReconnect) {
            m_audioEngine->stop();
            waitForCallbackComplete();
        }

        if (!m_direttaSync->reconnectSelectedTarget()) {
            return false;
        }
        reconnected = true;
    }

    // The decoder may still be paused while the old SDK session has been
    // discarded. Reopen the current URI so AudioEngine invokes the output
    // callback instead of taking its decoder-only resume shortcut.
    if (reconnected && reopenDecoderAfterReconnect) {
        m_audioEngine->setCurrentURI(m_currentURI, m_currentMetadata, true);
    }

    m_idleTimerActive.store(false, std::memory_order_release);
    m_direttaReleased.store(false, std::memory_order_release);
    m_disconnectCleanupPending.store(false, std::memory_order_release);

    if (m_audioEngine->getState() == AudioEngine::State::PLAYING) {
        DEBUG_LOG("[DirettaRenderer] Already playing, ignoring play");
        return true;
    }

    if (m_direttaSync->isOpen() && m_direttaSync->isPaused()) {
        DEBUG_LOG("[DirettaRenderer] Resuming from pause");
        m_direttaSync->resumePlayback();
        if (!m_audioEngine->play()) {
            if (m_ipc) m_ipc->notifyStateChange("stopped");
            return false;
        }
        if (m_ipc) m_ipc->notifyStateChange("playing");
        return true;
    }

    if (!m_direttaSync->isOpen()) {
        DEBUG_LOG("[DirettaRenderer] Reopening track");
        m_audioEngine->setCurrentURI(m_currentURI, m_currentMetadata, true);
    }

    auto now = std::chrono::steady_clock::now();
    auto timeSinceStop = std::chrono::duration_cast<std::chrono::milliseconds>(now - m_lastStopTime);
    if (timeSinceStop.count() < 100) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    if (!m_audioEngine->play()) {
        std::cerr << "[DirettaRenderer] AudioEngine::play() failed" << std::endl;
        if (m_ipc) m_ipc->notifyStateChange("stopped");
        return false;
    }
    if (!waitForOutputReadyLocked()) {
        std::cerr << "[DirettaRenderer] Playback output did not become ready" << std::endl;
        cleanupFailedPlaybackLocked();
        return false;
    }

    if (m_ipc) m_ipc->notifyStateChange("playing");
    return true;
}

std::optional<IPCServer::BufferedCommandResult> DirettaRenderer::bufferedCommand(
    const std::string& command, const std::string& path, const std::string& metadata,
    const std::optional<MemoryPlaybackOptions>& options) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_audioEngine) return std::nullopt;
    using Result = IPCServer::BufferedCommandResult;
    const auto state = m_audioEngine->getState();
    if (command == "queue_next") {
        if (!m_audioEngine->hasBufferedSession() || state == AudioEngine::State::STOPPED) return std::nullopt;
        const auto generation = m_audioEngine->queueBuffered(path, metadata);
        return Result{generation != 0, generation};
    }
    if (command == "set_uri" || command == "play_now") {
        m_memorySelection = options.value_or(MemoryPlaybackOptions{});
        if (!m_memorySelection.enabled) return std::nullopt;
        if (!setUriLocked(path, metadata, true)) return Result{false};
        if (command == "set_uri") return Result{true};
    } else if (command == "play") {
        if (!path.empty()) return std::nullopt;
        if (state == AudioEngine::State::PAUSED && m_audioEngine->hasBufferedSession()) {
            if (m_direttaSync && m_direttaSync->isPaused()) m_direttaSync->resumePlayback();
            return Result{m_audioEngine->play(), m_audioEngine->bufferedStatus().generation};
        }
        if (state == AudioEngine::State::PLAYING && m_audioEngine->hasBufferedSession()) {
            return Result{true, m_audioEngine->bufferedStatus().generation};
        }
        if (options) m_memorySelection = *options;
        if (!m_memorySelection.enabled) return std::nullopt;
    }
    if (!m_direttaSync || !m_direttaSync->isEnabled() || m_currentURI.empty()) return Result{false};
    m_idleTimerActive.store(false);
    const auto generation = m_audioEngine->startBuffered(effectivePreloadBytes(m_memorySelection.loadingBufferMaxSize),
        [](const TrackInfo& info) { return info.isDSD ? DirettaBuffer::calculateDsdSamplesPerCall(info.sampleRate) : size_t{2048}; });
    return Result{generation != 0, generation};
}

bool DirettaRenderer::waitForOutputReadyLocked() {
    // Full format changes can rebuild the SDK connection before the normal
    // online wait begins. Keep this below the API's 15 second command timeout.
    constexpr auto OUTPUT_READY_TIMEOUT = std::chrono::seconds(12);
    auto deadline = std::chrono::steady_clock::now() + OUTPUT_READY_TIMEOUT;

    while (std::chrono::steady_clock::now() < deadline) {
        if (m_direttaSync->isPlaying() && m_direttaSync->isOnline()) {
            return true;
        }
        if (m_audioEngine->getState() == AudioEngine::State::STOPPED) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return false;
}

void DirettaRenderer::cleanupFailedPlaybackLocked() {
    if (m_audioEngine) {
        m_audioEngine->stop();
        waitForCallbackComplete();
    }
    if (m_direttaSync) {
        m_direttaSync->release();
    }
    m_direttaReleased.store(true, std::memory_order_release);
    m_idleTimerActive.store(false, std::memory_order_release);
    if (m_ipc) m_ipc->notifyStateChange("stopped");
}

bool DirettaRenderer::replaceAndPlayLocked(const std::string& path, const std::string& metadata) {
    if (!setUriLocked(path, metadata, true)) {
        return false;
    }
    return playCurrentLocked();
}

bool DirettaRenderer::playPathLocked(const std::string& path, const std::string& metadata) {
    if (!m_audioEngine || path.empty()) {
        return false;
    }

    auto currentState = m_audioEngine->getState();
    if (currentState == AudioEngine::State::PLAYING) {
        if (path == m_currentURI) {
            DEBUG_LOG("[DirettaRenderer] Same path already playing, ignoring play(path)");
            return true;
        }
        return queueNextLocked(path, metadata);
    }

    if (currentState == AudioEngine::State::PAUSED && path == m_currentURI) {
        return playCurrentLocked();
    }

    return replaceAndPlayLocked(path, metadata);
}

//=============================================================================
// Start
//=============================================================================

bool DirettaRenderer::start(std::atomic<bool>* stopSignal) {
    if (m_running) {
        std::cerr << "[DirettaRenderer] Already running" << std::endl;
        return false;
    }

    DEBUG_LOG("[DirettaRenderer] Starting...");

    try {
        //=====================================================================
        // Create and enable DirettaSync (PRESERVED EXACTLY)
        //=====================================================================

        m_direttaSync = std::make_unique<DirettaSync>();
        m_direttaSync->setTargetIndex(m_config.targetIndex);

        const DirettaConfig& syncConfig = m_config.diretta;

        // Log non-default SDK settings
        std::cout << "[DirettaRenderer] Thread mode: " << syncConfig.threadMode << std::endl;
        std::cout << "[DirettaRenderer] Cycle time: " << syncConfig.cycleTimeUs
                  << " us (" << (syncConfig.cycleTimeAuto ? "auto" : "override") << ")" << std::endl;
        std::cout << "[DirettaRenderer] Info cycle: " << syncConfig.infoCycleUs << " us" << std::endl;
        std::cout << "[DirettaRenderer] Cycle min time: " << syncConfig.cycleMinTimeUs << " us" << std::endl;
        std::cout << "[DirettaRenderer] Transfer mode: " << transferModeName(syncConfig.transferMode) << std::endl;
        std::cout << "[DirettaRenderer] MTU override: " << syncConfig.mtu << std::endl;
        std::cout << "[DirettaRenderer] Target profile limit: " << syncConfig.targetProfileLimitTimeUs
                  << " us (" << (syncConfig.targetProfileLimitTimeUs > 0 ? "TargetProfile" : "SelfProfile") << ")" << std::endl;
        std::cout << "[DirettaRenderer] PCM output mode: " << pcmOutputModeName(syncConfig.pcmOutputMode) << std::endl;
        if (syncConfig.cpuAudio >= 0)
            std::cout << "[DirettaRenderer] CPU audio (Diretta worker): core " << syncConfig.cpuAudio << std::endl;
        if (syncConfig.cpuOther >= 0)
            std::cout << "[DirettaRenderer] CPU other (decode/IPC): core " << syncConfig.cpuOther << std::endl;

        // If target specified at startup, enable immediately (backward compat)
        // Otherwise, daemon starts idle — use select_target via IPC
        if (m_config.targetIndex >= 0) {
            if (!selectTarget(m_config.targetIndex, stopSignal)) {
                return false;
            }
        } else {
            std::cout << "[DirettaRenderer] No target specified — use IPC select_target to choose" << std::endl;
        }

        //=====================================================================
        // Create IPC Server (replaces UPnPDevice)
        //=====================================================================

        m_ipc = std::make_unique<IPCServer>();
        m_ipc->setDiagnosticCountersProvider([this]() {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (!m_direttaSync) {
                return DiagnosticCounters{};
            }
            return m_direttaSync->diagnosticCounters();
        });

        // Create AudioEngine
        m_audioEngine = std::make_unique<AudioEngine>();

        m_diagnosticSession = std::make_unique<DirettaDiagnosticSession>(
            DirettaDiagnosticSession::Transport{
                [this]() {
                    return m_audioEngine &&
                           m_audioEngine->getState() != AudioEngine::State::STOPPED;
                },
                [this](const DiagnosticFormat& request) {
                    if (!m_direttaSync || !m_direttaSync->isEnabled()) return false;
                    AudioFormat format(request.sampleRate, request.bitDepth, request.channels);
                    format.isDSD = request.format == "dsd";
                    if (format.isDSD) {
                        format.bitDepth = 1;
                        format.dsdFormat = AudioFormat::DSDFormat::DSF;
                    }
                    return m_direttaSync->open(format);
                },
                [this](const uint8_t* data, size_t, size_t samples) {
                    return m_direttaSync ? m_direttaSync->sendAudio(data, samples) : 0U;
                },
                [this]() {
                    if (m_direttaSync && m_direttaSync->isPlaying()) {
                        m_direttaSync->stopPlayback(false);
                    }
                }
            });
        m_ipc->setMaintenanceProvider([this]() {
            return m_diagnosticSession && m_diagnosticSession->active();
        });

        //=====================================================================
        // Audio Callback (PRESERVED EXACTLY)
        //=====================================================================

        m_audioEngine->setAudioCallback(
            [this](const AudioBuffer& buffer, size_t samples,
                   uint32_t sampleRate, uint32_t bitDepth, uint32_t channels) -> bool {

                // Check if shutdown requested (avoid work during teardown)
                if (m_shutdownRequested.load(std::memory_order_acquire)) {
                    return false;
                }

                // Lightweight atomic flag (no syscalls in hot path)
                m_callbackRunning.store(true, std::memory_order_release);
                struct Guard {
                    std::atomic<bool>& flag;
                    ~Guard() { flag.store(false, std::memory_order_release); }
                } guard{m_callbackRunning};

                const TrackInfo& trackInfo = m_audioEngine->getCurrentTrackInfo();

                // Build format
                AudioFormat format(sampleRate, bitDepth, channels);
                format.isDSD = trackInfo.isDSD;
                format.isCompressed = trackInfo.isCompressed;
                format.isRemoteStream = trackInfo.isRemoteStream;

                if (trackInfo.isDSD) {
                    format.bitDepth = 1;
                    // Use detected source format (from file extension or codec)
                    if (trackInfo.dsdSourceFormat == TrackInfo::DSDSourceFormat::DSF) {
                        format.dsdFormat = AudioFormat::DSDFormat::DSF;
                        DEBUG_LOG("[Callback] DSD format: DSF (LSB first)");
                    } else if (trackInfo.dsdSourceFormat == TrackInfo::DSDSourceFormat::DFF) {
                        format.dsdFormat = AudioFormat::DSDFormat::DFF;
                        DEBUG_LOG("[Callback] DSD format: DFF (MSB first)");
                    } else {
                        // Fallback to codec string if detection failed
                        format.dsdFormat = (trackInfo.codec.find("lsb") != std::string::npos)
                            ? AudioFormat::DSDFormat::DSF
                            : AudioFormat::DSDFormat::DFF;
                        DEBUG_LOG("[Callback] DSD format: "
                                  << (format.dsdFormat == AudioFormat::DSDFormat::DSF ? "DSF" : "DFF")
                                  << " (from codec fallback)");
                    }
                }

                // Open/resume connection if needed
                // Check isPlaying() not isOpen() - after stopPlayback(), isOpen() is true
                // but we still need to call open() to trigger quick resume
                //
                // CRITICAL FIX: Also check for format changes!
                // When transitioning DSD→PCM (or vice versa), DirettaSync may still be
                // "playing" but with the wrong format. We must call open() to reconfigure.
                bool needsOpen = !m_direttaSync->isPlaying();
                const auto outputGeneration = m_audioEngine->bufferedOutputGeneration();
                const auto outputCancelled = [&] {
                    return outputGeneration && (m_audioEngine->getTrackGeneration() != outputGeneration ||
                        m_audioEngine->getState() == AudioEngine::State::STOPPED);
                };

                if (!needsOpen && m_direttaSync->isOpen()) {
                    // Check if format has changed
                    const AudioFormat& currentSyncFormat = m_direttaSync->getFormat();
                    bool formatChanged = (currentSyncFormat.sampleRate != format.sampleRate ||
                                         currentSyncFormat.bitDepth != format.bitDepth ||
                                         currentSyncFormat.channels != format.channels ||
                                         currentSyncFormat.isDSD != format.isDSD ||
                                         (format.isDSD && currentSyncFormat.dsdFormat != format.dsdFormat));
                    if (formatChanged) {
                        std::cout << "[Callback] FORMAT CHANGE DETECTED!" << std::endl;
                        std::cout << "[Callback]   Old: " << currentSyncFormat.sampleRate << "Hz/"
                                  << currentSyncFormat.bitDepth << "bit "
                                  << (currentSyncFormat.isDSD ? "DSD" : "PCM") << std::endl;
                        std::cout << "[Callback]   New: " << format.sampleRate << "Hz/"
                                  << format.bitDepth << "bit "
                                  << (format.isDSD ? "DSD" : "PCM") << std::endl;

                        // v2.0.1 FIX: Use stopPlayback(false) to send silence before stopping
                        // This flushes the Diretta pipeline and prevents crackling on format transitions
                        // With immediate=true, no silence was sent, causing DAC sync issues
                        if (format.isDSD && currentSyncFormat.isDSD && currentSyncFormat.dsdFormat != format.dsdFormat) {
                            if (!m_direttaSync->release()) return false;
                        } else {
                            m_direttaSync->stopPlayback(false);
                        }
                        needsOpen = true;
                    }
                }

                if (needsOpen) {
                    if (outputGeneration && m_direttaReleased.load() && !m_direttaSync->isOnline() &&
                        !m_direttaSync->reconnectSelectedTarget()) return false;
                    if (outputCancelled()) {
                        m_direttaReleased.store(m_direttaSync->release());
                        return false;
                    }
                    if (!m_direttaSync->open(format)) {
                        std::cerr << "[Callback] Failed to open DirettaSync" << std::endl;
                        return false;
                    }
                    if (outputCancelled()) {
                        m_direttaReleased.store(m_direttaSync->release());
                        return false;
                    }
                    m_direttaReleased.store(false);
                    m_lastS24HintKey.clear();
                }
                if (outputCancelled()) return false;

                // Propagate S24 alignment hint once per PCM track, even when
                // gapless/same-format promotion avoids a DirettaSync::open().
                std::string s24HintKey = trackInfo.uri + "|" +
                    std::to_string(sampleRate) + "|" +
                    std::to_string(bitDepth) + "|" +
                    std::to_string(channels);
                if (!format.isDSD && s24HintKey != m_lastS24HintKey) {
                    m_lastS24HintKey = s24HintKey;
                    if (bitDepth == 24 &&
                        trackInfo.s24Alignment != TrackInfo::S24Alignment::Unknown) {
                        DirettaRingBuffer::S24PackMode hint =
                            (trackInfo.s24Alignment == TrackInfo::S24Alignment::LsbAligned)
                                ? DirettaRingBuffer::S24PackMode::LsbAligned
                                : DirettaRingBuffer::S24PackMode::MsbAligned;
                        m_direttaSync->setS24PackModeHint(hint);
                        DEBUG_LOG("[Callback] Set S24 hint: "
                                  << (hint == DirettaRingBuffer::S24PackMode::LsbAligned ? "LSB" : "MSB"));
                    } else {
                        m_direttaSync->resetS24PackMode();
                    }
                }

                // Send audio (DirettaSync handles all format conversions)
                if (trackInfo.isDSD) {
                    // DSD: Atomic send with event-based flow control (G1)
                    // Uses condition variable instead of blocking 5ms sleep
                    // Reduces jitter from ±2.5ms to ±50µs
                    int retryCount = 0;
                    const int maxRetries = 20;  // Reduced: each wait is ~500µs max
                    size_t sent = 0;

                    while (sent == 0 && retryCount < maxRetries) {
                        sent = m_direttaSync->sendAudio(buffer.data(), samples);

                        if (sent == 0) {
                            // Event-based wait: wake on space available or 500µs timeout
                            std::unique_lock<std::mutex> lock(m_direttaSync->getFlowMutex());
                            m_direttaSync->waitForSpace(lock, std::chrono::microseconds(500));
                            retryCount++;
                        }
                    }

                    if (sent == 0) {
                        std::cerr << "[Callback] DSD timeout after " << retryCount << " retries" << std::endl;
                        return false;
                    }
                } else {
                    // PCM: Incremental send with hybrid flow control
                    const uint8_t* audioData = buffer.data();
                    size_t remainingSamples = samples;
                    size_t bytesPerSample = (bitDepth == 24 || bitDepth == 32)
                        ? 4 * channels : (bitDepth / 8) * channels;

                    int retryCount = 0;

                    while (remainingSamples > 0 && retryCount < FlowControl::MAX_RETRIES) {
                        size_t sent = m_direttaSync->sendAudio(audioData, remainingSamples);

                        if (sent > 0) {
                            size_t samplesConsumed = sent / bytesPerSample;
                            remainingSamples -= samplesConsumed;
                            audioData += sent;
                            retryCount = 0;
                        } else {
                            // Backpressure or a short reconfiguration window. Never
                            // report success for an unsent block: AudioEngine would
                            // otherwise advance position and discard the samples.
                            std::this_thread::sleep_for(std::chrono::microseconds(FlowControl::MICROSLEEP_US));
                            retryCount++;
                        }
                    }

                    if (remainingSamples > 0) {
                        std::cerr << "[Callback] PCM output unavailable after "
                                  << retryCount << " retries" << std::endl;
                        return false;
                    }
                }

                return true;
            }
        );

        //=====================================================================
        // Track Change Callback (notification target changed: m_ipc)
        //=====================================================================

        m_audioEngine->setTrackChangeCallback(
            [this](int trackNumber, const TrackInfo& info, const std::string& uri, const std::string& metadata) {
                // Keep DirettaRenderer URI in sync with AudioEngine
                // try_to_lock: avoids deadlock when called from onPlay → play() → openCurrentTrack()
                {
                    std::unique_lock<std::mutex> lock(m_mutex, std::try_to_lock);
                    if (lock.owns_lock()) {
                        m_currentURI = uri;
                        m_currentMetadata = metadata;
                    }
                }

                if (g_verbose) {
                    std::cout << "[DirettaRenderer] Track " << trackNumber << ": " << info.codec;
                    if (info.isDSD) {
                        std::cout << " DSD" << info.dsdRate << " (" << info.sampleRate << "Hz)";
                    } else {
                        std::cout << " " << info.sampleRate << "Hz/" << info.bitDepth << "bit";
                    }
                    std::cout << "/" << info.channels << "ch" << std::endl;
                }

                // Notify IPC clients of track change
                double durationSec = (info.sampleRate > 0) ? static_cast<double>(info.duration) / info.sampleRate : 0.0;
                std::string fmt = info.isDSD ? "DSD" : "PCM";
                if (m_ipc) {
                    const auto buffered = m_audioEngine->hasBufferedSession()
                        ? m_audioEngine->bufferedStatus() : AudioEngine::BufferedStatus{};
                    if (!buffered.generation || buffered.path == uri) {
                        m_ipc->notifyTrackChange(uri, info.sampleRate, info.bitDepth, info.channels, fmt, durationSec,
                                                 buffered.generation);
                    }
                }
            }
        );

        //=====================================================================
        // Track End Callback (notification target changed: m_ipc)
        //=====================================================================

        m_audioEngine->setTrackEndCallback([this](uint64_t endedGeneration) {
            // AudioEngine releases its mutex before this callback. Taking the
            // renderer mutex serializes target release with PlayNow/select
            // commands. If a newer command won the race, it is authoritative
            // and this stale EOF callback must not tear down the new stream.
            std::lock_guard<std::mutex> rendererLock(m_mutex);
            if (!m_audioEngine || m_audioEngine->getTrackGeneration() != endedGeneration ||
                m_audioEngine->getState() != AudioEngine::State::STOPPED) {
                DEBUG_LOG("[DirettaRenderer] Track-end cleanup superseded by a new command");
                return;
            }
            std::cout << "[DirettaRenderer] Track ended naturally" << std::endl;

            // AudioEngine transitions to STOPPED before invoking this callback.
            // Mark the following SDK shutdown as intentional before release()
            // takes the sink offline, otherwise the audio thread can mistake a
            // normal playlist end for a target disconnect.
            m_direttaReleased.store(true, std::memory_order_release);
            m_idleTimerActive.store(false, std::memory_order_release);
            m_disconnectCleanupPending.store(false, std::memory_order_release);

            if (m_direttaSync) {
                // Wait for ring buffer to drain before stopping.
                if (m_direttaSync->isPlaying()) {
                    auto drainStart = std::chrono::steady_clock::now();
                    constexpr int DRAIN_TIMEOUT_MS = 2000;
                    constexpr float DRAIN_THRESHOLD = 0.01f;

                    while (m_direttaSync->isPlaying()) {
                        float level = m_direttaSync->getBufferLevel();
                        if (level < DRAIN_THRESHOLD) break;

                        auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - drainStart);
                        if (elapsed.count() >= DRAIN_TIMEOUT_MS) {
                            std::cerr << "[DirettaRenderer] Drain timeout ("
                                      << DRAIN_TIMEOUT_MS << "ms), level=" << level << std::endl;
                            break;
                        }
                        std::this_thread::sleep_for(std::chrono::milliseconds(5));
                    }
                }

                // Stop with silence tail for clean DAC shutdown
                m_direttaSync->stopPlayback(false);

                // Fully release the Diretta target on playlist end
                m_direttaSync->release();
            }

            // Notify IPC clients that track finished
            if (m_ipc) {
                m_ipc->notifyStateChange("stopped");
            }
        });

        m_audioEngine->setBufferedTransitionReady([this](const TrackInfo& current, const TrackInfo& next) {
            const bool sameFormat = current.sampleRate == next.sampleRate && current.bitDepth == next.bitDepth &&
                current.channels == next.channels && current.isDSD == next.isDSD &&
                (!current.isDSD || current.dsdSourceFormat == next.dsdSourceFormat);
            return sameFormat || !m_direttaSync || !m_direttaSync->isOnline() || m_direttaSync->getBufferLevel() < 0.01f;
        });

        m_audioEngine->setSeekCompleteCallback([this](double position, bool ok) {
            if (m_ipc) {
                m_ipc->notifySeekComplete(position, ok);
            }
        });

        //=====================================================================
        // IPC Command Handlers (replace UPnP callbacks)
        //=====================================================================

        IPCServer::Callbacks ipcCallbacks;
        ipcCallbacks.onBufferedCommand = [this](const auto& command, const auto& path, const auto& metadata,
                                                const auto& options) {
            return bufferedCommand(command, path, metadata, options);
        };

        ipcCallbacks.onDiagnosticStart = [this](const DiagnosticFormat& format) {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (!m_diagnosticSession) {
                return DiagnosticSessionResult{false, "diagnostic_unavailable",
                                               "diagnostic session is unavailable"};
            }
            return m_diagnosticSession->start(format);
        };

        ipcCallbacks.onDiagnosticStop = [this]() {
            if (!m_diagnosticSession) {
                return DiagnosticSessionResult{true, {}, {}};
            }
            m_diagnosticSession->stop();
            return DiagnosticSessionResult{true, {}, {}};
        };

        ipcCallbacks.onReadDeviceSettings = [this](DeviceSettingScope scope, bool defaults) {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (!m_direttaSync) {
                DeviceSettingsReadResult result;
                result.scope = scope;
                result.errorCode = "target_unavailable";
                result.error = "no Diretta target is selected";
                return result;
            }
            return m_direttaSync->readDeviceSettings(scope, defaults);
        };

        ipcCallbacks.onApplyDeviceSettings = [this](
            DeviceSettingScope scope, const std::string& baselineHash,
            const std::vector<DeviceSettingChange>& changes) {
            std::lock_guard<std::mutex> lock(m_mutex);
            DeviceSettingsApplyResult unavailable;
            unavailable.scope = scope;
            unavailable.baselineHash = baselineHash;
            if (m_audioEngine &&
                m_audioEngine->getState() != AudioEngine::State::STOPPED) {
                unavailable.errorCode = "playback_active";
                unavailable.error =
                    "device settings can only be applied while stopped";
                return unavailable;
            }
            if (!m_direttaSync) {
                unavailable.errorCode = "target_unavailable";
                unavailable.error = "no Diretta target is selected";
                return unavailable;
            }
            return m_direttaSync->applyDeviceSettings(scope, baselineHash, changes);
        };

        ipcCallbacks.onPlay = [this](const std::string& path, const std::string& metadata) -> bool {
            std::cout << "[DirettaRenderer] Play: " << path << std::endl;
            std::lock_guard<std::mutex> lock(m_mutex);
            return playPathLocked(path, metadata);
        };

        ipcCallbacks.onSetUri = [this](const std::string& path, const std::string& metadata) -> bool {
            std::cout << "[DirettaRenderer] Set URI: " << path << std::endl;
            std::lock_guard<std::mutex> lock(m_mutex);
            return setUriLocked(path, metadata, true);
        };

        ipcCallbacks.onQueueNext = [this](const std::string& path, const std::string& metadata) -> bool {
            std::lock_guard<std::mutex> lock(m_mutex);
            return queueNextLocked(path, metadata);
        };

        ipcCallbacks.onClearNext = [this]() -> bool {
            std::lock_guard<std::mutex> lock(m_mutex);
            return clearNextLocked();
        };

        ipcCallbacks.onPlayNow = [this](const std::string& path, const std::string& metadata) -> bool {
            std::cout << "[DirettaRenderer] Play now: " << path << std::endl;
            std::lock_guard<std::mutex> lock(m_mutex);
            return replaceAndPlayLocked(path, metadata);
        };

        ipcCallbacks.onResume = [this]() -> bool {
            std::cout << "[DirettaRenderer] Resume" << std::endl;
            std::lock_guard<std::mutex> lock(m_mutex);
            return playCurrentLocked();
        };

        ipcCallbacks.onPause = [this]() {
            std::lock_guard<std::mutex> lock(m_mutex);
            std::cout << "[DirettaRenderer] Pause" << std::endl;

            if (m_audioEngine) {
                m_audioEngine->pause();
            }
            if (m_direttaSync && m_direttaSync->isPlaying()) {
                m_direttaSync->pausePlayback();
            }
            if (m_ipc) m_ipc->notifyStateChange("paused");
        };

        ipcCallbacks.onStop = [this]() -> bool {
            std::lock_guard<std::mutex> lock(m_mutex);

            std::cout << "[DirettaRenderer] Stop" << std::endl;
            std::cout << "════════════════════════════════════════" << std::endl;

            m_lastStopTime = std::chrono::steady_clock::now();

            m_audioEngine->stop();
            waitForCallbackComplete();

            if (!m_currentURI.empty()) {
                m_audioEngine->setCurrentURI(m_currentURI, m_currentMetadata, true);
            }

            if (m_direttaSync) {
                if (m_direttaSync->isOpen()) m_direttaSync->stopPlayback(false);
                if (!m_direttaSync->release()) return false;
            }

            if (m_ipc) m_ipc->notifyStateChange("stopped");

            // Explicit STOP must release the target immediately so another host
            // can acquire it and so a subsequent target reboot starts cleanly.
            m_direttaReleased.store(true, std::memory_order_release);
            m_idleTimerActive.store(false, std::memory_order_release);
            m_disconnectCleanupPending.store(false, std::memory_order_release);
            return true;
        };

        ipcCallbacks.onSeek = [this](double seconds) -> bool {
            std::lock_guard<std::mutex> lock(m_mutex);
            std::cout << "[DirettaRenderer] Seek: " << seconds << "s" << std::endl;

            if (m_audioEngine) {
                if (m_audioEngine->hasBufferedSession() && m_audioEngine->getState() == AudioEngine::State::PLAYING) {
                    m_audioEngine->pause();
                    waitForCallbackComplete();
                    if (m_direttaSync && m_direttaSync->isPlaying()) m_direttaSync->pausePlayback();
                    const bool accepted = m_audioEngine->seek(seconds);
                    if (m_direttaSync && m_direttaSync->isPaused()) m_direttaSync->resumePlayback();
                    m_audioEngine->play();
                    return accepted;
                }
                return m_audioEngine->seek(seconds);
            }
            return false;
        };

        ipcCallbacks.onShutdown = [this]() {
            std::cout << "[DirettaRenderer] Shutdown requested via IPC" << std::endl;
            // Trigger main loop exit by setting running to false
            m_running = false;
        };

        ipcCallbacks.onDiscoverTargets = []() -> IPCServer::DiscoverResult {
            auto raw = DirettaSync::discoverTargetsDetailed();
            IPCServer::DiscoverResult result;
            result.ok = raw.ok;
            result.error = raw.error;
            result.error_code = raw.error_code;
            result.targets.reserve(raw.targets.size());
            for (const auto& t : raw.targets) {
                result.targets.push_back({t.index, t.name, t.output, t.portIn, t.portOut,
                                          t.multiport, t.config, t.version, t.productId});
            }
            return result;
        };

        ipcCallbacks.onSelectTarget = [this](int targetIndex) -> bool {
            std::lock_guard<std::mutex> lock(m_mutex);
            return selectTarget(targetIndex);
        };

        m_ipc->setCallbacks(ipcCallbacks);

        // Start IPC server
        if (!m_ipc->start(m_config.socketPath, [this]() { return buildStatusSnapshot(); })) {
            std::cerr << "[DirettaRenderer] Failed to start IPC server on " << m_config.socketPath << std::endl;
            return false;
        }

        // Start threads
        m_running = true;
        m_audioThread = std::thread(&DirettaRenderer::audioThreadFunc, this);
        m_positionThread = std::thread(&DirettaRenderer::positionThreadFunc, this);

        std::cout << "[DirettaRenderer] Started (IPC: " << m_config.socketPath << ")" << std::endl;
        return true;

    } catch (const std::exception& e) {
        std::cerr << "[DirettaRenderer] Exception: " << e.what() << std::endl;
        stop();
        return false;
    }
}

#ifdef DIRETTA_SYNC_DIAGNOSTIC_TEST_SEAMS
void DirettaRenderer::diagnosticsTestRecordSdkError() {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_direttaSync) {
        m_direttaSync->diagnosticsTestRecordSdkError();
    }
}

void DirettaRenderer::diagnosticsTestDisableSync() {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_direttaSync) {
        m_direttaSync->disable();
    }
}

IPCServer::StatusSnapshot DirettaRenderer::diagnosticsTestBufferedTargetDisconnect(const std::string& path) {
    m_direttaSync = std::make_unique<DirettaSync>();
    m_audioEngine = std::make_unique<AudioEngine>();
    m_audioEngine->setCurrentURI(path, {});
    m_audioEngine->startBuffered(256 * 1024, [](const TrackInfo&) { return size_t{2048}; });
    m_audioEngine->pause();
    m_direttaSync->diagnosticsTestSetOpen(true);
    cleanupDisconnectedBufferedTarget();
    return buildStatusSnapshot();
}
#endif

//=============================================================================
// Target Selection
//=============================================================================

bool DirettaRenderer::selectTarget(int targetIndex, std::atomic<bool>* stopSignal) {
    std::cout << "[DirettaRenderer] Selecting target #" << (targetIndex + 1) << "..." << std::endl;

    // A target switch supersedes any EOF cleanup that is waiting to acquire
    // m_mutex after AudioEngine released its own lock.
    if (m_audioEngine) {
        m_audioEngine->invalidateTrackEnd();
        if (m_audioEngine->hasBufferedSession()) {
            m_audioEngine->stop();
            waitForCallbackComplete();
        }
    }

    // Disable existing connection if any
    if (m_direttaSync) {
        if (!m_direttaSync->disable()) return false;
    }

    m_direttaSync->setTargetIndex(targetIndex);

    if (!m_direttaSync->enable(m_config.diretta, stopSignal)) {
        std::cerr << "[DirettaRenderer] Failed to enable target #" << (targetIndex + 1) << std::endl;
        return false;
    }

    std::cout << "[DirettaRenderer] Target #" << (targetIndex + 1) << " connected" << std::endl;
    m_disconnectCleanupPending.store(false, std::memory_order_release);

    // Pre-connect warmup to eliminate first-play glitch
    {
        AudioFormat warmupFmt;
        warmupFmt.sampleRate = 44100;
        warmupFmt.bitDepth = 16;
        if (m_config.diretta.pcmOutputMode == PcmOutputMode::FORCE_24) {
            warmupFmt.bitDepth = 24;
        } else if (m_config.diretta.pcmOutputMode == PcmOutputMode::FORCE_32 ||
                   m_config.diretta.pcmOutputMode == PcmOutputMode::PREFER_32) {
            warmupFmt.bitDepth = 32;
        }
        warmupFmt.channels = 2;
        warmupFmt.isDSD = false;
        std::cout << "[DirettaRenderer] Pre-connecting (warmup "
                  << warmupFmt.bitDepth << "-bit)..." << std::endl;
        if (m_direttaSync->open(warmupFmt)) {
            m_direttaSync->stopPlayback(true);
            m_lastStopTime = std::chrono::steady_clock::now();
            std::cout << "[DirettaRenderer] Warmup done" << std::endl;
        } else {
            std::cerr << "[DirettaRenderer] Warmup failed - target is not ready" << std::endl;
            m_direttaSync->disable();
            return false;
        }
    }

    return true;
}

//=============================================================================
// Stop
//=============================================================================

void DirettaRenderer::dumpStats() const {
    if (m_direttaSync) {
        m_direttaSync->dumpStats();
    }
}

void DirettaRenderer::stop() {
    if (!m_running) return;

    DEBUG_LOG("[DirettaRenderer] Stopping...");

    m_running = false;

    if (m_audioEngine) {
        m_audioEngine->stop();
    }

    if (m_diagnosticSession) {
        m_diagnosticSession->stop();
    }

    if (m_direttaSync) {
        m_direttaSync->disable();
    }

    if (m_ipc) {
        m_ipc->stop();
    }

    if (m_audioThread.joinable()) m_audioThread.join();
    if (m_positionThread.joinable()) m_positionThread.join();

    DEBUG_LOG("[DirettaRenderer] Stopped");
}

//=============================================================================
// Thread Functions
//=============================================================================

bool DirettaRenderer::cleanupDisconnectedBufferedTarget() {
    if (m_audioEngine->getState() == AudioEngine::State::STOPPED || !m_direttaSync ||
        !m_direttaSync->isOpen() || m_direttaReleased.load() || m_direttaSync->isOnline()) return false;

    std::unique_lock<std::mutex> lock(m_mutex, std::try_to_lock);
    if (lock.owns_lock() && m_audioEngine->hasBufferedSession() &&
        m_audioEngine->getState() != AudioEngine::State::STOPPED && m_direttaSync->isOpen() &&
        !m_direttaReleased.load() && !m_direttaSync->isOnline()) {
        m_audioEngine->failBufferedOutput("Diretta Target disconnected");
        m_direttaSync->resetDisconnected();
        m_direttaReleased.store(true);
        m_idleTimerActive.store(false);
    }
    return true;
}

void DirettaRenderer::audioThreadFunc() {
    if (m_config.diretta.cpuOther >= 0) pinThreadToCore(m_config.diretta.cpuOther, "Audio Thread");
    DEBUG_LOG("[Audio Thread] Started");

    // Buffer-level flow control thresholds (like MPD's Delay() approach)
    constexpr float BUFFER_HIGH_THRESHOLD = 0.5f;  // Throttle when >50% full
    constexpr float BUFFER_LOW_THRESHOLD = 0.25f;  // Warn when <25% full

    uint32_t lastSampleRate = 0;
    size_t currentSamplesPerCall = 8192;

    auto tryCleanupDisconnectedTarget = [this]() {
        if (!m_disconnectCleanupPending.load(std::memory_order_acquire)) {
            return;
        }

        std::unique_lock<std::mutex> lock(m_mutex, std::try_to_lock);
        if (!lock.owns_lock()) {
            return;
        }
        if (!m_disconnectCleanupPending.exchange(false, std::memory_order_acq_rel)) {
            return;
        }

        if (m_direttaSync && !m_direttaSync->isOnline() &&
            !m_direttaReleased.load(std::memory_order_acquire)) {
            std::cerr << "[DirettaRenderer] Target disconnected during playback" << std::endl;
            m_direttaSync->resetDisconnected();
            m_direttaReleased.store(true, std::memory_order_release);
            m_idleTimerActive.store(false, std::memory_order_release);
            if (m_ipc) m_ipc->notifyStateChange("stopped");
        }
    };

    IPCServer::StatusSnapshot lastBufferedStatus;
    while (m_running) {
        if (!m_audioEngine) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            continue;
        }

        auto state = m_audioEngine->getState();

        if (m_audioEngine->hasBufferedSession()) {
            if (!cleanupDisconnectedBufferedTarget() &&
                (!m_direttaSync || !m_direttaSync->isPlaying() || m_direttaSync->getBufferLevel() <= BUFFER_HIGH_THRESHOLD ||
                 state != AudioEngine::State::PLAYING)) m_audioEngine->process(0);
            auto status = buildStatusSnapshot();
            if (m_ipc && status.generation && (status.generation != lastBufferedStatus.generation ||
                status.transport != lastBufferedStatus.transport || status.error != lastBufferedStatus.error ||
                status.endReason != lastBufferedStatus.endReason)) {
                m_ipc->notifyBufferedState(status);
                lastBufferedStatus = std::move(status);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(4));
            continue;
        }

        if (state == AudioEngine::State::PLAYING) {
            const auto& trackInfo = m_audioEngine->getCurrentTrackInfo();
            uint32_t sampleRate = trackInfo.sampleRate;
            bool isDSD = trackInfo.isDSD;

            if (sampleRate == 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
                continue;
            }

            // Adjust samples per call based on format
            // PCM: 2048 samples = ~46ms at 44.1kHz
            // DSD: Rate-adaptive for consistent ~12ms chunks
            size_t samplesPerCall;
            if (isDSD) {
                samplesPerCall = DirettaBuffer::calculateDsdSamplesPerCall(sampleRate);
            } else {
                samplesPerCall = 2048;
            }

            if (sampleRate != lastSampleRate || samplesPerCall != currentSamplesPerCall) {
                currentSamplesPerCall = samplesPerCall;
                lastSampleRate = sampleRate;
                DEBUG_LOG("[Audio Thread] Format: " << sampleRate << "Hz "
                          << (isDSD ? "DSD" : "PCM") << ", samples/call="
                          << currentSamplesPerCall);
            }

            // Buffer-level flow control (MPD-style)
            float bufferLevel = 0.0f;
            if (m_direttaSync && m_direttaSync->isPlaying()) {
                bufferLevel = m_direttaSync->getBufferLevel();
            }

            if (bufferLevel > BUFFER_HIGH_THRESHOLD) {
                // Buffer is healthy - throttle to avoid wasting CPU
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            } else {
                // Buffer needs filling - process immediately
                bool success = m_audioEngine->process(currentSamplesPerCall);

                if (!success) {
                    if (m_audioEngine->getState() == AudioEngine::State::STOPPED &&
                        m_direttaSync && !m_direttaSync->isOnline() &&
                        !m_direttaReleased.load(std::memory_order_acquire)) {
                        m_disconnectCleanupPending.store(true, std::memory_order_release);
                        tryCleanupDisconnectedTarget();
                    }
                    // No data available from decoder, brief pause
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                } else if (bufferLevel < BUFFER_LOW_THRESHOLD && bufferLevel > 0.0f) {
                    // Buffer is getting low - process again immediately (catch up)
                    m_audioEngine->process(currentSamplesPerCall);
                }
            }
        } else {
            // The first cleanup attempt may have coincided with a long-running
            // select/play command. Retry on every idle loop until the renderer
            // mutex is available; otherwise the SDK can retain a dead target
            // session indefinitely.
            tryCleanupDisconnectedTarget();

            // Auto-release Diretta target after idle timeout
            if (m_idleTimerActive.load(std::memory_order_acquire) &&
                !m_direttaReleased.load(std::memory_order_acquire)) {
                auto elapsed = std::chrono::steady_clock::now() - m_lastStopTime;
                if (elapsed >= std::chrono::seconds(IDLE_RELEASE_TIMEOUT_S)) {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    if (m_direttaSync && m_direttaSync->isOpen()) {
                        std::cout << "[DirettaRenderer] No activity for "
                                  << IDLE_RELEASE_TIMEOUT_S
                                  << "s — releasing Diretta target for other sources"
                                  << std::endl;
                        m_direttaSync->release();
                    }
                    m_direttaReleased.store(true, std::memory_order_release);
                    m_idleTimerActive.store(false, std::memory_order_release);
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            lastSampleRate = 0;
        }
    }

    DEBUG_LOG("[Audio Thread] Stopped");
}

void DirettaRenderer::positionThreadFunc() {
    if (m_config.diretta.cpuOther >= 0) pinThreadToCore(m_config.diretta.cpuOther, "Position Thread");
    DEBUG_LOG("[Position Thread] Started");

    while (m_running) {
        if (!m_audioEngine || !m_ipc) {
            std::this_thread::sleep_for(std::chrono::seconds(1));
            continue;
        }

        auto state = m_audioEngine->getState();

        if (m_audioEngine->hasBufferedSession()) {
            if (m_audioEngine->expireBufferedOutput(std::chrono::steady_clock::now())) {
                const auto status = buildStatusSnapshot();
                if (status.generation && !status.error.empty()) m_ipc->notifyBufferedState(status);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            continue;
        }

        if (state == AudioEngine::State::PLAYING) {
            double positionSeconds = m_audioEngine->getPosition();
            const auto& trackInfo = m_audioEngine->getCurrentTrackInfo();
            double duration = 0.0;
            if (trackInfo.sampleRate > 0) {
                duration = static_cast<double>(trackInfo.duration) / trackInfo.sampleRate;
            }

            // Cap reported position to (duration - 1) while PLAYING
            if (duration > 0.0 && positionSeconds >= duration) {
                positionSeconds = duration - 1.0;
            }

            m_ipc->notifyPosition(positionSeconds, duration);
        }

        std::this_thread::sleep_for(std::chrono::seconds(1));
    }

    DEBUG_LOG("[Position Thread] Stopped");
}
