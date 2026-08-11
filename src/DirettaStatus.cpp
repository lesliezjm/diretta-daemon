#include "DirettaStatus.h"

#include <utility>

const char* parameterStateName(ParameterState state) {
    switch (state) {
        case ParameterState::EFFECTIVE: return "effective";
        case ParameterState::PENDING_RESTART: return "pending_restart";
        case ParameterState::ADJUSTED: return "adjusted";
        case ParameterState::UNSUPPORTED: return "unsupported";
        case ParameterState::UNAVAILABLE: return "unavailable";
        case ParameterState::ERROR: return "error";
    }
    return "error";
}

ParameterStatus makeParameterStatus(std::string requested,
                                    std::string effective,
                                    std::string source,
                                    ParameterState state,
                                    std::string reason) {
    ParameterStatus status;
    status.requested = std::move(requested);
    status.effective = std::move(effective);
    status.source = std::move(source);
    status.state = state;
    status.reason = std::move(reason);
    return status;
}

DirettaStatusSnapshot DirettaStatusStore::snapshot() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_snapshot;
}

void DirettaStatusStore::replace(const DirettaStatusSnapshot& snapshot) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_snapshot = snapshot;
}

void DirettaStatusStore::setParameter(const std::string& key,
                                      const ParameterStatus& status) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_snapshot.parameters[key] = status;
}

void DirettaStatusStore::setRuntime(const DirettaRuntimeStatus& runtime) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_snapshot.runtime = runtime;
}

namespace {

std::string sourceFor(const DirettaConfig& config, const std::string& key) {
    const auto it = config.valueSources.find(key);
    return it == config.valueSources.end()
        ? configValueSourceName(ConfigValueSource::DAEMON_DEFAULT)
        : configValueSourceName(it->second);
}

ParameterStatus unavailable(const DirettaConfig& config,
                            const std::string& key,
                            const std::string& requested) {
    return makeParameterStatus(requested, "unavailable", sourceFor(config, key),
                               ParameterState::UNAVAILABLE, "not connected");
}

}  // namespace

DirettaStatusSnapshot makeStartupStatus(const DirettaConfig& config) {
    DirettaStatusSnapshot snapshot;

    snapshot.parameters["THREAD_MODE"] = unavailable(
        config, "THREAD_MODE", std::to_string(config.threadMode));
    snapshot.parameters["CYCLE_TIME"] = unavailable(
        config, "CYCLE_TIME",
        config.cycleTimeAuto ? "auto" : std::to_string(config.cycleTimeUs));
    snapshot.parameters["CYCLE_MIN_TIME"] = unavailable(
        config, "CYCLE_MIN_TIME", std::to_string(config.cycleMinTimeUs));
    snapshot.parameters["MTU"] = unavailable(
        config, "MTU", config.mtu == 0 ? "auto" : std::to_string(config.mtu));
    snapshot.parameters["TRANSFER_MODE"] = unavailable(
        config, "TRANSFER_MODE", transferModeName(config.transferMode));
    snapshot.parameters["TRANSFER_FRAGMENTS"] = unavailable(
        config, "TRANSFER_FRAGMENTS", std::to_string(config.transferFragmentCount));
    snapshot.parameters["PCM_OUTPUT_MODE"] = unavailable(
        config, "PCM_OUTPUT_MODE", pcmOutputModeName(config.pcmOutputMode));
    snapshot.parameters["TARGET_PROFILE_LIMIT"] = unavailable(
        config, "TARGET_PROFILE_LIMIT",
        std::to_string(config.targetProfileLimitTimeUs));
    snapshot.parameters["INFO_CYCLE"] = unavailable(
        config, "INFO_CYCLE", std::to_string(config.infoCycleUs));
    snapshot.parameters["MS_MODE_REQUEST"] = unavailable(
        config, "MS_MODE_REQUEST", msModeRequestName(config.msModeRequest));
    snapshot.parameters["CPU_AUDIO"] = unavailable(
        config, "CPU_AUDIO", std::to_string(config.cpuAudio));
    snapshot.parameters["CPU_OTHER"] = unavailable(
        config, "CPU_OTHER", std::to_string(config.cpuOther));
    snapshot.parameters["CPU_OTHER_RANGE"] = unavailable(
        config, "CPU_OTHER_RANGE", std::to_string(config.cpuOtherRange));
    snapshot.parameters["RENDERER_NAME"] = unavailable(
        config, "RENDERER_NAME", config.rendererName);
    snapshot.parameters["MS_MODE_EFFECTIVE"] = makeParameterStatus(
        "read_only", "unavailable", configValueSourceName(ConfigValueSource::SDK_TARGET),
        ParameterState::UNAVAILABLE, "not connected");

    snapshot.runtime.transferMode = "unavailable";
    snapshot.runtime.msModeEffective = "unavailable";
    return snapshot;
}
