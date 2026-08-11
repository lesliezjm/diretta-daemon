#ifndef DIRETTA_DEVICE_SETTINGS_H
#define DIRETTA_DEVICE_SETTINGS_H

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

enum class DeviceSettingScope {
    TARGET,
    SINK,
};

enum class DeviceSettingType {
    STRING,
    VALUE,
    BOOL,
    SELECT,
    FIX,
    BITS,
    UNKNOWN,
};

const char* deviceSettingScopeName(DeviceSettingScope scope);
const char* deviceSettingTypeName(DeviceSettingType type);

/**
 * SDK-neutral copy of DIRETTA::Find::TargetSettingInfo.
 *
 * SDK149.8 exposes only Type, Label, Str, Select, Val, Min, Max and Def.
 * The adapter keeps Str in stringValue for every type.  For TYPE_STRING it is
 * the only returned current string payload and stringValueIsCurrent is true.
 * For every other current or future type it is opaque SDK text (the SDK
 * header describes it as a description); it is never guessed to be a value.
 */
struct SdkDeviceSettingRecord {
    int sdkType = 0;
    std::string label;
    std::string str;
    std::vector<std::string> select;
    int value = 0;
    int minimum = 0;
    int maximum = 0;
    int defaultValue = 0;
};

struct DeviceSetting {
    std::uint16_t index = 0;
    DeviceSettingType type = DeviceSettingType::UNKNOWN;
    int sdkType = 0;
    std::string label;
    // Exact SDK TargetSettingInfo::Str payload.  This is intentionally not
    // named description because Str is overloaded by TYPE_STRING.
    std::string stringValue;
    bool stringValueIsCurrent = false;
    std::vector<std::string> options;
    int value = 0;
    int minimum = 0;
    int maximum = 0;
    int defaultValue = 0;
    bool writable = false;
    // SDK149.8 headers do not document which type requires the combined
    // string+uint16_t setter.  Production mapping leaves this false.  A
    // future adapter may set it only after proving that mapping explicitly.
    bool combinedWritable = false;
};

DeviceSetting deviceSettingFromSdkRecord(std::uint16_t index,
                                         const SdkDeviceSettingRecord& record);

class DeviceSettingsBackend {
public:
    virtual ~DeviceSettingsBackend() = default;

    virtual std::vector<DeviceSetting> read(DeviceSettingScope scope, bool defaults) = 0;
    virtual bool setString(DeviceSettingScope scope, std::uint16_t index,
                           const std::string& value) = 0;
    virtual bool setValue(DeviceSettingScope scope, std::uint16_t index,
                          std::uint16_t value) = 0;
    virtual bool setCombined(DeviceSettingScope scope, std::uint16_t index,
                             const std::string& value, std::uint16_t number) = 0;
    virtual bool finalize(DeviceSettingScope scope, bool commit) = 0;

    // Empty means the last read succeeded.  This keeps the plan's vector
    // read API while allowing production SDK failures to become structured
    // IPC errors instead of being mistaken for an empty capability list.
    virtual std::string lastError() const { return {}; }
};

struct DeviceSettingsTarget {
    bool selected = false;
    std::string name;
    std::string output;
    std::string address;
};

struct DeviceSettingsReadResult {
    bool ok = false;
    DeviceSettingScope scope = DeviceSettingScope::TARGET;
    DeviceSettingsTarget target;
    std::string baselineHash;
    std::vector<DeviceSetting> settings;
    std::string errorCode;
    std::string error;
};

struct DeviceSettingChange {
    std::uint16_t index = 0;
    std::optional<std::string> stringValue;
    std::optional<int> value;
};

struct DeviceSettingsApplyResult {
    bool ok = false;
    DeviceSettingScope scope = DeviceSettingScope::TARGET;
    DeviceSettingsTarget target;
    std::string baselineHash;
    std::vector<DeviceSetting> settings;
    std::string errorCode;
    std::string error;
    bool rollbackAttempted = false;
    bool rollbackOk = false;
};

std::string hashDeviceSettings(DeviceSettingScope scope,
                               const std::vector<DeviceSetting>& settings);

class DeviceSettingsAdapter {
public:
    DeviceSettingsAdapter(DeviceSettingsBackend* backend, DeviceSettingsTarget target);

    DeviceSettingsReadResult read(DeviceSettingScope scope, bool defaults);
    DeviceSettingsApplyResult apply(DeviceSettingScope scope,
                                    const std::string& baselineHash,
                                    const std::vector<DeviceSettingChange>& changes);

private:
    DeviceSettingsBackend* m_backend;
    DeviceSettingsTarget m_target;
};

struct DeviceSettingsReadRequest {
    DeviceSettingScope scope = DeviceSettingScope::TARGET;
    bool defaults = false;
};

struct DeviceSettingsApplyRequest {
    DeviceSettingScope scope = DeviceSettingScope::TARGET;
    std::string baselineHash;
    std::vector<DeviceSettingChange> changes;
};

bool parseDeviceSettingsReadRequest(const std::string& json,
                                    DeviceSettingsReadRequest& request,
                                    std::string& error);
bool parseDeviceSettingsApplyRequest(const std::string& json,
                                     DeviceSettingsApplyRequest& request,
                                     std::string& error);

std::string buildDeviceSettingsReadJson(const DeviceSettingsReadResult& result);
std::string buildDeviceSettingsApplyJson(const DeviceSettingsApplyResult& result);

#endif  // DIRETTA_DEVICE_SETTINGS_H
