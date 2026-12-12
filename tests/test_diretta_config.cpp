#include "DirettaConfig.h"

#include <cstdlib>
#include <iostream>
#include <map>
#include <string>

namespace {

int failures = 0;

void expect(bool condition, const std::string& message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        ++failures;
    }
}

void expectOk(const std::map<std::string, std::string>& values,
             const std::string& message,
             std::size_t onlineCpuCount = 8) {
    const ParseResult result = parseConfig(values, onlineCpuCount);
    expect(result.ok, message + " should be accepted");
}

void expectRejected(const std::map<std::string, std::string>& values,
                    const std::string& message,
                    std::size_t onlineCpuCount = 8) {
    const ParseResult result = parseConfig(values, onlineCpuCount);
    expect(!result.ok, message + " should be rejected");
    expect(!result.errors.empty(), message + " should explain the rejection");
}

void testDefaultsAndUnspecifiedValues() {
    const ParseResult result = parseConfig({}, 8);
    expect(result.ok, "empty configuration is accepted");
    expect(result.config.threadMode == 1, "thread mode default");
    expect(result.config.cycleTimeUs == 10000, "cycle time default");
    expect(result.config.cycleTimeAuto, "cycle time omission preserves auto policy");
    expect(result.config.cycleMinTimeUs == 0, "cycle minimum default");
    expect(result.config.infoCycleUs == 100000, "info cycle default");
    expect(result.config.mtu == 0, "MTU default is auto");
    expect(result.config.mtuFallback == 1500, "MTU fallback default");
    expect(result.config.transferMode == TransferMode::AUTO, "transfer mode default");
    expect(result.config.transferFragmentCount == 1, "fragment count default");
    expect(result.config.pcmOutputMode == PcmOutputMode::AUTO, "PCM mode default");
    expect(result.config.targetProfileLimitTimeUs == 0, "target profile limit default");
    expect(result.config.msModeRequest == MsModeRequest::AUTO, "MS request default");
    expect(result.config.cpuAudio == -1, "audio CPU default");
    expect(result.config.cpuOther == -1, "other CPU default");
    expect(result.config.cpuOtherRange == 0, "other CPU range default");
    expect(result.config.rendererName == "PureAlbum", "renderer name default");

    const ParseResult partial = parseConfig({{"INFO_CYCLE", "1000"}}, 8);
    expect(partial.ok, "partial configuration is accepted");
    expect(partial.config.infoCycleUs == 1000, "specified value is applied");
    expect(partial.config.cycleTimeAuto, "unspecified cycle time remains automatic");
    expect(partial.config.transferMode == TransferMode::AUTO,
           "unspecified transfer mode remains canonical auto");
}

void testNumericBoundaries() {
    expectOk({{"THREAD_MODE", "0"}}, "minimum thread mode");
    expectOk({{"THREAD_MODE", "65535"}}, "maximum thread mode");
    expectOk({{"CYCLE_TIME", "333"}}, "minimum cycle time");
    expectOk({{"CYCLE_TIME", "100000"}}, "maximum cycle time");
    expectOk({{"CYCLE_MIN_TIME", "0"}}, "minimum cycle minimum");
    expectOk({{"CYCLE_MIN_TIME", "100000"}}, "maximum cycle minimum");
    expectOk({{"INFO_CYCLE", "1000"}}, "minimum info cycle");
    expectOk({{"INFO_CYCLE", "10000000"}}, "maximum info cycle");
    expectOk({{"MTU", "0"}}, "automatic MTU");
    expectOk({{"MTU", "576"}}, "minimum explicit MTU");
    expectOk({{"MTU", "65535"}}, "maximum explicit MTU");
    expectOk({{"TARGET_PROFILE_LIMIT", "0"}}, "minimum target profile limit");
    expectOk({{"TARGET_PROFILE_LIMIT", "1000000"}}, "maximum target profile limit");
    expectOk({{"TRANSFER_FRAGMENTS", "1"}}, "minimum transfer fragments");
    expectOk({{"TRANSFER_FRAGMENTS", "64"}}, "maximum transfer fragments");
    expectOk({{"CPU_AUDIO", "-1"}}, "unassigned audio CPU");
    expectOk({{"CPU_AUDIO", "0"}}, "first audio CPU");
    expectOk({{"CPU_AUDIO", "7"}}, "last online audio CPU", 8);
    expectOk({{"CPU_OTHER", "-1"}}, "unassigned other CPU");
    expectOk({{"CPU_OTHER", "7"}}, "last online other CPU", 8);
    expectOk({{"CPU_OTHER_RANGE", "0"}}, "minimum other CPU range");
    expectOk({{"CPU_OTHER_RANGE", "8"}}, "maximum other CPU range", 8);

    const ParseResult explicitCycle = parseConfig({{"CYCLE_TIME", "333"}}, 8);
    expect(explicitCycle.ok && !explicitCycle.config.cycleTimeAuto,
           "explicit cycle time disables auto policy");

    expectOk({{"TRANSFER_MODE", "random"}, {"CYCLE_TIME", "10000"},
              {"CYCLE_MIN_TIME", "333"}}, "valid random cycle range");
}

void testCanonicalEnums() {
    const std::map<std::string, TransferMode> transferModes = {
        {"auto", TransferMode::AUTO}, {"fix", TransferMode::FIX},
        {"var", TransferMode::VAR}, {"varmax", TransferMode::VAR_MAX},
        {"fixauto", TransferMode::FIX_AUTO}, {"varauto", TransferMode::VAR_AUTO},
        {"random", TransferMode::RANDOM},
    };
    for (const auto& [name, expected] : transferModes) {
        const ParseResult result = parseConfig({{"TRANSFER_MODE", name}}, 8);
        expect(result.ok && result.config.transferMode == expected,
               "canonical transfer mode " + name);
        expect(transferModeName(expected) == name, "transfer mode round trip " + name);
    }

    const std::map<std::string, PcmOutputMode> pcmModes = {
        {"auto", PcmOutputMode::AUTO}, {"force16", PcmOutputMode::FORCE_16},
        {"force24", PcmOutputMode::FORCE_24}, {"force32", PcmOutputMode::FORCE_32},
        {"prefer32", PcmOutputMode::PREFER_32},
    };
    for (const auto& [name, expected] : pcmModes) {
        const ParseResult result = parseConfig({{"PCM_OUTPUT_MODE", name}}, 8);
        expect(result.ok && result.config.pcmOutputMode == expected,
               "canonical PCM mode " + name);
        expect(pcmOutputModeName(expected) == name, "PCM mode round trip " + name);
    }

    const std::map<std::string, MsModeRequest> msModes = {
        {"auto", MsModeRequest::AUTO}, {"none", MsModeRequest::NONE},
        {"ms1", MsModeRequest::MS1}, {"ms2", MsModeRequest::MS2},
        {"ms3", MsModeRequest::MS3},
    };
    for (const auto& [name, expected] : msModes) {
        const ParseResult result = parseConfig({{"MS_MODE_REQUEST", name}}, 8);
        expect(result.ok && result.config.msModeRequest == expected,
               "canonical MS mode " + name);
        expect(msModeRequestName(expected) == name, "MS mode round trip " + name);
    }
}

void testStrictRejection() {
    expectRejected({{"THREAD_MODE", "1x"}}, "trailing numeric junk");
    expectRejected({{"INFO_CYCLE", "18446744073709551616"}}, "integer overflow");
    expectRejected({{"INFO_CYCLE", "-1"}}, "negative unsigned value");
    expectRejected({{"MTU", "575"}}, "MTU below explicit minimum");
    expectRejected({{"TARGET_PROFILE_LIMIT", "1000001"}}, "target profile limit above maximum");
    expectRejected({{"TRANSFER_FRAGMENTS", "0"}}, "zero fragments");
    expectRejected({{"CPU_AUDIO", "8"}}, "audio CPU beyond online range", 8);
    expectRejected({{"CPU_OTHER", "8"}}, "other CPU beyond online range", 8);
    expectRejected({{"CPU_OTHER_RANGE", "9"}}, "other CPU range beyond online count", 8);
    expectRejected({{"TRANSFER_MODE", "variable"}}, "unknown transfer mode");
    expectRejected({{"PCM_OUTPUT_MODE", "force64"}}, "unknown PCM mode");
    expectRejected({{"MS_MODE_REQUEST", "ms4"}}, "unknown MS mode");
    expectRejected({{"UNKNOWN_KEY", "1"}}, "unknown configuration key");
    expectRejected({{"TRANSFER_MODE", "random"}, {"CYCLE_TIME", "10000"},
                    {"CYCLE_MIN_TIME", "10001"}}, "random minimum above cycle");
}

void testJsonEscaping() {
    const std::string input = "quote\" slash\\ newline\n tab\t control\x01";
    const std::string escaped = jsonEscape(input);
    expect(escaped == "quote\\\" slash\\\\ newline\\n tab\\t control\\u0001",
           "JSON escaping protects quotes, slashes, and controls");
}

void testDedicatedNicConfig() {
    const auto defaults = parseConfig({}, 8);
    expect(defaults.config.nicMode == NicMode::Kernel, "kernel NIC by default");
    const auto dpdk = parseConfig({{"NIC_MODE", "dpdk"}, {"DPDK_PCI", "0000:00:1f.6"},
                                   {"DPDK_MAC", "08:bf:b8:c9:15:b2"}}, 8);
    expect(dpdk.ok && dpdk.config.nicMode == NicMode::Dpdk, "valid dedicated NIC");
    expectRejected({{"NIC_MODE", "dpdk"}}, "missing DPDK identity");
    expectRejected({{"NIC_MODE", "invalid"}}, "invalid NIC mode");
    expectRejected({{"NIC_MODE", "dpdk"}, {"DPDK_PCI", "00:1f"},
                    {"DPDK_MAC", "08:bf:b8:c9:15:b2"}}, "invalid PCI address");
    expectRejected({{"NIC_MODE", "dpdk"}, {"DPDK_PCI", "0000:00:ff.0"},
                    {"DPDK_MAC", "08:bf:b8:c9:15:b2"}}, "invalid PCI device number");
    expectRejected({{"NIC_MODE", "dpdk"}, {"DPDK_PCI", "0000:00:1f.6"},
                    {"DPDK_MAC", "bad"}}, "invalid MAC address");
    const auto afPacket = parseConfig({{"NIC_MODE", "dpdk"}, {"DPDK_INTERFACE", "eth0"},
                                      {"DPDK_MAC", "08:bf:b8:c9:15:b2"}}, 8);
    expect(afPacket.ok && afPacket.config.nicMode == NicMode::Dpdk && afPacket.config.dpdkInterface == "eth0",
           "valid AF_PACKET NIC");
    expectRejected({{"NIC_MODE", "dpdk"}, {"DPDK_INTERFACE", "eth0"}}, "AF_PACKET requires a MAC address");
    for (const std::string name : {"eth0,qpairs=2", "eth[0]", "eth0/other", "..", "abcdefghijklmnop", ""}) {
        expectRejected({{"NIC_MODE", "dpdk"}, {"DPDK_INTERFACE", name},
                        {"DPDK_MAC", "08:bf:b8:c9:15:b2"}}, "invalid AF_PACKET interface name");
    }
    char program[] = "DirettaRenderer";
    char option1[] = "--nic-mode", value1[] = "dpdk";
    char option2[] = "--dpdk-pci", value2[] = "0000:00:1f.6";
    char option3[] = "--dpdk-mac", value3[] = "08:bf:b8:c9:15:b2";
    char* argv[] = {program, option1, value1, option2, value2, option3, value3};
    const auto command = parseCommandLine(7, argv, 8);
    expect(command.ok && command.config.diretta.dpdkPci == value2, "DPDK command-line options");

    char interfaceOption[] = "--dpdk-interface", interfaceName[] = "eth0";
    char* afPacketArgv[] = {program, option1, value1, interfaceOption, interfaceName, option3, value3};
    const auto interfaceCommand = parseCommandLine(7, afPacketArgv, 8);
    expect(interfaceCommand.ok && interfaceCommand.config.diretta.dpdkInterface == interfaceName,
           "AF_PACKET command-line options");
    char* mixedArgv[] = {program, option1, value1, option2, value2, interfaceOption, interfaceName, option3, value3};
    expect(!parseCommandLine(9, mixedArgv, 8).ok, "PCI and AF_PACKET command-line options are exclusive");

    const auto rp1Dev = parseConfig({{"NIC_MODE", "dpdk"}, {"DPDK_DEVICE", "/dev/rp1-gem-uio"},
                                     {"DPDK_MAC", "08:bf:b8:c9:15:b2"}}, 8);
    expect(rp1Dev.ok && rp1Dev.config.nicMode == NicMode::Dpdk && rp1Dev.config.dpdkDevice == "/dev/rp1-gem-uio",
           "valid RP1 GEM device NIC");
    expectRejected({{"NIC_MODE", "dpdk"}, {"DPDK_DEVICE", "/dev/rp1-gem-uio"}}, "RP1 GEM device requires MAC");
    for (const std::string bad : {"", "/dev/", "/dev/..", "/dev/a/b", "/tmp/rp1-gem-uio", "/dev/rp1,bad=1", "/dev/rp1[0]"}) {
        expectRejected({{"NIC_MODE", "dpdk"}, {"DPDK_DEVICE", bad},
                        {"DPDK_MAC", "08:bf:b8:c9:15:b2"}}, "invalid DPDK device node");
    }
    char devOption[] = "--dpdk-device", devPath[] = "/dev/rp1-gem-uio";
    char* devArgv[] = {program, option1, value1, devOption, devPath, option3, value3};
    const auto devCommand = parseCommandLine(7, devArgv, 8);
    expect(devCommand.ok && devCommand.config.diretta.dpdkDevice == devPath, "RP1 GEM command-line options");
    char* mixedDevArgv[] = {program, option1, value1, interfaceOption, interfaceName, devOption, devPath, option3, value3};
    expect(!parseCommandLine(9, mixedDevArgv, 8).ok, "AF_PACKET and device node command-line options are exclusive");
}

}  // namespace

int main() {
    testDefaultsAndUnspecifiedValues();
    testNumericBoundaries();
    testCanonicalEnums();
    testStrictRejection();
    testJsonEscaping();
    testDedicatedNicConfig();

    if (failures != 0) {
        std::cerr << failures << " test assertion(s) failed\n";
        return EXIT_FAILURE;
    }
    std::cout << "DirettaConfig tests passed\n";
    return EXIT_SUCCESS;
}
