#include "DirettaStatus.h"

#include <cstdint>
#include <string_view>
#include <utility>
#include <vector>

namespace {

class JsonWriter {
public:
    void beginObject() {
        valuePrefix();
        m_json.push_back('{');
        m_first.push_back(true);
    }

    void endObject() {
        m_json.push_back('}');
        m_first.pop_back();
    }

    void beginArray() {
        valuePrefix();
        m_json.push_back('[');
        m_first.push_back(true);
    }

    void endArray() {
        m_json.push_back(']');
        m_first.pop_back();
    }

    void key(std::string_view value) {
        comma();
        quoted(value);
        m_json.push_back(':');
        m_afterKey = true;
    }

    void stringValue(std::string_view value) {
        valuePrefix();
        quoted(value);
    }

    void arrayString(std::string_view value) {
        valuePrefix();
        quoted(value);
    }

    void boolValue(bool value) {
        valuePrefix();
        m_json += value ? "true" : "false";
    }

    void unsignedValue(std::uint64_t value) {
        valuePrefix();
        m_json += std::to_string(value);
    }

    void signedValue(int value) {
        valuePrefix();
        m_json += std::to_string(value);
    }

    std::string finish() && { return std::move(m_json); }

private:
    void comma() {
        if (m_first.empty()) return;
        if (m_first.back()) {
            m_first.back() = false;
        } else {
            m_json.push_back(',');
        }
    }

    void valuePrefix() {
        if (m_afterKey) {
            m_afterKey = false;
            return;
        }
        comma();
    }

    void quoted(std::string_view value) {
        m_json.push_back('"');
        m_json += jsonEscape(std::string(value));
        m_json.push_back('"');
    }

    std::string m_json;
    std::vector<bool> m_first;
    bool m_afterKey = false;
};

struct SchemaEntry {
    const char* key;
    const char* type;
    const char* units;
    bool hasRange;
    int min;
    int max;
    bool restartRequired;
    const char* description;
    std::vector<const char*> values;
    const char* alias;
};

const std::vector<SchemaEntry>& schemaEntries() {
    static const std::vector<SchemaEntry> entries = {
        {"THREAD_MODE", "integer", "bitmask", true, 0, 65535, true,
         "SDK Sync thread mode bitmask", {}, nullptr},
        {"CYCLE_TIME", "integer_or_auto", "microseconds", true, 333, 100000, true,
         "Target cycle time; omission or auto keeps daemon format policy", {"auto"}, nullptr},
        {"CYCLE_MIN_TIME", "integer", "microseconds", true, 0, 100000, true,
         "Minimum cycle time used by random transfer mode", {}, nullptr},
        {"MTU", "integer_or_auto", "bytes", true, 0, 65535, true,
         "Sink MTU; zero selects measurement/fallback", {"auto"}, nullptr},
        {"TRANSFER_MODE", "enum", "mode", false, 0, 0, true,
         "Canonical SDK-native transfer profile", {"auto", "fix", "var", "varmax", "fixauto", "varauto", "random"}, "FLEX_CYCLE"},
        {"PCM_OUTPUT_MODE", "enum", "mode", false, 0, 0, true,
         "PCM sink bit-depth selection and conversion policy", {"auto", "force16", "force24", "force32", "prefer32"}, nullptr},
        {"TARGET_PROFILE_LIMIT", "integer", "microseconds", true, 0, 1000000, true,
         "Target ProfileMaker minimum cycle limit", {}, "TARGET_PROFILE_LIMIT_TIME"},
        {"INFO_CYCLE", "integer", "microseconds", true, 1000, 10000000, true,
         "SDK information packet cycle", {}, nullptr},
        {"MS_MODE_REQUEST", "enum", "mode", false, 0, 0, true,
         "SDK multi-stream request; effective value is read-only", {"auto", "none", "ms1", "ms2", "ms3"}, nullptr},
        {"TRANSFER_FRAGMENTS", "integer", "count", true, 1, 64, true,
         "Maximum simultaneous transfer fragments", {}, nullptr},
        {"CPU_AUDIO", "integer", "online CPU index or -1", false, 0, 0, true,
         "SDK main/occupied CPU; -1 leaves it unpinned", {"-1"}, nullptr},
        {"CPU_OTHER", "integer", "online CPU index or -1", false, 0, 0, true,
         "SDK secondary CPU; -1 leaves it unpinned", {"-1"}, nullptr},
        {"CPU_OTHER_RANGE", "integer", "CPU count", false, 0, 0, true,
         "SDK secondary CPU random range", {}, nullptr},
        {"RENDERER_NAME", "string", "name", false, 0, 0, true,
         "Renderer identity passed to SDK Sync::open", {}, nullptr},
    };
    return entries;
}

void writeSchemaEntry(JsonWriter& writer, const SchemaEntry& entry) {
    writer.key(entry.key);
    writer.beginObject();
    writer.key("type");
    writer.stringValue(entry.type);
    writer.key("units");
    writer.stringValue(entry.units);
    if (entry.hasRange) {
        writer.key("range");
        writer.beginObject();
        writer.key("min");
        writer.signedValue(entry.min);
        writer.key("max");
        writer.signedValue(entry.max);
        writer.endObject();
    }
    if (std::string_view(entry.key) == "MTU") {
        writer.key("constraint");
        writer.stringValue("0 or [576,65535]");
    } else if (std::string_view(entry.key) == "CYCLE_MIN_TIME") {
        writer.key("constraint");
        writer.stringValue("random mode: 0 or no greater than CYCLE_TIME");
    } else if (std::string_view(entry.key) == "CPU_AUDIO" ||
               std::string_view(entry.key) == "CPU_OTHER") {
        writer.key("constraint");
        writer.stringValue("-1 or an online CPU index");
    } else if (std::string_view(entry.key) == "CPU_OTHER_RANGE") {
        writer.key("constraint");
        writer.stringValue("0..online CPU count");
    }
    if (!entry.values.empty()) {
        writer.key("values");
        writer.beginArray();
        for (const char* value : entry.values) writer.arrayString(value);
        writer.endArray();
    }
    if (entry.alias != nullptr) {
        writer.key("aliases");
        writer.beginArray();
        writer.arrayString(entry.alias);
        writer.endArray();
    }
    writer.key("restartRequired");
    writer.boolValue(entry.restartRequired);
    writer.key("description");
    writer.stringValue(entry.description);
    writer.endObject();
}

}  // namespace

const char* parameterStateName(ParameterState state) {
    switch (state) {
        case ParameterState::EFFECTIVE: return "effective";
        case ParameterState::PENDING_RESTART: return "pending_restart";
        case ParameterState::ADJUSTED: return "adjusted";
        case ParameterState::UNSUPPORTED: return "unsupported";
        case ParameterState::UNAVAILABLE: return "unavailable";
        case ParameterState::ERROR: return "error";
    }
    return "error";
}

ParameterStatus makeParameterStatus(std::string requested,
                                    std::string effective,
                                    std::string source,
                                    ParameterState state,
                                    std::string reason) {
    ParameterStatus status;
    status.requested = std::move(requested);
    status.effective = std::move(effective);
    status.source = std::move(source);
    status.state = state;
    status.reason = std::move(reason);
    return status;
}

DirettaStatusSnapshot DirettaStatusStore::snapshot() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_snapshot;
}

void DirettaStatusStore::replace(const DirettaStatusSnapshot& snapshot) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_snapshot = snapshot;
}

void DirettaStatusStore::setParameter(const std::string& key,
                                      const ParameterStatus& status) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_snapshot.parameters[key] = status;
}

void DirettaStatusStore::setRuntime(const DirettaRuntimeStatus& runtime) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_snapshot.runtime = runtime;
}

namespace {

std::string sourceFor(const DirettaConfig& config, const std::string& key) {
    const auto it = config.valueSources.find(key);
    return it == config.valueSources.end()
        ? configValueSourceName(ConfigValueSource::DAEMON_DEFAULT)
        : configValueSourceName(it->second);
}

ParameterStatus unavailable(const DirettaConfig& config,
                            const std::string& key,
                            const std::string& requested) {
    return makeParameterStatus(requested, "unavailable", sourceFor(config, key),
                               ParameterState::UNAVAILABLE, "not connected");
}

}  // namespace

DirettaStatusSnapshot makeStartupStatus(const DirettaConfig& config) {
    DirettaStatusSnapshot snapshot;

    snapshot.parameters["THREAD_MODE"] = unavailable(
        config, "THREAD_MODE", std::to_string(config.threadMode));
    snapshot.parameters["CYCLE_TIME"] = unavailable(
        config, "CYCLE_TIME",
        config.cycleTimeAuto ? "auto" : std::to_string(config.cycleTimeUs));
    snapshot.parameters["CYCLE_MIN_TIME"] = unavailable(
        config, "CYCLE_MIN_TIME", std::to_string(config.cycleMinTimeUs));
    snapshot.parameters["MTU"] = unavailable(
        config, "MTU", config.mtu == 0 ? "auto" : std::to_string(config.mtu));
    snapshot.parameters["TRANSFER_MODE"] = unavailable(
        config, "TRANSFER_MODE", transferModeName(config.transferMode));
    snapshot.parameters["TRANSFER_FRAGMENTS"] = unavailable(
        config, "TRANSFER_FRAGMENTS", std::to_string(config.transferFragmentCount));
    snapshot.parameters["PCM_OUTPUT_MODE"] = unavailable(
        config, "PCM_OUTPUT_MODE", pcmOutputModeName(config.pcmOutputMode));
    snapshot.parameters["TARGET_PROFILE_LIMIT"] = unavailable(
        config, "TARGET_PROFILE_LIMIT",
        std::to_string(config.targetProfileLimitTimeUs));
    snapshot.parameters["INFO_CYCLE"] = unavailable(
        config, "INFO_CYCLE", std::to_string(config.infoCycleUs));
    snapshot.parameters["MS_MODE_REQUEST"] = unavailable(
        config, "MS_MODE_REQUEST", msModeRequestName(config.msModeRequest));
    snapshot.parameters["CPU_AUDIO"] = unavailable(
        config, "CPU_AUDIO", std::to_string(config.cpuAudio));
    snapshot.parameters["CPU_OTHER"] = unavailable(
        config, "CPU_OTHER", std::to_string(config.cpuOther));
    snapshot.parameters["CPU_OTHER_RANGE"] = unavailable(
        config, "CPU_OTHER_RANGE", std::to_string(config.cpuOtherRange));
    snapshot.parameters["RENDERER_NAME"] = unavailable(
        config, "RENDERER_NAME", config.rendererName);
    snapshot.parameters["MS_MODE_EFFECTIVE"] = makeParameterStatus(
        "read_only", "unavailable", configValueSourceName(ConfigValueSource::SDK_TARGET),
        ParameterState::UNAVAILABLE, "not connected");

    snapshot.runtime.transferMode = "unavailable";
    snapshot.runtime.msModeEffective = "unavailable";
    return snapshot;
}

std::string buildConfigSchemaJson() {
    JsonWriter writer;
    writer.beginObject();
    writer.key("schemaVersion");
    writer.signedValue(1);
    writer.key("daemonVersion");
    writer.stringValue(DIRETTA_DAEMON_VERSION);
    writer.key("sdk");
    writer.beginObject();
    writer.key("package");
    writer.stringValue(DIRETTA_SDK_PACKAGE_VERSION);
    writer.key("release");
    writer.signedValue(DIRETTA_SDK_RELEASE_NO);
    writer.endObject();
    writer.key("parameters");
    writer.beginObject();
    for (const SchemaEntry& entry : schemaEntries()) {
        writeSchemaEntry(writer, entry);
    }
    writer.endObject();
    writer.endObject();
    return std::move(writer).finish();
}

std::string buildConfigStatusJson(const DirettaStatusSnapshot& snapshot) {
    JsonWriter writer;
    writer.beginObject();
    writer.key("schemaVersion");
    writer.signedValue(snapshot.schemaVersion);
    writer.key("daemonVersion");
    writer.stringValue(snapshot.daemonVersion);
    writer.key("sdk");
    writer.beginObject();
    writer.key("package");
    writer.stringValue(snapshot.sdkPackage);
    writer.key("release");
    writer.signedValue(snapshot.sdkRelease);
    writer.endObject();
    writer.key("parameters");
    writer.beginObject();
    for (const auto& [key, parameter] : snapshot.parameters) {
        writer.key(key);
        writer.beginObject();
        writer.key("requested");
        writer.stringValue(parameter.requested);
        writer.key("effective");
        writer.stringValue(parameter.effective);
        writer.key("source");
        writer.stringValue(parameter.source);
        writer.key("state");
        writer.stringValue(parameterStateName(parameter.state));
        writer.key("reason");
        writer.stringValue(parameter.reason);
        writer.endObject();
    }
    writer.endObject();
    writer.key("runtime");
    writer.beginObject();
    writer.key("online");
    writer.boolValue(snapshot.runtime.online);
    writer.key("cycleTimeUs");
    writer.unsignedValue(snapshot.runtime.cycleTimeUs);
    writer.key("cycleMinTimeUs");
    writer.unsignedValue(snapshot.runtime.cycleMinTimeUs);
    writer.key("cycleSizeBytes");
    writer.unsignedValue(snapshot.runtime.cycleSizeBytes);
    writer.key("cyclePackets");
    writer.unsignedValue(snapshot.runtime.cyclePackets);
    writer.key("frameMaxBytes");
    writer.unsignedValue(snapshot.runtime.frameMaxBytes);
    writer.key("frameNoneBaseMinBytes");
    writer.unsignedValue(snapshot.runtime.frameNoneBaseMinBytes);
    writer.key("transferMode");
    writer.stringValue(snapshot.runtime.transferMode);
    writer.key("nicModeEffective");
    writer.stringValue(snapshot.runtime.nicModeEffective);
    writer.key("dpdkSent");
    writer.unsignedValue(snapshot.runtime.dpdkSent);
    writer.key("dpdkDdsSent");
    writer.unsignedValue(snapshot.runtime.dpdkDdsSent);
    writer.key("dpdkReceived");
    writer.unsignedValue(snapshot.runtime.dpdkReceived);
    writer.key("dpdkDropped");
    writer.unsignedValue(snapshot.runtime.dpdkDropped);
    writer.key("msModeEffective");
    writer.stringValue(snapshot.runtime.msModeEffective);
    writer.key("latencyUs");
    writer.unsignedValue(snapshot.runtime.latencyUs);
    writer.endObject();
    writer.endObject();
    return std::move(writer).finish();
}
