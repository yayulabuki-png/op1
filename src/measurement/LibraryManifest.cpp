#include "src/measurement/LibraryManifest.h"

#include "src/measurement/Sha256.h"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <limits>
#include <map>
#include <set>
#include <sstream>
#include <tuple>
#include <utility>

namespace fmvst::measurement {
namespace {

struct JsonValue {
    enum class Type { Null, Boolean, Number, String, Array, Object };
    Type type = Type::Null;
    bool boolean = false;
    std::string scalar;
    std::vector<JsonValue> array;
    std::map<std::string, JsonValue> object;
};

class JsonParser {
public:
    explicit JsonParser(const std::string& source) : source_(source) {}

    bool parse(JsonValue& output, std::string& error) {
        error.clear();
        skipWhitespace();
        if (!parseValue(output, 0, error))
            return false;
        skipWhitespace();
        if (position_ != source_.size())
            return fail(error, "unexpected characters after the JSON value");
        return true;
    }

private:
    bool fail(std::string& error, const char* message) const {
        error = std::string(message) + " at byte " + std::to_string(position_);
        return false;
    }

    void skipWhitespace() {
        while (position_ < source_.size()) {
            const char c = source_[position_];
            if (c != ' ' && c != '\t' && c != '\r' && c != '\n')
                break;
            ++position_;
        }
    }

    bool consume(char expected) {
        if (position_ >= source_.size() || source_[position_] != expected)
            return false;
        ++position_;
        return true;
    }

    static void appendUtf8(std::string& out, std::uint32_t codepoint) {
        if (codepoint <= 0x7fu) {
            out.push_back(static_cast<char>(codepoint));
        } else if (codepoint <= 0x7ffu) {
            out.push_back(static_cast<char>(0xc0u | (codepoint >> 6)));
            out.push_back(static_cast<char>(0x80u | (codepoint & 0x3fu)));
        } else if (codepoint <= 0xffffu) {
            out.push_back(static_cast<char>(0xe0u | (codepoint >> 12)));
            out.push_back(static_cast<char>(0x80u | ((codepoint >> 6) & 0x3fu)));
            out.push_back(static_cast<char>(0x80u | (codepoint & 0x3fu)));
        } else {
            out.push_back(static_cast<char>(0xf0u | (codepoint >> 18)));
            out.push_back(static_cast<char>(0x80u | ((codepoint >> 12) & 0x3fu)));
            out.push_back(static_cast<char>(0x80u | ((codepoint >> 6) & 0x3fu)));
            out.push_back(static_cast<char>(0x80u | (codepoint & 0x3fu)));
        }
    }

    bool readHex4(std::uint32_t& value) {
        if (source_.size() - position_ < 4)
            return false;
        value = 0;
        for (int i = 0; i < 4; ++i) {
            const unsigned char c = static_cast<unsigned char>(source_[position_++]);
            unsigned digit = 0;
            if (c >= '0' && c <= '9') digit = c - '0';
            else if (c >= 'a' && c <= 'f') digit = c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') digit = c - 'A' + 10;
            else return false;
            value = (value << 4) | digit;
        }
        return true;
    }

    bool parseString(std::string& output, std::string& error) {
        if (!consume('"'))
            return fail(error, "expected a JSON string");
        output.clear();
        while (position_ < source_.size()) {
            const unsigned char c = static_cast<unsigned char>(source_[position_++]);
            if (c == '"')
                return true;
            if (c < 0x20u)
                return fail(error, "unescaped control character in JSON string");
            if (c != '\\') {
                output.push_back(static_cast<char>(c));
                continue;
            }
            if (position_ >= source_.size())
                return fail(error, "truncated JSON escape");
            const char escape = source_[position_++];
            switch (escape) {
            case '"': output.push_back('"'); break;
            case '\\': output.push_back('\\'); break;
            case '/': output.push_back('/'); break;
            case 'b': output.push_back('\b'); break;
            case 'f': output.push_back('\f'); break;
            case 'n': output.push_back('\n'); break;
            case 'r': output.push_back('\r'); break;
            case 't': output.push_back('\t'); break;
            case 'u': {
                std::uint32_t codepoint = 0;
                if (!readHex4(codepoint))
                    return fail(error, "invalid Unicode escape");
                if (codepoint >= 0xd800u && codepoint <= 0xdbffu) {
                    if (source_.size() - position_ < 6 ||
                        source_[position_] != '\\' || source_[position_ + 1] != 'u')
                        return fail(error, "unpaired high surrogate in JSON string");
                    position_ += 2;
                    std::uint32_t low = 0;
                    if (!readHex4(low) || low < 0xdc00u || low > 0xdfffu)
                        return fail(error, "invalid low surrogate in JSON string");
                    codepoint = 0x10000u +
                        ((codepoint - 0xd800u) << 10) + (low - 0xdc00u);
                } else if (codepoint >= 0xdc00u && codepoint <= 0xdfffu) {
                    return fail(error, "unpaired low surrogate in JSON string");
                }
                appendUtf8(output, codepoint);
                break;
            }
            default:
                return fail(error, "unknown JSON string escape");
            }
        }
        return fail(error, "unterminated JSON string");
    }

    bool parseNumber(JsonValue& output, std::string& error) {
        const std::size_t first = position_;
        consume('-');
        if (position_ >= source_.size())
            return fail(error, "truncated JSON number");
        if (source_[position_] == '0') {
            ++position_;
            if (position_ < source_.size() &&
                source_[position_] >= '0' && source_[position_] <= '9')
                return fail(error, "leading zero in JSON number");
        } else {
            if (source_[position_] < '1' || source_[position_] > '9')
                return fail(error, "invalid JSON number");
            while (position_ < source_.size() &&
                   source_[position_] >= '0' && source_[position_] <= '9')
                ++position_;
        }
        if (consume('.')) {
            const std::size_t fractional = position_;
            while (position_ < source_.size() &&
                   source_[position_] >= '0' && source_[position_] <= '9')
                ++position_;
            if (position_ == fractional)
                return fail(error, "missing digits after decimal point");
        }
        if (position_ < source_.size() &&
            (source_[position_] == 'e' || source_[position_] == 'E')) {
            ++position_;
            if (position_ < source_.size() &&
                (source_[position_] == '+' || source_[position_] == '-'))
                ++position_;
            const std::size_t exponent = position_;
            while (position_ < source_.size() &&
                   source_[position_] >= '0' && source_[position_] <= '9')
                ++position_;
            if (position_ == exponent)
                return fail(error, "missing exponent digits");
        }
        output.type = JsonValue::Type::Number;
        output.scalar = source_.substr(first, position_ - first);
        return true;
    }

    bool parseValue(JsonValue& output, unsigned depth, std::string& error) {
        if (depth > 64)
            return fail(error, "JSON nesting exceeds the supported depth");
        skipWhitespace();
        if (position_ >= source_.size())
            return fail(error, "unexpected end of JSON input");

        const char c = source_[position_];
        if (c == '"') {
            output.type = JsonValue::Type::String;
            return parseString(output.scalar, error);
        }
        if (c == '{')
            return parseObject(output, depth + 1, error);
        if (c == '[')
            return parseArray(output, depth + 1, error);
        if (c == '-' || (c >= '0' && c <= '9'))
            return parseNumber(output, error);
        if (source_.compare(position_, 4, "true") == 0) {
            position_ += 4;
            output.type = JsonValue::Type::Boolean;
            output.boolean = true;
            return true;
        }
        if (source_.compare(position_, 5, "false") == 0) {
            position_ += 5;
            output.type = JsonValue::Type::Boolean;
            output.boolean = false;
            return true;
        }
        if (source_.compare(position_, 4, "null") == 0) {
            position_ += 4;
            output.type = JsonValue::Type::Null;
            return true;
        }
        return fail(error, "invalid JSON value");
    }

    bool parseObject(JsonValue& output, unsigned depth, std::string& error) {
        consume('{');
        output.type = JsonValue::Type::Object;
        output.object.clear();
        skipWhitespace();
        if (consume('}'))
            return true;
        for (;;) {
            skipWhitespace();
            std::string key;
            if (!parseString(key, error))
                return false;
            skipWhitespace();
            if (!consume(':'))
                return fail(error, "expected ':' after JSON object key");
            JsonValue value;
            if (!parseValue(value, depth, error))
                return false;
            if (!output.object.emplace(std::move(key), std::move(value)).second)
                return fail(error, "duplicate JSON object key");
            skipWhitespace();
            if (consume('}'))
                return true;
            if (!consume(','))
                return fail(error, "expected ',' or '}' in JSON object");
        }
    }

    bool parseArray(JsonValue& output, unsigned depth, std::string& error) {
        consume('[');
        output.type = JsonValue::Type::Array;
        output.array.clear();
        skipWhitespace();
        if (consume(']'))
            return true;
        for (;;) {
            if (output.array.size() >= 1000000)
                return fail(error, "JSON array exceeds the supported entry count");
            JsonValue value;
            if (!parseValue(value, depth, error))
                return false;
            output.array.push_back(std::move(value));
            skipWhitespace();
            if (consume(']'))
                return true;
            if (!consume(','))
                return fail(error, "expected ',' or ']' in JSON array");
        }
    }

    const std::string& source_;
    std::size_t position_ = 0;
};

const JsonValue* member(const JsonValue& value, const char* key) {
    if (value.type != JsonValue::Type::Object)
        return nullptr;
    const auto found = value.object.find(key);
    return found == value.object.end() ? nullptr : &found->second;
}

bool stringValue(const JsonValue* value, std::string& output,
                 bool required, const char* field, std::string& error) {
    if (value == nullptr || value->type == JsonValue::Type::Null) {
        if (!required) {
            output.clear();
            return true;
        }
        error = std::string("manifest field '") + field + "' must be a string";
        return false;
    }
    if (value->type != JsonValue::Type::String) {
        error = std::string("manifest field '") + field + "' must be a string";
        return false;
    }
    output = value->scalar;
    return true;
}

bool numberValue(const JsonValue* value, double& output,
                 double fallback, bool required, const char* field,
                 std::string& error) {
    if (value == nullptr || value->type == JsonValue::Type::Null) {
        if (!required) {
            output = fallback;
            return true;
        }
        error = std::string("manifest field '") + field + "' must be numeric";
        return false;
    }
    if (value->type != JsonValue::Type::Number) {
        error = std::string("manifest field '") + field + "' must be numeric";
        return false;
    }
    char* end = nullptr;
    errno = 0;
    output = std::strtod(value->scalar.c_str(), &end);
    if (errno == ERANGE || end == value->scalar.c_str() ||
        *end != '\0' || !std::isfinite(output)) {
        error = std::string("manifest field '") + field + "' is not a finite number";
        return false;
    }
    return true;
}

bool integerValue(const JsonValue* value, int& output, int fallback,
                  bool required, const char* field, std::string& error) {
    double number = 0.0;
    if (!numberValue(value, number, static_cast<double>(fallback),
                     required, field, error))
        return false;
    if (number < static_cast<double>(std::numeric_limits<int>::min()) ||
        number > static_cast<double>(std::numeric_limits<int>::max()) ||
        std::floor(number) != number) {
        error = std::string("manifest field '") + field + "' must be an integer";
        return false;
    }
    output = static_cast<int>(number);
    return true;
}

std::string lowerAscii(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(),
        [](unsigned char c) {
            return static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
        });
    return value;
}

std::string pathUtf8(const std::filesystem::path& path) {
    const auto value = path.u8string();
    return std::string(value.begin(), value.end());
}

bool supportedAudioPath(const std::filesystem::path& path) {
    const auto extension = lowerAscii(pathUtf8(path.extension()));
    static const char* supported[] = {
        ".wav", ".wave", ".rf64", ".w64", ".aif", ".aiff",
        ".aifc", ".flac", ".caf", ".au", ".ncw"
    };
    return std::any_of(std::begin(supported), std::end(supported),
        [&extension](const char* candidate) { return extension == candidate; });
}

bool containedBy(const std::filesystem::path& root,
                 const std::filesystem::path& candidate,
                 std::filesystem::path& relative) {
    relative = candidate.lexically_relative(root);
    if (relative.empty() || relative.is_absolute())
        return false;
    for (const auto& component : relative) {
        if (component == "..")
            return false;
    }
    return true;
}

void setError(LibraryManifestError& error, const char* code,
              std::string message) {
    error.code = code;
    error.message = std::move(message);
}

} // namespace

bool libraryEventTypeId(const std::string& eventType,
                        std::uint32_t& eventId) noexcept {
    static const std::pair<const char*, std::uint32_t> eventTypes[] = {
        {"key_down", 0u}, {"key_up", 1u}, {"hammer", 2u},
        {"hammer_return", 3u}, {"pedal_sustain_down", 4u},
        {"pedal_sustain_up", 5u}, {"pedal_sostenuto_down", 6u},
        {"pedal_sostenuto_up", 7u}, {"pedal_soft_down", 8u},
        {"pedal_soft_up", 9u}, {"damper_lift", 10u},
        {"damper_contact", 11u}, {"damper_return", 12u},
        {"string_contact", 13u}, {"mechanical", 14u}, {"release", 15u}
    };
    for (const auto& item : eventTypes) {
        if (eventType == item.first) {
            eventId = item.second;
            return true;
        }
    }
    return false;
}

bool loadLibraryManifest(const std::filesystem::path& libraryRoot,
                         const std::filesystem::path& manifestPath,
                         LibraryManifest& manifest,
                         LibraryManifestError& error,
                         const LibraryManifestOptions& options) {
    manifest = {};
    error = {};
    std::error_code filesystemError;
    const auto root = std::filesystem::canonical(libraryRoot, filesystemError);
    if (filesystemError || !std::filesystem::is_directory(root)) {
        setError(error, "library-root-invalid",
            "The selected measurement library folder does not exist or is not a directory.");
        return false;
    }

    const auto requestedManifest = manifestPath.is_absolute()
        ? manifestPath : root / manifestPath;
    const auto resolvedManifest = std::filesystem::canonical(
        requestedManifest, filesystemError);
    if (filesystemError || !std::filesystem::is_regular_file(resolvedManifest)) {
        setError(error, "manifest-file-invalid",
            "The library manifest does not exist or is not a regular file: " +
            pathUtf8(requestedManifest));
        return false;
    }
    const auto manifestBytes = std::filesystem::file_size(
        resolvedManifest, filesystemError);
    if (filesystemError || manifestBytes == 0 ||
        manifestBytes > options.maximumManifestBytes) {
        setError(error, "manifest-size-invalid",
            "The library manifest is empty or exceeds the configured size limit.");
        return false;
    }

    std::ifstream stream(resolvedManifest, std::ios::binary);
    if (!stream) {
        setError(error, "manifest-open-failed",
            "Could not open library manifest: " + pathUtf8(resolvedManifest));
        return false;
    }
    std::string json;
    try {
        json.resize(static_cast<std::size_t>(manifestBytes));
    } catch (...) {
        setError(error, "manifest-memory-failed",
            "Not enough memory to read the library manifest.");
        return false;
    }
    stream.read(json.data(), static_cast<std::streamsize>(json.size()));
    if (!stream || static_cast<std::size_t>(stream.gcount()) != json.size()) {
        setError(error, "manifest-read-failed",
            "The library manifest was truncated or changed while reading.");
        return false;
    }

    JsonValue document;
    std::string parseError;
    JsonParser parser(json);
    if (!parser.parse(document, parseError)) {
        setError(error, "manifest-json-invalid",
            "Could not parse library manifest: " + parseError);
        return false;
    }
    if (document.type != JsonValue::Type::Object) {
        setError(error, "manifest-schema-invalid",
            "The library manifest root must be a JSON object.");
        return false;
    }
    int schemaVersion = 0;
    if (!integerValue(member(document, "schema_version"), schemaVersion,
                      0, true, "schema_version", parseError) ||
        schemaVersion != 1) {
        setError(error, "manifest-schema-version",
            parseError.empty()
                ? "Only library manifest schema_version=1 is supported."
                : parseError);
        return false;
    }

    const auto* microphoneArray = member(document, "microphones");
    const auto* recordingArray = member(document, "recordings");
    if (microphoneArray == nullptr ||
        microphoneArray->type != JsonValue::Type::Array ||
        microphoneArray->array.empty()) {
        setError(error, "manifest-microphones-empty",
            "The library manifest must declare at least one microphone.");
        return false;
    }
    if (microphoneArray->array.size() > 64) {
        setError(error, "manifest-microphone-count",
            "The library manifest exceeds the V4 limit of 64 microphones.");
        return false;
    }
    if (recordingArray == nullptr ||
        recordingArray->type != JsonValue::Type::Array ||
        recordingArray->array.empty()) {
        setError(error, "manifest-recordings-empty",
            "The library manifest must declare at least one recording.");
        return false;
    }
    if (recordingArray->array.size() > options.maximumRecordings) {
        setError(error, "manifest-recording-count",
            "The library manifest exceeds the configured recording count limit.");
        return false;
    }

    LibraryManifest parsed;
    parsed.root = root;
    parsed.manifestPath = resolvedManifest;
    std::set<std::string> microphoneIds;
    std::map<std::string, std::size_t> microphoneIndices;
    for (const auto& item : microphoneArray->array) {
        if (item.type != JsonValue::Type::Object) {
            setError(error, "manifest-microphone-invalid",
                "Every microphone declaration must be a JSON object.");
            return false;
        }
        LibraryMicrophone microphone;
        if (!stringValue(member(item, "id"), microphone.id, true,
                         "microphone.id", parseError)) {
            setError(error, "manifest-microphone-invalid", parseError);
            return false;
        }
        if (microphone.id.empty() || microphone.id.size() > 64 ||
            !microphoneIds.insert(microphone.id).second) {
            setError(error, "manifest-microphone-id",
                "Microphone IDs must be unique, non-empty, and no longer than 64 UTF-8 bytes.");
            return false;
        }
        if (!stringValue(member(item, "type"), microphone.type, false,
                         "microphone.type", parseError) ||
            !stringValue(member(item, "model"), microphone.model, false,
                         "microphone.model", parseError) ||
            !stringValue(member(item, "directivity"), microphone.directivity, false,
                         "microphone.directivity", parseError) ||
            !stringValue(member(item, "position"), microphone.position, false,
                         "microphone.position", parseError) ||
            !numberValue(member(item, "distance_m"), microphone.distanceM,
                         0.0, false, "distance_m", parseError) ||
            !numberValue(member(item, "azimuth_deg"), microphone.azimuthDeg,
                         0.0, false, "azimuth_deg", parseError) ||
            !numberValue(member(item, "elevation_deg"), microphone.elevationDeg,
                         0.0, false, "elevation_deg", parseError)) {
            setError(error, "manifest-microphone-field", parseError);
            return false;
        }
        if (microphone.type.size() > 64 || microphone.model.size() > 128 ||
            microphone.directivity.size() > 64 || microphone.position.size() > 128 ||
            microphone.distanceM < 0.0 || microphone.distanceM > 1000.0 ||
            microphone.azimuthDeg < -360.0 || microphone.azimuthDeg > 360.0 ||
            microphone.elevationDeg < -90.0 || microphone.elevationDeg > 90.0) {
            setError(error, "manifest-microphone-range",
                "Microphone metadata exceeds the supported V4 field ranges.");
            return false;
        }
        microphoneIndices.emplace(microphone.id, parsed.microphones.size());
        parsed.microphones.push_back(std::move(microphone));
    }

    if (!stringValue(member(document, "reference_microphone"),
                     parsed.referenceMicrophone, false,
                     "reference_microphone", parseError)) {
        setError(error, "manifest-reference-microphone", parseError);
        return false;
    }
    if (parsed.referenceMicrophone.empty())
        parsed.referenceMicrophone = parsed.microphones.front().id;
    const auto reference = microphoneIndices.find(parsed.referenceMicrophone);
    if (reference == microphoneIndices.end()) {
        setError(error, "manifest-reference-microphone",
            "reference_microphone must match a declared microphone ID.");
        return false;
    }
    parsed.microphones[reference->second].reference = true;

    using Assignment = std::tuple<int, std::string, std::string,
                                   std::string, int, int>;
    std::set<Assignment> assignments;
    std::set<std::string> assignedFiles;
    std::uint64_t eventRecordingCount = 0;
    parsed.recordings.reserve(recordingArray->array.size());
    for (const auto& item : recordingArray->array) {
        if (item.type != JsonValue::Type::Object) {
            setError(error, "manifest-recording-invalid",
                "Every recording declaration must be a JSON object.");
            return false;
        }
        std::string sourceName;
        std::string kindName;
        std::string microphoneId;
        std::string takeId;
        if (!stringValue(member(item, "file"), sourceName, true,
                         "recording.file", parseError) ||
            !stringValue(member(item, "kind"), kindName, true,
                         "recording.kind", parseError) ||
            !stringValue(member(item, "microphone_id"), microphoneId, true,
                         "recording.microphone_id", parseError)) {
            setError(error, "manifest-recording-field", parseError);
            return false;
        }
        if (sourceName.empty() || sourceName.size() > 4096) {
            setError(error, "manifest-recording-file",
                "Recording file paths must be non-empty and no longer than 4096 UTF-8 bytes.");
            return false;
        }
        const auto microphoneFound = microphoneIndices.find(microphoneId);
        if (microphoneFound == microphoneIndices.end()) {
            setError(error, "manifest-recording-microphone",
                "Recording refers to an undeclared microphone: " + microphoneId);
            return false;
        }
        const auto kind = lowerAscii(kindName);
        LibraryRecording record;
        record.kind = kind == "note" ? LibraryRecordingKind::Note :
                      kind == "event" ? LibraryRecordingKind::Event :
                      LibraryRecordingKind::Note;
        if (kind != "note" && kind != "event") {
            setError(error, "manifest-recording-kind",
                "Recording kind must be 'note' or 'event': " + sourceName);
            return false;
        }
        if (record.kind == LibraryRecordingKind::Event &&
            ++eventRecordingCount > 65536) {
            setError(error, "manifest-event-count",
                "The library manifest exceeds the V4 limit of 65,536 event recordings.");
            return false;
        }

        std::filesystem::path sourcePath;
        try {
            const auto source = std::filesystem::u8path(sourceName);
            sourcePath = std::filesystem::canonical(
                source.is_absolute() ? source : root / source, filesystemError);
        } catch (...) {
            filesystemError = std::make_error_code(std::errc::invalid_argument);
        }
        if (filesystemError || !std::filesystem::is_regular_file(sourcePath)) {
            setError(error, "manifest-recording-missing",
                "Recording file is missing or inaccessible: " + sourceName);
            return false;
        }
        std::filesystem::path relative;
        if (!containedBy(root, sourcePath, relative)) {
            setError(error, "manifest-path-outside-root",
                "Recording path escapes the selected library folder: " + sourceName);
            return false;
        }
        if (!supportedAudioPath(sourcePath)) {
            setError(error, "manifest-recording-format",
                "Recording extension is not in the lossless audio allowlist: " + sourceName);
            return false;
        }
        std::string relativeName = pathUtf8(relative);
        std::replace(relativeName.begin(), relativeName.end(), '\\', '/');
        const std::string normalizedFile = lowerAscii(relativeName);
        if (!assignedFiles.insert(normalizedFile).second) {
            setError(error, "manifest-file-duplicate",
                "A source audio file may be assigned only once: " + sourceName);
            return false;
        }

        if (!stringValue(member(item, "take_id"), takeId, false,
                         "recording.take_id", parseError)) {
            setError(error, "manifest-recording-take", parseError);
            return false;
        }
        if (takeId.empty())
            takeId = pathUtf8(relative.stem());
        if (takeId.empty() || takeId.size() > 128) {
            setError(error, "manifest-recording-take",
                "Recording take_id must be non-empty and no longer than 128 bytes.");
            return false;
        }

        record.sourcePath = sourcePath;
        record.relativePath = relativeName;
        record.microphoneId = microphoneId;
        record.takeId = takeId;
        std::string assignmentEvent;
        if (record.kind == LibraryRecordingKind::Note) {
            if (!integerValue(member(item, "midi"), record.midi, 0,
                              true, "recording.midi", parseError) ||
                !integerValue(member(item, "velocity"), record.velocity, 0,
                              true, "recording.velocity", parseError) ||
                record.midi < 21 || record.midi > 108 ||
                record.velocity < 1 || record.velocity > 127) {
                setError(error, "manifest-note-range",
                    parseError.empty()
                        ? "Note recordings require MIDI 21-108 and velocity 1-127."
                        : parseError);
                return false;
            }
            assignmentEvent = "note";
        } else {
            if (!stringValue(member(item, "event_type"), record.eventType,
                             true, "recording.event_type", parseError)) {
                setError(error, "manifest-event-type", parseError);
                return false;
            }
            record.eventType = lowerAscii(record.eventType);
            if (!libraryEventTypeId(record.eventType, record.eventId)) {
                setError(error, "manifest-event-type",
                    "Unsupported acoustic event type: " + record.eventType);
                return false;
            }
            if (!integerValue(member(item, "midi"), record.midi, 0,
                              false, "recording.midi", parseError) ||
                !integerValue(member(item, "velocity"), record.velocity, 0,
                              false, "recording.velocity", parseError)) {
                setError(error, "manifest-event-identity", parseError);
                return false;
            }
            if ((record.midi != 0 &&
                 (record.midi < 21 || record.midi > 108)) ||
                (record.velocity != 0 &&
                 (record.velocity < 1 || record.velocity > 127))) {
                setError(error, "manifest-event-identity",
                    "Event MIDI must be zero or 21-108 and velocity zero or 1-127.");
                return false;
            }
            assignmentEvent = record.eventType;
        }

        const int kindNumber = record.kind == LibraryRecordingKind::Note ? 0 : 1;
        const Assignment identity(kindNumber, microphoneId, takeId,
                                   assignmentEvent, record.midi, record.velocity);
        if (!assignments.insert(identity).second) {
            setError(error, "manifest-assignment-duplicate",
                "Duplicate recording assignment for microphone/take/key/event: " +
                sourceName);
            return false;
        }

        std::string hashError;
        if (!sha256File(sourcePath, record.sha256, hashError)) {
            setError(error, "manifest-recording-hash",
                "Could not hash recording " + sourceName + ": " + hashError);
            return false;
        }
        parsed.recordings.push_back(std::move(record));
    }

    manifest = std::move(parsed);
    error = {};
    return true;
}

} // namespace fmvst::measurement
