#include "DirettaConfig.h"

#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

namespace {

int failures = 0;

void expect(bool condition, const std::string& message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        ++failures;
    }
}

CommandLineResult parse(std::initializer_list<std::string> arguments) {
    std::vector<std::string> storage;
    storage.emplace_back("DirettaRenderer");
    storage.insert(storage.end(), arguments.begin(), arguments.end());

    std::vector<char*> argv;
    argv.reserve(storage.size());
    for (std::string& value : storage) argv.push_back(value.data());
    return parseCommandLine(static_cast<int>(argv.size()), argv.data(), 8);
}

void testAllSdkCliMappings() {
    const CommandLineResult result = parse({
        "--thread-mode", "272",
        "--cycle-time", "10000",
        "--cycle-min-time", "333",
        "--info-cycle", "100000",
        "--mtu", "9000",
        "--transfer-mode", "fix",
        "--transfer-fragments", "4",
        "--pcm-output-mode", "prefer32",
        "--target-profile-limit", "0",
        "--ms-mode", "ms2",
        "--renderer-name", "Host\"\\name\n",
        "--cpu-audio", "2",
        "--cpu-other", "3",
        "--cpu-other-range", "2",
    });

    expect(result.ok, "all SDK CLI options are accepted");
    const DirettaConfig& config = result.config.diretta;
    expect(config.threadMode == 272, "--thread-mode mapping");
    expect(config.cycleTimeUs == 10000 && !config.cycleTimeAuto,
           "--cycle-time mapping disables auto");
    expect(config.cycleMinTimeUs == 333, "--cycle-min-time mapping");
    expect(config.infoCycleUs == 100000, "--info-cycle mapping");
    expect(config.mtu == 9000, "--mtu mapping");
    expect(config.transferMode == TransferMode::FIX, "--transfer-mode mapping");
    expect(config.transferFragmentCount == 4, "--transfer-fragments mapping");
    expect(config.pcmOutputMode == PcmOutputMode::PREFER_32, "--pcm-output-mode mapping");
    expect(config.targetProfileLimitTimeUs == 0, "--target-profile-limit mapping");
    expect(config.msModeRequest == MsModeRequest::MS2, "--ms-mode maps to MS_MODE_REQUEST");
    expect(config.rendererName == "Host\"\\name\n", "--renderer-name preserves its value");
    expect(config.cpuAudio == 2, "--cpu-audio mapping");
    expect(config.cpuOther == 3, "--cpu-other mapping");
    expect(config.cpuOtherRange == 2, "--cpu-other-range mapping");
}

void testCanonicalTransferCliValues() {
    const std::vector<std::pair<std::string, TransferMode>> modes = {
        {"auto", TransferMode::AUTO}, {"fix", TransferMode::FIX},
        {"var", TransferMode::VAR}, {"varmax", TransferMode::VAR_MAX},
        {"fixauto", TransferMode::FIX_AUTO}, {"varauto", TransferMode::VAR_AUTO},
        {"random", TransferMode::RANDOM},
    };
    for (const auto& [name, expected] : modes) {
        const CommandLineResult result = parse({"--transfer-mode", name});
        expect(result.ok && result.config.diretta.transferMode == expected,
               "CLI transfer value " + name);
    }
}

void testProcessOptionsAndActions() {
    const CommandLineResult process = parse({
        "-s", "/tmp/custom.sock", "-t", "2", "--interface", "eth0",
        "--rt-priority", "80", "-v",
    });
    expect(process.ok, "process options are accepted");
    expect(process.config.socketPath == "/tmp/custom.sock", "socket path preserved");
    expect(process.config.targetIndex == 1, "target index remains zero-based internally");
    expect(process.config.networkInterface == "eth0", "network interface preserved");
    expect(process.config.rtPriority == 80, "RT priority preserved");
    expect(process.config.verbose && !process.config.quiet, "verbose selects DEBUG mode");

    const CommandLineResult quiet = parse({"-q"});
    expect(quiet.ok && quiet.config.quiet && !quiet.config.verbose,
           "quiet selects WARN mode");

    const CommandLineResult lowPriority = parse({"--rt-priority", "0"});
    expect(lowPriority.ok && lowPriority.config.rtPriority == 1,
           "legacy low RT priority is clamped to 1");
    const CommandLineResult highPriority = parse({"--rt-priority", "120"});
    expect(highPriority.ok && highPriority.config.rtPriority == 99,
           "legacy high RT priority is clamped to 99");

    const CommandLineResult noTarget = parse({"--target", "0"});
    expect(noTarget.ok && noTarget.config.targetIndex == -1, "target zero means no target");

    expect(parse({"--help"}).ok && parse({"--help"}).action == CommandAction::HELP,
           "help action is returned without exiting");
    expect(parse({"--version"}).ok && parse({"--version"}).action == CommandAction::VERSION,
           "version action is returned without target discovery");
    expect(parse({"--list-targets"}).ok &&
               parse({"--list-targets"}).action == CommandAction::LIST_TARGETS,
           "list-targets action is returned without discovery");
}

void testInvalidCli() {
    expect(!parse({"-vv"}).ok, "-vv is rejected");
    expect(!parse({"--unknown-option", "1"}).ok, "unknown option is rejected");
    expect(!parse({"--thread-mode"}).ok, "missing option value is rejected");
    expect(!parse({"--transfer-mode", "variable"}).ok, "unknown transfer value is rejected");
    expect(!parse({"--ms-mode", "ms4"}).ok, "unknown MS request is rejected");
    expect(!parse({"--cycle-time", "10000x"}).ok, "trailing numeric junk is rejected");
}

void testVersionParsesPrecedingOptions() {
    const CommandLineResult result = parse({
        "--thread-mode", "272", "--cycle-time", "10000", "--transfer-mode", "fix",
        "--ms-mode", "auto", "--renderer-name", "PureAlbum", "--target", "0",
        "--version",
    });
    expect(result.ok && result.action == CommandAction::VERSION,
           "version follows and validates preceding options");
    expect(result.config.diretta.threadMode == 272 &&
               result.config.diretta.transferMode == TransferMode::FIX,
           "version action retains parsed configuration");
}

}  // namespace

int main() {
    testAllSdkCliMappings();
    testCanonicalTransferCliValues();
    testProcessOptionsAndActions();
    testInvalidCli();
    testVersionParsesPrecedingOptions();

    if (failures != 0) {
        std::cerr << failures << " test assertion(s) failed\n";
        return EXIT_FAILURE;
    }
    std::cout << "CLI config tests passed\n";
    return EXIT_SUCCESS;
}
