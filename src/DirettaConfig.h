#ifndef DIRETTA_CONFIG_H
#define DIRETTA_CONFIG_H

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>
#include <map>

enum class TransferMode {
    AUTO,
    FIX,
    VAR,
    VAR_MAX,
    FIX_AUTO,
    VAR_AUTO,
    RANDOM,
};

enum class PcmOutputMode {
    AUTO,
    FORCE_16,
    FORCE_24,
    FORCE_32,
    PREFER_32,
};

enum class MsModeRequest {
    AUTO,
    NONE,
    MS1,
    MS2,
    MS3,
};

enum class NicMode { Kernel, Dpdk };

struct ConfigValueSource {
    enum Value {
        DAEMON_DEFAULT,
        KERNEL_PROFILE,
        OVERRIDE,
        DIAGNOSTIC_CANDIDATE,
        SDK_TARGET,
    };
};

struct DirettaConfig {
    NicMode nicMode = NicMode::Kernel;
    std::string dpdkPci;
    std::string dpdkInterface;
    std::string dpdkDevice;
    std::string dpdkMac;
    int threadMode = 1;
    unsigned int cycleTimeUs = 10000;
    bool cycleTimeAuto = true;
    unsigned int cycleMinTimeUs = 0;
    unsigned int infoCycleUs = 100000;
    unsigned int mtu = 0;
    unsigned int mtuFallback = 1500;
    TransferMode transferMode = TransferMode::AUTO;
    int transferFragmentCount = 1;
    PcmOutputMode pcmOutputMode = PcmOutputMode::AUTO;
    unsigned int targetProfileLimitTimeUs = 0;
    MsModeRequest msModeRequest = MsModeRequest::AUTO;
    int cpuAudio = -1;
    int cpuOther = -1;
    int cpuOtherRange = 0;
    std::string rendererName = "PureAlbum";
    std::map<std::string, ConfigValueSource::Value> valueSources;

    // Existing lifecycle tuning remains part of the typed daemon config but
    // is not exposed as a priority SDK parameter in the G1 schema.
    unsigned int dacStabilizationMs = 100;
    unsigned int onlineWaitMs = 2000;
    unsigned int formatSwitchDelayMs = 800;
};

// The SDK-facing open arguments stay independent of the SDK headers so the
// parser and adapter tests can verify the complete call without linking the
// host library.
struct SyncOpenArguments {
    int threadMode = 0;
    unsigned int infoCycleUs = 0;
    std::uint16_t interfaceNo = 0;
    std::string rendererName;
    std::uint64_t rendererId = 0;
    int cpuMain = -1;
    int cpuOther = -1;
    int cpuOtherRange = 0;
    MsModeRequest msModeRequest = MsModeRequest::AUTO;
};

SyncOpenArguments makeSyncOpenArguments(const DirettaConfig& config);
int sdkMsModeValue(MsModeRequest mode);

struct SyncReadback {
    int currentThreadMode = 0;
    int cpuMain = -1;
    int cpuOther = -1;
    int cpuOtherRange = 0;
    int msModeEffective = 0;
    bool msModeAvailable = false;
};

class TransferProfileBackend {
public:
    virtual ~TransferProfileBackend() = default;
    virtual bool configTransferFix(unsigned int cycleUs, int fragmentCount) = 0;
    virtual bool configTransferVar(unsigned int cycleUs, int fragmentCount) = 0;
    virtual bool configTransferVarMax(unsigned int cycleUs) = 0;
    virtual bool configTransferFixAuto(unsigned int cycleUs) = 0;
    virtual bool configTransferVarAuto(unsigned int cycleUs) = 0;
    virtual bool configTransferRandom(unsigned int minCycleUs,
                                      unsigned int cycleUs,
                                      int fragmentCount) = 0;
};

struct TransferProfileApplyResult {
    bool ok = false;
    TransferMode effectiveMode = TransferMode::AUTO;
    std::string error;
};

TransferProfileApplyResult applyTransferProfile(TransferProfileBackend& backend,
                                                 TransferMode requestedMode,
                                                 bool lowBitrate,
                                                 bool dsd,
                                                 unsigned int minCycleUs,
                                                 unsigned int cycleUs,
                                                 int fragmentCount);

struct ParseResult {
    bool ok = false;
    DirettaConfig config;
    std::vector<std::string> errors;
};

struct RendererApplicationConfig {
    std::string socketPath = "/tmp/diretta-renderer.sock";
    bool gaplessEnabled = true;
    int targetIndex = -1;
    std::string networkInterface;
    int rtPriority = 50;
    bool verbose = false;
    bool quiet = false;
    DirettaConfig diretta;
};

enum class CommandAction {
    RUN,
    HELP,
    VERSION,
    LIST_TARGETS,
};

struct CommandLineResult {
    bool ok = false;
    CommandAction action = CommandAction::RUN;
    RendererApplicationConfig config;
    std::vector<std::string> errors;
};

ParseResult parseConfig(const std::map<std::string, std::string>& overrides,
                        std::size_t onlineCpuCount = 0);

CommandLineResult parseCommandLine(int argc, char* argv[],
                                   std::size_t onlineCpuCount = 0);

std::string transferModeName(TransferMode mode);
std::string pcmOutputModeName(PcmOutputMode mode);
std::string msModeRequestName(MsModeRequest mode);
std::string configValueSourceName(ConfigValueSource::Value source);
std::string jsonEscape(const std::string& value);

#endif  // DIRETTA_CONFIG_H
