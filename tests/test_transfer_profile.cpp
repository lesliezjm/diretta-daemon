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

struct Call {
    std::string method;
    unsigned int minCycleUs = 0;
    unsigned int cycleUs = 0;
    int fragments = 0;
};

class RecordingBackend final : public TransferProfileBackend {
public:
    std::vector<Call> calls;
    std::string failMethod;

    bool configTransferFix(unsigned int cycleUs, int fragments) override {
        return record("fix", 0, cycleUs, fragments);
    }
    bool configTransferVar(unsigned int cycleUs, int fragments) override {
        return record("var", 0, cycleUs, fragments);
    }
    bool configTransferVarMax(unsigned int cycleUs) override {
        return record("varmax", 0, cycleUs, 0);
    }
    bool configTransferFixAuto(unsigned int cycleUs) override {
        return record("fixauto", 0, cycleUs, 0);
    }
    bool configTransferVarAuto(unsigned int cycleUs) override {
        return record("varauto", 0, cycleUs, 0);
    }
    bool configTransferRandom(unsigned int minCycleUs, unsigned int cycleUs,
                              int fragments) override {
        return record("random", minCycleUs, cycleUs, fragments);
    }

private:
    bool record(const std::string& method, unsigned int minCycleUs,
                unsigned int cycleUs, int fragments) {
        calls.push_back({method, minCycleUs, cycleUs, fragments});
        return method != failMethod;
    }
};

void expectCall(const RecordingBackend& backend, const std::string& method,
                unsigned int minCycleUs, unsigned int cycleUs, int fragments,
                const std::string& context) {
    expect(backend.calls.size() == 1, context + " makes exactly one SDK selection call");
    if (backend.calls.empty()) return;
    const Call& call = backend.calls.front();
    expect(call.method == method, context + " selects " + method);
    expect(call.minCycleUs == minCycleUs, context + " passes minimum cycle");
    expect(call.cycleUs == cycleUs, context + " passes cycle");
    expect(call.fragments == fragments, context + " passes fragment count");
}

void testSelfAndTargetMappings() {
    const std::vector<std::pair<TransferMode, std::string>> modes = {
        {TransferMode::FIX, "fix"}, {TransferMode::VAR, "var"},
        {TransferMode::VAR_MAX, "varmax"}, {TransferMode::FIX_AUTO, "fixauto"},
        {TransferMode::VAR_AUTO, "varauto"}, {TransferMode::RANDOM, "random"},
    };

    for (const std::string& profilePath : {std::string("SelfProfile"), std::string("TargetProfile")}) {
        for (const auto& [mode, method] : modes) {
            RecordingBackend backend;
            const TransferProfileApplyResult result = applyTransferProfile(
                backend, mode, false, false, 333, 10000, 7);
            expect(result.ok, profilePath + " " + method + " succeeds");
            expect(result.effectiveMode == mode, profilePath + " records " + method + " effective mode");
            expectCall(backend, method, method == "random" ? 333 : 0, 10000,
                       method == "fix" || method == "var" || method == "random" ? 7 : 0,
                       profilePath + " " + method);
        }
    }
}

void testAutoPolicyRecordsEffectiveMode() {
    RecordingBackend normalPcm;
    const TransferProfileApplyResult normalResult = applyTransferProfile(
        normalPcm, TransferMode::AUTO, false, false, 0, 10000, 1);
    expect(normalResult.ok && normalResult.effectiveMode == TransferMode::VAR_MAX,
           "auto normal PCM selects varmax");
    expectCall(normalPcm, "varmax", 0, 10000, 0, "auto normal PCM");

    RecordingBackend lowBitrate;
    const TransferProfileApplyResult lowResult = applyTransferProfile(
        lowBitrate, TransferMode::AUTO, true, false, 0, 10000, 1);
    expect(lowResult.ok && lowResult.effectiveMode == TransferMode::VAR_AUTO,
           "auto low bitrate selects varauto");
    expectCall(lowBitrate, "varauto", 0, 10000, 0, "auto low bitrate");

    RecordingBackend dsd;
    const TransferProfileApplyResult dsdResult = applyTransferProfile(
        dsd, TransferMode::AUTO, false, true, 0, 10000, 1);
    expect(dsdResult.ok && dsdResult.effectiveMode == TransferMode::VAR_AUTO,
           "auto DSD selects varauto");
    expectCall(dsd, "varauto", 0, 10000, 0, "auto DSD");
}

void testFailureStopsSelection() {
    RecordingBackend backend;
    backend.failMethod = "fix";
    const TransferProfileApplyResult result = applyTransferProfile(
        backend, TransferMode::FIX, false, false, 0, 10000, 1);
    expect(!result.ok, "false SDK profile result is propagated as failure");
    expect(!result.error.empty(), "profile failure includes a reason");
}

}  // namespace

int main() {
    testSelfAndTargetMappings();
    testAutoPolicyRecordsEffectiveMode();
    testFailureStopsSelection();

    if (failures != 0) {
        std::cerr << failures << " test assertion(s) failed\n";
        return EXIT_FAILURE;
    }
    std::cout << "Transfer profile tests passed\n";
    return EXIT_SUCCESS;
}
