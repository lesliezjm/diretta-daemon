#include "DirettaDeviceSettings.h"
#include "MemoryPlaybackOptions.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstring>
#include <limits>
#include <map>
#include <sstream>
#include <string_view>
#include <utility>

namespace {

constexpr int SDK_TYPE_NONE = 0;
constexpr int SDK_TYPE_STRING = 1;
constexpr int SDK_TYPE_VALUE = 2;
constexpr int SDK_TYPE_BOOL = 3;
constexpr int SDK_TYPE_SELECT = 4;
constexpr int SDK_TYPE_FIX = 5;
constexpr int SDK_TYPE_BITS = 6;

DeviceSettingType deviceSettingTypeFromSdk(int sdkType) {
    switch (sdkType) {
        case SDK_TYPE_STRING: return DeviceSettingType::STRING;
        case SDK_TYPE_VALUE: return DeviceSettingType::VALUE;
        case SDK_TYPE_BOOL: return DeviceSettingType::BOOL;
        case SDK_TYPE_SELECT: return DeviceSettingType::SELECT;
        case SDK_TYPE_FIX: return DeviceSettingType::FIX;
        case SDK_TYPE_BITS: return DeviceSettingType::BITS;
        case SDK_TYPE_NONE:
        default: return DeviceSettingType::UNKNOWN;
    }
}

bool isNumericType(DeviceSettingType type) {
    return type == DeviceSettingType::VALUE ||
           type == DeviceSettingType::BOOL ||
           type == DeviceSettingType::SELECT ||
           type == DeviceSettingType::BITS;
}

bool numericSetterCanRepresent(const SdkDeviceSettingRecord& record) {
    return record.minimum >= 0 && record.maximum >= record.minimum &&
           record.maximum <= std::numeric_limits<std::uint16_t>::max();
}

bool stringBoundsAreMeaningful(const SdkDeviceSettingRecord& record) {
    return record.minimum >= 0 && record.maximum >= record.minimum &&
           record.maximum > 0;
}

bool isValidUtf8(std::string_view value) {
    for (std::size_t i = 0; i < value.size();) {
        const auto first = static_cast<unsigned char>(value[i]);
        if (first <= 0x7f) {
            ++i;
            continue;
        }
        std::size_t width = 0;
        unsigned char secondMinimum = 0x80;
        unsigned char secondMaximum = 0xbf;
        if (first >= 0xc2 && first <= 0xdf) {
            width = 2;
        } else if (first == 0xe0) {
            width = 3;
            secondMinimum = 0xa0;
        } else if (first >= 0xe1 && first <= 0xec) {
            width = 3;
        } else if (first == 0xed) {
            width = 3;
            secondMaximum = 0x9f;
        } else if (first >= 0xee && first <= 0xef) {
            width = 3;
        } else if (first == 0xf0) {
            width = 4;
            secondMinimum = 0x90;
        } else if (first >= 0xf1 && first <= 0xf3) {
            width = 4;
        } else if (first == 0xf4) {
            width = 4;
            secondMaximum = 0x8f;
        } else {
            return false;
        }
        if (i + width > value.size()) return false;
        const auto second = static_cast<unsigned char>(value[i + 1]);
        if (second < secondMinimum || second > secondMaximum) return false;
        for (std::size_t offset = 2; offset < width; ++offset) {
            const auto continuation = static_cast<unsigned char>(value[i + offset]);
            if (continuation < 0x80 || continuation > 0xbf) return false;
        }
        i += width;
    }
    return true;
}

void appendLengthPrefixed(std::string& output, std::string_view value) {
    output += std::to_string(value.size());
    output.push_back(':');
    output.append(value.data(), value.size());
    output.push_back('|');
}

void appendInteger(std::string& output, std::int64_t value) {
    output += std::to_string(value);
    output.push_back('|');
}

// Compact SHA-256 implementation used to avoid adding a crypto link
// dependency to the daemon.  The output is the standard lowercase 64-hex
// digest used by the system-agent and fixture tooling.
class Sha256 {
public:
    Sha256() { reset(); }

    void update(const std::uint8_t* data, std::size_t length) {
        for (std::size_t i = 0; i < length; ++i) {
            m_buffer[m_length % 64] = data[i];
            ++m_length;
            if (m_length % 64 == 0) transform(m_buffer.data());
        }
    }

    std::string finish() {
        const std::uint64_t bitLength = m_length * 8;
        const std::size_t offset = m_length % 64;
        m_buffer[offset] = 0x80;
        for (std::size_t i = offset + 1; i < 64; ++i) m_buffer[i] = 0;
        if (offset >= 56) {
            transform(m_buffer.data());
            m_buffer.fill(0);
        }
        for (int i = 0; i < 8; ++i) {
            m_buffer[63 - i] = static_cast<std::uint8_t>(bitLength >> (i * 8));
        }
        transform(m_buffer.data());

        static constexpr char hex[] = "0123456789abcdef";
        std::string output;
        output.reserve(64);
        for (std::uint32_t word : m_state) {
            for (int shift = 28; shift >= 0; shift -= 4) {
                output.push_back(hex[(word >> shift) & 0x0f]);
            }
        }
        return output;
    }

private:
    static constexpr std::array<std::uint32_t, 64> k = {
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5,
        0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
        0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
        0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
        0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc,
        0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
        0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7,
        0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
        0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
        0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
        0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3,
        0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
        0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5,
        0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
        0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
        0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
    };

    static std::uint32_t rotr(std::uint32_t value, int amount) {
        return (value >> amount) | (value << (32 - amount));
    }

    void reset() {
        m_state = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                   0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
        m_buffer.fill(0);
        m_length = 0;
    }

    void transform(const std::uint8_t* block) {
        std::array<std::uint32_t, 64> words{};
        for (int i = 0; i < 16; ++i) {
            words[i] = (static_cast<std::uint32_t>(block[i * 4]) << 24) |
                       (static_cast<std::uint32_t>(block[i * 4 + 1]) << 16) |
                       (static_cast<std::uint32_t>(block[i * 4 + 2]) << 8) |
                       static_cast<std::uint32_t>(block[i * 4 + 3]);
        }
        for (int i = 16; i < 64; ++i) {
            const std::uint32_t s0 = rotr(words[i - 15], 7) ^
                                     rotr(words[i - 15], 18) ^ (words[i - 15] >> 3);
            const std::uint32_t s1 = rotr(words[i - 2], 17) ^
                                     rotr(words[i - 2], 19) ^ (words[i - 2] >> 10);
            words[i] = words[i - 16] + s0 + words[i - 7] + s1;
        }

        std::uint32_t a = m_state[0];
        std::uint32_t b = m_state[1];
        std::uint32_t c = m_state[2];
        std::uint32_t d = m_state[3];
        std::uint32_t e = m_state[4];
        std::uint32_t f = m_state[5];
        std::uint32_t g = m_state[6];
        std::uint32_t h = m_state[7];
        for (int i = 0; i < 64; ++i) {
            const std::uint32_t s1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
            const std::uint32_t choice = (e & f) ^ ((~e) & g);
            const std::uint32_t temp1 = h + s1 + choice + k[i] + words[i];
            const std::uint32_t s0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
            const std::uint32_t majority = (a & b) ^ (a & c) ^ (b & c);
            const std::uint32_t temp2 = s0 + majority;
            h = g;
            g = f;
            f = e;
            e = d + temp1;
            d = c;
            c = b;
            b = a;
            a = temp1 + temp2;
        }
        m_state[0] += a;
        m_state[1] += b;
        m_state[2] += c;
        m_state[3] += d;
        m_state[4] += e;
        m_state[5] += f;
        m_state[6] += g;
        m_state[7] += h;
    }

    std::array<std::uint32_t, 8> m_state{};
    std::array<std::uint8_t, 64> m_buffer{};
    std::uint64_t m_length = 0;
};

std::string sha256(std::string_view value) {
    Sha256 digest;
    digest.update(reinterpret_cast<const std::uint8_t*>(value.data()), value.size());
    return digest.finish();
}

DeviceSettingsReadResult errorRead(DeviceSettingScope scope,
                                    const DeviceSettingsTarget& target,
                                    std::string code, std::string message) {
    DeviceSettingsReadResult result;
    result.scope = scope;
    result.target = target;
    result.errorCode = std::move(code);
    result.error = std::move(message);
    return result;
}

DeviceSettingsApplyResult errorApply(DeviceSettingScope scope,
                                     const DeviceSettingsTarget& target,
                                     std::string code, std::string message) {
    DeviceSettingsApplyResult result;
    result.scope = scope;
    result.target = target;
    result.errorCode = std::move(code);
    result.error = std::move(message);
    return result;
}

const DeviceSetting* findSetting(const std::vector<DeviceSetting>& settings,
                                 std::uint16_t index) {
    for (const auto& setting : settings) {
        if (setting.index == index) return &setting;
    }
    return nullptr;
}

bool sameSettingValue(const DeviceSetting& left, const DeviceSetting& right) {
    if (left.index != right.index || left.sdkType != right.sdkType ||
        left.type != right.type || left.value != right.value ||
        left.minimum != right.minimum || left.maximum != right.maximum ||
        left.defaultValue != right.defaultValue ||
        left.options != right.options ||
        left.stringValueIsCurrent != right.stringValueIsCurrent ||
        left.stringBoundsMeaningful != right.stringBoundsMeaningful) {
        return false;
    }
    if (left.stringValueIsCurrent && left.stringValue != right.stringValue) return false;
    return true;
}

bool sameSettings(const std::vector<DeviceSetting>& left,
                  const std::vector<DeviceSetting>& right) {
    if (left.size() != right.size()) return false;
    for (const auto& setting : left) {
        const DeviceSetting* other = findSetting(right, setting.index);
        if (other == nullptr || !sameSettingValue(setting, *other)) return false;
    }
    return true;
}

bool validateNumericChange(const DeviceSetting& setting, int value,
                           std::string& code, std::string& message) {
    if (!isNumericType(setting.type) || !setting.writable) {
        code = "unsupported_setting";
        message = "setting " + std::to_string(setting.index) + " is read-only";
        return false;
    }
    if (setting.type == DeviceSettingType::SELECT && setting.options.empty()) {
        code = "invalid_select";
        message = "select setting " + std::to_string(setting.index) +
                  " has no target-provided options";
        return false;
    }
    if (value < setting.minimum || value > setting.maximum ||
        value < 0 || value > std::numeric_limits<std::uint16_t>::max()) {
        code = "invalid_value";
        message = "setting " + std::to_string(setting.index) +
                  " value is outside the target-provided range";
        return false;
    }
    if (setting.type == DeviceSettingType::BOOL && value != 0 && value != 1) {
        code = "invalid_value";
        message = "boolean setting " + std::to_string(setting.index) +
                  " must be 0 or 1";
        return false;
    }
    if (setting.type == DeviceSettingType::SELECT && !setting.options.empty() &&
        value >= static_cast<int>(setting.options.size())) {
        code = "invalid_select";
        message = "select setting " + std::to_string(setting.index) +
                  " does not contain that option index";
        return false;
    }
    return true;
}

bool validateStringChange(const DeviceSetting& setting, const std::string& value,
                          std::string& code, std::string& message) {
    if (!setting.writable || setting.type != DeviceSettingType::STRING ||
        !setting.stringValueIsCurrent) {
        code = "unsupported_setting";
        message = "setting " + std::to_string(setting.index) +
                  " does not expose a writable string payload";
        return false;
    }
    if (!isValidUtf8(value)) {
        code = "invalid_string";
        message = "string setting " + std::to_string(setting.index) +
                  " is not valid UTF-8";
        return false;
    }
    // SDK149.8 does not specify another unit for TYPE_STRING bounds. Treat
    // the payload as UTF-8 and validate its byte length; all unbounded values
    // still receive the local cap so a malformed client cannot allocate an
    // unbounded setting payload.
    const std::size_t byteLength = value.size();
    if (byteLength > DEVICE_SETTINGS_MAX_STRING_BYTES ||
        (setting.stringBoundsMeaningful &&
         (byteLength < static_cast<std::size_t>(setting.minimum) ||
          byteLength > static_cast<std::size_t>(setting.maximum)))) {
        code = "invalid_string";
        message = "string setting " + std::to_string(setting.index) +
                  " is outside the target-provided byte range or local cap";
        return false;
    }
    return true;
}

bool stageSetting(DeviceSettingsBackend& backend, DeviceSettingScope scope,
                  const DeviceSetting& setting, const DeviceSettingChange& change) {
    if (change.stringValue.has_value() && change.value.has_value()) {
        return setting.combinedWritable &&
               backend.setCombined(scope, setting.index, *change.stringValue,
                                   static_cast<std::uint16_t>(*change.value));
    }
    if (change.stringValue.has_value()) {
        return backend.setString(scope, setting.index, *change.stringValue);
    }
    return backend.setValue(scope, setting.index,
                            static_cast<std::uint16_t>(*change.value));
}

bool stageBaseline(DeviceSettingsBackend& backend, DeviceSettingScope scope,
                   const std::vector<DeviceSetting>& baseline) {
    for (const auto& setting : baseline) {
        if (!setting.writable) continue;
        DeviceSettingChange change;
        change.index = setting.index;
        if (setting.combinedWritable && setting.stringValueIsCurrent) {
            change.stringValue = setting.stringValue;
            change.value = setting.value;
        } else if (setting.type == DeviceSettingType::STRING &&
                   setting.stringValueIsCurrent) {
            change.stringValue = setting.stringValue;
        } else if (isNumericType(setting.type)) {
            change.value = setting.value;
        } else {
            return false;
        }
        if (!stageSetting(backend, scope, setting, change)) return false;
    }
    return true;
}

bool changeMatches(const DeviceSetting& setting, const DeviceSettingChange& change) {
    if (change.stringValue.has_value() &&
        setting.stringValue != *change.stringValue) return false;
    if (change.value.has_value() && setting.value != *change.value) return false;
    return true;
}

std::string jsonEscape(std::string_view value) {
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

void appendJsonString(std::string& output, std::string_view value) {
    output.push_back('"');
    output += jsonEscape(value);
    output.push_back('"');
}

void appendJsonKey(std::string& output, std::string_view key, bool& first) {
    if (!first) output.push_back(',');
    first = false;
    appendJsonString(output, key);
    output.push_back(':');
}

void appendSettingJson(std::string& output, const DeviceSetting& setting) {
    output += "{\"index\":" + std::to_string(setting.index) +
              ",\"type\":";
    appendJsonString(output, deviceSettingTypeName(setting.type));
    output += ",\"sdkType\":" + std::to_string(setting.sdkType) +
              ",\"label\":";
    appendJsonString(output, setting.label);
    output += ",\"stringValue\":";
    appendJsonString(output, setting.stringValue);
    output += ",\"stringValueIsCurrent\":" +
              std::string(setting.stringValueIsCurrent ? "true" : "false") +
              ",\"options\":[";
    for (std::size_t i = 0; i < setting.options.size(); ++i) {
        if (i != 0) output.push_back(',');
        appendJsonString(output, setting.options[i]);
    }
    output += "],\"value\":" + std::to_string(setting.value) +
              ",\"minimum\":" + std::to_string(setting.minimum) +
              ",\"maximum\":" + std::to_string(setting.maximum) +
              ",\"defaultValue\":" + std::to_string(setting.defaultValue) +
              ",\"stringBoundsMeaningful\":" +
              std::string(setting.stringBoundsMeaningful ? "true" : "false") +
              ",\"writable\":" +
              std::string(setting.writable ? "true" : "false") +
              ",\"combinedWritable\":" +
              std::string(setting.combinedWritable ? "true" : "false") + "}";
}

// The parser below intentionally accepts only the small command shapes used
// by this IPC surface. Unknown fields are skipped, but types for known fields
// are strict so malformed requests fail closed before the transaction starts.
class JsonParser {
public:
    explicit JsonParser(const std::string& input) : m_input(input) {}

    bool beginObject() { return consume('{'); }
    bool endObject() { return consume('}'); }
    bool beginArray() { return consume('['); }
    bool endArray() { return consume(']'); }
    bool commaOrEnd(char end, bool& done) {
        skipWhitespace();
        if (consume(end)) {
            done = true;
            return true;
        }
        if (!consume(',')) return false;
        done = false;
        return true;
    }

    bool parseString(std::string& value) {
        skipWhitespace();
        if (m_pos >= m_input.size() || m_input[m_pos] != '"') return false;
        ++m_pos;
        value.clear();
        while (m_pos < m_input.size()) {
            const unsigned char ch = static_cast<unsigned char>(m_input[m_pos++]);
            if (ch == '"') return true;
            if (ch != '\\') {
                if (ch < 0x20) return false;
                value.push_back(static_cast<char>(ch));
                continue;
            }
            if (m_pos >= m_input.size()) return false;
            const char escaped = m_input[m_pos++];
            switch (escaped) {
                case '"': value.push_back('"'); break;
                case '\\': value.push_back('\\'); break;
                case '/': value.push_back('/'); break;
                case 'b': value.push_back('\b'); break;
                case 'f': value.push_back('\f'); break;
                case 'n': value.push_back('\n'); break;
                case 'r': value.push_back('\r'); break;
                case 't': value.push_back('\t'); break;
                case 'u':
                    // Preserve only the ASCII subset; non-ASCII JSON text is
                    // allowed unescaped and remains UTF-8.  Rejecting escaped
                    // non-ASCII is safer than silently changing a setting.
                    if (m_pos + 4 > m_input.size()) return false;
                    if (m_input[m_pos] != '0' || m_input[m_pos + 1] != '0' ||
                        m_input[m_pos + 2] != '0' || m_input[m_pos + 3] > '7') {
                        return false;
                    }
                    value.push_back(static_cast<char>(
                        (m_input[m_pos + 3] - '0')));
                    m_pos += 4;
                    break;
                default: return false;
            }
        }
        return false;
    }

    bool parseInt(int& value) {
        skipWhitespace();
        const std::size_t start = m_pos;
        if (m_pos < m_input.size() && (m_input[m_pos] == '-' || m_input[m_pos] == '+')) ++m_pos;
        const std::size_t digits = m_pos;
        while (m_pos < m_input.size() && m_input[m_pos] >= '0' && m_input[m_pos] <= '9') ++m_pos;
        if (digits == m_pos) return false;
        const auto converted = std::from_chars(m_input.data() + start,
                                               m_input.data() + m_pos, value, 10);
        return converted.ec == std::errc() && converted.ptr == m_input.data() + m_pos;
    }

    bool parseBool(bool& value) {
        skipWhitespace();
        if (m_input.compare(m_pos, 4, "true") == 0) {
            m_pos += 4;
            value = true;
            return true;
        }
        if (m_input.compare(m_pos, 5, "false") == 0) {
            m_pos += 5;
            value = false;
            return true;
        }
        return false;
    }

    bool skipValue() {
        skipWhitespace();
        if (m_pos >= m_input.size()) return false;
        if (m_input[m_pos] == '"') {
            std::string ignored;
            return parseString(ignored);
        }
        if (m_input[m_pos] == '{') {
            ++m_pos;
            bool done = false;
            skipWhitespace();
            if (consume('}')) return true;
            while (!done) {
                std::string key;
                if (!parseString(key) || !consume(':') || !skipValue()) return false;
                if (!commaOrEnd('}', done)) return false;
            }
            return true;
        }
        if (m_input[m_pos] == '[') {
            ++m_pos;
            bool done = false;
            skipWhitespace();
            if (consume(']')) return true;
            while (!done) {
                if (!skipValue() || !commaOrEnd(']', done)) return false;
            }
            return true;
        }
        const std::size_t start = m_pos;
        while (m_pos < m_input.size() && m_input[m_pos] != ',' &&
               m_input[m_pos] != '}' && m_input[m_pos] != ']') ++m_pos;
        return m_pos > start;
    }

    void skipWhitespace() {
        while (m_pos < m_input.size() &&
               (m_input[m_pos] == ' ' || m_input[m_pos] == '\t' ||
                m_input[m_pos] == '\n' || m_input[m_pos] == '\r')) ++m_pos;
    }

    bool consume(char expected) {
        skipWhitespace();
        if (m_pos >= m_input.size() || m_input[m_pos] != expected) return false;
        ++m_pos;
        return true;
    }

    bool atEnd() {
        skipWhitespace();
        return m_pos == m_input.size();
    }

private:
    const std::string& m_input;
    std::size_t m_pos = 0;
};

bool parseScope(JsonParser& parser, DeviceSettingScope& scope) {
    std::string value;
    if (!parser.parseString(value)) return false;
    if (value == "target") {
        scope = DeviceSettingScope::TARGET;
        return true;
    }
    if (value == "sink") {
        scope = DeviceSettingScope::SINK;
        return true;
    }
    return false;
}

bool parseChangeObject(JsonParser& parser, DeviceSettingChange& change) {
    if (!parser.beginObject()) return false;
    bool haveIndex = false;
    bool done = false;
    if (parser.consume('}')) return false;
    while (!done) {
        std::string key;
        if (!parser.parseString(key) || !parser.consume(':')) return false;
        if (key == "index") {
            int index = -1;
            if (!parser.parseInt(index) || index < 0 || index > 65535) return false;
            change.index = static_cast<std::uint16_t>(index);
            haveIndex = true;
        } else if (key == "stringValue") {
            std::string value;
            if (!parser.parseString(value)) return false;
            change.stringValue = std::move(value);
        } else if (key == "value") {
            int value = 0;
            if (!parser.parseInt(value)) return false;
            change.value = value;
        } else if (!parser.skipValue()) {
            return false;
        }
        if (!parser.commaOrEnd('}', done)) return false;
    }
    return haveIndex && (change.stringValue.has_value() || change.value.has_value());
}

bool parseRootFields(const std::string& json, DeviceSettingScope& scope,
                     bool* defaults, std::string* baselineHash,
                     std::vector<DeviceSettingChange>* changes,
                     std::string& error) {
    if (json.size() > DEVICE_SETTINGS_MAX_REQUEST_BYTES) {
        error = "request exceeds the 64 KiB device settings body limit";
        return false;
    }
    JsonParser parser(json);
    if (!parser.beginObject()) {
        error = "request must be a JSON object";
        return false;
    }
    bool haveScope = false;
    bool haveBaseline = baselineHash == nullptr;
    bool haveChanges = changes == nullptr;
    bool done = false;
    if (parser.consume('}')) {
        error = "request is missing fields";
        return false;
    }
    while (!done) {
        std::string key;
        if (!parser.parseString(key) || !parser.consume(':')) {
            error = "invalid JSON object field";
            return false;
        }
        if (key == "scope") {
            if (!parseScope(parser, scope)) {
                error = "scope must be target or sink";
                return false;
            }
            haveScope = true;
        } else if (key == "defaults" && defaults != nullptr) {
            if (!parser.parseBool(*defaults)) {
                error = "defaults must be boolean";
                return false;
            }
        } else if (key == "baseline_hash" && baselineHash != nullptr) {
            if (!parser.parseString(*baselineHash) || baselineHash->empty()) {
                error = "baseline_hash is required";
                return false;
            }
            haveBaseline = true;
        } else if (key == "changes" && changes != nullptr) {
            if (!parser.beginArray()) {
                error = "changes must be an array";
                return false;
            }
            if (!parser.consume(']')) {
                bool arrayDone = false;
                while (!arrayDone) {
                    DeviceSettingChange change;
                    if (!parseChangeObject(parser, change)) {
                        error = "each change needs an index and value or stringValue";
                        return false;
                    }
                    changes->push_back(std::move(change));
                    if (!parser.commaOrEnd(']', arrayDone)) {
                        error = "invalid changes array";
                        return false;
                    }
                }
            }
            haveChanges = true;
        } else if (!parser.skipValue()) {
            error = "invalid value for " + key;
            return false;
        }
        if (!parser.commaOrEnd('}', done)) {
            error = "invalid JSON object separator";
            return false;
        }
    }
    if (!parser.atEnd()) {
        error = "trailing data after request";
        return false;
    }
    if (!haveScope) {
        error = "scope is required";
        return false;
    }
    if (!haveBaseline) {
        error = "baseline_hash is required";
        return false;
    }
    if (!haveChanges) {
        error = "changes is required";
        return false;
    }
    return true;
}

}  // namespace

const char* deviceSettingScopeName(DeviceSettingScope scope) {
    return scope == DeviceSettingScope::TARGET ? "target" : "sink";
}

const char* deviceSettingTypeName(DeviceSettingType type) {
    switch (type) {
        case DeviceSettingType::STRING: return "STRING";
        case DeviceSettingType::VALUE: return "VALUE";
        case DeviceSettingType::BOOL: return "BOOL";
        case DeviceSettingType::SELECT: return "SELECT";
        case DeviceSettingType::FIX: return "FIX";
        case DeviceSettingType::BITS: return "BITS";
        case DeviceSettingType::UNKNOWN: return "UNKNOWN";
    }
    return "UNKNOWN";
}

DeviceSetting deviceSettingFromSdkRecord(std::uint16_t index,
                                         const SdkDeviceSettingRecord& record) {
    DeviceSetting setting;
    setting.index = index;
    setting.type = deviceSettingTypeFromSdk(record.sdkType);
    setting.sdkType = record.sdkType;
    setting.label = record.label;
    setting.stringValue = record.str;
    setting.stringValueIsCurrent = setting.type == DeviceSettingType::STRING;
    setting.options = record.select;
    setting.value = record.value;
    setting.minimum = record.minimum;
    setting.maximum = record.maximum;
    setting.defaultValue = record.defaultValue;
    setting.stringBoundsMeaningful =
        setting.type == DeviceSettingType::STRING && stringBoundsAreMeaningful(record);
    setting.writable = setting.type == DeviceSettingType::STRING ||
                       (isNumericType(setting.type) && numericSetterCanRepresent(record));
    // No SDK149.8 header comment or enum identifies a combined setter type.
    // Keep this false until a future SDK contract provides that proof.
    setting.combinedWritable = false;
    if (setting.type == DeviceSettingType::FIX ||
        setting.type == DeviceSettingType::UNKNOWN) {
        setting.writable = false;
    }
    if (setting.type == DeviceSettingType::SELECT && setting.options.empty()) {
        setting.writable = false;
    }
    return setting;
}

bool deviceSettingsFromSdkRecords(const std::vector<SdkDeviceSettingRecord>& records,
                                  std::vector<DeviceSetting>& settings,
                                  std::string& error) {
    settings.clear();
    error.clear();
    if (records.size() > static_cast<std::size_t>(DEVICE_SETTINGS_MAX_INDEX) + 1) {
        error = "SDK returned more than 65536 device settings; index space is exhausted";
        return false;
    }
    settings.reserve(records.size());
    for (std::size_t ordinal = 0; ordinal < records.size(); ++ordinal) {
        settings.push_back(deviceSettingFromSdkRecord(
            static_cast<std::uint16_t>(ordinal), records[ordinal]));
    }
    return true;
}

std::string hashDeviceSettings(DeviceSettingScope scope,
                               const DeviceSettingsTarget& target,
                               const std::vector<DeviceSetting>& settings) {
    std::vector<DeviceSetting> ordered = settings;
    std::sort(ordered.begin(), ordered.end(), [](const DeviceSetting& left,
                                                 const DeviceSetting& right) {
        return left.index < right.index;
    });

    std::string canonical;
    appendLengthPrefixed(canonical, deviceSettingScopeName(scope));
    appendLengthPrefixed(canonical, target.address);
    appendInteger(canonical, target.productId);
    for (const auto& setting : ordered) {
        appendInteger(canonical, setting.index);
        appendInteger(canonical, setting.sdkType);
        appendLengthPrefixed(canonical, deviceSettingTypeName(setting.type));
        appendInteger(canonical, setting.value);
        appendInteger(canonical, setting.minimum);
        appendInteger(canonical, setting.maximum);
        appendInteger(canonical, setting.defaultValue);
        appendInteger(canonical, setting.stringValueIsCurrent ? 1 : 0);
        if (setting.stringValueIsCurrent) {
            appendLengthPrefixed(canonical, setting.stringValue);
        }
        appendInteger(canonical, setting.options.size());
        for (const auto& option : setting.options) appendLengthPrefixed(canonical, option);
    }
    return sha256(canonical);
}

DeviceSettingsAdapter::DeviceSettingsAdapter(DeviceSettingsBackend* backend,
                                             DeviceSettingsTarget target)
    : m_backend(backend), m_target(std::move(target)) {}

DeviceSettingsReadResult DeviceSettingsAdapter::read(DeviceSettingScope scope, bool defaults) {
    if (m_backend == nullptr || !m_target.selected) {
        return errorRead(scope, m_target, "target_unavailable",
                         "no target is selected");
    }

    const std::vector<DeviceSetting> settings = m_backend->read(scope, defaults);
    if (const std::string error = m_backend->lastError(); !error.empty()) {
        return errorRead(scope, m_target, "device_settings_unavailable", error);
    }

    DeviceSettingsReadResult result;
    result.ok = true;
    result.scope = scope;
    result.target = m_target;
    result.settings = settings;
    result.baselineHash = hashDeviceSettings(scope, m_target, result.settings);
    return result;
}

DeviceSettingsApplyResult DeviceSettingsAdapter::apply(
    DeviceSettingScope scope, const std::string& baselineHash,
    const std::vector<DeviceSettingChange>& changes) {
    if (m_backend == nullptr || !m_target.selected) {
        return errorApply(scope, m_target, "target_unavailable",
                          "no target is selected");
    }

    const DeviceSettingsReadResult baseline = read(scope, false);
    DeviceSettingsApplyResult result;
    result.scope = scope;
    result.target = m_target;
    result.baselineHash = baseline.baselineHash;
    if (!baseline.ok) {
        result.errorCode = baseline.errorCode;
        result.error = baseline.error;
        return result;
    }
    if (baselineHash.empty() || baselineHash != baseline.baselineHash) {
        result.errorCode = "stale_baseline";
        result.error = "device settings changed; reload the current baseline";
        return result;
    }

    std::map<std::uint16_t, const DeviceSetting*> descriptors;
    for (const auto& setting : baseline.settings) {
        if (!descriptors.emplace(setting.index, &setting).second) {
            result.errorCode = "invalid_schema";
            result.error = "device returned duplicate setting index " +
                           std::to_string(setting.index);
            return result;
        }
    }

    std::map<std::uint16_t, bool> seen;
    for (const auto& change : changes) {
        if (!seen.emplace(change.index, true).second) {
            result.errorCode = "duplicate_change";
            result.error = "setting " + std::to_string(change.index) +
                           " appears more than once";
            return result;
        }
        const auto descriptor = descriptors.find(change.index);
        if (descriptor == descriptors.end()) {
            result.errorCode = "unknown_setting";
            result.error = "setting " + std::to_string(change.index) +
                           " is not present in the fresh baseline";
            return result;
        }
        const DeviceSetting& setting = *descriptor->second;
        const bool hasString = change.stringValue.has_value();
        const bool hasValue = change.value.has_value();
        if (hasString && hasValue) {
            if (!setting.combinedWritable) {
                result.errorCode = "combined_unsupported";
                result.error = "SDK149.8 does not document a combined setter mapping for setting " +
                               std::to_string(change.index);
                return result;
            }
            if (!validateNumericChange(setting, *change.value,
                                       result.errorCode, result.error)) return result;
        } else if (hasString) {
            if (!validateStringChange(*descriptor->second, *change.stringValue,
                                      result.errorCode, result.error)) return result;
        } else if (hasValue) {
            if (!validateNumericChange(setting, *change.value,
                                       result.errorCode, result.error)) return result;
        } else {
            result.errorCode = "invalid_change";
            result.error = "setting " + std::to_string(change.index) +
                           " has no value or stringValue";
            return result;
        }
    }

    if (changes.empty()) {
        result.ok = true;
        result.rollbackOk = true;
        result.settings = baseline.settings;
        return result;
    }

    auto rollback = [&](const std::string& code, const std::string& message) {
        result.errorCode = code;
        result.error = message;
        result.rollbackAttempted = true;

        // Abort any partially staged primary transaction before staging the
        // captured baseline. Even if abort itself fails, the baseline attempt
        // still runs and its result is reported separately.
        (void)m_backend->finalize(scope, false);
        const bool staged = stageBaseline(*m_backend, scope, baseline.settings);
        const bool committed = staged && m_backend->finalize(scope, true);
        const DeviceSettingsReadResult restored = read(scope, false);
        result.settings = restored.settings;
        result.rollbackOk = staged && committed && restored.ok &&
                            sameSettings(restored.settings, baseline.settings);
    };

    for (const auto& change : changes) {
        const DeviceSetting& setting = *descriptors.at(change.index);
        if (!stageSetting(*m_backend, scope, setting, change)) {
            rollback("stage_failed", "SDK rejected staged setting " +
                                      std::to_string(change.index));
            return result;
        }
    }

    if (!m_backend->finalize(scope, true)) {
        rollback("finalize_failed", "SDK rejected device settings commit");
        return result;
    }

    const DeviceSettingsReadResult readback = read(scope, false);
    if (!readback.ok) {
        rollback("readback_failed", readback.error);
        return result;
    }
    for (const auto& change : changes) {
        const DeviceSetting* setting = findSetting(readback.settings, change.index);
        if (setting == nullptr || !changeMatches(*setting, change)) {
            rollback("readback_mismatch", "device readback did not match setting " +
                                            std::to_string(change.index));
            return result;
        }
    }

    result.ok = true;
    result.rollbackOk = true;
    result.settings = readback.settings;
    return result;
}

bool parseDeviceSettingsReadRequest(const std::string& json,
                                    DeviceSettingsReadRequest& request,
                                    std::string& error) {
    return parseRootFields(json, request.scope, &request.defaults, nullptr, nullptr, error);
}

bool parseMemoryPlaybackOptions(const std::string& json, std::optional<MemoryPlaybackOptions>& options) {
    options.reset();
    JsonParser parser(json);
    if (!parser.beginObject()) return false;
    if (parser.endObject()) return parser.atEnd();
    bool rootDone = false;
    while (!rootDone) {
        std::string key;
        if (!parser.parseString(key) || !parser.consume(':')) return false;
        if (key == "memoryPlayback") {
            if (options || !parser.beginObject()) return false;
            MemoryPlaybackOptions parsed;
            bool haveEnabled = false;
            bool haveSize = false;
            bool optionsDone = false;
            while (!optionsDone) {
                std::string field;
                if (!parser.parseString(field) || !parser.consume(':')) return false;
                if (field == "enabled" && !haveEnabled) {
                    haveEnabled = parser.parseBool(parsed.enabled);
                    if (!haveEnabled) return false;
                } else if (field == "loadingBufferMaxSize" && !haveSize) {
                    haveSize = parser.parseInt(parsed.loadingBufferMaxSize);
                    if (!haveSize || parsed.loadingBufferMaxSize < 256 || parsed.loadingBufferMaxSize % 256 != 0) return false;
                } else {
                    return false;
                }
                if (!parser.commaOrEnd('}', optionsDone)) return false;
            }
            if (!haveEnabled || !haveSize) return false;
            options = parsed;
        } else if (!parser.skipValue()) {
            return false;
        }
        if (!parser.commaOrEnd('}', rootDone)) return false;
    }
    return parser.atEnd();
}

bool parseDeviceSettingsApplyRequest(const std::string& json,
                                     DeviceSettingsApplyRequest& request,
                                     std::string& error) {
    return parseRootFields(json, request.scope, nullptr, &request.baselineHash,
                            &request.changes, error);
}

std::string buildDeviceSettingsReadJson(const DeviceSettingsReadResult& result) {
    if (!result.ok) {
        return "{\"ok\":false,\"errorCode\":\"" +
               jsonEscape(result.errorCode) + "\",\"error\":\"" +
               jsonEscape(result.error) + "\"}";
    }
    std::string output = "{\"ok\":true,\"device_settings\":{";
    bool first = true;
    appendJsonKey(output, "schemaVersion", first);
    output += "1";
    appendJsonKey(output, "scope", first);
    appendJsonString(output, deviceSettingScopeName(result.scope));
    appendJsonKey(output, "target", first);
    output += "{\"name\":";
    appendJsonString(output, result.target.name);
    output += ",\"output\":";
    appendJsonString(output, result.target.output);
    output += ",\"address\":";
    appendJsonString(output, result.target.address);
    output += ",\"productId\":" + std::to_string(result.target.productId);
    output += "}";
    appendJsonKey(output, "baselineHash", first);
    appendJsonString(output, result.baselineHash);
    appendJsonKey(output, "settings", first);
    output.push_back('[');
    for (std::size_t i = 0; i < result.settings.size(); ++i) {
        if (i != 0) output.push_back(',');
        appendSettingJson(output, result.settings[i]);
    }
    output += "]}}";
    return output;
}

std::string buildDeviceSettingsApplyJson(const DeviceSettingsApplyResult& result) {
    std::string output = "{\"ok\":" +
                         std::string(result.ok ? "true" : "false") +
                         ",\"scope\":";
    appendJsonString(output, deviceSettingScopeName(result.scope));
    output += ",\"target\":{\"name\":";
    appendJsonString(output, result.target.name);
    output += ",\"output\":";
    appendJsonString(output, result.target.output);
    output += ",\"address\":";
    appendJsonString(output, result.target.address);
    output += ",\"productId\":" + std::to_string(result.target.productId) +
              "},\"baselineHash\":";
    appendJsonString(output, result.baselineHash);
    output += ",\"rollback_ok\":" +
              std::string(result.rollbackOk ? "true" : "false") +
              ",\"rollback_attempted\":" +
              std::string(result.rollbackAttempted ? "true" : "false");
    if (!result.ok) {
        output += ",\"errorCode\":\"" + jsonEscape(result.errorCode) +
                  "\",\"error\":\"" + jsonEscape(result.error) + "\"}";
        return output;
    }
    output += ",\"settings\":[";
    for (std::size_t i = 0; i < result.settings.size(); ++i) {
        if (i != 0) output.push_back(',');
        appendSettingJson(output, result.settings[i]);
    }
    output += "]}";
    return output;
}
