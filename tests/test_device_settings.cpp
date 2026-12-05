#include "DirettaDeviceSettings.h"

#include <cstdlib>
#include <iostream>
#include <map>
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

struct FakeBackend final : DeviceSettingsBackend {
    std::vector<DeviceSetting> current;
    std::vector<std::string> calls;
    std::string readError;
    std::string lastReadError;
    std::string setterError;
    int failSetIndex = -1;
    int failSetCount = 0;
    int suppressValueUpdateCount = 0;
    int suppressStringUpdateCount = 0;
    int failReadAtCall = -1;
    int readCount = 0;
    int failFinalizeCommitCount = 0;
    int failFinalizeAbortCount = 0;

    std::vector<DeviceSetting> read(DeviceSettingScope, bool) override {
        calls.emplace_back("read");
        ++readCount;
        if (!readError.empty()) {
            lastReadError = readError;
            return current;
        }
        if (readCount == failReadAtCall) {
            lastReadError = "injected read failure";
            return {};
        }
        lastReadError.clear();
        return current;
    }

    std::string lastError() const override { return lastReadError; }

    bool setString(DeviceSettingScope, uint16_t index, const std::string& value) override {
        calls.emplace_back("setString:" + std::to_string(index));
        if (!setterError.empty()) return false;
        if (failSetIndex == index && failSetCount > 0) {
            --failSetCount;
            return false;
        }
        if (suppressStringUpdateCount > 0) {
            --suppressStringUpdateCount;
            return true;
        }
        for (auto& setting : current) {
            if (setting.index == index) setting.stringValue = value;
        }
        return true;
    }

    bool setValue(DeviceSettingScope, uint16_t index, uint16_t value) override {
        calls.emplace_back("setValue:" + std::to_string(index));
        if (!setterError.empty()) return false;
        if (failSetIndex == index && failSetCount > 0) {
            --failSetCount;
            return false;
        }
        if (suppressValueUpdateCount > 0) {
            --suppressValueUpdateCount;
            return true;
        }
        for (auto& setting : current) {
            if (setting.index == index) setting.value = static_cast<int>(value);
        }
        return true;
    }

    bool setCombined(DeviceSettingScope, uint16_t index, const std::string& value,
                     uint16_t number) override {
        calls.emplace_back("setCombined:" + std::to_string(index));
        if (!setterError.empty()) return false;
        for (auto& setting : current) {
            if (setting.index == index) {
                setting.stringValue = value;
                setting.value = static_cast<int>(number);
            }
        }
        return true;
    }

    bool finalize(DeviceSettingScope, bool commit) override {
        calls.emplace_back(std::string("finalize:") + (commit ? "true" : "false"));
        if (commit && failFinalizeCommitCount > 0) {
            --failFinalizeCommitCount;
            return false;
        }
        if (!commit && failFinalizeAbortCount > 0) {
            --failFinalizeAbortCount;
            return false;
        }
        return true;
    }
};

DeviceSetting stringSetting(uint16_t index, const std::string& value) {
    DeviceSetting setting;
    setting.index = index;
    setting.type = DeviceSettingType::STRING;
    setting.sdkType = 1;
    setting.stringValue = value;
    setting.stringValueIsCurrent = true;
    setting.writable = true;
    return setting;
}

DeviceSetting numericSetting(uint16_t index, DeviceSettingType type, int value,
                             int minimum, int maximum) {
    DeviceSetting setting;
    setting.index = index;
    setting.type = type;
    setting.sdkType = type == DeviceSettingType::VALUE ? 2
        : type == DeviceSettingType::BOOL ? 3
        : type == DeviceSettingType::SELECT ? 4
        : type == DeviceSettingType::FIX ? 5
        : type == DeviceSettingType::BITS ? 6 : 0;
    setting.value = value;
    setting.minimum = minimum;
    setting.maximum = maximum;
    setting.writable = true;
    return setting;
}

void testSdkMappingPreservesStringPayloadAndFutureTypes() {
    SdkDeviceSettingRecord sdk;
    sdk.sdkType = 1;
    sdk.label = "Host name";
    sdk.str = "device-host";
    sdk.value = 9;
    sdk.minimum = 0;
    sdk.maximum = 10;
    sdk.defaultValue = 4;

    const DeviceSetting stringSetting = deviceSettingFromSdkRecord(7, sdk);
    expect(stringSetting.type == DeviceSettingType::STRING,
           "TYPE_STRING maps to STRING");
    expect(stringSetting.stringValue == "device-host",
           "TYPE_STRING preserves SDK Str as stringValue");
    expect(stringSetting.stringValueIsCurrent,
           "TYPE_STRING marks Str as the current string payload");
    expect(stringSetting.label == "Host name", "SDK label is preserved");
    expect(stringSetting.writable, "TYPE_STRING is writable through string setter");
    expect(stringSetting.stringBoundsMeaningful,
           "TYPE_STRING uses meaningful SDK Min/Max as byte bounds");

    sdk.sdkType = 2;
    const DeviceSetting value = deviceSettingFromSdkRecord(8, sdk);
    expect(value.type == DeviceSettingType::VALUE && value.writable,
           "TYPE_VALUE maps to writable VALUE");
    sdk.sdkType = 3;
    const DeviceSetting boolean = deviceSettingFromSdkRecord(9, sdk);
    expect(boolean.type == DeviceSettingType::BOOL && boolean.writable,
           "TYPE_BOOL maps to writable BOOL");
    sdk.sdkType = 4;
    sdk.select = {"off", "on"};
    const DeviceSetting select = deviceSettingFromSdkRecord(10, sdk);
    expect(select.type == DeviceSettingType::SELECT && select.options.size() == 2,
           "TYPE_SELECT preserves options");
    sdk.sdkType = 6;
    const DeviceSetting bits = deviceSettingFromSdkRecord(11, sdk);
    expect(bits.type == DeviceSettingType::BITS && bits.writable,
           "TYPE_BITS maps to writable BITS");

    sdk.sdkType = 0;
    const DeviceSetting none = deviceSettingFromSdkRecord(12, sdk);
    expect(none.type == DeviceSettingType::UNKNOWN && !none.writable,
           "TYPE_NONE maps to read-only UNKNOWN");

    sdk.sdkType = 91;
    sdk.str = "future firmware text";
    const DeviceSetting unknown = deviceSettingFromSdkRecord(8, sdk);
    expect(unknown.type == DeviceSettingType::UNKNOWN,
           "future SDK type maps to UNKNOWN");
    expect(unknown.sdkType == 91, "future SDK type number is preserved");
    expect(unknown.stringValue == "future firmware text",
           "unknown SDK Str payload is preserved verbatim");
    expect(!unknown.stringValueIsCurrent,
           "unknown SDK Str is not guessed to be a current value");
    expect(!unknown.writable, "future SDK type is read-only");

    sdk.sdkType = 5;
    const DeviceSetting fixed = deviceSettingFromSdkRecord(9, sdk);
    expect(fixed.type == DeviceSettingType::FIX, "TYPE_FIX maps to FIX");
    expect(!fixed.writable, "TYPE_FIX is read-only");
}

void testReadHashExcludesFirmwareTextButIncludesValues() {
    DeviceSettingsTarget targetA;
    targetA.selected = true;
    targetA.address = "10.0.0.10";
    targetA.productId = 42;
    expect(hashDeviceSettings(DeviceSettingScope::TARGET, targetA, {}) ==
               "29e1e052c66e7fd821290f9a9e2b8378c9ae66409b3d2eafb07c9d860374b318",
           "baseline hash uses target identity and standard SHA-256");

    std::vector<DeviceSetting> first = {
        stringSetting(1, "host-a"),
        numericSetting(2, DeviceSettingType::VALUE, 3, 1, 5),
    };
    first[1].label = "localized label";
    first[1].stringValue = "localized description";

    std::vector<DeviceSetting> second = first;
    second[1].label = "another label";
    second[1].stringValue = "another localized description";
    expect(hashDeviceSettings(DeviceSettingScope::TARGET, targetA, first) ==
               hashDeviceSettings(DeviceSettingScope::TARGET, targetA, second),
           "non-string labels/text do not affect the baseline hash");

    second[0].stringValue = "host-b";
    expect(hashDeviceSettings(DeviceSettingScope::TARGET, targetA, first) !=
               hashDeviceSettings(DeviceSettingScope::TARGET, targetA, second),
           "TYPE_STRING string payload affects the baseline hash");

    second = first;
    second[1].value = 4;
    expect(hashDeviceSettings(DeviceSettingScope::TARGET, targetA, first) !=
               hashDeviceSettings(DeviceSettingScope::TARGET, targetA, second),
           "numeric value affects the baseline hash");

    DeviceSettingsTarget targetB = targetA;
    targetB.address = "10.0.0.11";
    expect(hashDeviceSettings(DeviceSettingScope::TARGET, targetA, first) !=
               hashDeviceSettings(DeviceSettingScope::TARGET, targetB, first),
           "different selected target addresses cannot reuse a baseline hash");
}

void testTargetSwitchRejectsIdenticalSettingsBaseline() {
    FakeBackend backend;
    backend.current = {numericSetting(1, DeviceSettingType::VALUE, 3, 0, 10)};
    DeviceSettingsTarget targetA{true, "Target A", "USB", "10.0.0.10", 42};
    DeviceSettingsTarget targetB{true, "Target B", "USB", "10.0.0.11", 42};
    DeviceSettingsAdapter adapterA(&backend, targetA);
    DeviceSettingsAdapter adapterB(&backend, targetB);
    const auto baselineA = adapterA.read(DeviceSettingScope::TARGET, false);
    const auto switched = adapterB.apply(
        DeviceSettingScope::TARGET, baselineA.baselineHash,
        {{1, std::nullopt, 4}});
    expect(!switched.ok && switched.errorCode == "stale_baseline",
           "target switch rejects an otherwise identical settings baseline");
    expect(backend.calls == std::vector<std::string>{"read", "read"},
           "target identity rejection occurs before any setter");
}

void testTransactionDispatchesStringAndNumericAndCommitsOnce() {
    FakeBackend backend;
    backend.current = {
        stringSetting(1, "old-host"),
        numericSetting(2, DeviceSettingType::VALUE, 3, 1, 5),
    };
    DeviceSettingsTarget target;
    target.selected = true;
    target.name = "Target A";
    DeviceSettingsAdapter adapter(&backend, target);

    const DeviceSettingsReadResult baseline =
        adapter.read(DeviceSettingScope::TARGET, false);
    const DeviceSettingsApplyResult result = adapter.apply(
        DeviceSettingScope::TARGET, baseline.baselineHash,
        {{1, std::string("new-host"), std::nullopt},
         {2, std::nullopt, 4}});

    expect(result.ok, "valid string and numeric transaction succeeds");
    expect(!result.rollbackAttempted, "successful transaction does not attempt rollback");
    expect(result.rollbackOk, "successful transaction reports rollback_ok=true as safe");
    expect(backend.calls == std::vector<std::string>{
               "read", "read", "setString:1", "setValue:2", "finalize:true", "read"},
           "transaction order is fresh read, validate, stage, one commit, readback");
    expect(backend.current[0].stringValue == "new-host",
           "string setter receives the explicit string payload");
    expect(backend.current[1].value == 4, "numeric setter receives the numeric value");
}

void testValidationHappensBeforeAnyWrite() {
    FakeBackend backend;
    auto select = numericSetting(3, DeviceSettingType::SELECT, 1, 0, 2);
    select.options = {"zero", "one", "two"};
    backend.current = {select};
    DeviceSettingsTarget target;
    target.selected = true;
    DeviceSettingsAdapter adapter(&backend, target);
    const auto baseline = adapter.read(DeviceSettingScope::SINK, false);

    const auto outOfRange = adapter.apply(
        DeviceSettingScope::SINK, baseline.baselineHash,
        {{3, std::nullopt, 7}});
    expect(!outOfRange.ok, "out-of-range value is rejected");
    expect(outOfRange.errorCode == "invalid_value", "range error is structured");
    expect(backend.calls == std::vector<std::string>{"read", "read"},
           "invalid value causes no setter or finale call");

    backend.calls.clear();
    const auto combined = adapter.apply(
        DeviceSettingScope::SINK, baseline.baselineHash,
        {{3, std::string("one"), 1}});
    expect(!combined.ok, "combined payload is rejected when mapping is unproven");
    expect(combined.errorCode == "combined_unsupported",
           "combined mapping limitation is structured");
    expect(backend.calls == std::vector<std::string>{"read"},
           "combined mapping rejection happens before any write");

    backend.calls.clear();
    select.options.clear();
    backend.current = {select};
    const auto emptyOptionsBaseline = adapter.read(DeviceSettingScope::SINK, false);
    const auto emptyOptions = adapter.apply(
        DeviceSettingScope::SINK, emptyOptionsBaseline.baselineHash,
        {{3, std::nullopt, 0}});
    expect(!emptyOptions.ok && emptyOptions.errorCode == "invalid_select",
           "SELECT without target-provided options fails closed");
    expect(backend.calls == std::vector<std::string>{"read", "read"},
           "empty SELECT options are rejected before any setter");
}

void testAllTypesAndValidationStayBeforeWrites() {
    FakeBackend backend;
    auto value = numericSetting(1, DeviceSettingType::VALUE, 3, 0, 10);
    auto boolean = numericSetting(2, DeviceSettingType::BOOL, 1, 0, 1);
    auto select = numericSetting(3, DeviceSettingType::SELECT, 1, 0, 2);
    select.options = {"zero", "one", "two"};
    auto bits = numericSetting(4, DeviceSettingType::BITS, 2, 0, 7);
    auto fixed = numericSetting(5, DeviceSettingType::FIX, 1, 0, 2);
    fixed.writable = false;
    auto unknown = numericSetting(6, DeviceSettingType::UNKNOWN, 1, 0, 2);
    unknown.writable = false;
    backend.current = {value, boolean, select, bits, fixed, unknown};
    DeviceSettingsTarget target;
    target.selected = true;
    target.address = "10.0.0.10";
    DeviceSettingsAdapter adapter(&backend, target);
    const auto baseline = adapter.read(DeviceSettingScope::TARGET, false);

    const auto valid = adapter.apply(
        DeviceSettingScope::TARGET, baseline.baselineHash,
        {{1, std::nullopt, 4}, {2, std::nullopt, 0}, {3, std::nullopt, 2},
         {4, std::nullopt, 7}});
    expect(valid.ok, "VALUE BOOL SELECT and BITS dispatch successfully");
    const auto current = adapter.read(DeviceSettingScope::TARGET, false);

    const std::vector<DeviceSettingChange> invalidChanges = {
        {2, std::nullopt, 2}, {3, std::nullopt, 3},
        {1, std::nullopt, 65536}, {4, std::nullopt, 8},
        {5, std::nullopt, 1}, {6, std::nullopt, 1},
    };
    for (const auto& invalid : invalidChanges) {
        backend.calls.clear();
        const auto rejected = adapter.apply(
            DeviceSettingScope::TARGET, current.baselineHash, {invalid});
        expect(!rejected.ok, "invalid type/range/select change is rejected");
        expect(backend.calls == std::vector<std::string>{"read"},
               "invalid change is rejected before any setter");
    }

    backend.calls.clear();
    const auto allBeforeWrite = adapter.apply(
        DeviceSettingScope::TARGET, current.baselineHash,
        {{1, std::nullopt, 4}, {2, std::nullopt, 9}});
    expect(!allBeforeWrite.ok && allBeforeWrite.errorCode == "invalid_value",
           "one invalid change rejects the complete batch");
    expect(backend.calls == std::vector<std::string>{"read"},
           "batch validation completes before the first setter");
}

void testStringBoundsAndSizeCap() {
    FakeBackend backend;
    auto setting = stringSetting(7, "old");
    setting.minimum = 2;
    setting.maximum = 4;
    setting.stringBoundsMeaningful = true;
    backend.current = {setting};
    DeviceSettingsTarget target;
    target.selected = true;
    target.address = "10.0.0.10";
    DeviceSettingsAdapter adapter(&backend, target);
    const auto baseline = adapter.read(DeviceSettingScope::TARGET, false);

    const auto tooShort = adapter.apply(
        DeviceSettingScope::TARGET, baseline.baselineHash,
        {{7, std::string("x"), std::nullopt}});
    expect(!tooShort.ok && tooShort.errorCode == "invalid_string",
           "TYPE_STRING enforces the target minimum byte length");
    expect(backend.calls == std::vector<std::string>{"read", "read"},
           "short string is rejected before writing");

    backend.calls.clear();
    const auto validUtf8 = adapter.apply(
        DeviceSettingScope::TARGET, baseline.baselineHash,
        {{7, std::string("éé"), std::nullopt}});
    expect(validUtf8.ok, "TYPE_STRING validates UTF-8 payload by byte length");

    const auto current = adapter.read(DeviceSettingScope::TARGET, false);

    backend.calls.clear();
    const std::string invalidUtf8("\xC3\x28", 2);
    const auto invalidUtf8Result = adapter.apply(
        DeviceSettingScope::TARGET, current.baselineHash,
        {{7, invalidUtf8, std::nullopt}});
    expect(!invalidUtf8Result.ok && invalidUtf8Result.errorCode == "invalid_string",
           "TYPE_STRING rejects malformed UTF-8 before writing");
    expect(backend.calls == std::vector<std::string>{"read"},
           "malformed UTF-8 is rejected before any setter");

    backend.calls.clear();
    const auto tooLong = adapter.apply(
        DeviceSettingScope::TARGET, current.baselineHash,
        {{7, std::string(DEVICE_SETTINGS_MAX_STRING_BYTES + 1, 'x'), std::nullopt}});
    expect(!tooLong.ok && tooLong.errorCode == "invalid_string",
           "unbounded or oversized string payloads are capped");
    expect(backend.calls == std::vector<std::string>{"read"},
           "oversized string is rejected before writing");

    DeviceSettingsReadRequest request;
    std::string parseError;
    const std::string oversizedRequest =
        "{\"scope\":\"target\",\"defaults\":false,\"padding\":\"" +
        std::string(DEVICE_SETTINGS_MAX_REQUEST_BYTES, 'x') + "\"}";
    expect(!parseDeviceSettingsReadRequest(oversizedRequest, request, parseError) &&
               parseError.find("64 KiB") != std::string::npos,
           "IPC request body is capped at 64 KiB");
}

void testRollbackOnReadbackFailure() {
    FakeBackend backend;
    backend.current = {numericSetting(4, DeviceSettingType::BITS, 2, 0, 7)};
    DeviceSettingsTarget target;
    target.selected = true;
    DeviceSettingsAdapter adapter(&backend, target);
    const auto baseline = adapter.read(DeviceSettingScope::TARGET, false);

    // The fake accepts the staged value but deliberately leaves the device at
    // the old value.  The adapter must detect that readback mismatch and then
    // restore the captured baseline in a second transaction.
    backend.suppressValueUpdateCount = 1;
    const auto result = adapter.apply(
        DeviceSettingScope::TARGET, baseline.baselineHash,
        {{4, std::nullopt, 5}});

    expect(!result.ok, "readback mismatch fails the transaction");
    expect(result.errorCode == "readback_mismatch",
           "readback mismatch has a structured error");
    expect(result.rollbackAttempted, "readback mismatch attempts rollback");
    expect(result.rollbackOk, "captured baseline rollback succeeds");
    expect(backend.current[0].value == 2, "rollback restores the baseline value");
    expect(backend.calls == std::vector<std::string>{
               "read", "read", "setValue:4", "finalize:true", "read",
               "finalize:false", "setValue:4", "finalize:true", "read"},
           "readback failure aborts, restores, commits once, then verifies");
}

void testStageFailureRollsBack() {
    FakeBackend backend;
    backend.current = {stringSetting(1, "old"),
                       numericSetting(2, DeviceSettingType::VALUE, 3, 0, 10)};
    backend.failSetIndex = 2;
    backend.failSetCount = 1;
    DeviceSettingsTarget target{true, "", "", "10.0.0.10"};
    DeviceSettingsAdapter adapter(&backend, target);
    const auto baseline = adapter.read(DeviceSettingScope::TARGET, false);
    const auto result = adapter.apply(
        DeviceSettingScope::TARGET, baseline.baselineHash,
        {{1, std::string("new"), std::nullopt}, {2, std::nullopt, 4}});
    expect(!result.ok && result.errorCode == "stage_failed",
           "stage failure reports a transaction error");
    expect(result.rollbackAttempted && result.rollbackOk,
           "stage failure restores and verifies the captured baseline");
}

void testFinalizeFailureRollsBack() {
    FakeBackend backend;
    backend.current = {numericSetting(2, DeviceSettingType::VALUE, 3, 0, 10)};
    backend.failFinalizeCommitCount = 1;
    DeviceSettingsTarget target{true, "", "", "10.0.0.10"};
    DeviceSettingsAdapter adapter(&backend, target);
    const auto baseline = adapter.read(DeviceSettingScope::TARGET, false);
    const auto result = adapter.apply(
        DeviceSettingScope::TARGET, baseline.baselineHash,
        {{2, std::nullopt, 4}});
    expect(!result.ok && result.errorCode == "finalize_failed",
           "primary finalize failure is reported");
    expect(result.rollbackAttempted && result.rollbackOk,
           "primary finalize failure restores and verifies the baseline");
}

void testReadbackReadFailureRollsBack() {
    FakeBackend backend;
    backend.current = {numericSetting(2, DeviceSettingType::VALUE, 3, 0, 10)};
    DeviceSettingsTarget target{true, "", "", "10.0.0.10"};
    DeviceSettingsAdapter adapter(&backend, target);
    const auto baseline = adapter.read(DeviceSettingScope::TARGET, false);
    backend.failReadAtCall = 3;
    const auto result = adapter.apply(
        DeviceSettingScope::TARGET, baseline.baselineHash,
        {{2, std::nullopt, 4}});
    expect(!result.ok && result.errorCode == "readback_failed",
           "readback read failure is reported");
    expect(result.rollbackAttempted && result.rollbackOk,
           "readback read failure restores and verifies the baseline");
}

void testRollbackFailureIsReportedSeparately() {
    FakeBackend backend;
    backend.current = {numericSetting(2, DeviceSettingType::VALUE, 3, 0, 10)};
    backend.setterError = "all setters fail";
    DeviceSettingsTarget target{true, "", "", "10.0.0.10"};
    DeviceSettingsAdapter adapter(&backend, target);
    const auto baseline = adapter.read(DeviceSettingScope::TARGET, false);
    const auto result = adapter.apply(
        DeviceSettingScope::TARGET, baseline.baselineHash,
        {{2, std::nullopt, 4}});
    expect(!result.ok && result.errorCode == "stage_failed",
           "primary setter failure remains the apply error");
    expect(result.rollbackAttempted && !result.rollbackOk,
           "rollback failure is separately reported as rollback_ok=false");
}

void testTooManySdkRecordsFailClosed() {
    std::vector<SdkDeviceSettingRecord> records(DEVICE_SETTINGS_MAX_INDEX + 2);
    std::vector<DeviceSetting> settings;
    std::string error;
    expect(!deviceSettingsFromSdkRecords(records, settings, error),
           "more than 65536 SDK settings fail the read");
    expect(!error.empty() && settings.empty(),
           "oversized SDK schema returns a structured read error");
}

void testNoSelectedTargetIsUnavailable() {
    DeviceSettingsAdapter adapter(nullptr, DeviceSettingsTarget{});
    const auto read = adapter.read(DeviceSettingScope::TARGET, false);
    expect(!read.ok, "read without selected target fails closed");
    expect(read.errorCode == "target_unavailable",
           "no-target read has structured unavailable code");
    const auto apply = adapter.apply(DeviceSettingScope::SINK, "hash", {});
    expect(!apply.ok, "apply without selected target fails closed");
    expect(apply.errorCode == "target_unavailable",
           "no-target apply has structured unavailable code");
}

}  // namespace

int main() {
    testSdkMappingPreservesStringPayloadAndFutureTypes();
    testReadHashExcludesFirmwareTextButIncludesValues();
    testTargetSwitchRejectsIdenticalSettingsBaseline();
    testTransactionDispatchesStringAndNumericAndCommitsOnce();
    testValidationHappensBeforeAnyWrite();
    testAllTypesAndValidationStayBeforeWrites();
    testStringBoundsAndSizeCap();
    testRollbackOnReadbackFailure();
    testStageFailureRollsBack();
    testFinalizeFailureRollsBack();
    testReadbackReadFailureRollsBack();
    testRollbackFailureIsReportedSeparately();
    testTooManySdkRecordsFailClosed();
    testNoSelectedTargetIsUnavailable();

    if (failures != 0) {
        std::cerr << failures << " test assertion(s) failed\n";
        return EXIT_FAILURE;
    }
    std::cout << "Device settings tests passed\n";
    return EXIT_SUCCESS;
}
