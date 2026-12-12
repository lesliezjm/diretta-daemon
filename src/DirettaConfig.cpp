#include "DirettaConfig.h"

#include <algorithm>
#include <charconv>
#include <cerrno>
#include <initializer_list>
#include <limits>
#include <net/if.h>
#include <set>
#include <sstream>
#include <string_view>
#include <type_traits>
#include <unistd.h>

namespace {

std::size_t resolveOnlineCpuCount(std::size_t requested) {
    if (requested != 0) return requested;
    const long count = sysconf(_SC_NPROCESSORS_ONLN);
    return count > 0 ? static_cast<std::size_t>(count) : 1;
}

void addError(ParseResult& result, const std::string& message) {
    result.errors.push_back(message);
}

void addError(CommandLineResult& result, const std::string& message) {
    result.errors.push_back(message);
}

template <typename Integer>
bool parseInteger(const std::string& text, Integer& value) {
    if (text.empty()) return false;
    if constexpr (std::is_unsigned_v<Integer>) {
        if (text.front() == '-') return false;
    }

    Integer parsed{};
    const char* first = text.data();
    const char* last = text.data() + text.size();
    const auto converted = std::from_chars(first, last, parsed, 10);
    if (converted.ec != std::errc() || converted.ptr != last) return false;
    value = parsed;
    return true;
}

bool parseBoundedUnsigned(const std::map<std::string, std::string>& values,
                          const char* key, unsigned int min, unsigned int max,
                          unsigned int& destination, ParseResult& result) {
    const auto it = values.find(key);
    if (it == values.end()) return true;

    unsigned int parsed = 0;
    if (!parseInteger(it->second, parsed) || parsed < min || parsed > max) {
        addError(result, std::string(key) + " must be an integer in [" +
                           std::to_string(min) + "," + std::to_string(max) + "]");
        return false;
    }
    destination = parsed;
    return true;
}

bool parseBoundedSigned(const std::map<std::string, std::string>& values,
                        const char* key, int min, int max, int& destination,
                        ParseResult& result) {
    const auto it = values.find(key);
    if (it == values.end()) return true;

    int parsed = 0;
    if (!parseInteger(it->second, parsed) || parsed < min || parsed > max) {
        addError(result, std::string(key) + " must be an integer in [" +
                           std::to_string(min) + "," + std::to_string(max) + "]");
        return false;
    }
    destination = parsed;
    return true;
}

bool parseCpu(const std::map<std::string, std::string>& values,
              const char* key, int& destination, std::size_t onlineCpuCount,
              ParseResult& result) {
    const auto it = values.find(key);
    if (it == values.end()) return true;

    int parsed = 0;
    const int maxCpu = onlineCpuCount > 0
        ? static_cast<int>(onlineCpuCount - 1)
        : -1;
    if (!parseInteger(it->second, parsed) ||
        (parsed != -1 && (parsed < 0 || parsed > maxCpu))) {
        addError(result, std::string(key) + " must be -1 or an online CPU in [0," +
                           std::to_string(maxCpu) + "]");
        return false;
    }
    destination = parsed;
    return true;
}

bool parseTransferModeValue(const std::string& value, TransferMode& destination) {
    if (value == "auto") destination = TransferMode::AUTO;
    else if (value == "fix") destination = TransferMode::FIX;
    else if (value == "var") destination = TransferMode::VAR;
    else if (value == "varmax") destination = TransferMode::VAR_MAX;
    else if (value == "fixauto") destination = TransferMode::FIX_AUTO;
    else if (value == "varauto") destination = TransferMode::VAR_AUTO;
    else if (value == "random") destination = TransferMode::RANDOM;
    else return false;
    return true;
}

bool parseLegacyFlexCycle(const std::string& value, TransferMode& destination) {
    if (value == "disable") destination = TransferMode::FIX;
    else if (value == "enable") destination = TransferMode::VAR;
    else if (value == "max") destination = TransferMode::VAR_MAX;
    else if (value == "random") destination = TransferMode::RANDOM;
    else if (value == "auto") destination = TransferMode::AUTO;
    else if (value == "fix") destination = TransferMode::FIX;
    else if (value == "var") destination = TransferMode::VAR;
    else if (value == "varmax") destination = TransferMode::VAR_MAX;
    else if (value == "fixauto") destination = TransferMode::FIX_AUTO;
    else if (value == "varauto") destination = TransferMode::VAR_AUTO;
    else return false;
    return true;
}

bool parsePcmModeValue(const std::string& value, PcmOutputMode& destination) {
    if (value == "auto") destination = PcmOutputMode::AUTO;
    else if (value == "force16") destination = PcmOutputMode::FORCE_16;
    else if (value == "force24") destination = PcmOutputMode::FORCE_24;
    else if (value == "force32") destination = PcmOutputMode::FORCE_32;
    else if (value == "prefer32") destination = PcmOutputMode::PREFER_32;
    else return false;
    return true;
}

bool parseMsModeValue(const std::string& value, MsModeRequest& destination) {
    if (value == "auto") destination = MsModeRequest::AUTO;
    else if (value == "none") destination = MsModeRequest::NONE;
    else if (value == "ms1") destination = MsModeRequest::MS1;
    else if (value == "ms2") destination = MsModeRequest::MS2;
    else if (value == "ms3") destination = MsModeRequest::MS3;
    else return false;
    return true;
}

bool hasAny(const std::map<std::string, std::string>& values,
           std::initializer_list<const char*> keys) {
    for (const char* key : keys) {
        if (values.find(key) != values.end()) return true;
    }
    return false;
}

const std::string* findFirst(const std::map<std::string, std::string>& values,
                             std::initializer_list<const char*> keys) {
    for (const char* key : keys) {
        const auto it = values.find(key);
        if (it != values.end()) return &it->second;
    }
    return nullptr;
}

}  // namespace

std::string transferModeName(TransferMode mode) {
    switch (mode) {
        case TransferMode::AUTO: return "auto";
        case TransferMode::FIX: return "fix";
        case TransferMode::VAR: return "var";
        case TransferMode::VAR_MAX: return "varmax";
        case TransferMode::FIX_AUTO: return "fixauto";
        case TransferMode::VAR_AUTO: return "varauto";
        case TransferMode::RANDOM: return "random";
    }
    return "auto";
}

std::string pcmOutputModeName(PcmOutputMode mode) {
    switch (mode) {
        case PcmOutputMode::AUTO: return "auto";
        case PcmOutputMode::FORCE_16: return "force16";
        case PcmOutputMode::FORCE_24: return "force24";
        case PcmOutputMode::FORCE_32: return "force32";
        case PcmOutputMode::PREFER_32: return "prefer32";
    }
    return "auto";
}

std::string msModeRequestName(MsModeRequest mode) {
    switch (mode) {
        case MsModeRequest::AUTO: return "auto";
        case MsModeRequest::NONE: return "none";
        case MsModeRequest::MS1: return "ms1";
        case MsModeRequest::MS2: return "ms2";
        case MsModeRequest::MS3: return "ms3";
    }
    return "auto";
}

SyncOpenArguments makeSyncOpenArguments(const DirettaConfig& config) {
    SyncOpenArguments args;
    args.threadMode = config.threadMode;
    args.infoCycleUs = config.infoCycleUs;
    args.interfaceNo = 0;
    args.rendererName = config.rendererName;
    args.rendererId = 0;
    args.cpuMain = config.cpuAudio;
    args.cpuOther = config.cpuOther;
    args.cpuOtherRange = config.cpuOtherRange;
    args.msModeRequest = config.msModeRequest;
    return args;
}

int sdkMsModeValue(MsModeRequest mode) {
    switch (mode) {
        case MsModeRequest::NONE: return 0;
        case MsModeRequest::MS1: return 1;
        case MsModeRequest::MS2: return 2;
        case MsModeRequest::MS3: return 4;
        case MsModeRequest::AUTO: return 5;
    }
    return 5;
}

std::string configValueSourceName(ConfigValueSource::Value source) {
    switch (source) {
        case ConfigValueSource::DAEMON_DEFAULT: return "daemon_default";
        case ConfigValueSource::KERNEL_PROFILE: return "kernel_profile";
        case ConfigValueSource::OVERRIDE: return "override";
        case ConfigValueSource::DIAGNOSTIC_CANDIDATE: return "diagnostic_candidate";
        case ConfigValueSource::SDK_TARGET: return "sdk_target";
    }
    return "daemon_default";
}

std::string jsonEscape(const std::string& value) {
    std::string escaped;
    escaped.reserve(value.size());
    static constexpr char hex[] = "0123456789abcdef";
    for (unsigned char ch : value) {
        switch (ch) {
            case '"': escaped += "\\\""; break;
            case '\\': escaped += "\\\\"; break;
            case '\b': escaped += "\\b"; break;
            case '\f': escaped += "\\f"; break;
            case '\n': escaped += "\\n"; break;
            case '\r': escaped += "\\r"; break;
            case '\t': escaped += "\\t"; break;
            default:
                if (ch < 0x20) {
                    escaped += "\\u000";
                    escaped.push_back(hex[ch & 0x0f]);
                } else {
                    escaped.push_back(static_cast<char>(ch));
                }
                break;
        }
    }
    return escaped;
}

TransferProfileApplyResult applyTransferProfile(TransferProfileBackend& backend,
                                                 TransferMode requestedMode,
                                                 bool lowBitrate,
                                                 bool dsd,
                                                 unsigned int minCycleUs,
                                                 unsigned int cycleUs,
                                                 int fragmentCount) {
    TransferProfileApplyResult result;
    if (cycleUs == 0) {
        result.error = "cycle time must be non-zero";
        return result;
    }
    if (fragmentCount <= 0) {
        result.error = "fragment count must be positive";
        return result;
    }

    TransferMode effectiveMode = requestedMode;
    if (requestedMode == TransferMode::AUTO) {
        effectiveMode = (lowBitrate || dsd) ? TransferMode::VAR_AUTO : TransferMode::VAR_MAX;
    }

    bool applied = false;
    switch (effectiveMode) {
        case TransferMode::FIX:
            applied = backend.configTransferFix(cycleUs, fragmentCount);
            break;
        case TransferMode::VAR:
            applied = backend.configTransferVar(cycleUs, fragmentCount);
            break;
        case TransferMode::VAR_MAX:
            applied = backend.configTransferVarMax(cycleUs);
            break;
        case TransferMode::FIX_AUTO:
            applied = backend.configTransferFixAuto(cycleUs);
            break;
        case TransferMode::VAR_AUTO:
            applied = backend.configTransferVarAuto(cycleUs);
            break;
        case TransferMode::RANDOM:
            applied = backend.configTransferRandom(
                minCycleUs == 0 ? 333 : minCycleUs, cycleUs, fragmentCount);
            break;
        case TransferMode::AUTO:
            break;
    }

    if (!applied) {
        result.effectiveMode = effectiveMode;
        result.error = "SDK rejected transfer mode " + transferModeName(effectiveMode);
        return result;
    }

    result.ok = true;
    result.effectiveMode = effectiveMode;
    return result;
}

ParseResult parseConfig(const std::map<std::string, std::string>& overrides,
                        std::size_t onlineCpuCount) {
    ParseResult result;
    const std::size_t cpuCount = resolveOnlineCpuCount(onlineCpuCount);

    static const std::set<std::string> supportedKeys = {
        "THREAD_MODE", "CYCLE_TIME", "CYCLE_MIN_TIME", "INFO_CYCLE", "MTU",
        "TRANSFER_MODE", "TRANSFER_FRAGMENTS", "PCM_OUTPUT_MODE",
        "TARGET_PROFILE_LIMIT", "TARGET_PROFILE_LIMIT_TIME", "MS_MODE_REQUEST",
        "CPU_AUDIO", "CPU_OTHER", "CPU_OTHER_RANGE",
        "RENDERER_NAME", "FLEX_CYCLE", "NIC_MODE", "DPDK_PCI", "DPDK_INTERFACE", "DPDK_DEVICE", "DPDK_MAC",
    };
    for (const auto& [key, value] : overrides) {
        (void)value;
        if (supportedKeys.find(key) == supportedKeys.end()) {
            addError(result, "unknown configuration key: " + key);
        }
    }

    parseBoundedSigned(overrides, "THREAD_MODE", 0, 65535, result.config.threadMode, result);

    const auto cycleIt = overrides.find("CYCLE_TIME");
    if (cycleIt != overrides.end()) {
        unsigned int cycle = 0;
        if (!parseInteger(cycleIt->second, cycle) || cycle < 333 || cycle > 100000) {
            addError(result, "CYCLE_TIME must be an integer in [333,100000]");
        } else {
            result.config.cycleTimeUs = cycle;
            result.config.cycleTimeAuto = false;
        }
    }

    parseBoundedUnsigned(overrides, "CYCLE_MIN_TIME", 0, 100000,
                         result.config.cycleMinTimeUs, result);
    parseBoundedUnsigned(overrides, "INFO_CYCLE", 1000, 10000000,
                         result.config.infoCycleUs, result);

    const auto mtuIt = overrides.find("MTU");
    if (mtuIt != overrides.end()) {
        unsigned int mtu = 0;
        if (!parseInteger(mtuIt->second, mtu) || (mtu != 0 && (mtu < 576 || mtu > 65535))) {
            addError(result, "MTU must be 0 or an integer in [576,65535]");
        } else {
            result.config.mtu = mtu;
        }
    }

    const bool hasTransfer = overrides.find("TRANSFER_MODE") != overrides.end();
    const bool hasFlexCycle = overrides.find("FLEX_CYCLE") != overrides.end();
    if (hasTransfer && hasFlexCycle) {
        addError(result, "TRANSFER_MODE and FLEX_CYCLE cannot both be specified");
    } else if (hasTransfer || hasFlexCycle) {
        const char* key = hasTransfer ? "TRANSFER_MODE" : "FLEX_CYCLE";
        const std::string& value = overrides.at(key);
        const bool parsed = hasTransfer
            ? parseTransferModeValue(value, result.config.transferMode)
            : parseLegacyFlexCycle(value, result.config.transferMode);
        if (!parsed) {
            addError(result, std::string(key) + " has an unknown value: " + value);
        }
    }

    parseBoundedSigned(overrides, "TRANSFER_FRAGMENTS", 1, 64,
                       result.config.transferFragmentCount, result);

    const auto pcmIt = overrides.find("PCM_OUTPUT_MODE");
    if (pcmIt != overrides.end() && !parsePcmModeValue(pcmIt->second, result.config.pcmOutputMode)) {
        addError(result, "PCM_OUTPUT_MODE has an unknown value: " + pcmIt->second);
    }

    const bool hasProfileLimit = hasAny(overrides, {"TARGET_PROFILE_LIMIT", "TARGET_PROFILE_LIMIT_TIME"});
    if (overrides.find("TARGET_PROFILE_LIMIT") != overrides.end() &&
        overrides.find("TARGET_PROFILE_LIMIT_TIME") != overrides.end()) {
        addError(result, "TARGET_PROFILE_LIMIT and TARGET_PROFILE_LIMIT_TIME cannot both be specified");
    } else if (hasProfileLimit) {
        const std::string* value = findFirst(overrides, {"TARGET_PROFILE_LIMIT", "TARGET_PROFILE_LIMIT_TIME"});
        unsigned int limit = 0;
        if (!value || !parseInteger(*value, limit) || limit > 1000000) {
            addError(result, "TARGET_PROFILE_LIMIT must be an integer in [0,1000000]");
        } else {
            result.config.targetProfileLimitTimeUs = limit;
        }
    }

    const auto msModeIt = overrides.find("MS_MODE_REQUEST");
    if (msModeIt != overrides.end() && !parseMsModeValue(msModeIt->second, result.config.msModeRequest)) {
        addError(result, "MS_MODE_REQUEST has an unknown value: " + msModeIt->second);
    }

    const auto nicMode = overrides.find("NIC_MODE");
    if (nicMode != overrides.end()) {
        if (nicMode->second == "dpdk") result.config.nicMode = NicMode::Dpdk;
        else if (nicMode->second != "kernel") addError(result, "NIC_MODE must be kernel or dpdk");
    }
    const auto pci = overrides.find("DPDK_PCI");
    const auto interface = overrides.find("DPDK_INTERFACE");
    const auto device = overrides.find("DPDK_DEVICE");
    const auto mac = overrides.find("DPDK_MAC");
    if (pci != overrides.end()) result.config.dpdkPci = pci->second;
    if (interface != overrides.end()) result.config.dpdkInterface = interface->second;
    if (device != overrides.end()) result.config.dpdkDevice = device->second;
    if (mac != overrides.end()) result.config.dpdkMac = mac->second;
    const int dpdkSelectors = (pci != overrides.end() ? 1 : 0) +
                              (interface != overrides.end() ? 1 : 0) +
                              (device != overrides.end() ? 1 : 0);
    if (dpdkSelectors > 1)
        addError(result, "DPDK_PCI, DPDK_INTERFACE, and DPDK_DEVICE are mutually exclusive");
    if (result.config.nicMode == NicMode::Dpdk) {
        const auto validHex = [](const std::string& value, const std::string& pattern) {
            if (value.size() != pattern.size()) return false;
            for (std::size_t i = 0; i < value.size(); ++i) {
                if (pattern[i] == 'x') {
                    const char c = value[i];
                    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
                          (c >= 'A' && c <= 'F'))) return false;
                } else if (value[i] != pattern[i]) return false;
            }
            return true;
        };
        if (device != overrides.end()) {
            const auto& path = result.config.dpdkDevice;
            const bool prefixOk = path.size() > 5 && path.size() < 128 &&
                                  path.compare(0, 5, "/dev/") == 0;
            bool charsOk = prefixOk && path.find("..") == std::string::npos;
            for (std::size_t i = 5; charsOk && i < path.size(); ++i) {
                const char c = path[i];
                const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                                (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
                if (!ok) charsOk = false;
            }
            if (!charsOk) {
                addError(result, "DPDK_DEVICE must be a /dev/ device node without DPDK argument delimiters");
            }
        } else if (interface != overrides.end()) {
            const auto& name = result.config.dpdkInterface;
            if (name.empty() || name.size() >= IF_NAMESIZE || name == "." || name == ".." ||
                name.find_first_of("/: \t\n\r\v\f,=[]") != std::string::npos ||
                name.find('\0') != std::string::npos) {
                addError(result, "DPDK_INTERFACE must be a Linux interface name without DPDK argument delimiters");
            }
        } else if (pci == overrides.end()) {
            addError(result, "DPDK mode requires DPDK_PCI, DPDK_INTERFACE, or DPDK_DEVICE");
        } else if (!validHex(result.config.dpdkPci, "xxxx:xx:xx.x") ||
                   result.config.dpdkPci[8] > '1' || result.config.dpdkPci.back() > '7') {
            addError(result, "DPDK_PCI must be a PCI address");
        }
        if (!validHex(result.config.dpdkMac, "xx:xx:xx:xx:xx:xx"))
            addError(result, "DPDK_MAC must be a MAC address");
    }

    parseCpu(overrides, "CPU_AUDIO", result.config.cpuAudio, cpuCount, result);
    parseCpu(overrides, "CPU_OTHER", result.config.cpuOther, cpuCount, result);
    parseBoundedSigned(overrides, "CPU_OTHER_RANGE", 0,
                       static_cast<int>(cpuCount), result.config.cpuOtherRange, result);

    const auto rendererIt = overrides.find("RENDERER_NAME");
    if (rendererIt != overrides.end()) {
        if (rendererIt->second.empty()) {
            addError(result, "RENDERER_NAME must not be empty");
        } else {
            result.config.rendererName = rendererIt->second;
        }
    }

    if (result.config.transferMode == TransferMode::RANDOM &&
        result.config.cycleMinTimeUs != 0 &&
        result.config.cycleMinTimeUs > result.config.cycleTimeUs) {
        addError(result, "CYCLE_MIN_TIME must be zero or no greater than CYCLE_TIME for random mode");
    }

    for (const auto& [key, value] : overrides) {
        (void)value;
        std::string canonicalKey = key;
        if (canonicalKey == "FLEX_CYCLE") canonicalKey = "TRANSFER_MODE";
        if (canonicalKey == "TARGET_PROFILE_LIMIT_TIME") {
            canonicalKey = "TARGET_PROFILE_LIMIT";
        }
        if (supportedKeys.find(key) != supportedKeys.end() &&
            canonicalKey != "FLEX_CYCLE") {
            result.config.valueSources[canonicalKey] = ConfigValueSource::OVERRIDE;
        }
    }

    result.ok = result.errors.empty();
    return result;
}

CommandLineResult parseCommandLine(int argc, char* argv[], std::size_t onlineCpuCount) {
    CommandLineResult result;
    std::map<std::string, std::string> overrides;

    static const std::map<std::string, std::string> optionKeys = {
        {"--thread-mode", "THREAD_MODE"},
        {"--cycle-time", "CYCLE_TIME"},
        {"--cycle-min-time", "CYCLE_MIN_TIME"},
        {"--info-cycle", "INFO_CYCLE"},
        {"--mtu", "MTU"},
        {"--transfer-mode", "TRANSFER_MODE"},
        {"--transfer-fragments", "TRANSFER_FRAGMENTS"},
        {"--pcm-output-mode", "PCM_OUTPUT_MODE"},
        {"--target-profile-limit", "TARGET_PROFILE_LIMIT"},
        {"--ms-mode", "MS_MODE_REQUEST"},
        {"--nic-mode", "NIC_MODE"},
        {"--dpdk-pci", "DPDK_PCI"},
        {"--dpdk-interface", "DPDK_INTERFACE"},
        {"--dpdk-device", "DPDK_DEVICE"},
        {"--dpdk-mac", "DPDK_MAC"},
        {"--renderer-name", "RENDERER_NAME"},
        {"--cpu-audio", "CPU_AUDIO"},
        {"--cpu-other", "CPU_OTHER"},
        {"--cpu-other-range", "CPU_OTHER_RANGE"},
    };

    auto requireValue = [&](int& index, const std::string& option, std::string& value) {
        if (index + 1 >= argc) {
            addError(result, option + " requires a value");
            return false;
        }
        value = argv[++index];
        return true;
    };

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        std::string value;

        if (arg == "--socket-path" || arg == "-s") {
            if (requireValue(i, arg, value)) result.config.socketPath = value;
        } else if (arg == "--target" || arg == "-t") {
            if (requireValue(i, arg, value)) {
                int target = 0;
                if (!parseInteger(value, target) || target < 0) {
                    addError(result, "--target must be a non-negative integer");
                } else {
                    result.config.targetIndex = target == 0 ? -1 : target - 1;
                }
            }
        } else if (arg == "--interface") {
            if (requireValue(i, arg, value)) result.config.networkInterface = value;
        } else if (arg == "--list-targets" || arg == "-l") {
            result.action = CommandAction::LIST_TARGETS;
        } else if (arg == "--version" || arg == "-V") {
            result.action = CommandAction::VERSION;
        } else if (arg == "--help" || arg == "-h") {
            result.action = CommandAction::HELP;
        } else if (arg == "--verbose" || arg == "-v") {
            result.config.verbose = true;
            result.config.quiet = false;
        } else if (arg == "--quiet" || arg == "-q") {
            result.config.quiet = true;
            result.config.verbose = false;
        } else if (arg == "--rt-priority") {
            if (requireValue(i, arg, value)) {
                int priority = 0;
                if (!parseInteger(value, priority)) {
                    addError(result, "--rt-priority must be an integer");
                } else {
                    // Preserve the legacy daemon behavior: valid integers
                    // outside the SCHED_FIFO range are warned/clamped by the
                    // caller's effective setting rather than aborting startup.
                    result.config.rtPriority = std::max(1, std::min(99, priority));
                }
            }
        } else {
            const auto optionIt = optionKeys.find(arg);
            if (optionIt == optionKeys.end()) {
                addError(result, "unknown option: " + arg);
            } else if (requireValue(i, arg, value)) {
                overrides[optionIt->second] = value;
            }
        }
    }

    const ParseResult configResult = parseConfig(overrides, onlineCpuCount);
    result.config.diretta = configResult.config;
    result.errors.insert(result.errors.end(), configResult.errors.begin(), configResult.errors.end());
    result.ok = result.errors.empty();
    return result;
}
