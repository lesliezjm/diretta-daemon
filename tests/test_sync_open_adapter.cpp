#include "DirettaConfig.h"

#include <Sync.hpp>

#include <cstdlib>
#include <iostream>
#include <string>

namespace {

int failures = 0;

void expect(bool condition, const std::string& message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        ++failures;
    }
}

void testOpenArguments() {
    DirettaConfig config;
    config.threadMode = 272;
    config.infoCycleUs = 100000;
    config.rendererName = "Renderer \"custom\"";
    config.cpuAudio = 3;
    config.cpuOther = 5;
    config.cpuOtherRange = 2;
    config.msModeRequest = MsModeRequest::MS2;

    const SyncOpenArguments args = makeSyncOpenArguments(config);
    expect(args.threadMode == 272, "open preserves thread mode bitmask");
    expect(args.infoCycleUs == 100000, "open preserves info cycle microseconds");
    expect(args.interfaceNo == 0, "open uses the default interface number");
    expect(args.rendererName == "Renderer \"custom\"", "open preserves renderer identity");
    expect(args.rendererId == 0, "open uses the canonical zero vendor id");
    expect(args.cpuMain == 3, "open passes CPU main");
    expect(args.cpuOther == 5, "open passes CPU other");
    expect(args.cpuOtherRange == 2, "open passes CPU other range");
    expect(args.msModeRequest == MsModeRequest::MS2, "open preserves MS request");
}

void testMsModeMapping() {
    expect(sdkMsModeValue(MsModeRequest::AUTO) == DIRETTA::Sync::MSMODE_AUTO,
           "auto maps to SDK MSMODE_AUTO");
    expect(sdkMsModeValue(MsModeRequest::NONE) == DIRETTA::Sync::MSMODE_NONE,
           "none maps to SDK MSMODE_NONE");
    expect(sdkMsModeValue(MsModeRequest::MS1) == DIRETTA::Sync::MSMODE_MS1,
           "ms1 maps to SDK MSMODE_MS1");
    expect(sdkMsModeValue(MsModeRequest::MS2) == DIRETTA::Sync::MSMODE_MS2,
           "ms2 maps to SDK MSMODE_MS2");
    expect(sdkMsModeValue(MsModeRequest::MS3) == DIRETTA::Sync::MSMODE_MS3,
           "ms3 maps to SDK MSMODE_MS3");
}

}  // namespace

int main() {
    testOpenArguments();
    testMsModeMapping();

    if (failures != 0) {
        std::cerr << failures << " test assertion(s) failed\n";
        return EXIT_FAILURE;
    }
    std::cout << "Sync open adapter tests passed\n";
    return EXIT_SUCCESS;
}
