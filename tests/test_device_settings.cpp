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
    std::string setterError;
    std::string finalizeError;
    int failSetIndex = -1;
    int failSetCount = 0;
    int suppressValueUpdateCount = 0;
    bool finalizeResult = true;

    std::vector<DeviceSetting> read(DeviceSettingScope, bool) override {
        calls.emplace_back("read");
        return current;
    }

    std::string lastError() const override { return readError; }

    bool setString(DeviceSettingScope, uint16_t index, const std::string& value) override {
        calls.emplace_back("setString:" + std::to_string(index));
        if (!setterError.empty() || (failSetIndex == index && failSetCount-- > 0)) return false;
        for (auto& setting : current) {
            if (setting.index == index) setting.stringValue = value;
        }
        return true;
    }

    bool setValue(DeviceSettingScope, uint16_t index, uint16_t value) override {
        calls.emplace_back("setValue:" + std::to_string(index));
        if (!setterError.empty() || (failSetIndex == index && failSetCount-- > 0)) return false;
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
        return finalizeError.empty() && finalizeResult;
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
    expect(hashDeviceSettings(DeviceSettingScope::TARGET, {}) ==
               "e870d255b9d89fd794250bcdf33afbb60f8fb7eb742d67d02e078fe8e3a82f4a",
           "baseline hash uses the standard SHA-256 digest");

    std::vector<DeviceSetting> first = {
        stringSetting(1, "host-a"),
        numericSetting(2, DeviceSettingType::VALUE, 3, 1, 5),
    };
    first[1].label = "localized label";
    first[1].stringValue = "localized description";

    std::vector<DeviceSetting> second = first;
    second[1].label = "another label";
    second[1].stringValue = "another localized description";
    expect(hashDeviceSettings(DeviceSettingScope::TARGET, first) ==
               hashDeviceSettings(DeviceSettingScope::TARGET, second),
           "non-string labels/text do not affect the baseline hash");

    second[0].stringValue = "host-b";
    expect(hashDeviceSettings(DeviceSettingScope::TARGET, first) !=
               hashDeviceSettings(DeviceSettingScope::TARGET, second),
           "TYPE_STRING string payload affects the baseline hash");

    second = first;
    second[1].value = 4;
    expect(hashDeviceSettings(DeviceSettingScope::TARGET, first) !=
               hashDeviceSettings(DeviceSettingScope::TARGET, second),
           "numeric value affects the baseline hash");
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
    expect(result.rollbackOk, "successful transaction has rollback_ok=true");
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
    backend.finalizeResult = true;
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
    testTransactionDispatchesStringAndNumericAndCommitsOnce();
    testValidationHappensBeforeAnyWrite();
    testRollbackOnReadbackFailure();
    testNoSelectedTargetIsUnavailable();

    if (failures != 0) {
        std::cerr << failures << " test assertion(s) failed\n";
        return EXIT_FAILURE;
    }
    std::cout << "Device settings tests passed\n";
    return EXIT_SUCCESS;
}
