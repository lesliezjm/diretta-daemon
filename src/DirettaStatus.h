#ifndef DIRETTA_STATUS_H
#define DIRETTA_STATUS_H

#include "DirettaBuildInfo.h"
#include "DirettaConfig.h"

#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>

enum class ParameterState {
    EFFECTIVE,
    PENDING_RESTART,
    ADJUSTED,
    UNSUPPORTED,
    UNAVAILABLE,
    ERROR,
};

const char* parameterStateName(ParameterState state);

struct ParameterStatus {
    std::string requested;
    std::string effective;
    std::string source;
    ParameterState state = ParameterState::UNAVAILABLE;
    std::string reason;
};

struct DirettaRuntimeStatus {
    bool online = false;
    std::uint64_t cycleTimeUs = 0;
    std::uint64_t cycleMinTimeUs = 0;
    std::size_t cycleSizeBytes = 0;
    std::size_t cyclePackets = 0;
    // Frame-size capability read back from the SDK. The tuning model derives
    // the transmission cycle from payload size, so this is its authoritative
    // input rather than an MTU figure inferred on the PureAlbum side.
    std::uint32_t frameMaxBytes = 0;
    std::uint32_t frameNoneBaseMinBytes = 0;
    std::string transferMode;
    std::string msModeEffective;
    std::string nicModeEffective = "kernel";
    std::uint64_t dpdkSent = 0, dpdkDdsSent = 0, dpdkReceived = 0, dpdkDropped = 0;
    std::uint64_t latencyUs = 0;
};

struct DirettaStatusSnapshot {
    int schemaVersion = 1;
    std::string daemonVersion = DIRETTA_DAEMON_VERSION;
    std::string sdkPackage = DIRETTA_SDK_PACKAGE_VERSION;
    int sdkRelease = DIRETTA_SDK_RELEASE_NO;
    std::map<std::string, ParameterStatus> parameters;
    DirettaRuntimeStatus runtime;
};

class DirettaStatusStore {
public:
    DirettaStatusStore() = default;

    DirettaStatusSnapshot snapshot() const;
    void replace(const DirettaStatusSnapshot& snapshot);
    void setParameter(const std::string& key, const ParameterStatus& status);
    void setRuntime(const DirettaRuntimeStatus& runtime);

private:
    mutable std::mutex m_mutex;
    DirettaStatusSnapshot m_snapshot;
};

ParameterStatus makeParameterStatus(std::string requested,
                                    std::string effective,
                                    std::string source,
                                    ParameterState state,
                                    std::string reason);

DirettaStatusSnapshot makeStartupStatus(const DirettaConfig& config);

// New configuration payloads are built with an append-only JSON writer.  The
// returned strings are JSON objects; IPCServer adds the command response
// envelope around them.
std::string buildConfigSchemaJson();
std::string buildConfigStatusJson(const DirettaStatusSnapshot& snapshot);

#endif  // DIRETTA_STATUS_H
