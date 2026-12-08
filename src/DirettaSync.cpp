#include "DpdkNic.h"
/**
 * @file DirettaSync.cpp
 * @brief Unified Diretta sync implementation
 *
 * Based on MPD Diretta Output Plugin v0.4.0
 * Preserves DSD planar handling from original UPnP renderer
 */

#include "DirettaSync.h"
#include <stdexcept>
#include <iomanip>
#include <limits>
#include <list>
#include <pthread.h>
#include <sched.h>

namespace {

#if DIRETTA_SDK_RELEASE_NO == 160
constexpr char kDeviceSettingsUnavailable[] = "SDK 160 does not expose Target or Sink settings";
#else
class SdkDeviceSettingsBackend final : public DeviceSettingsBackend {
public:
    SdkDeviceSettingsBackend(DIRETTA::Find& finder, const ACQUA::IPAddress& address)
        : m_finder(finder), m_address(address) {}

    std::vector<DeviceSetting> read(DeviceSettingScope scope, bool defaults) override {
        m_lastError.clear();
        std::list<DIRETTA::Find::TargetSettingInfo> info;
        const bool ok = scope == DeviceSettingScope::TARGET
            ? m_finder.TargetSetting(m_address, info, defaults)
            : m_finder.SinkSetting(m_address, info, defaults);
        if (!ok) {
            m_lastError = std::string("SDK ") + deviceSettingScopeName(scope) +
                          " settings read failed";
            return {};
        }

        std::vector<SdkDeviceSettingRecord> records;
        records.reserve(info.size());
        for (const auto& sdkSetting : info) {
            SdkDeviceSettingRecord record;
            record.sdkType = static_cast<int>(sdkSetting.Type);
            record.label = sdkSetting.Label;
            record.str = sdkSetting.Str;
            record.select = sdkSetting.Select;
            record.value = sdkSetting.Val;
            record.minimum = sdkSetting.Min;
            record.maximum = sdkSetting.Max;
            record.defaultValue = sdkSetting.Def;
            records.push_back(std::move(record));
        }
        std::vector<DeviceSetting> settings;
        std::string schemaError;
        if (!deviceSettingsFromSdkRecords(records, settings, schemaError)) {
            m_lastError = schemaError;
            return {};
        }
        return settings;
    }

    std::string lastError() const override { return m_lastError; }

    bool setString(DeviceSettingScope scope, std::uint16_t index,
                   const std::string& value) override {
        return scope == DeviceSettingScope::TARGET
            ? m_finder.setTargetSetting(m_address, index, value)
            : m_finder.setSinkSetting(m_address, index, value);
    }

    bool setValue(DeviceSettingScope scope, std::uint16_t index,
                  std::uint16_t value) override {
        return scope == DeviceSettingScope::TARGET
            ? m_finder.setTargetSetting(m_address, index, value)
            : m_finder.setSinkSetting(m_address, index, value);
    }

    bool setCombined(DeviceSettingScope scope, std::uint16_t index,
                     const std::string& value, std::uint16_t number) override {
        return scope == DeviceSettingScope::TARGET
            ? m_finder.setTargetSetting(m_address, index, value, number)
            : m_finder.setSinkSetting(m_address, index, value, number);
    }

    bool finalize(DeviceSettingScope scope, bool commit) override {
        return scope == DeviceSettingScope::TARGET
            ? m_finder.TargetSettingFinale(m_address, commit)
            : m_finder.SinkSettingFinale(m_address, commit);
    }

private:
    DIRETTA::Find& m_finder;
    ACQUA::IPAddress m_address;
    std::string m_lastError;
};
#endif

uint16_t sdkSupportedMsModes(const DIRETTA::Sync::Info& info) {
#if DIRETTA_SDK_RELEASE_NO == 160
    uint16_t mode = 0;
    if (info.checkSinkSupportMSmode1()) mode |= 0x01;
    if (info.checkSinkSupportMSmode2()) mode |= 0x02;
    if (info.checkSinkSupportMSmode3()) mode |= 0x04;
    return mode;
#else
    return info.supportMSmode;
#endif
}

// G1: Interruptible wait helper for format transitions
// Uses condition variable instead of sleep_for to allow shutdown interruption
// Returns true if wait completed, false if interrupted by wakeup signal
bool interruptibleWait(std::mutex& mutex, std::condition_variable& cv,
                       std::atomic<bool>& wakeupFlag, int timeoutMs) {
    std::unique_lock<std::mutex> lock(mutex);
    bool interrupted = cv.wait_for(lock, std::chrono::milliseconds(timeoutMs),
                                   [&wakeupFlag]() { return wakeupFlag.load(std::memory_order_acquire); });
    if (interrupted) {
        wakeupFlag.store(false, std::memory_order_release);  // Reset for next use
    }
    return !interrupted;  // Return true if timeout (normal), false if interrupted
}

// F1: Worker thread priority elevation for reduced jitter
// Sets SCHED_FIFO real-time priority (requires root on Linux)
// Returns true on success, false on failure (logs warning but continues)
bool setRealtimePriority(int priority = 50) {
    struct sched_param param;
    param.sched_priority = priority;

    int ret = pthread_setschedparam(pthread_self(), SCHED_FIFO, &param);
    if (ret != 0) {
        // Not fatal - may not have CAP_SYS_NICE or running as non-root
        if (g_verbose) {
            std::cerr << "[DirettaSync] Warning: Could not set SCHED_FIFO priority "
                      << priority << " (error " << ret << ")" << std::endl;
        }
        return false;
    }

    if (g_verbose) {
        std::cout << "[DirettaSync] Worker thread set to SCHED_FIFO priority " << priority << std::endl;
    }
    return true;
}

DIRETTA::FormatID pcmFormatIdForBits(int bits) {
    switch (bits) {
        case 16: return DIRETTA::FormatID::FMT_PCM_SIGNED_16;
        case 24: return DIRETTA::FormatID::FMT_PCM_SIGNED_24;
        case 32: return DIRETTA::FormatID::FMT_PCM_SIGNED_32;
        default: throw std::runtime_error("Invalid PCM bit depth");
    }
}

bool isExpectedSinkConfigurationError(const std::string& error) {
    return error == "Invalid PCM bit depth" ||
           error == "Forced PCM output mode is not supported by sink" ||
           error == "No supported PCM format found" ||
           error == "No supported DSD format found";
}

bool isSdkTransferProfileRejection(const std::string& error) {
    return error.rfind("SDK rejected transfer mode ", 0) == 0;
}

const char* yesNo(bool value) {
    return value ? "yes" : "no";
}

std::string pcmConversionName(int inputBits, int sinkBits, int inputBps, int direttaBps) {
    std::ostringstream name;
    name << inputBits << "->" << sinkBits;

    if (inputBits == 24 && sinkBits == 24 && inputBps == 4 && direttaBps == 3) {
        name << "-packed";
    } else if (inputBits == 32 && sinkBits == 24 && inputBps == 4 && direttaBps == 3) {
        name << "-packed";
    }

    return name.str();
}

std::string sdkMsModeName(int value) {
    switch (value) {
        case 0: return "none";
        case 1: return "ms1";
        case 2: return "ms2";
        case 4: return "ms3";
        case 5: return "auto";
        default: return "unavailable";
    }
}

std::string sdkProfileModeName(DIRETTA::Profile::ModeType mode) {
    switch (mode) {
        case DIRETTA::Profile::VARIABLE: return "variable";
        case DIRETTA::Profile::FIX: return "fix";
        case DIRETTA::Profile::RANDOM: return "random";
        case DIRETTA::Profile::TRIANGOLO: return "triangolo";
    }
    return "unknown";
}

class RingAccessGuard {
public:
    RingAccessGuard(std::atomic<int>& users, const std::atomic<bool>& reconfiguring)
        : users_(users), active_(false) {
        if (reconfiguring.load(std::memory_order_acquire)) {
            return;
        }
        // C2: acq_rel ensures increment is visible to beginReconfigure() (release)
        // and that we see m_reconfiguring changes (acquire)
        users_.fetch_add(1, std::memory_order_acq_rel);
        if (reconfiguring.load(std::memory_order_acquire)) {
            // C2: bail-out - never entered guarded section, relaxed is safe
            users_.fetch_sub(1, std::memory_order_relaxed);
            return;
        }
        active_ = true;
    }

    ~RingAccessGuard() {
        if (active_) {
            // C2: release ensures all ring ops complete before decrement
            users_.fetch_sub(1, std::memory_order_release);
        }
    }

    bool active() const { return active_; }

private:
    std::atomic<int>& users_;
    bool active_;
};

class StreamCallbackDiagnosticsGuard final {
public:
    explicit StreamCallbackDiagnosticsGuard(DirettaDiagnostics& diagnostics) noexcept
        : diagnostics_(diagnostics), started_(std::chrono::steady_clock::now()) {}

    ~StreamCallbackDiagnosticsGuard() noexcept {
        // Nanoseconds, not microseconds: this callback routinely completes in
        // well under a microsecond, and duration_cast truncates toward zero, so
        // the microsecond form reported every sample as 0 and made the
        // histogram's percentiles a constant.
        const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - started_).count();
        diagnostics_.recordStreamCallbackNs(
            elapsed > 0 ? static_cast<uint64_t>(elapsed) : uint64_t{0});
    }

    StreamCallbackDiagnosticsGuard(const StreamCallbackDiagnosticsGuard&) = delete;
    StreamCallbackDiagnosticsGuard& operator=(const StreamCallbackDiagnosticsGuard&) = delete;

private:
    DirettaDiagnostics& diagnostics_;
    std::chrono::steady_clock::time_point started_;
};

class SelfProfileBackend final : public TransferProfileBackend {
public:
    explicit SelfProfileBackend(DIRETTA::Sync& sync) : sync_(sync) {}

    bool configTransferFix(unsigned int cycleUs, int fragments) override {
        return sync_.configTransferFix(ACQUA::Clock::MicroSeconds(cycleUs), fragments);
    }
    bool configTransferVar(unsigned int cycleUs, int fragments) override {
        return sync_.configTransferVar(ACQUA::Clock::MicroSeconds(cycleUs), fragments);
    }
    bool configTransferVarMax(unsigned int cycleUs) override {
        sync_.configTransferVarMax(ACQUA::Clock::MicroSeconds(cycleUs));
        return true;
    }
    bool configTransferFixAuto(unsigned int cycleUs) override {
        return sync_.configTransferFixAuto(ACQUA::Clock::MicroSeconds(cycleUs));
    }
    bool configTransferVarAuto(unsigned int cycleUs) override {
        return sync_.configTransferVarAuto(ACQUA::Clock::MicroSeconds(cycleUs));
    }
    bool configTransferRandom(unsigned int minCycleUs, unsigned int cycleUs,
                              int fragments) override {
        return sync_.configTransferRandom(
            ACQUA::Clock::MicroSeconds(minCycleUs),
            ACQUA::Clock::MicroSeconds(cycleUs), fragments);
    }

private:
    DIRETTA::Sync& sync_;
};

class TargetProfileBackend final : public TransferProfileBackend {
public:
    explicit TargetProfileBackend(DIRETTA::ProfileMaker& maker) : maker_(maker) {}

    bool configTransferFix(unsigned int cycleUs, int fragments) override {
        return maker_.configTransferFix(ACQUA::Clock::MicroSeconds(cycleUs), fragments);
    }
    bool configTransferVar(unsigned int cycleUs, int fragments) override {
        return maker_.configTransferVar(ACQUA::Clock::MicroSeconds(cycleUs), fragments);
    }
    bool configTransferVarMax(unsigned int /*cycleUs*/) override {
        maker_.configTransferSizeMax();
        return true;
    }
    bool configTransferFixAuto(unsigned int cycleUs) override {
        return maker_.configTransferFixAuto(ACQUA::Clock::MicroSeconds(cycleUs));
    }
    bool configTransferVarAuto(unsigned int cycleUs) override {
        return maker_.configTransferVarAuto(ACQUA::Clock::MicroSeconds(cycleUs));
    }
    bool configTransferRandom(unsigned int minCycleUs, unsigned int cycleUs,
                              int fragments) override {
        return maker_.configTransferRandom(
            ACQUA::Clock::MicroSeconds(minCycleUs),
            ACQUA::Clock::MicroSeconds(cycleUs), fragments);
    }

private:
    DIRETTA::ProfileMaker& maker_;
};
} // namespace

//=============================================================================
// Constructor / Destructor
//=============================================================================

DirettaSync::DirettaSync() {
    m_ringBuffer.resize(44100 * 2 * 4, 0x00);
    DIRETTA_LOG("Created");
}

DirettaSync::~DirettaSync() {
    disable();
    DIRETTA_LOG("Destroyed");
}

#ifdef DIRETTA_SYNC_DIAGNOSTIC_TEST_SEAMS
void DirettaSync::diagnosticsTestSetEnabled(bool enabled) noexcept {
    m_enabled.store(enabled, std::memory_order_release);
}

void DirettaSync::diagnosticsTestSetOnline(bool online, uint64_t latencyUs) noexcept {
    m_diagnosticsTestLatencyUs.store(latencyUs, std::memory_order_relaxed);
    m_diagnosticsTestOnline.store(online ? 1 : 0, std::memory_order_release);
}

void DirettaSync::diagnosticsTestConfigurePcm(std::size_t ringSize, int bytesPerBuffer) {
    if (ringSize < 2 || bytesPerBuffer <= 0) {
        return;
    }

    m_ringBuffer.resize(ringSize, 0x00);
    m_sampleRate.store(44100, std::memory_order_release);
    m_channels.store(2, std::memory_order_release);
    m_bytesPerSample.store(2, std::memory_order_release);
    m_inputBytesPerSample.store(2, std::memory_order_release);
    m_inputBitDepth.store(16, std::memory_order_release);
    m_sinkBitDepth.store(16, std::memory_order_release);
    m_bytesPerBuffer.store(bytesPerBuffer, std::memory_order_release);
    m_bytesPerFrame.store(4, std::memory_order_release);
    m_framesPerBufferRemainder.store(0, std::memory_order_release);
    m_framesPerBufferAccumulator.store(0, std::memory_order_release);
    m_need24BitPack.store(false, std::memory_order_release);
    m_need16To32Upsample.store(false, std::memory_order_release);
    m_need16To24Upsample.store(false, std::memory_order_release);
    m_isDsdMode.store(false, std::memory_order_release);
    m_dsdConversionMode.store(DirettaRingBuffer::DSDConversionMode::Passthrough,
                              std::memory_order_release);
    m_currentFormat = AudioFormat(44100, 16, 2);

    m_prefillTarget = 0;
    m_prefillComplete.store(true, std::memory_order_release);
    m_postOnlineDelayDone.store(true, std::memory_order_release);
    m_silenceBuffersRemaining.store(0, std::memory_order_release);
    m_stabilizationCount.store(0, std::memory_order_release);
    m_stopRequested.store(false, std::memory_order_release);
    m_draining.store(false, std::memory_order_release);
    m_rebuffering.store(false, std::memory_order_release);
    m_cachedFormatGen = UINT32_MAX;
    m_cachedConsumerGen = UINT32_MAX;
    m_formatGeneration.fetch_add(1, std::memory_order_release);
    m_consumerStateGen.fetch_add(1, std::memory_order_release);
}

void DirettaSync::diagnosticsTestFillBuffer(std::size_t bytes) {
    const std::size_t accepted = std::min(bytes, m_ringBuffer.getFreeSpace());
    if (accepted == 0) {
        return;
    }

    std::vector<uint8_t> data(accepted, 0x00);
    m_ringBuffer.push(data.data(), accepted);
}

void DirettaSync::diagnosticsTestSetPrefillComplete(bool complete) noexcept {
    m_prefillComplete.store(complete, std::memory_order_release);
}

void DirettaSync::diagnosticsTestRecordSdkError() noexcept {
    m_diagnostics.recordSdkError();
}
#endif

namespace {

DeviceSettingsTarget selectedDeviceSettingsTarget(bool selected,
                                                  const ACQUA::IPAddress& address,
                                                  const std::string& name,
                                                  const std::string& output,
                                                  std::uint64_t productId) {
    DeviceSettingsTarget target;
    target.selected = selected;
    target.name = name;
    target.output = output;
    target.address = address.get_full_str();
    target.productId = productId;
    return target;
}

DeviceSettingsReadResult deviceSettingsReadError(DeviceSettingScope scope,
                                                 const DeviceSettingsTarget& target,
                                                 const std::string& message) {
    DeviceSettingsReadResult result;
    result.scope = scope;
    result.target = target;
    result.errorCode = "device_settings_unavailable";
    result.error = message;
    return result;
}

DeviceSettingsApplyResult deviceSettingsApplyError(DeviceSettingScope scope,
                                                   const DeviceSettingsTarget& target,
                                                   const std::string& message) {
    DeviceSettingsApplyResult result;
    result.scope = scope;
    result.target = target;
    result.errorCode = "device_settings_unavailable";
    result.error = message;
    return result;
}

}  // namespace

DeviceSettingsReadResult DirettaSync::readDeviceSettings(DeviceSettingScope scope,
                                                         bool defaults) {
    const bool selected = m_enabled.load(std::memory_order_acquire) &&
                          !m_targetAddress.is_empty_address();
    const DeviceSettingsTarget target = selectedDeviceSettingsTarget(
        selected, m_targetAddress, m_targetName, m_targetOutput, m_targetProductId);
#if DIRETTA_SDK_RELEASE_NO == 160
    static_cast<void>(defaults);
    return deviceSettingsReadError(scope, target, kDeviceSettingsUnavailable);
#else
    if (!selected) {
        DeviceSettingsAdapter adapter(nullptr, target);
        return adapter.read(scope, defaults);
    }

    DIRETTA::Find::Setting findSettings;
    findSettings.Loopback = false;
    findSettings.ProductID = 0;
    findSettings.Name = m_config.rendererName;
    findSettings.MyID = 0;
    DIRETTA::Find finder(findSettings);
    if (!finder.open()) {
        return deviceSettingsReadError(scope, target, "SDK finder could not open");
    }

    SdkDeviceSettingsBackend backend(finder, m_targetAddress);
    DeviceSettingsAdapter adapter(&backend, target);
    DeviceSettingsReadResult result = adapter.read(scope, defaults);
    finder.close();
    return result;
#endif
}

DeviceSettingsApplyResult DirettaSync::applyDeviceSettings(
    DeviceSettingScope scope, const std::string& baselineHash,
    const std::vector<DeviceSettingChange>& changes) {
    const bool selected = m_enabled.load(std::memory_order_acquire) &&
                          !m_targetAddress.is_empty_address();
    const DeviceSettingsTarget target = selectedDeviceSettingsTarget(
        selected, m_targetAddress, m_targetName, m_targetOutput, m_targetProductId);
#if DIRETTA_SDK_RELEASE_NO == 160
    static_cast<void>(baselineHash);
    static_cast<void>(changes);
    return deviceSettingsApplyError(scope, target, kDeviceSettingsUnavailable);
#else
    if (!selected) {
        DeviceSettingsAdapter adapter(nullptr, target);
        return adapter.apply(scope, baselineHash, changes);
    }

    DIRETTA::Find::Setting findSettings;
    findSettings.Loopback = false;
    findSettings.ProductID = 0;
    findSettings.Name = m_config.rendererName;
    findSettings.MyID = 0;
    DIRETTA::Find finder(findSettings);
    if (!finder.open()) {
        return deviceSettingsApplyError(scope, target, "SDK finder could not open");
    }

    SdkDeviceSettingsBackend backend(finder, m_targetAddress);
    DeviceSettingsAdapter adapter(&backend, target);
    DeviceSettingsApplyResult result = adapter.apply(scope, baselineHash, changes);
    finder.close();
    return result;
#endif
}

void DirettaSync::statusUpdate() {
    if (!m_sdkOpen.load(std::memory_order_acquire)) return;

    const bool online = is_online();
    if (online) {
        captureSdkReadback(true);
    } else {
        markSdkReadbackOffline();
    }
    refreshStatusSnapshot(online, online ? "SDK status update" : "target offline");
}

//=============================================================================
// Initialization (Enable/Disable like MPD)
//=============================================================================

bool DirettaSync::enable(const DirettaConfig& config,
                         std::atomic<bool>* stopSignal) {
    if (m_enabled) {
        DIRETTA_LOG("Already enabled");
        return true;
    }

    m_config = config;
    m_statusStore.replace(makeStartupStatus(m_config));
    DIRETTA_LOG("Enabling...");

    if (!discoverTarget(stopSignal)) {
        DIRETTA_LOG("Failed to discover target");
        return false;
    }

    if (!measureMTU()) {
        DIRETTA_LOG("MTU measurement failed, using fallback");
    }

    m_calculator = std::make_unique<DirettaCycleCalculator>(m_effectiveMTU);

    if (!openSyncConnection()) {
        DIRETTA_LOG("Failed to open sync connection");
        return false;
    }

    m_enabled = true;
    std::cout << "[DirettaSync] Enabled, MTU=" << m_effectiveMTU << std::endl;
    return true;
}

bool DirettaSync::disable() {
    DIRETTA_LOG("Disabling...");
    markSdkReadbackOffline();

    // G1: Signal any pending format transition waits to wake up immediately
    {
        std::lock_guard<std::mutex> lock(m_transitionMutex);
        m_transitionWakeup.store(true, std::memory_order_release);
    }
    m_transitionCv.notify_all();

    if (m_open) {
        if (!close()) return false;
    }

    if (m_enabled) {
        m_stopRequested = true;
        if (m_sdkOpen) {
            closeSdkForClose();
            m_sdkOpen = false;
        }
        m_calculator.reset();
        m_enabled = false;
    }

    m_hasPreviousFormat = false;
    DIRETTA_LOG("Disabled");
    return true;
}

bool DirettaSync::openSDK() {
#ifdef DIRETTA_SYNC_LIFECYCLE_TEST_SEAMS
    if (m_testOpenSdk) {
        const bool opened = m_testOpenSdk();
        if (opened) m_sdkOpen = true;
        return opened;
    }
#endif
    const SyncOpenArguments args = makeSyncOpenArguments(m_config);
    bool opened = false;
    try {
        opened = DIRETTA::Sync::open(
            static_cast<DIRETTA::Sync::THRED_MODE>(args.threadMode),
            ACQUA::Clock::MicroSeconds(args.infoCycleUs),
#if DIRETTA_SDK_RELEASE_NO != 160
            args.interfaceNo,
#endif
            args.rendererName,
            args.rendererId,
            args.cpuMain,
            args.cpuOther,
            args.cpuOtherRange,
            static_cast<DIRETTA::Sync::MSMODE>(sdkMsModeValue(args.msModeRequest))
#if DIRETTA_SDK_RELEASE_NO == 160
            , false, createDedicatedNicSocket(), createDedicatedNicSocket()
#endif
        );
    } catch (...) {
        m_diagnostics.recordSdkError();
        throw;
    }

    if (!opened) {
        m_diagnostics.recordSdkError();
        return false;
    }

    m_sdkOpen = true;
    captureSdkReadback(false);
    DIRETTA_LOG("Opened SDK Sync name=" << args.rendererName
                << " threadMode=" << args.threadMode
                << " infoCycle=" << args.infoCycleUs << "us"
                << " cpuMain=" << args.cpuMain
                << " cpuOther=" << args.cpuOther
                << " cpuOtherRange=" << args.cpuOtherRange
                << " msRequest=" << msModeRequestName(args.msModeRequest));
    return opened;
}

void DirettaSync::captureSdkReadback(bool online) {
    int cpuMain = -1;
    int cpuOther = -1;
    int cpuOtherRange = 0;
    const DIRETTA::Sync::THRED_MODE mode = currentWorkMode(
        cpuMain, cpuOther, cpuOtherRange);

    m_effectiveThreadMode.store(static_cast<int>(mode), std::memory_order_release);
    m_effectiveCpuMain.store(cpuMain, std::memory_order_release);
    m_effectiveCpuOther.store(cpuOther, std::memory_order_release);
    m_effectiveCpuOtherRange.store(cpuOtherRange, std::memory_order_release);

    if (online && is_online()) {
        m_effectiveMsMode.store(static_cast<int>(is_MSmode()),
                                std::memory_order_release);
        m_msModeAvailable.store(true, std::memory_order_release);
    } else {
        markSdkReadbackOffline();
    }
}

void DirettaSync::markSdkReadbackOffline() {
    m_msModeAvailable.store(false, std::memory_order_release);
}

void DirettaSync::refreshStatusSnapshot(bool online, const char* reason) {
    DirettaStatusSnapshot status = m_statusStore.snapshot();
    if (status.parameters.empty()) {
        status = makeStartupStatus(m_config);
    }

    const bool actualOnline = online && is_online();
    if (!actualOnline) {
        for (auto& [key, parameter] : status.parameters) {
            (void)key;
            if (parameter.state == ParameterState::ERROR) continue;
            parameter.effective = "unavailable";
            parameter.state = ParameterState::UNAVAILABLE;
            parameter.reason = reason != nullptr ? reason : "not connected";
        }
        status.runtime.online = false;
        status.runtime.cycleTimeUs = 0;
        status.runtime.cycleMinTimeUs = 0;
        status.runtime.cycleSizeBytes = 0;
        status.runtime.cyclePackets = 0;
        status.runtime.transferMode = "unavailable";
        status.runtime.msModeEffective = "unavailable";
        status.runtime.latencyUs = 0;
        m_statusStore.replace(status);
        return;
    }

    const SyncReadback readback = getSyncReadback();
    const std::uint64_t cycleTimeUs = getCycleTime().getMicroSeconds();
    const std::uint64_t cycleMinTimeUs = getMinCycleTime().getMicroSeconds();
    const std::string selectedTransfer = transferModeName(getEffectiveTransferMode());
    const std::string sdkTransfer = sdkProfileModeName(getMode());
    const std::string msEffective = readback.msModeAvailable
        ? sdkMsModeName(readback.msModeEffective)
        : "unavailable";

    auto setEffective = [&](const char* key, const std::string& effective,
                            const std::string& updateReason) {
        ParameterStatus& parameter = status.parameters[key];
        parameter.effective = effective;
        parameter.state = parameter.requested == effective
            ? ParameterState::EFFECTIVE
            : ParameterState::ADJUSTED;
        parameter.reason = updateReason;
    };

    setEffective("THREAD_MODE", std::to_string(readback.currentThreadMode),
                 "SDK currentWorkMode()");
    setEffective("CPU_AUDIO", std::to_string(readback.cpuMain),
                 "SDK currentWorkMode(cpuMain,...)");
    setEffective("CPU_OTHER", std::to_string(readback.cpuOther),
                 "SDK currentWorkMode(...,cpuOther,...)");
    setEffective("CPU_OTHER_RANGE", std::to_string(readback.cpuOtherRange),
                 "SDK currentWorkMode(...,rngOther)");
    setEffective("CYCLE_TIME", std::to_string(cycleTimeUs),
                 "SDK getCycleTime()");
    setEffective("CYCLE_MIN_TIME", std::to_string(cycleMinTimeUs),
                 "SDK getMinCycleTime()");
    setEffective("MTU", std::to_string(m_effectiveMTU),
                 "value passed to SDK setSink()");
    setEffective("TRANSFER_MODE", selectedTransfer,
                 "selected=" + selectedTransfer + "; SDK getMode()=" + sdkTransfer);

    ParameterStatus& fragments = status.parameters["TRANSFER_FRAGMENTS"];
    fragments.effective = "unavailable";
    fragments.state = ParameterState::UNAVAILABLE;
    fragments.reason = "SDK149.8 has no transfer-fragment getter";

    if (m_isDsdMode.load(std::memory_order_acquire)) {
        ParameterStatus& pcm = status.parameters["PCM_OUTPUT_MODE"];
        pcm.effective = "not_applicable";
        pcm.state = ParameterState::UNSUPPORTED;
        pcm.reason = "PCM output mode does not apply to DSD";
    } else {
        const int sinkBits = m_sinkBitDepth.load(std::memory_order_acquire);
        if (sinkBits > 0) {
            setEffective("PCM_OUTPUT_MODE",
                         std::to_string(sinkBits) + "bit/" +
                             pcmOutputModeName(m_config.pcmOutputMode),
                         "negotiated sink bit depth and conversion policy");
        } else {
            ParameterStatus& pcm = status.parameters["PCM_OUTPUT_MODE"];
            pcm.effective = "unavailable";
            pcm.state = ParameterState::UNAVAILABLE;
            pcm.reason = "sink format has not been negotiated";
        }
    }

    ParameterStatus& targetLimit = status.parameters["TARGET_PROFILE_LIMIT"];
    targetLimit.effective = "unavailable";
    targetLimit.state = ParameterState::UNAVAILABLE;
    targetLimit.reason = "SDK149.8 exposes no target-profile-limit getter";

    ParameterStatus& infoCycle = status.parameters["INFO_CYCLE"];
    infoCycle.effective = "unavailable";
    infoCycle.state = ParameterState::UNAVAILABLE;
    infoCycle.reason = "SDK149.8 exposes no info-cycle getter";

    ParameterStatus& renderer = status.parameters["RENDERER_NAME"];
    renderer.effective = "unavailable";
    renderer.state = ParameterState::UNAVAILABLE;
    renderer.reason = "SDK149.8 exposes no renderer-name getter";

    if (readback.msModeAvailable) {
        setEffective("MS_MODE_REQUEST", msEffective,
                     "SDK is_MSmode() while online");
        ParameterStatus& msEffectiveParameter = status.parameters["MS_MODE_EFFECTIVE"];
        msEffectiveParameter.effective = msEffective;
        msEffectiveParameter.state = ParameterState::EFFECTIVE;
        msEffectiveParameter.reason = "SDK is_MSmode() while online";
    } else {
        ParameterStatus& msRequest = status.parameters["MS_MODE_REQUEST"];
        msRequest.effective = "unavailable";
        msRequest.state = ParameterState::UNAVAILABLE;
        msRequest.reason = "SDK is_MSmode() is unavailable while offline";
        ParameterStatus& msEffectiveParameter = status.parameters["MS_MODE_EFFECTIVE"];
        msEffectiveParameter.effective = "unavailable";
        msEffectiveParameter.state = ParameterState::UNAVAILABLE;
        msEffectiveParameter.reason = "SDK is_MSmode() is unavailable while offline";
    }

    status.runtime.online = true;
    status.runtime.cycleTimeUs = cycleTimeUs;
    status.runtime.cycleMinTimeUs = cycleMinTimeUs;
    status.runtime.cycleSizeBytes = getCycleSize();
    status.runtime.cyclePackets = getCyclePackets();
    status.runtime.frameMaxBytes = getFrameMax();
    status.runtime.frameNoneBaseMinBytes = getNoneBaseMin();
    status.runtime.transferMode = selectedTransfer;
    status.runtime.msModeEffective = msEffective;
    status.runtime.latencyUs = getLatency().getMicroSeconds();
    m_statusStore.replace(status);
}

void DirettaSync::markStatusError(const char* key, const std::string& reason) {
    DirettaStatusSnapshot status = m_statusStore.snapshot();
    if (status.parameters.empty()) {
        status = makeStartupStatus(m_config);
    }
    ParameterStatus& parameter = status.parameters[key];
    parameter.effective = "unavailable";
    parameter.state = ParameterState::ERROR;
    parameter.reason = reason;
    status.runtime.online = false;
    status.runtime.msModeEffective = "unavailable";
    m_statusStore.replace(status);
}

bool DirettaSync::openSyncConnection() {
    DIRETTA_LOG("Opening DIRETTA::Sync with threadMode=" << m_config.threadMode);

    bool opened = false;
    for (int attempt = 0; attempt < DirettaRetry::OPEN_RETRIES && !opened; attempt++) {
        if (attempt > 0) {
            DIRETTA_LOG("open() retry #" << attempt);
            std::this_thread::sleep_for(std::chrono::milliseconds(DirettaRetry::OPEN_DELAY_MS));
        }
        opened = openSDK();
    }

    if (!opened) {
        DIRETTA_LOG("DIRETTA::Sync::open failed after 3 attempts");
        return false;
    }

    m_sdkOpen = true;
    inquirySupportFormat(m_targetAddress);

    if (g_verbose) {
        logSinkCapabilities();
    }

    refreshStatusSnapshot(false, "SDK open; target is offline");

    return true;
}

//=============================================================================
// Target Discovery
//=============================================================================

bool DirettaSync::discoverTarget(std::atomic<bool>* stopSignal) {
    DIRETTA_LOG("Discovering Diretta target...");

    auto lastLogTime = std::chrono::steady_clock::now();
    bool firstAttempt = true;

    while (true) {
        // Check stop signal (Ctrl+C, etc.)
        if (stopSignal && !stopSignal->load(std::memory_order_acquire)) {
            DIRETTA_LOG("Discovery cancelled");
            return false;
        }

        DIRETTA::Find::Setting findSettings;
        findSettings.Loopback = false;
        findSettings.ProductID = 0;
#if DIRETTA_SDK_RELEASE_NO != 160
        findSettings.Name = m_config.rendererName;
#endif
        findSettings.MyID = 0;

        DIRETTA::Find find(findSettings);
        if (!find.open()) {
            DIRETTA_LOG("Failed to open finder");
            if (!stopSignal) return false;  // No retry if no stop signal
            std::this_thread::sleep_for(
                std::chrono::milliseconds(DirettaRetry::DISCOVER_RETRY_MS));
            continue;
        }

        DIRETTA::Find::PortResalts results;
        bool found = find.findOutput(results) && !results.empty();
        find.close();

        if (found) {
            if (!firstAttempt) {
                std::cout << "[DirettaSync] Found target!" << std::endl;
            }
            DIRETTA_LOG("Found " << results.size() << " target(s)");

            if (results.size() == 1 || m_targetIndex == 0) {
                auto it = results.begin();
                m_targetAddress = it->first;
                m_targetName = it->second.targetName;
                m_targetOutput = it->second.outputName;
                m_targetProductId = it->second.productID;
                DIRETTA_LOG("Selected: " << it->second.targetName);
            } else if (m_targetIndex > 0 && m_targetIndex < static_cast<int>(results.size())) {
                auto it = results.begin();
                std::advance(it, m_targetIndex);
                m_targetAddress = it->first;
                m_targetName = it->second.targetName;
                m_targetOutput = it->second.outputName;
                m_targetProductId = it->second.productID;
                DIRETTA_LOG("Selected target #" << (m_targetIndex + 1));
            } else {
                auto it = results.begin();
                m_targetAddress = it->first;
                m_targetName = it->second.targetName;
                m_targetOutput = it->second.outputName;
                m_targetProductId = it->second.productID;
                DIRETTA_LOG("Selected first target: " << it->second.targetName);
            }
            return true;
        }

        // Target not found
        if (!stopSignal) {
            // No stop signal provided — legacy behavior, fail immediately
            DIRETTA_LOG("No Diretta targets found");
            return false;
        }

        // Log periodically (every 5 seconds)
        auto now = std::chrono::steady_clock::now();
        auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            now - lastLogTime).count();
        if (firstAttempt || elapsed >= DirettaRetry::DISCOVER_LOG_INTERVAL_MS) {
            std::cout << "[DirettaSync] Target not found, retrying..." << std::endl;
            lastLogTime = now;
        }
        firstAttempt = false;

        // Wait before retry, checking stop signal periodically
        for (int waited = 0; waited < DirettaRetry::DISCOVER_RETRY_MS; waited += 100) {
            if (stopSignal && !stopSignal->load(std::memory_order_acquire)) {
                DIRETTA_LOG("Discovery cancelled");
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }
}

bool DirettaSync::measureMTU() {
    if (m_mtuOverride > 0) {
        m_effectiveMTU = m_mtuOverride;
        DIRETTA_LOG("Using configured MTU=" << m_effectiveMTU);
        return true;
    }

    if (m_config.mtu > 0) {
        m_effectiveMTU = m_config.mtu;
        DIRETTA_LOG("Using config MTU=" << m_effectiveMTU);
        return true;
    }

    DIRETTA_LOG("Measuring MTU...");

    DIRETTA::Find::Setting findSettings;
    findSettings.Loopback = false;
    findSettings.ProductID = 0;

    DIRETTA::Find find(findSettings);
    if (!find.open()) {
        m_effectiveMTU = m_config.mtuFallback;
        return false;
    }

    uint32_t measuredMTU = 0;
    bool ok = find.measSendMTU(m_targetAddress, measuredMTU);
    find.close();

    if (ok && measuredMTU > 0) {
        m_effectiveMTU = measuredMTU;
        DIRETTA_LOG("Measured MTU=" << m_effectiveMTU);
        return true;
    }

    m_effectiveMTU = m_config.mtuFallback;
    DIRETTA_LOG("MTU measurement failed, using fallback=" << m_effectiveMTU);
    return false;
}

bool DirettaSync::verifyTargetAvailable() {
    DIRETTA::Find::Setting findSettings;
    findSettings.Loopback = false;
    findSettings.ProductID = 0;

    DIRETTA::Find find(findSettings);
    if (!find.open()) return false;

    DIRETTA::Find::PortResalts results;
    bool found = find.findOutput(results) && !results.empty();
    find.close();

    return found;
}

bool DirettaSync::rediscoverSelectedTarget() {
    if (m_targetName.empty()) {
        return false;
    }

    DIRETTA_LOG("Rediscovering selected target: " << m_targetName
                << (m_targetOutput.empty() ? "" : " / " + m_targetOutput));

    DIRETTA::Find::Setting findSettings;
    findSettings.Loopback = false;
    findSettings.ProductID = 0;
#if DIRETTA_SDK_RELEASE_NO != 160
    findSettings.Name = m_config.rendererName;
#endif
    findSettings.MyID = 0;

    DIRETTA::Find find(findSettings);
    if (!find.open()) {
        return false;
    }

    DIRETTA::Find::PortResalts results;
    bool foundAny = find.findOutput(results) && !results.empty();
    find.close();
    if (!foundAny) {
        return false;
    }

    int index = 0;
    for (const auto& entry : results) {
        const auto& info = entry.second;
        if (info.targetName == m_targetName &&
            (m_targetOutput.empty() || info.outputName == m_targetOutput)) {
            m_targetAddress = entry.first;
            m_targetName = info.targetName;
            m_targetOutput = info.outputName;
            m_targetProductId = info.productID;
            m_targetIndex = index;
            DIRETTA_LOG("Rediscovered selected target at index " << (index + 1));
            return true;
        }
        index++;
    }

    DIRETTA_LOG("Previously selected target was not found");
    return false;
}

void DirettaSync::listTargets() {
    DIRETTA::Find::Setting findSettings;
    findSettings.Loopback = false;
    findSettings.ProductID = 0;

    DIRETTA::Find find(findSettings);
    if (!find.open()) {
        std::cerr << "Failed to open Diretta finder" << std::endl;
        return;
    }

    DIRETTA::Find::PortResalts results;
    if (!find.findOutput(results) || results.empty()) {
        std::cout << "No Diretta targets found" << std::endl;
        find.close();
        return;
    }

    std::cout << "\nAvailable Diretta Targets (" << results.size() << " found):\n" << std::endl;

    int index = 1;
    for (const auto& target : results) {
        const auto& info = target.second;
        std::cout << "[" << index << "] " << info.targetName << std::endl;

        // Show output/port name if available (differentiates I2S vs USB, etc.)
        if (!info.outputName.empty()) {
            std::cout << "    Output: " << info.outputName << std::endl;
        }

        // Show port numbers
        std::cout << "    Port: IN=" << info.PI << " OUT=" << info.PO;
        if (info.multiport) {
            std::cout << " (multiport)";
        }
        std::cout << std::endl;

        // Show configuration URL if available
        if (!info.config.empty()) {
            std::cout << "    Config: " << info.config << std::endl;
        }

        // Show SDK version
        std::cout << "    Version: " << info.version << std::endl;

        // Show Product ID
        std::cout << "    ProductID: 0x" << std::hex << info.productID << std::dec << std::endl;

        std::cout << std::endl;
        index++;
    }

    find.close();
}

DirettaSync::DiscoverOutcome DirettaSync::discoverTargetsDetailed() {
    DiscoverOutcome outcome;

    DIRETTA::Find::Setting findSettings;
    findSettings.Loopback = false;
    findSettings.ProductID = 0;

    DIRETTA::Find find(findSettings);
    if (!find.open()) {
        outcome.error_code = "find_open_failed";
        outcome.error = "Diretta Find could not open";
        return outcome;
    }

    DIRETTA::Find::PortResalts results;
    if (!find.findOutput(results)) {
        find.close();
        outcome.error_code = "find_failed";
        outcome.error = "Diretta Find findOutput failed";
        return outcome;
    }
    find.close();

    // A successful scan with no results is a legitimate empty answer, not a
    // failure: consumers tell "absent" apart from "unknown" on ok=true.
    outcome.ok = true;
    int index = 1;
    for (const auto& target : results) {
        const auto& info = target.second;
        TargetInfo ti;
        ti.index = index++;
        ti.name = info.targetName;
        ti.output = info.outputName;
        ti.portIn = info.PI;
        ti.portOut = info.PO;
        ti.multiport = info.multiport;
        ti.config = info.config;
        ti.version = info.version;
        ti.productId = info.productID;
        outcome.targets.push_back(std::move(ti));
    }

    return outcome;
}

std::vector<DirettaSync::TargetInfo> DirettaSync::discoverTargets() {
    return discoverTargetsDetailed().targets;
}

void DirettaSync::logSinkCapabilities() {
    const auto& info = getSinkInfo();
    std::cout << "[DirettaSync] Sink capabilities:" << std::endl;
    std::cout << "[DirettaSync]   PCM: " << (info.checkSinkSupportPCM() ? "YES" : "NO") << std::endl;
    std::cout << "[DirettaSync]   DSD: " << (info.checkSinkSupportDSD() ? "YES" : "NO") << std::endl;
    std::cout << "[DirettaSync]   DSD LSB: " << (info.checkSinkSupportDSDlsb() ? "YES" : "NO") << std::endl;
    std::cout << "[DirettaSync]   DSD MSB: " << (info.checkSinkSupportDSDmsb() ? "YES" : "NO") << std::endl;

    uint16_t msmode = sdkSupportedMsModes(info);
    if (msmode != 0) {
        std::cout << "[DirettaSync]   MS modes supported: "
                  << ((msmode & 0x01) ? "MS1 " : "")
                  << ((msmode & 0x02) ? "MS2 " : "")
                  << ((msmode & 0x04) ? "MS3 " : "")
                  << std::endl;
        std::cout << "[DirettaSync]   MS mode requested: AUTO (prefers MS3 > MS1 > NONE)" << std::endl;
        // Note: the actual negotiated MS mode (MSmodeSet) is private in the SDK.
        // We infer the active mode from the AUTO algorithm + target capabilities.
        const char* activeMode = "NONE";
        if (msmode & 0x04) activeMode = "MS3";
        else if (msmode & 0x01) activeMode = "MS1";
        std::cout << "[DirettaSync]   MS mode negotiated: " << activeMode
                  << " (AUTO selects highest supported)" << std::endl;
    } else {
        std::cout << "[DirettaSync]   MS modes: (available from next track — target reports capabilities after first connection)"
                  << std::endl;
    }
}

//=============================================================================
// Open/Close (Connection Management)
//=============================================================================

bool DirettaSync::open(const AudioFormat& format) {
    std::lock_guard<std::recursive_mutex> lifecycleLock(m_lifecycleMutex);
    m_openAbortRequested.store(false, std::memory_order_release);

    std::cout << "[DirettaSync] ========== OPEN ==========" << std::endl;
    std::cout << "[DirettaSync] Format: " << format.sampleRate << "Hz/"
              << format.bitDepth << "bit/" << format.channels << "ch "
              << (format.isDSD ? "DSD" : "PCM") << std::endl;

    if (!m_enabled) {
        std::cerr << "[DirettaSync] ERROR: Not enabled" << std::endl;
        return false;
    }

    // A target restart leaves the SDK object open with a stale connection
    // state. Never take the same-format quick-resume path in that state: tear
    // the session down, rediscover the target (its address may have changed),
    // and reopen the SDK in-process.
    if (m_open && !is_online()) {
        if (!reconnectSelectedTarget()) {
            std::cerr << "[DirettaSync] ERROR: Target is still offline" << std::endl;
            return false;
        }
    }

    // Reopen SDK if it was released (e.g., after playlist end)
    if (!m_sdkOpen) {
        std::cout << "[DirettaSync] SDK was released, reopening..." << std::endl;
        if (!openSyncConnection()) {
            std::cerr << "[DirettaSync] ERROR: Failed to reopen SDK" << std::endl;
            return false;
        }
        std::cout << "[DirettaSync] SDK reopened successfully" << std::endl;
    }

    bool newIsDsd = format.isDSD;
    bool needFullConnect = true;  // Whether we need connectPrepare/connect/connectWait

    // Fast path: Already open with same format - just reset buffer and resume
    // This avoids the expensive setSink/connect sequence for same-format track transitions
    if (m_open && m_hasPreviousFormat) {
        bool sameFormat = (m_previousFormat.sampleRate == format.sampleRate &&
                          m_previousFormat.bitDepth == format.bitDepth &&
                          m_previousFormat.channels == format.channels &&
                          m_previousFormat.isDSD == format.isDSD);

        std::cout << "[DirettaSync]   Previous: " << m_previousFormat.sampleRate << "Hz/"
                  << m_previousFormat.bitDepth << "bit/" << m_previousFormat.channels << "ch"
                  << (m_previousFormat.isDSD ? " DSD" : " PCM") << std::endl;
        std::cout << "[DirettaSync]   Current:  " << format.sampleRate << "Hz/"
                  << format.bitDepth << "bit/" << format.channels << "ch"
                  << (format.isDSD ? " DSD" : " PCM") << std::endl;

        if (sameFormat) {
            std::cout << "[DirettaSync] Same format - quick resume (no setSink)" << std::endl;

            // Send silence before transition to flush Diretta pipeline
            if (m_isDsdMode.load(std::memory_order_acquire)) {
                requestShutdownSilence(30);
                auto start = std::chrono::steady_clock::now();
                while (m_silenceBuffersRemaining.load(std::memory_order_acquire) > 0) {
                    if (std::chrono::steady_clock::now() - start > std::chrono::milliseconds(100)) break;
                    std::this_thread::yield();
                }
            }

            // Clear buffer and reset flags
            // NOTE: Do NOT reset m_postOnlineDelayDone for quick resume!
            // The DAC is already stable from the previous track - no need
            // to send additional silence after prefill completes.
            m_ringBuffer.clear();
            m_prefillComplete = false;
            m_rebuffering.store(false, std::memory_order_relaxed);
            // m_postOnlineDelayDone stays true - DAC already stable
            m_stabilizationCount = 0;
            m_stopRequested = false;
            m_draining = false;
            m_silenceBuffersRemaining = 0;
            play();
            m_playing = true;
            m_paused = false;

            if (g_logLevel >= LogLevel::DEBUG) {
                const auto& info = getSinkInfo();
                uint16_t msmode = sdkSupportedMsModes(info);
                if (msmode != 0) {
                    const char* activeMode = "NONE";
                    if (msmode & 0x04) activeMode = "MS3";
                    else if (msmode & 0x01) activeMode = "MS1";
                    DIRETTA_LOG("MS mode negotiated: " << activeMode);
                }
            }

            std::cout << "[DirettaSync] ========== OPEN COMPLETE (quick) ==========" << std::endl;
            return true;
        } else {
            // Format change detected
            bool wasDSD = m_previousFormat.isDSD;
            bool nowDSD = format.isDSD;
            bool nowPCM = !format.isDSD;

            // Detect rate changes (DSD or PCM)
            // DSD512×44.1 (22,579,200 Hz) ↔ DSD512×48 (24,576,000 Hz) requires clock domain change
            bool isDsdRateChange = wasDSD && nowDSD &&
                                   (m_previousFormat.sampleRate != format.sampleRate);
            bool isPcmRateChange = !wasDSD && nowPCM &&
                                   (m_previousFormat.sampleRate != format.sampleRate);

            if (wasDSD && (nowPCM || isDsdRateChange)) {
                // DSD→PCM or any DSD rate change: Full close/reopen for clean transition
                // I2S targets are timing-sensitive and need a clean break
                // Rate changes cause noise if target's internal buffers aren't fully flushed
                // Clock domain changes (44.1kHz ↔ 48kHz family) also require full reset
                // Note: We can't send silence here because playback is already stopped
                // (auto-stop happens before URI change), so getNewStream() isn't being called
                if (nowPCM) {
                    std::cout << "[DirettaSync] DSD->PCM transition - full close/reopen" << std::endl;
                } else {
                    int prevMultiplier = m_previousFormat.sampleRate / 2822400;
                    int newMultiplier = format.sampleRate / 2822400;
                    std::cout << "[DirettaSync] DSD" << (prevMultiplier * 64) << "->DSD"
                              << (newMultiplier * 64) << " rate change - full close/reopen" << std::endl;
                }

                int dsdMultiplier = m_previousFormat.sampleRate / 2822400;  // DSD64=1, DSD512=8
                std::cout << "[DirettaSync] Previous format was DSD" << (dsdMultiplier * 64) << std::endl;

                // Clear any pending silence requests (playback is stopped, can't send anyway)
                m_silenceBuffersRemaining = 0;

                // Stop playback and disconnect
                stop();
                disconnect(true);

                // disconnect(true) joins the SDK-owned sender before closing.
                closeSdkForClose();

                m_open = false;
                m_playing = false;
                m_paused = false;

                // Extended delay for target to fully reset
                // DSD→PCM needs delay for clock domain switch
                // DSD rate downgrade needs time to flush internal buffers
                // G4: Scale delay with DSD rate - higher rates have deeper pipelines
                // G1: Use interruptible wait for responsive shutdown
                int resetDelayMs = 200 * std::max(1, dsdMultiplier);  // 200ms (DSD64) to 1600ms (DSD512)
                std::cout << "[DirettaSync] Waiting " << resetDelayMs
                          << "ms for target to reset..." << std::endl;
                interruptibleWait(m_transitionMutex, m_transitionCv, m_transitionWakeup, resetDelayMs);

                // Check if abort was requested during wait
                if (m_openAbortRequested.load(std::memory_order_acquire)) {
                    std::cout << "[DirettaSync] open() aborted during DSD format transition" << std::endl;
                    m_openAbortRequested.store(false, std::memory_order_release);
                    return false;
                }

                // Reopen DIRETTA::Sync fresh
                if (!openSDK()) {
                    std::cerr << "[DirettaSync] Failed to re-open DIRETTA::Sync" << std::endl;
                    return false;
                }
                std::cout << "[DirettaSync] DIRETTA::Sync reopened" << std::endl;

                // Fall through to full open path (needFullConnect is already true)
            } else if (isPcmRateChange) {
                // PCM rate change: Full close/reopen for clean transition
                // Same issue as DSD - stale samples at old rate cause transition noise
                std::cout << "[DirettaSync] PCM " << m_previousFormat.sampleRate << "Hz->"
                          << format.sampleRate << "Hz rate change - full close/reopen" << std::endl;

                // Clear any pending silence requests
                m_silenceBuffersRemaining = 0;

                // Stop playback and disconnect
                stop();
                disconnect(true);

                // disconnect(true) joins the SDK-owned sender before closing.
                closeSdkForClose();

                m_open = false;
                m_playing = false;
                m_paused = false;

                // Shorter delay for PCM rate change (TEST: reduced from 200 to 100)
                // G1: Use interruptible wait for responsive shutdown
                int resetDelayMs = 100;
                std::cout << "[DirettaSync] Waiting " << resetDelayMs
                          << "ms for target to reset..." << std::endl;
                interruptibleWait(m_transitionMutex, m_transitionCv, m_transitionWakeup, resetDelayMs);

                // Check if abort was requested during wait
                if (m_openAbortRequested.load(std::memory_order_acquire)) {
                    std::cout << "[DirettaSync] open() aborted during PCM rate change" << std::endl;
                    m_openAbortRequested.store(false, std::memory_order_release);
                    return false;
                }

                // Reopen DIRETTA::Sync fresh
                if (!openSDK()) {
                    std::cerr << "[DirettaSync] Failed to re-open DIRETTA::Sync" << std::endl;
                    return false;
                }
                std::cout << "[DirettaSync] DIRETTA::Sync reopened" << std::endl;

                // Fall through to full open path
            } else {
                // Other format changes (PCM→DSD, bit depth change):
                // use existing reopenForFormatChange()
                std::cout << "[DirettaSync] Format change - reopen" << std::endl;
                if (!reopenForFormatChange()) {
                    std::cerr << "[DirettaSync] Failed to reopen for format change" << std::endl;
                    return false;
                }
            }
            needFullConnect = true;
        }
    }

    // Full reset for first open or after format change reopen
    if (needFullConnect) {
        fullReset();

        // Check if abort was requested while we were doing format transition
        if (m_openAbortRequested.load(std::memory_order_acquire)) {
            std::cout << "[DirettaSync] open() aborted before sink configuration" << std::endl;
            m_openAbortRequested.store(false, std::memory_order_release);
            return false;
        }

        if (g_logLevel >= LogLevel::DEBUG && m_hasPreviousFormat) {
            const auto& info = getSinkInfo();
            uint16_t msmode = sdkSupportedMsModes(info);
            if (msmode != 0) {
                const char* activeMode = "NONE";
                if (msmode & 0x04) activeMode = "MS3";
                else if (msmode & 0x01) activeMode = "MS1";
                DIRETTA_LOG("MS mode negotiated: " << activeMode);
            }
        }
    }
    m_isDsdMode.store(newIsDsd, std::memory_order_release);
    m_isRemoteStream.store(format.isRemoteStream, std::memory_order_release);

    if (format.isRemoteStream) {
        std::cout << "[DirettaSync] Remote stream detected - using larger buffer" << std::endl;
    }

    uint32_t effectiveSampleRate;
    int effectiveChannels = format.channels;
    int bitsPerSample;

    try {
        if (m_isDsdMode.load(std::memory_order_acquire)) {
            uint32_t dsdBitRate = format.sampleRate;
            uint32_t byteRate = dsdBitRate / 8;
            effectiveSampleRate = dsdBitRate;
            bitsPerSample = 1;

            DIRETTA_LOG("DSD: bitRate=" << dsdBitRate << " byteRate=" << byteRate);

            configureSinkDSD(dsdBitRate, format.channels, format);
            configureRingDSD(byteRate, format.channels);
        } else {
            effectiveSampleRate = format.sampleRate;

            int acceptedBits;
            configureSinkPCM(format.sampleRate, format.channels, format.bitDepth, acceptedBits);
            bitsPerSample = acceptedBits;

            int direttaBps = (acceptedBits == 32) ? 4 : (acceptedBits == 24) ? 3 : 2;
            int inputBps = (format.bitDepth == 32 || format.bitDepth == 24) ? 4 : 2;

            configureRingPCM(format.sampleRate, format.channels, direttaBps, inputBps,
                             format.bitDepth, acceptedBits);
        }
    } catch (const std::exception& e) {
        std::cerr << "[DirettaSync] Sink configuration failed: " << e.what() << std::endl;
        if (!isExpectedSinkConfigurationError(e.what())) {
            m_diagnostics.recordSdkError();
        }
        markStatusError("PCM_OUTPUT_MODE", e.what());
        return false;
    } catch (...) {
        m_diagnostics.recordSdkError();
        throw;
    }

    unsigned int cycleTimeUs = calculateCycleTime(effectiveSampleRate, effectiveChannels, bitsPerSample);
    ACQUA::Clock cycleTime = ACQUA::Clock::MicroSeconds(cycleTimeUs);

    // Initial delay - Target needs time to prepare for new format
    // Longer delay for first open/reconnect, shorter for reconfigure
    int initialDelayMs = needFullConnect ? 500 : 200;
    std::this_thread::sleep_for(std::chrono::milliseconds(initialDelayMs));

    // setSink reconfiguration
    bool sinkSet = false;
    int maxAttempts = needFullConnect ? DirettaRetry::SETSINK_RETRIES_FULL : DirettaRetry::SETSINK_RETRIES_QUICK;
    int retryDelayMs = needFullConnect ? DirettaRetry::SETSINK_DELAY_FULL_MS : DirettaRetry::SETSINK_DELAY_QUICK_MS;
    for (int attempt = 0; attempt < maxAttempts && !sinkSet; attempt++) {
        if (attempt > 0) {
            DIRETTA_LOG("setSink retry #" << attempt);
            std::this_thread::sleep_for(std::chrono::milliseconds(retryDelayMs));
        }
        try {
            sinkSet = setSink(m_targetAddress, cycleTime, false, m_effectiveMTU);
        } catch (...) {
            m_diagnostics.recordSdkError();
            throw;
        }
        if (!sinkSet) {
            m_diagnostics.recordSdkError();
        }
    }

    if (!sinkSet) {
        std::cerr << "[DirettaSync] Failed to set sink after " << maxAttempts << " attempts" << std::endl;
        markStatusError("MTU", "SDK setSink() rejected the effective MTU");
        return false;
    }

    refreshStatusSnapshot(false, "sink configured; awaiting online readback");

    // SDK 149: Query format support after setSink to initialize internal structures
    // This may be required for stream objects to be properly allocated
    if (needFullConnect) {
        inquirySupportFormat(m_targetAddress);
    }

    if (!applyTransferMode(m_config.transferMode, cycleTime)) {
        std::cerr << "[DirettaSync] Failed to apply requested transfer profile" << std::endl;
        return false;
    }

    // Connect sequence - only needed after disconnect
    if (needFullConnect) {
        bool prepared = false;
        try {
            prepared = connectPrepare();
        } catch (...) {
            m_diagnostics.recordSdkError();
            throw;
        }
        if (!prepared) {
            m_diagnostics.recordSdkError();
            std::cerr << "[DirettaSync] connectPrepare failed" << std::endl;
            return false;
        }

        bool connected = false;
        for (int attempt = 0; attempt < DirettaRetry::CONNECT_RETRIES && !connected; attempt++) {
            if (attempt > 0) {
                DIRETTA_LOG("connect retry #" << attempt);
                std::this_thread::sleep_for(std::chrono::milliseconds(DirettaRetry::CONNECT_DELAY_MS));
            }
            try {
                connected = connectSdk();
            } catch (...) {
                m_diagnostics.recordSdkError();
                throw;
            }
            if (!connected) {
                m_diagnostics.recordSdkError();
            }
        }

        if (!connected) {
            std::cerr << "[DirettaSync] connect failed" << std::endl;
            return false;
        }

#if DIRETTA_SDK_RELEASE_NO != 160
        bool waited = false;
        try {
            waited = connectWait();
        } catch (...) {
            m_diagnostics.recordSdkError();
            throw;
        }
        if (!waited) {
            m_diagnostics.recordSdkError();
            std::cerr << "[DirettaSync] connectWait failed" << std::endl;
            disconnect();
            return false;
        }
#endif
    } else {
        DIRETTA_LOG("Skipping connect sequence (still connected)");
    }

    // Clear buffer and start playback
    m_ringBuffer.clear();
    m_prefillComplete = false;
    m_postOnlineDelayDone = false;

    play();

    if (!waitForOnline(m_config.onlineWaitMs)) {
        std::cerr << "[DirettaSync] ERROR: Target did not come online within timeout" << std::endl;
        m_diagnostics.recordSdkError();
        resetFailedConnection("online timeout");
        return false;
    }

    // Read the SDK's current work mode and MS mode only after the target is
    // online.  SDK149.8 documents that is_MSmode() returns MSMODE_NONE while
    // offline, which is not a valid effective readback for that state.
    captureSdkReadback(true);
    refreshStatusSnapshot(true, "SDK readback captured");

    m_postOnlineDelayDone = false;
    m_stabilizationCount = 0;

    // Save format state
    m_previousFormat = format;
    m_hasPreviousFormat = true;
    m_currentFormat = format;

    m_open = true;
    m_playing = true;
    m_paused = false;

    std::cout << "[DirettaSync] ========== OPEN COMPLETE ==========" << std::endl;
    return true;
}

bool DirettaSync::close() {
    std::lock_guard<std::recursive_mutex> lifecycleLock(m_lifecycleMutex);

    std::cout << "[DirettaSync] Close()" << std::endl;

    if (!m_open) {
        DIRETTA_LOG("Not open");
        return true;
    }

    // Signal any running open() to abort
    m_openAbortRequested.store(true, std::memory_order_release);
    m_transitionWakeup.store(true, std::memory_order_release);
    m_transitionCv.notify_all();

    // Request shutdown silence only while the SDK is still playing. Explicit
    // STOP already sent its tail before release(), so waiting here would only
    // add a guaranteed timeout with no worker consuming the request.
    if (m_playing && is_online()) {
        requestShutdownSilence(m_isDsdMode.load(std::memory_order_acquire) ? 50 : 20);

        auto start = std::chrono::steady_clock::now();
        while (m_silenceBuffersRemaining.load(std::memory_order_acquire) > 0) {
            if (std::chrono::steady_clock::now() - start > std::chrono::milliseconds(150)) {
                DIRETTA_LOG("Silence timeout");
                break;
            }
            std::this_thread::yield();
        }
    }

    m_stopRequested = true;

    stopSdkForClose();
    // The SDK now owns the actual thread handle, entry and terminal-state tail.
    // Its wait=true path joins that sender; never mix in an application join.
    disconnectSdkForClose(true);
    markSdkReadbackOffline();
    closeSdkForClose();
    m_sdkOpen = false;

    // Brief delay for target to process disconnect (like reopenForFormatChange)
    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    m_open = false;
    m_playing = false;
    m_paused = false;
    m_rebuffering.store(false, std::memory_order_relaxed);
    refreshStatusSnapshot(false, "disconnected");

    // Reset cached consumer generation to force reload on next getNewStream()
    m_cachedConsumerGen = UINT32_MAX;

    m_openAbortRequested.store(false, std::memory_order_release);
    DIRETTA_LOG("Close() done (SDK closed)");
    return true;
}

bool DirettaSync::release() {
    std::lock_guard<std::recursive_mutex> lifecycleLock(m_lifecycleMutex);

    std::cout << "[DirettaSync] Release() - fully releasing target" << std::endl;

    // A powered-off/rebooting target cannot acknowledge the graceful
    // disconnect used by close(). Force-close the local SDK session instead so
    // the daemon does not retain a stale connection until process restart.
    if ((m_open || m_sdkOpen) && !is_online()) {
        resetFailedConnection("release while target offline");
        return true;
    }

    // First do a normal close if still open
    if (m_open) {
        if (!close()) return false;
    }

    // Now fully close the SDK connection so target is released
    if (m_sdkOpen) {
        DIRETTA_LOG("Closing SDK connection...");

        // Close SDK-level connection
        closeSdkForClose();
        m_sdkOpen = false;

        // Brief delay to ensure target processes the disconnect
        std::this_thread::sleep_for(std::chrono::milliseconds(100));

        std::cout << "[DirettaSync] Target released" << std::endl;
    }

    // Clear format state so next open() starts fresh
    m_hasPreviousFormat = false;

    // v2.0.1 FIX: Reset cached consumer generation to force reload on next getNewStream()
    m_cachedConsumerGen = UINT32_MAX;
    return true;
}

void DirettaSync::resetDisconnected() {
    std::lock_guard<std::recursive_mutex> lifecycleLock(m_lifecycleMutex);
    if (is_online()) {
        return;
    }
    resetFailedConnection("target disconnected during playback");
}

bool DirettaSync::reconnectSelectedTarget() {
    std::lock_guard<std::recursive_mutex> lifecycleLock(m_lifecycleMutex);
    if (is_online()) {
        return true;
    }

    resetFailedConnection("reconnect selected target");
    if (!rediscoverSelectedTarget()) {
        return false;
    }
    if (!measureMTU()) {
        DIRETTA_LOG("MTU measurement failed during reconnect, using fallback");
    }
    m_calculator = std::make_unique<DirettaCycleCalculator>(m_effectiveMTU);
    if (!openSyncConnection()) {
        return false;
    }

    m_isFirstConnect = true;
    m_diagnostics.recordReconnect();
    return true;
}

void DirettaSync::resetFailedConnection(const char* reason) {
    DIRETTA_LOG("Resetting failed connection: " << reason);
    markSdkReadbackOffline();

    m_openAbortRequested.store(true, std::memory_order_release);
    m_transitionWakeup.store(true, std::memory_order_release);
    m_transitionCv.notify_all();
    m_stopRequested.store(true, std::memory_order_release);
    m_draining.store(false, std::memory_order_release);

    if (m_sdkOpen) {
        stopSdkForClose();
        disconnectSdkForClose(DIRETTA_SDK_RELEASE_NO == 160);
#if DIRETTA_SDK_RELEASE_NO == 160
        m_joinSdkSenderOnly = true;
        try {
            connectSdk();
        } catch (...) {
            m_joinSdkSenderOnly = false;
            throw;
        }
        m_joinSdkSenderOnly = false;
#endif
        closeSdkForClose();
        m_sdkOpen = false;
    }

    {
        std::lock_guard<std::mutex> configLock(m_configMutex);
        ReconfigureGuard guard(*this);
        m_ringBuffer.clear();
        m_prefillComplete = false;
        m_postOnlineDelayDone = false;
        m_rebuffering.store(false, std::memory_order_relaxed);
        m_silenceBuffersRemaining = 0;
    }

    m_open = false;
    m_playing = false;
    m_paused = false;
    m_hasPreviousFormat = false;
    m_sinkBitDepth = 0;
    m_cachedConsumerGen = UINT32_MAX;
    m_openAbortRequested.store(false, std::memory_order_release);
    m_transitionWakeup.store(false, std::memory_order_release);
    refreshStatusSnapshot(false, reason);
    DIRETTA_LOG("Failed connection reset complete");
}

bool DirettaSync::reopenForFormatChange() {
    DIRETTA_LOG("reopenForFormatChange: stopping...");

    stopSdkForClose();
    disconnectSdkForClose(true);
    markSdkReadbackOffline();

    // SDK disconnect/close share ownership of the SDK-managed sender.
    closeSdkForClose();

    // G1: Use interruptible wait for responsive shutdown
    DIRETTA_LOG("Waiting " << m_config.formatSwitchDelayMs << "ms...");
    interruptibleWait(m_transitionMutex, m_transitionCv, m_transitionWakeup,
                      static_cast<int>(m_config.formatSwitchDelayMs));

    // Check if abort was requested during wait
    if (m_openAbortRequested.load(std::memory_order_acquire)) {
        std::cout << "[DirettaSync] reopenForFormatChange() aborted" << std::endl;
        m_openAbortRequested.store(false, std::memory_order_release);
        return false;
    }

    if (!openSDK()) {
        std::cerr << "[DirettaSync] Failed to re-open sync" << std::endl;
        return false;
    }

    // NOTE: Do NOT call setSink() or inquirySupportFormat() here!
    // The caller will handle all configuration with the proper cycleTime
    // calculated from the new format. Calling setSink() twice with different
    // parameters corrupts SDK 149's internal stream state.

    DIRETTA_LOG("reopenForFormatChange complete (SDK reopened, awaiting caller config)");
    return true;
}

void DirettaSync::fullReset() {
    DIRETTA_LOG("fullReset()");

    m_stopRequested = true;
    m_draining = false;

    int waitCount = 0;
    while (m_workerActive.load(std::memory_order_acquire) && waitCount < 50) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        waitCount++;
    }

    {
        std::lock_guard<std::mutex> lock(m_configMutex);
        ReconfigureGuard guard(*this);

        m_prefillComplete = false;
        m_postOnlineDelayDone = false;
        m_silenceBuffersRemaining = 0;
        m_stabilizationCount = 0;
        m_streamCount = 0;
        m_pushCount = 0;
        m_rebuffering.store(false, std::memory_order_relaxed);
        m_isDsdMode.store(false, std::memory_order_release);
        m_needDsdBitReversal.store(false, std::memory_order_release);
        m_needDsdByteSwap.store(false, std::memory_order_release);
        m_isLowBitrate.store(false, std::memory_order_release);
        m_isRemoteStream.store(false, std::memory_order_release);
        m_need24BitPack.store(false, std::memory_order_release);
        m_need16To32Upsample.store(false, std::memory_order_release);
        m_need16To24Upsample.store(false, std::memory_order_release);
        m_bytesPerFrame.store(0, std::memory_order_release);
        m_framesPerBufferRemainder.store(0, std::memory_order_release);
        m_framesPerBufferAccumulator.store(0, std::memory_order_release);

        m_ringBuffer.clear();
    }

    // v2.0.1 FIX: Reset cached consumer generation to force reload on next getNewStream()
    m_cachedConsumerGen = UINT32_MAX;

    m_stopRequested = false;
}

//=============================================================================
// Sink Configuration
//=============================================================================

void DirettaSync::configureSinkPCM(int rate, int channels, int inputBits, int& acceptedBits) {
    std::lock_guard<std::mutex> lock(m_configMutex);

    DIRETTA::FormatConfigure fmt;
    fmt.setSpeed(rate);
    fmt.setChannel(channels);

    auto checkBits = [&](int bits) {
        fmt.setFormat(pcmFormatIdForBits(bits));
        return checkSinkSupport(fmt);
    };

    auto selectBits = [&](int bits) {
        fmt.setFormat(pcmFormatIdForBits(bits));
        setSinkConfigure(fmt);
        acceptedBits = bits;
        DIRETTA_LOG("PCM sink selected_bits=" << bits
                    << " mode=" << pcmOutputModeName(m_config.pcmOutputMode));
        DIRETTA_LOG("Sink PCM: " << rate << "Hz " << channels << "ch " << bits << "-bit");
    };

    bool support16 = checkBits(16);
    bool support24 = checkBits(24);
    bool support32 = checkBits(32);

    DIRETTA_LOG("PCM src rate=" << rate
                << " ch=" << channels
                << " bits=" << inputBits
                << " fmt=s" << inputBits
                << " transport=" << (m_isRemoteStream.load(std::memory_order_acquire) ? "remote" : "local"));
    DIRETTA_LOG("PCM device sink="
                << (m_targetName.empty() ? "(unknown)" : m_targetName)
                << " output="
                << (m_targetOutput.empty() ? "(unknown)" : m_targetOutput));
    DIRETTA_LOG("PCM sink support: 16=" << yesNo(support16)
                << " 24=" << yesNo(support24)
                << " 32=" << yesNo(support32));

    auto trySelect = [&](int bits) {
        bool supported = (bits == 16) ? support16 : (bits == 24) ? support24 : support32;
        if (supported) {
            selectBits(bits);
            return true;
        }
        return false;
    };

    auto forceSelect = [&](int bits) {
        if (!trySelect(bits)) {
            DIRETTA_LOG("PCM sink selected_bits=none mode=" << pcmOutputModeName(m_config.pcmOutputMode));
            throw std::runtime_error("Forced PCM output mode is not supported by sink");
        }
    };

    switch (m_config.pcmOutputMode) {
        case PcmOutputMode::FORCE_16:
            forceSelect(16);
            return;
        case PcmOutputMode::FORCE_24:
            forceSelect(24);
            return;
        case PcmOutputMode::FORCE_32:
            forceSelect(32);
            return;
        case PcmOutputMode::PREFER_32:
            if (trySelect(32)) return;
            break;
        case PcmOutputMode::AUTO:
            break;
    }

    // Auto mode is source-bit-depth first. This avoids unnecessary container
    // promotion such as 16->24 packed, which causes Holo Red USB targets to
    // run an extra 24->32 shift path before the DAC.
    if (inputBits <= 16 && trySelect(16)) {
        return;
    }

    if (inputBits == 24 && trySelect(24)) {
        return;
    }

    if (inputBits >= 32 && trySelect(32)) {
        return;
    }

    if (trySelect(24)) {
        return;
    }

    if (trySelect(16)) {
        return;
    }

    DIRETTA_LOG("PCM sink selected_bits=none mode=" << pcmOutputModeName(m_config.pcmOutputMode));
    throw std::runtime_error("No supported PCM format found");
}

void DirettaSync::configureSinkDSD(uint32_t dsdBitRate, int channels, const AudioFormat& format) {
    std::lock_guard<std::mutex> lock(m_configMutex);

    DIRETTA_LOG("DSD: bitRate=" << dsdBitRate << " ch=" << channels);

    // Source format: DSF=LSB, DFF=MSB
    bool sourceIsLSB = (format.dsdFormat == AudioFormat::DSDFormat::DSF);
    DIRETTA_LOG("Source DSD format: " << (sourceIsLSB ? "LSB (DSF)" : "MSB (DFF)"));

    const auto& info = getSinkInfo();
    DIRETTA_LOG("Sink DSD support: " << (info.checkSinkSupportDSD() ? "YES" : "NO"));
    DIRETTA_LOG("Sink DSD LSB: " << (info.checkSinkSupportDSDlsb() ? "YES" : "NO"));
    DIRETTA_LOG("Sink DSD MSB: " << (info.checkSinkSupportDSDmsb() ? "YES" : "NO"));

    DIRETTA::FormatConfigure fmt;
    fmt.setSpeed(dsdBitRate);
    fmt.setChannel(channels);

    // Try LSB | BIG first (most common for DSF files)
    fmt.setFormat(DIRETTA::FormatID::FMT_DSD1 |
                  DIRETTA::FormatID::FMT_DSD_SIZ_32 |
                  DIRETTA::FormatID::FMT_DSD_LSB |
                  DIRETTA::FormatID::FMT_DSD_BIG);
    if (checkSinkSupport(fmt)) {
        setSinkConfigure(fmt);
        m_needDsdBitReversal.store(!sourceIsLSB, std::memory_order_release);  // Reverse if source is MSB (DFF)
        m_needDsdByteSwap.store(false, std::memory_order_release);  // BIG endian = no swap
        // Set cached conversion mode: no swap, maybe bit reverse
        m_dsdConversionMode.store(m_needDsdBitReversal.load(std::memory_order_acquire)
            ? DirettaRingBuffer::DSDConversionMode::BitReverseOnly
            : DirettaRingBuffer::DSDConversionMode::Passthrough, std::memory_order_release);
        DIRETTA_LOG("Sink DSD: LSB | BIG"
                    << (m_needDsdBitReversal.load(std::memory_order_acquire) ? " (bit reversal)" : "")
                    << " mode=" << static_cast<int>(m_dsdConversionMode.load(std::memory_order_relaxed)));
        return;
    }

    // Try MSB | BIG
    fmt.setFormat(DIRETTA::FormatID::FMT_DSD1 |
                  DIRETTA::FormatID::FMT_DSD_SIZ_32 |
                  DIRETTA::FormatID::FMT_DSD_MSB |
                  DIRETTA::FormatID::FMT_DSD_BIG);
    if (checkSinkSupport(fmt)) {
        setSinkConfigure(fmt);
        m_needDsdBitReversal.store(sourceIsLSB, std::memory_order_release);  // Reverse if source is LSB (DSF)
        m_needDsdByteSwap.store(false, std::memory_order_release);  // BIG endian = no swap
        // Set cached conversion mode: no swap, maybe bit reverse
        m_dsdConversionMode.store(m_needDsdBitReversal.load(std::memory_order_acquire)
            ? DirettaRingBuffer::DSDConversionMode::BitReverseOnly
            : DirettaRingBuffer::DSDConversionMode::Passthrough, std::memory_order_release);
        DIRETTA_LOG("Sink DSD: MSB | BIG"
                    << (m_needDsdBitReversal.load(std::memory_order_acquire) ? " (bit reversal)" : "")
                    << " mode=" << static_cast<int>(m_dsdConversionMode.load(std::memory_order_relaxed)));
        return;
    }

    // Try LSB | LITTLE
    fmt.setFormat(DIRETTA::FormatID::FMT_DSD1 |
                  DIRETTA::FormatID::FMT_DSD_SIZ_32 |
                  DIRETTA::FormatID::FMT_DSD_LSB |
                  DIRETTA::FormatID::FMT_DSD_LITTLE);
    if (checkSinkSupport(fmt)) {
        setSinkConfigure(fmt);
        m_needDsdBitReversal.store(!sourceIsLSB, std::memory_order_release);
        m_needDsdByteSwap.store(true, std::memory_order_release);  // LITTLE endian = swap bytes
        // Set cached conversion mode: always swap, maybe bit reverse
        m_dsdConversionMode.store(m_needDsdBitReversal.load(std::memory_order_acquire)
            ? DirettaRingBuffer::DSDConversionMode::BitReverseAndSwap
            : DirettaRingBuffer::DSDConversionMode::ByteSwapOnly, std::memory_order_release);
        DIRETTA_LOG("Sink DSD: LSB | LITTLE"
                    << (m_needDsdBitReversal.load(std::memory_order_acquire) ? " (bit reversal)" : "")
                    << " (byte swap) mode=" << static_cast<int>(m_dsdConversionMode.load(std::memory_order_relaxed)));
        return;
    }

    // Try MSB | LITTLE
    fmt.setFormat(DIRETTA::FormatID::FMT_DSD1 |
                  DIRETTA::FormatID::FMT_DSD_SIZ_32 |
                  DIRETTA::FormatID::FMT_DSD_MSB |
                  DIRETTA::FormatID::FMT_DSD_LITTLE);
    if (checkSinkSupport(fmt)) {
        setSinkConfigure(fmt);
        m_needDsdBitReversal.store(sourceIsLSB, std::memory_order_release);
        m_needDsdByteSwap.store(true, std::memory_order_release);  // LITTLE endian = swap bytes
        // Set cached conversion mode: always swap, maybe bit reverse
        m_dsdConversionMode.store(m_needDsdBitReversal.load(std::memory_order_acquire)
            ? DirettaRingBuffer::DSDConversionMode::BitReverseAndSwap
            : DirettaRingBuffer::DSDConversionMode::ByteSwapOnly, std::memory_order_release);
        DIRETTA_LOG("Sink DSD: MSB | LITTLE"
                    << (m_needDsdBitReversal.load(std::memory_order_acquire) ? " (bit reversal)" : "")
                    << " (byte swap) mode=" << static_cast<int>(m_dsdConversionMode.load(std::memory_order_relaxed)));
        return;
    }

    // Last resort - assume LSB | BIG target
    fmt.setFormat(DIRETTA::FormatID::FMT_DSD1);
    if (checkSinkSupport(fmt)) {
        setSinkConfigure(fmt);
        m_needDsdBitReversal.store(!sourceIsLSB, std::memory_order_release);
        m_needDsdByteSwap.store(false, std::memory_order_release);
        DIRETTA_LOG("Sink DSD: FMT_DSD1 only"
                    << (m_needDsdBitReversal.load(std::memory_order_acquire) ? " (bit reversal)" : ""));

        // Set cached conversion mode for optimized DSD path
        bool needReverse = m_needDsdBitReversal.load(std::memory_order_acquire);
        bool needSwap = m_needDsdByteSwap.load(std::memory_order_acquire);
        if (needReverse && needSwap) {
            m_dsdConversionMode.store(DirettaRingBuffer::DSDConversionMode::BitReverseAndSwap, std::memory_order_release);
        } else if (needReverse) {
            m_dsdConversionMode.store(DirettaRingBuffer::DSDConversionMode::BitReverseOnly, std::memory_order_release);
        } else if (needSwap) {
            m_dsdConversionMode.store(DirettaRingBuffer::DSDConversionMode::ByteSwapOnly, std::memory_order_release);
        } else {
            m_dsdConversionMode.store(DirettaRingBuffer::DSDConversionMode::Passthrough, std::memory_order_release);
        }
        DIRETTA_LOG("DSD conversion mode: " << static_cast<int>(m_dsdConversionMode.load(std::memory_order_relaxed)));
        return;
    }

    throw std::runtime_error("No supported DSD format found");
}

//=============================================================================
// Ring Buffer Configuration
//=============================================================================

void DirettaSync::configureRingPCM(int rate, int channels, int direttaBps, int inputBps,
                                   int inputBits, int sinkBits) {
    std::lock_guard<std::mutex> lock(m_configMutex);
    ReconfigureGuard guard(*this);

    m_sampleRate.store(rate, std::memory_order_release);
    m_channels.store(channels, std::memory_order_release);
    m_bytesPerSample.store(direttaBps, std::memory_order_release);
    m_inputBytesPerSample.store(inputBps, std::memory_order_release);
    m_inputBitDepth.store(inputBits, std::memory_order_release);
    m_sinkBitDepth.store(sinkBits, std::memory_order_release);
    m_need24BitPack.store(direttaBps == 3 && inputBps == 4, std::memory_order_release);
    m_need16To32Upsample.store(direttaBps == 4 && inputBps == 2, std::memory_order_release);
    m_need16To24Upsample.store(direttaBps == 3 && inputBps == 2, std::memory_order_release);
    m_isDsdMode.store(false, std::memory_order_release);
    m_needDsdBitReversal.store(false, std::memory_order_release);
    m_needDsdByteSwap.store(false, std::memory_order_release);
    m_isLowBitrate.store(direttaBps <= 2 && rate <= 48000, std::memory_order_release);
    m_dsdConversionMode.store(DirettaRingBuffer::DSDConversionMode::Passthrough, std::memory_order_release);

    // Increment format generation to invalidate cached values in sendAudio
    m_formatGeneration.fetch_add(1, std::memory_order_release);
    // C1: Also increment consumer generation for getNewStream
    m_consumerStateGen.fetch_add(1, std::memory_order_release);

    size_t bytesPerSecond = static_cast<size_t>(rate) * channels * direttaBps;
    bool remoteStream = m_isRemoteStream.load(std::memory_order_acquire);
    float bufferSeconds = DirettaBuffer::pcmBufferSeconds(static_cast<uint32_t>(rate), remoteStream);
    size_t ringSize = DirettaBuffer::calculateBufferSize(bytesPerSecond, bufferSeconds);

    m_ringBuffer.resize(ringSize, 0x00);
    ringSize = m_ringBuffer.size();
    m_lastS24EffectiveLogGen = UINT32_MAX;
    DIRETTA_LOG("S24 hint=reset effective="
                << DirettaRingBuffer::s24PackModeName(m_ringBuffer.getS24PackMode()));

    int bytesPerFrame = channels * direttaBps;

    // Calculate bytesPerBuffer to match DirettaCycleCalculator
    // The cycle time is calculated as: cycleTimeUs = (efficientMTU / bytesPerSecond) * 1000000
    // SDK's m_effectiveMTU already accounts for IP/UDP headers, only Diretta overhead (~3 bytes)
    // Tested by Hoorna: OVERHEAD=3 works at MTU 1500
    constexpr int OVERHEAD = 3;
    int efficientMTU = static_cast<int>(m_effectiveMTU) - OVERHEAD;
    if (efficientMTU < 64) efficientMTU = 1497;  // Fallback (1500 - 3)

    // Align to frame boundary for clean audio
    int framesPerBuffer = efficientMTU / bytesPerFrame;
    int bytesPerBuffer = framesPerBuffer * bytesPerFrame;

    // For low sample rates (<=96kHz), 1ms worth of data fits in MTU, use that instead
    // This gives better timing resolution and matches original behavior
    int bytesPerMs = (rate / 1000) * bytesPerFrame;
    if (bytesPerMs <= efficientMTU) {
        // Low sample rate: use 1ms buffers with drift correction for 44.1kHz family
        int framesBase = rate / 1000;
        int framesRemainder = rate % 1000;
        bytesPerBuffer = framesBase * bytesPerFrame;

        m_bytesPerFrame.store(bytesPerFrame, std::memory_order_release);
        m_framesPerBufferRemainder.store(static_cast<uint32_t>(framesRemainder), std::memory_order_release);
        m_framesPerBufferAccumulator.store(0, std::memory_order_release);
        m_bytesPerBuffer.store(bytesPerBuffer, std::memory_order_release);

        DIRETTA_LOG("PCM buffer (1ms): " << bytesPerBuffer << " bytes (" << framesBase << " frames)");
    } else {
        // High sample rate: use MTU-sized buffers, no drift correction needed
        // Cycle time and buffer size are matched via DirettaCycleCalculator
        m_bytesPerFrame.store(bytesPerFrame, std::memory_order_release);
        m_framesPerBufferRemainder.store(0, std::memory_order_release);
        m_framesPerBufferAccumulator.store(0, std::memory_order_release);
        m_bytesPerBuffer.store(bytesPerBuffer, std::memory_order_release);

        DIRETTA_LOG("PCM buffer (MTU): " << bytesPerBuffer << " bytes (" << framesPerBuffer << " frames)");
    }

    bool highRate = static_cast<uint32_t>(rate) > DirettaBuffer::HIGHRATE_THRESHOLD;
    m_prefillTarget = DirettaBuffer::calculatePrefill(bytesPerSecond, false,
        m_isLowBitrate.load(std::memory_order_acquire), remoteStream,
        static_cast<uint32_t>(rate));
    m_prefillTarget = std::min(m_prefillTarget, ringSize / (highRate ? 2 : 4));
    m_prefillComplete = false;

    DIRETTA_LOG("Ring PCM: " << rate << "Hz " << channels << "ch "
                << direttaBps << "bps, buffer=" << ringSize
                << ", bytesPerBuffer=" << bytesPerBuffer
                << ", prefill=" << m_prefillTarget);
    DIRETTA_LOG("PCM path input_bps=" << inputBps
                << " diretta_bps=" << direttaBps
                << " conversion=" << pcmConversionName(inputBits, sinkBits, inputBps, direttaBps));
}

void DirettaSync::configureRingDSD(uint32_t byteRate, int channels) {
    std::lock_guard<std::mutex> lock(m_configMutex);
    ReconfigureGuard guard(*this);

    m_isDsdMode.store(true, std::memory_order_release);
    m_need24BitPack.store(false, std::memory_order_release);
    m_need16To32Upsample.store(false, std::memory_order_release);
    m_need16To24Upsample.store(false, std::memory_order_release);
    m_channels.store(channels, std::memory_order_release);
    m_isLowBitrate.store(false, std::memory_order_release);
    // DSD always uses DSD_BUFFER_SECONDS regardless of source type
    m_isRemoteStream.store(false, std::memory_order_release);

    // Increment format generation to invalidate cached values in sendAudio
    m_formatGeneration.fetch_add(1, std::memory_order_release);
    // C1: Also increment consumer generation for getNewStream
    m_consumerStateGen.fetch_add(1, std::memory_order_release);

    uint32_t bytesPerSecond = byteRate * channels;
    size_t ringSize = DirettaBuffer::calculateBufferSize(bytesPerSecond, DirettaBuffer::DSD_BUFFER_SECONDS);

    m_ringBuffer.resize(ringSize, 0x69);  // DSD silence
    ringSize = m_ringBuffer.size();

    // Calculate bytesPerBuffer to match DirettaCycleCalculator
    // SDK's m_effectiveMTU already accounts for IP/UDP headers, only Diretta overhead (~3 bytes)
    // Tested by Hoorna: OVERHEAD=3 works at MTU 1500
    constexpr int OVERHEAD = 3;
    int efficientMTU = static_cast<int>(m_effectiveMTU) - OVERHEAD;
    if (efficientMTU < 64) efficientMTU = 1497;  // Fallback (1500 - 3)

    size_t blockSize = 4 * channels;
    size_t bytesPerBuffer = (efficientMTU / blockSize) * blockSize;
    if (bytesPerBuffer < 64) bytesPerBuffer = 64;

    // For low DSD rates where 1ms fits in MTU, use 1ms buffers
    uint32_t inputBytesPerMs = (byteRate / 1000) * channels;
    size_t bytesPerMsAligned = ((inputBytesPerMs + blockSize - 1) / blockSize) * blockSize;
    if (bytesPerMsAligned <= static_cast<size_t>(efficientMTU)) {
        bytesPerBuffer = bytesPerMsAligned;
        DIRETTA_LOG("DSD buffer (1ms): " << bytesPerBuffer << " bytes");
    } else {
        DIRETTA_LOG("DSD buffer (MTU): " << bytesPerBuffer << " bytes");
    }

    m_bytesPerBuffer.store(static_cast<int>(bytesPerBuffer), std::memory_order_release);
    m_bytesPerFrame.store(0, std::memory_order_release);
    m_framesPerBufferRemainder.store(0, std::memory_order_release);
    m_framesPerBufferAccumulator.store(0, std::memory_order_release);

    m_prefillTarget = DirettaBuffer::calculatePrefill(bytesPerSecond, true, false);
    m_prefillTarget = std::min(m_prefillTarget, ringSize / 4);
    m_prefillComplete = false;

    DIRETTA_LOG("Ring DSD: byteRate=" << byteRate << " ch=" << channels
                << " buffer=" << ringSize << " bytesPerBuffer=" << bytesPerBuffer
                << " prefill=" << m_prefillTarget);
}

//=============================================================================
// Playback Control
//=============================================================================

bool DirettaSync::startPlayback() {
    std::lock_guard<std::recursive_mutex> lifecycleLock(m_lifecycleMutex);
    if (!m_open) return false;
    if (m_playing && !m_paused) return true;

    if (m_paused) {
        resumePlayback();
        return true;
    }

    play();
    m_playing = true;
    m_paused = false;
    return true;
}

void DirettaSync::stopPlayback(bool immediate) {
    // Signal any running open() to abort early
    m_openAbortRequested.store(true, std::memory_order_release);
    m_transitionWakeup.store(true, std::memory_order_release);
    m_transitionCv.notify_all();

    std::lock_guard<std::recursive_mutex> lifecycleLock(m_lifecycleMutex);
    m_openAbortRequested.store(false, std::memory_order_release);

    // Log accumulated underruns at session end
    uint32_t underruns = m_sessionUnderrunCount.exchange(0, std::memory_order_relaxed);
    if (underruns > 0) {
        std::cerr << "[DirettaSync] Session had " << underruns << " underrun(s)" << std::endl;
    }

    if (!m_playing) return;

    if (!immediate) {
        requestShutdownSilence(m_isDsdMode.load(std::memory_order_acquire) ? 50 : 20);

        auto start = std::chrono::steady_clock::now();
        while (m_silenceBuffersRemaining.load() > 0) {
            if (std::chrono::steady_clock::now() - start > std::chrono::milliseconds(150)) break;
            std::this_thread::yield();
        }
    }

    stop();
    m_playing = false;
    m_paused = false;
}

void DirettaSync::pausePlayback() {
    std::lock_guard<std::recursive_mutex> lifecycleLock(m_lifecycleMutex);
    if (!m_playing || m_paused) return;

    requestShutdownSilence(m_isDsdMode.load(std::memory_order_acquire) ? 30 : 10);

    auto start = std::chrono::steady_clock::now();
    while (m_silenceBuffersRemaining.load() > 0) {
        if (std::chrono::steady_clock::now() - start > std::chrono::milliseconds(80)) break;
        std::this_thread::yield();
    }

    stop();
    m_paused = true;
}

void DirettaSync::resumePlayback() {
    std::lock_guard<std::recursive_mutex> lifecycleLock(m_lifecycleMutex);
    if (!m_paused) return;

    DIRETTA_LOG("Resuming from pause...");

    // Reset flags set during pausePlayback()
    m_draining = false;
    m_stopRequested = false;
    m_silenceBuffersRemaining = 0;

    // Clear stale buffer data and require fresh prefill
    m_ringBuffer.clear();
    m_prefillComplete = false;

    play();
    m_paused = false;
    m_playing = true;

    DIRETTA_LOG("Resumed - buffer cleared, waiting for prefill");
}

void DirettaSync::sendPreTransitionSilence() {
    // Pre-transition silence disabled - was causing issues during format switching
    // The stopPlayback() silence mechanism handles this case adequately
}

//=============================================================================
// Audio Data (Push Interface)
//=============================================================================

size_t DirettaSync::sendAudio(const uint8_t* data, size_t numSamples) {
    if (m_draining.load(std::memory_order_acquire)) return 0;
    if (m_stopRequested.load(std::memory_order_acquire)) return 0;
    if (!isOnlineForDiagnostics()) return 0;

    RingAccessGuard ringGuard(m_ringUsers, m_reconfiguring);
    if (!ringGuard.active()) return 0;

    // Generation counter optimization: single atomic load vs 5-6 loads
    // Only reload format atomics when format has actually changed
    uint32_t gen = m_formatGeneration.load(std::memory_order_acquire);
    if (gen != m_cachedFormatGen) {
        m_cachedDsdMode = m_isDsdMode.load(std::memory_order_acquire);
        m_cachedPack24bit = m_need24BitPack.load(std::memory_order_acquire);
        m_cachedUpsample16to32 = m_need16To32Upsample.load(std::memory_order_acquire);
        m_cachedUpsample16to24 = m_need16To24Upsample.load(std::memory_order_acquire);
        m_cachedChannels = m_channels.load(std::memory_order_acquire);
        m_cachedBytesPerSample = m_bytesPerSample.load(std::memory_order_acquire);
        m_cachedInputBytesPerSample = m_inputBytesPerSample.load(std::memory_order_acquire);
        m_cachedInputBitDepth = m_inputBitDepth.load(std::memory_order_acquire);
        m_cachedSinkBitDepth = m_sinkBitDepth.load(std::memory_order_acquire);
        m_cachedDsdConversionMode = m_dsdConversionMode.load(std::memory_order_acquire);
        m_cachedFormatGen = gen;
        if (!m_cachedDsdMode) {
            DIRETTA_LOG("PCM first_send input_bps=" << m_cachedInputBytesPerSample
                        << " diretta_bps=" << m_cachedBytesPerSample
                        << " conversion=" << pcmConversionName(m_cachedInputBitDepth,
                                                               m_cachedSinkBitDepth,
                                                               m_cachedInputBytesPerSample,
                                                               m_cachedBytesPerSample));
        }
    }

    // Use cached values (no atomic loads in hot path)
    bool dsdMode = m_cachedDsdMode;
    bool pack24bit = m_cachedPack24bit;
    bool upsample16to32 = m_cachedUpsample16to32;
    bool upsample16to24 = m_cachedUpsample16to24;
    int numChannels = m_cachedChannels;
    int bytesPerSample = m_cachedBytesPerSample;

    size_t written = 0;
    size_t totalBytes;
    const char* formatLabel;

    if (dsdMode) {
        // DSD: numSamples encoding from AudioEngine
        // numSamples = (totalBytes * 8) / channels
        // Reverse: totalBytes = numSamples * channels / 8
        totalBytes = (numSamples * numChannels) / 8;

        // Use optimized path with cached conversion mode (no per-iteration branching)
        written = m_ringBuffer.pushDSDPlanarOptimized(
            data, totalBytes, numChannels, m_cachedDsdConversionMode);
        formatLabel = "DSD";

    } else if (pack24bit) {
        // PCM 24-bit: numSamples is sample count
        size_t bytesPerFrame = 4 * numChannels;  // S24_P32
        totalBytes = numSamples * bytesPerFrame;

        written = m_ringBuffer.push24BitPacked(data, totalBytes);
        formatLabel = "PCM24";

    } else if (upsample16to32) {
        // PCM 16->32
        size_t bytesPerFrame = 2 * numChannels;
        totalBytes = numSamples * bytesPerFrame;

        written = m_ringBuffer.push16To32(data, totalBytes);
        formatLabel = "PCM16->32";

    } else if (upsample16to24) {
        // PCM 16->24 (sink only supports 24-bit, not 32-bit)
        size_t bytesPerFrame = 2 * numChannels;
        totalBytes = numSamples * bytesPerFrame;

        written = m_ringBuffer.push16To24(data, totalBytes);
        formatLabel = "PCM16->24";

    } else {
        // PCM direct copy
        size_t bytesPerFrame = static_cast<size_t>(bytesPerSample) * numChannels;
        totalBytes = numSamples * bytesPerFrame;

        written = m_ringBuffer.push(data, totalBytes);
        formatLabel = "PCM";
    }

    // Check prefill completion
    if (written > 0) {
        m_diagnostics.recordPush(static_cast<uint64_t>(written));

        if (pack24bit && m_lastS24EffectiveLogGen != gen) {
            DIRETTA_LOG("S24 hint="
                        << DirettaRingBuffer::s24PackModeName(m_ringBuffer.getS24Hint())
                        << " effective="
                        << DirettaRingBuffer::s24PackModeName(m_ringBuffer.getS24PackMode()));
            m_lastS24EffectiveLogGen = gen;
        }

        if (!m_prefillComplete.load(std::memory_order_acquire)) {
            if (m_ringBuffer.getAvailable() >= m_prefillTarget) {
                m_prefillComplete = true;
                DIRETTA_LOG(formatLabel << " prefill complete: " << m_ringBuffer.getAvailable() << " bytes");
            }
        }

        if (g_verbose) {
            int count = m_pushCount.fetch_add(1, std::memory_order_relaxed) + 1;
            if (count <= 3 || count % 500 == 0) {
                // A3: Async logging in hot path - avoids cout blocking
                DIRETTA_LOG_ASYNC("sendAudio #" << count << " in=" << totalBytes
                                  << " out=" << written << " avail=" << m_ringBuffer.getAvailable()
                                  << " [" << formatLabel << "]");
            }
        }
    }

    return written;
}

float DirettaSync::getBufferLevel() const {
    RingAccessGuard ringGuard(m_ringUsers, m_reconfiguring);
    if (!ringGuard.active()) return 0.0f;
    size_t size = m_ringBuffer.size();
    if (size == 0) return 0.0f;
    return static_cast<float>(m_ringBuffer.getAvailable()) / static_cast<float>(size);
}

bool DirettaSync::isOnlineForDiagnostics() const {
#ifdef DIRETTA_SYNC_DIAGNOSTIC_TEST_SEAMS
    const int testOnline = m_diagnosticsTestOnline.load(std::memory_order_acquire);
    if (testOnline >= 0) {
        return testOnline != 0;
    }
#endif

    // Keep the diagnostics wrapper equivalent to the existing SDK admission
    // check; wiring diagnostics must not change sendAudio admission semantics.
    return const_cast<DirettaSync*>(this)->is_online();
}

DiagnosticCounters DirettaSync::diagnosticCounters() const {
    DiagnosticCounters result = m_diagnostics.snapshot();

    // The diagnostics object survives disable/close for the daemon lifetime.
    // Once the sync object is disabled, do not query SDK runtime state: the
    // monotonic counters remain visible, while the composed runtime fields
    // represent an offline target.
    if (!m_enabled.load(std::memory_order_acquire)) {
        result.online = false;
        result.latencyUs = 0;
        result.bufferLevelPermille = 0;
        return result;
    }

    const bool online = isOnlineForDiagnostics();
    result.online = online;

#ifdef DIRETTA_SYNC_DIAGNOSTIC_TEST_SEAMS
    const int testOnline = m_diagnosticsTestOnline.load(std::memory_order_acquire);
    if (online && testOnline >= 0) {
        result.latencyUs = m_diagnosticsTestLatencyUs.load(std::memory_order_relaxed);
    } else if (online) {
        result.latencyUs = const_cast<DirettaSync*>(this)->getLatency().getMicroSeconds();
    } else {
        result.latencyUs = 0;
    }
#else
    result.latencyUs = online
        ? const_cast<DirettaSync*>(this)->getLatency().getMicroSeconds()
        : 0;
#endif

    const float bufferLevel = getBufferLevel();
    if (!std::isfinite(bufferLevel) || bufferLevel <= 0.0f) {
        result.bufferLevelPermille = 0;
    } else if (bufferLevel >= 1.0f) {
        result.bufferLevelPermille = 1000;
    } else {
        result.bufferLevelPermille = static_cast<uint32_t>(bufferLevel * 1000.0f);
    }

    return result;
}

void DirettaSync::dumpStats() const {
    std::cout << "\n════════════════════════════════════════" << std::endl;
    std::cout << "[DirettaSync] Runtime Statistics" << std::endl;
    std::cout << "════════════════════════════════════════" << std::endl;

    // Connection state
    std::cout << "  State:       "
              << (m_playing.load(std::memory_order_relaxed) ? "PLAYING" :
                  m_paused.load(std::memory_order_relaxed) ? "PAUSED" :
                  m_open.load(std::memory_order_relaxed) ? "OPEN" : "STOPPED")
              << std::endl;

    // Format
    const auto& fmt = m_currentFormat;
    if (m_open.load(std::memory_order_relaxed)) {
        std::cout << "  Format:      " << fmt.sampleRate << "Hz/"
                  << fmt.bitDepth << "bit/" << fmt.channels << "ch "
                  << (fmt.isDSD ? "DSD" : "PCM") << std::endl;
    }

    // Buffer
    size_t ringSize = m_ringBuffer.size();
    size_t avail = m_ringBuffer.getAvailable();
    float fillPct = ringSize > 0 ? (100.0f * avail / ringSize) : 0.0f;
    std::cout << "  Buffer:      " << avail << "/" << ringSize
              << " bytes (" << std::fixed << std::setprecision(1) << fillPct << "%)"
              << std::endl;
    std::cout << "  MTU:         " << m_effectiveMTU << std::endl;

    // Counters
    std::cout << "  Streams:     " << m_streamCount.load(std::memory_order_relaxed) << std::endl;
    std::cout << "  Pushes:      " << m_pushCount.load(std::memory_order_relaxed) << std::endl;
    std::cout << "  Underruns:   " << m_sessionUnderrunCount.load(std::memory_order_relaxed) << std::endl;

    std::cout << "════════════════════════════════════════\n" << std::endl;
}

//=============================================================================
// DIRETTA::Sync Overrides
//=============================================================================

bool DirettaSync::getNewStream(diretta_stream& baseStream) {
    StreamCallbackDiagnosticsGuard callbackDiagnostics(m_diagnostics);

    // SDK 149 API (application-managed buffer; introduced in SDK 148)
    // changed from getNewStream(Stream&) to getNewStream(diretta_stream&)
    // The application must manage memory: allocate buffer, assign to Data.P and Size
    // (Confirmed by Yu Harada: memory management is application's responsibility)

    m_workerActive = true;

    // C1: Generation counter optimization for stable state
    // Single atomic load in common case (format rarely changes during playback)
    uint32_t gen = m_consumerStateGen.load(std::memory_order_acquire);
    if (gen != m_cachedConsumerGen) {
        // Cold path: reload stable state values
        m_cachedBytesPerBuffer = m_bytesPerBuffer.load(std::memory_order_acquire);
        m_cachedSilenceByte = m_ringBuffer.silenceByte();
        m_cachedConsumerIsDsd = m_isDsdMode.load(std::memory_order_acquire);
        m_cachedConsumerSampleRate = m_sampleRate.load(std::memory_order_acquire);
        // PCM buffer rounding drift fix values (stable per-track)
        m_cachedBytesPerFrame = m_bytesPerFrame.load(std::memory_order_acquire);
        m_cachedFramesPerBufferRemainder = m_framesPerBufferRemainder.load(std::memory_order_acquire);
        m_cachedConsumerGen = gen;
    }

    // Hot path: use cached values
    int currentBytesPerBuffer = m_cachedBytesPerBuffer;
    uint8_t currentSilenceByte = m_cachedSilenceByte;

    // PCM buffer rounding drift fix: accumulator adjusts buffer size for 44.1k family
    // Uses cached remainder/bytesPerFrame, only accumulator is per-call
    if (m_cachedFramesPerBufferRemainder != 0) {
        uint32_t acc = m_framesPerBufferAccumulator.load(std::memory_order_relaxed);
        acc += m_cachedFramesPerBufferRemainder;
        if (acc >= 1000) {
            acc -= 1000;
            currentBytesPerBuffer += m_cachedBytesPerFrame;
        }
        m_framesPerBufferAccumulator.store(acc, std::memory_order_relaxed);
    }

    // SDK 149 requirement: Use our own buffer instead of Stream::resize()
    // Resize our persistent buffer if needed
    if (m_streamData.size() != static_cast<size_t>(currentBytesPerBuffer)) {
        m_streamData.resize(currentBytesPerBuffer);
    }

    // Directly set the diretta_stream C structure fields
    // The SDK only reads Data.P (pointer) and Size fields
    baseStream.Data.P = m_streamData.data();
    baseStream.Size = currentBytesPerBuffer;

    uint8_t* dest = m_streamData.data();

    RingAccessGuard ringGuard(m_ringUsers, m_reconfiguring);
    if (!ringGuard.active()) {
        std::memset(dest, currentSilenceByte, currentBytesPerBuffer);
        m_workerActive = false;
        return true;
    }

    bool currentIsDsd = m_cachedConsumerIsDsd;
    size_t currentRingSize = m_ringBuffer.size();

    // Shutdown silence
    int silenceRemaining = m_silenceBuffersRemaining.load(std::memory_order_acquire);
    if (silenceRemaining > 0) {
        std::memset(dest, currentSilenceByte, currentBytesPerBuffer);
        m_silenceBuffersRemaining.fetch_sub(1, std::memory_order_acq_rel);
        m_workerActive = false;
        return true;
    }

    // Stop requested
    if (m_stopRequested.load(std::memory_order_acquire)) {
        std::memset(dest, currentSilenceByte, currentBytesPerBuffer);
        m_workerActive = false;
        return true;
    }

    // Prefill not complete
    if (!m_prefillComplete.load(std::memory_order_acquire)) {
        std::memset(dest, currentSilenceByte, currentBytesPerBuffer);
        m_workerActive = false;
        return true;
    }

    // Post-online stabilization
    // Scale stabilization to achieve consistent WARMUP TIME regardless of MTU
    // With small MTU (1500), getNewStream() is called more frequently (shorter cycle time)
    // With large MTU (9000+), calls are less frequent (longer cycle time)
    // We need to scale buffer count to achieve target warmup duration
    if (!m_postOnlineDelayDone.load(std::memory_order_acquire)) {
        int stabilizationTarget = static_cast<int>(DirettaBuffer::POST_ONLINE_SILENCE_BUFFERS);

        // Calculate cycle time based on MTU and data rate for time-based scaling
        int efficientMTU = static_cast<int>(m_effectiveMTU) - 3;
        int currentSampleRate = m_cachedConsumerSampleRate;

        if (currentIsDsd) {
            // Target warmup time scales with DSD rate:
            // DSD64: 50ms, DSD128: 100ms, DSD256: 200ms, DSD512: 400ms
            int dsdMultiplier = currentSampleRate / 2822400;  // DSD64 = 1
            int targetWarmupMs = 50 * std::max(1, dsdMultiplier);  // 50ms baseline

            double bytesPerSecond = static_cast<double>(currentSampleRate) * 2 / 8.0;  // 2ch, 1bit
            double cycleTimeUs = (static_cast<double>(efficientMTU) / bytesPerSecond) * 1000000.0;

            double buffersNeeded = (targetWarmupMs * 1000.0) / cycleTimeUs;
            stabilizationTarget = static_cast<int>(std::ceil(buffersNeeded));
            stabilizationTarget = std::max(50, std::min(stabilizationTarget, 3000));
        } else {
            // PCM: Scale stabilization with MTU like DSD
            // First connect needs extra time for target clock sync
            int targetWarmupMs = m_isFirstConnect
                ? static_cast<int>(DirettaBuffer::FIRST_CONNECT_STABILIZATION_MS)
                : static_cast<int>(DirettaBuffer::DAC_STABILIZATION_MS);

            int channels = m_channels.load(std::memory_order_acquire);
            int bps = m_bytesPerSample.load(std::memory_order_acquire);
            if (channels <= 0) channels = 2;
            if (bps <= 0) bps = 4;
            double bytesPerSecond = static_cast<double>(currentSampleRate) * channels * bps;
            double cycleTimeUs = (static_cast<double>(efficientMTU) / bytesPerSecond) * 1000000.0;

            double buffersNeeded = (targetWarmupMs * 1000.0) / cycleTimeUs;
            stabilizationTarget = static_cast<int>(std::ceil(buffersNeeded));
            stabilizationTarget = std::max(static_cast<int>(DirettaBuffer::POST_ONLINE_SILENCE_BUFFERS),
                                           std::min(stabilizationTarget, 3000));
        }

        int count = m_stabilizationCount.fetch_add(1, std::memory_order_relaxed) + 1;
        if (count >= stabilizationTarget) {
            m_postOnlineDelayDone = true;
            m_stabilizationCount.store(0, std::memory_order_relaxed);
            if (m_isFirstConnect) {
                m_isFirstConnect = false;
                DIRETTA_LOG("First connect stabilization complete (" << count << " buffers)");
            } else {
                DIRETTA_LOG("Post-online stabilization complete (" << count << " buffers)");
            }
        }
        std::memset(dest, currentSilenceByte, currentBytesPerBuffer);
        m_workerActive = false;
        return true;
    }

    int count = m_streamCount.fetch_add(1, std::memory_order_relaxed) + 1;
    size_t avail = m_ringBuffer.getAvailable();

    if (g_verbose && (count <= 5 || count % 5000 == 0)) {
        float fillPct = (currentRingSize > 0) ? (100.0f * avail / currentRingSize) : 0.0f;
        // A3: Async logging in hot path - avoids cout blocking in Diretta callback
        DIRETTA_LOG_ASYNC("getNewStream #" << count << " bpb=" << currentBytesPerBuffer
                          << " avail=" << avail << " (" << std::fixed << std::setprecision(1)
                          << fillPct << "%) " << (currentIsDsd ? "[DSD]" : "[PCM]"));
    }

    const bool bufferUnderrun = avail < static_cast<size_t>(currentBytesPerBuffer);
    if (bufferUnderrun) {
        m_sessionUnderrunCount.fetch_add(1, std::memory_order_relaxed);
        m_diagnostics.recordUnderrun();
    }

    // Rebuffering: hold silence until buffer recovers to threshold
    // Prevents stuttering ("CD skip" effect) when small data bursts trickle in
    // during a network stall — accumulates data for a clean resumption
    if (m_rebuffering.load(std::memory_order_acquire)) {
        size_t threshold = static_cast<size_t>(currentRingSize * DirettaBuffer::REBUFFER_THRESHOLD_PCT);
        if (avail >= threshold) {
            m_rebuffering.store(false, std::memory_order_release);
            LOG_WARN("[DirettaSync] Rebuffering complete — resuming playback (avail="
                     << avail << ", threshold=" << threshold << ")");
            // Fall through to normal pop below
        } else {
            std::memset(dest, currentSilenceByte, currentBytesPerBuffer);
            m_workerActive = false;
            return true;
        }
    }

    // Underrun detection — enter rebuffering mode for clean silence
    if (bufferUnderrun) {
        if (!m_rebuffering.load(std::memory_order_relaxed)) {
            m_rebuffering.store(true, std::memory_order_release);
            m_diagnostics.recordRebufferEntry();
            LOG_WARN("[DirettaSync] Buffer underrun — entering rebuffering mode (avail=" << avail << ")");
        }
        std::memset(dest, currentSilenceByte, currentBytesPerBuffer);
        m_workerActive = false;
        return true;
    }

    // Pop from ring buffer directly into SDK stream
    m_ringBuffer.pop(dest, currentBytesPerBuffer);

    // G1: Signal producer that space is now available
    // Use try_lock to avoid blocking the time-critical consumer thread
    // If producer isn't waiting, this is a no-op (harmless notification)
    if (m_flowMutex.try_lock()) {
        m_flowMutex.unlock();
        m_spaceAvailable.notify_one();
    }

    m_workerActive = false;
    return true;
}

bool DirettaSync::startSyncWorker() {
    if (m_joinSdkSenderOnly) return false;
    m_stopRequested = false;
    return startSdkWorker();
}

//=============================================================================
// Internal Helpers
//=============================================================================

void DirettaSync::beginReconfigure() {
    m_reconfiguring.store(true, std::memory_order_release);
    while (m_ringUsers.load(std::memory_order_acquire) > 0) {
        std::this_thread::yield();
    }
}

void DirettaSync::endReconfigure() {
    m_reconfiguring.store(false, std::memory_order_release);
}

void DirettaSync::stopSdkForClose() {
#ifdef DIRETTA_SYNC_LIFECYCLE_TEST_SEAMS
    if (m_testStopSdk) { m_testStopSdk(); return; }
#endif
    stop();
}

void DirettaSync::disconnectSdkForClose(bool wait) {
#ifdef DIRETTA_SYNC_LIFECYCLE_TEST_SEAMS
    if (m_testDisconnectSdk) { m_testDisconnectSdk(wait); return; }
#endif
    disconnect(wait);
}

void DirettaSync::closeSdkForClose() {
#ifdef DIRETTA_SYNC_LIFECYCLE_TEST_SEAMS
    if (m_testCloseSdk) m_testCloseSdk();
    else
#endif
    DIRETTA::Sync::close();
    m_sdkOpen = false;
    m_open = false;
    m_playing = false;
    m_paused = false;
}

bool DirettaSync::connectSdk() {
#ifdef DIRETTA_SYNC_LIFECYCLE_TEST_SEAMS
    if (m_testConnectSdk) return m_testConnectSdk(-1);
#endif
    // SDK149 connect(nonnegative) overwrites cpuMain. Keep the configured CPU.
    return connect(-1);
}

bool DirettaSync::startSdkWorker() {
#ifdef DIRETTA_SYNC_LIFECYCLE_TEST_SEAMS
    if (m_testStartSdkWorker) return m_testStartSdkWorker();
#endif
    return DIRETTA::Sync::startSyncWorker();
}

void DirettaSync::requestShutdownSilence(int buffers) {
    // N7: Scale silence buffers with DSD rate for consistent flush timing
    // Higher DSD rates have deeper pipelines requiring more buffers
    int scaledBuffers = buffers;
    if (m_isDsdMode.load(std::memory_order_relaxed)) {
        int sampleRate = m_sampleRate.load(std::memory_order_relaxed);
        int dsdMultiplier = sampleRate / 2822400;  // DSD64=1, DSD512=8
        scaledBuffers = buffers * std::max(1, dsdMultiplier);
    }

    m_silenceBuffersRemaining = scaledBuffers;
    m_draining = true;
    DIRETTA_LOG("Requested " << scaledBuffers << " shutdown silence buffers"
                << (scaledBuffers != buffers ? " (scaled from " + std::to_string(buffers) + ")" : ""));
}

bool DirettaSync::waitForOnline(unsigned int timeoutMs) {
    auto start = std::chrono::steady_clock::now();
    auto timeout = std::chrono::milliseconds(timeoutMs);

    while (!is_online()) {
        if (std::chrono::steady_clock::now() - start > timeout) {
            DIRETTA_LOG("Online timeout");
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start).count();
    DIRETTA_LOG("Online after " << elapsed << "ms");
    return true;
}

bool DirettaSync::applyTransferMode(TransferMode mode, ACQUA::Clock cycleTime) {
    const unsigned int cycleUs = static_cast<unsigned int>(cycleTime.getMicroSeconds());
    const bool lowBitrate = m_isLowBitrate.load(std::memory_order_acquire);
    const bool dsd = m_isDsdMode.load(std::memory_order_acquire);
    const unsigned int minCycleUs = m_config.cycleMinTimeUs;
    const int fragments = m_config.transferFragmentCount;

    TransferProfileApplyResult result;
    if (m_config.targetProfileLimitTimeUs > 0) {
        DIRETTA::ProfileMaker profileMaker = getProfileMaker(
            ACQUA::Clock::MicroSeconds(m_config.targetProfileLimitTimeUs));
        TargetProfileBackend backend(profileMaker);
        try {
            result = applyTransferProfile(backend, mode, lowBitrate, dsd,
                                          minCycleUs, cycleUs, fragments);
        } catch (...) {
            m_diagnostics.recordSdkError();
            throw;
        }
        if (!result.ok) {
            if (isSdkTransferProfileRejection(result.error)) {
                m_diagnostics.recordSdkError();
            }
            DIRETTA_LOG("TargetProfile transfer selection failed: " << result.error);
            markStatusError("TRANSFER_MODE", result.error);
            return false;
        }
        setConfigTransfer(static_cast<DIRETTA::Profile>(profileMaker));
    } else {
        SelfProfileBackend backend(*this);
        try {
            result = applyTransferProfile(backend, mode, lowBitrate, dsd,
                                          minCycleUs, cycleUs, fragments);
        } catch (...) {
            m_diagnostics.recordSdkError();
            throw;
        }
        if (!result.ok) {
            if (isSdkTransferProfileRejection(result.error)) {
                m_diagnostics.recordSdkError();
            }
            DIRETTA_LOG("SelfProfile transfer selection failed: " << result.error);
            markStatusError("TRANSFER_MODE", result.error);
            return false;
        }
    }

    m_effectiveTransferMode.store(static_cast<int>(result.effectiveMode),
                                  std::memory_order_release);
    DIRETTA_LOG("Transfer profile requested=" << transferModeName(mode)
                << " effective=" << transferModeName(result.effectiveMode)
                << " cycle=" << cycleUs << "us fragments=" << fragments);
    refreshStatusSnapshot(false, "transfer profile applied; awaiting online readback");
    return true;
}

unsigned int DirettaSync::calculateCycleTime(uint32_t sampleRate, int channels, int bitsPerSample) {
    if (!m_config.cycleTimeAuto || !m_calculator) {
        return m_config.cycleTimeUs;
    }
    return m_calculator->calculate(sampleRate, channels, bitsPerSample);
}


DirettaStatusSnapshot DirettaSync::getStatusSnapshot() const {
    auto snapshot = m_statusStore.snapshot();
    addDedicatedNicStatus(snapshot);
    return snapshot;
}
