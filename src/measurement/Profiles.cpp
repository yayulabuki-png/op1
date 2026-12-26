#include "src/measurement/Profiles.h"

#include <algorithm>
#include <charconv>
#include <cctype>
#include <fstream>
#include <map>
#include <regex>
#include <set>
#include <iterator>
#include <stdexcept>
#include <system_error>
#include <unordered_map>
#include <utility>

namespace fmvst::measurement {
namespace {

using MappingValue = std::pair<int, int>;

std::string lowerAscii(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(),
        [](unsigned char c) {
            return static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
        });
    return value;
}

std::string trim(std::string value) {
    const auto first = std::find_if_not(value.begin(), value.end(),
        [](unsigned char c) { return std::isspace(c) != 0; });
    if (first == value.end())
        return {};
    const auto last = std::find_if_not(value.rbegin(), value.rend(),
        [](unsigned char c) { return std::isspace(c) != 0; }).base();
    return std::string(first, last);
}

std::string normalizePathKey(std::string value) {
    std::replace(value.begin(), value.end(), '\\', '/');
    while (value.rfind("./", 0) == 0)
        value.erase(0, 2);
    return lowerAscii(value);
}

std::string pathUtf8(const std::filesystem::path& path) {
    const auto value = path.u8string();
    return std::string(value.begin(), value.end());
}

bool parseInteger(const std::string& text, int& value) {
    const std::string cleaned = trim(text);
    if (cleaned.empty())
        return false;
    const char* begin = cleaned.data();
    const char* end = begin + cleaned.size();
    const auto parsed = std::from_chars(begin, end, value);
    return parsed.ec == std::errc{} && parsed.ptr == end;
}

bool parseCsvRow(const std::string& line, std::vector<std::string>& fields) {
    fields.clear();
    std::string field;
    bool quoted = false;
    for (std::size_t i = 0; i < line.size(); ++i) {
        const char c = line[i];
        if (quoted) {
            if (c == '"') {
                if (i + 1 < line.size() && line[i + 1] == '"') {
                    field.push_back('"');
                    ++i;
                } else {
                    quoted = false;
                }
            } else {
                field.push_back(c);
            }
        } else if (c == ',' ) {
            fields.push_back(std::move(field));
            field.clear();
        } else if (c == '"' && field.empty()) {
            quoted = true;
        } else {
            field.push_back(c);
        }
    }
    if (quoted)
        return false;
    fields.push_back(std::move(field));
    return true;
}

bool isSupportedAudioExtension(const std::filesystem::path& path) {
    const std::string extension = lowerAscii(path.extension().string());
    static const char* values[] = {
        ".wav", ".wave", ".rf64", ".w64",
        ".aif", ".aiff", ".aifc", ".flac", ".caf", ".au", ".ncw"
    };
    return std::any_of(std::begin(values), std::end(values),
        [&extension](const char* value) { return extension == value; });
}

int parseMidiNote(const std::string& value) {
    int midi = -1;
    if (parseInteger(value, midi))
        return midi;
    return parseMeasurementNoteToken(value);
}

int parseVelocityOrLayer(const std::string& kind,
                         const std::string& rawValue) {
    int value = -1;
    if (!parseInteger(rawValue, value))
        throw std::runtime_error("invalid velocity/layer value: " + rawValue);
    return lowerAscii(kind) == "layer"
        ? measurementVelocityFromLayer(value)
        : normalizeMeasurementVelocity(value);
}

bool inferFromStem(const std::filesystem::path& path,
                   int& midi, int& velocity, std::string& reason) {
    const std::string stem = pathUtf8(path.stem());
    static const std::regex metaPattern(
        R"(INSPiano_Vel([0-9]{2})_(Cs|Ds|Fs|Gs|As|[A-G])(-?[0-9]+)_01)",
        std::regex_constants::icase);
    std::smatch match;
    if (std::regex_match(stem, match, metaPattern)) {
        int layer = 0;
        if (!parseInteger(match[1].str(), layer) ||
            layer < 1 || layer > 4) {
            reason = "Meta Piano velocity layer is outside 1-4";
            return false;
        }
        try {
            midi = parseMeasurementNoteToken(
                match[2].str() + match[3].str());
            velocity = measurementVelocityFromLayer(layer);
            if (midi < 21 || midi > 108)
                throw std::out_of_range("MIDI key outside the piano range 21-108");
            return true;
        } catch (const std::exception& error) {
            reason = error.what();
            return false;
        }
    }

    static const std::regex noteSuffixPattern(
        R"((.+?)[._-](v|vel|layer)([0-9]+))",
        std::regex_constants::icase);
    if (std::regex_match(stem, match, noteSuffixPattern)) {
        try {
            midi = parseMidiNote(match[1].str());
            velocity = parseVelocityOrLayer(match[2].str(), match[3].str());
            if (midi < 21 || midi > 108)
                throw std::out_of_range("MIDI key outside the piano range 21-108");
            return true;
        } catch (const std::exception&) {
            // Preserve the legacy parser's second numeric-MIDI spelling below.
        }
    }

    static const std::regex numericMidiPattern(
        R"((?:midi)?([0-9]+)[._-](v|vel|layer)([0-9]+))",
        std::regex_constants::icase);
    if (std::regex_match(stem, match, numericMidiPattern)) {
        try {
            midi = parseMidiNote(match[1].str());
            velocity = parseVelocityOrLayer(match[2].str(), match[3].str());
            if (midi < 21 || midi > 108)
                throw std::out_of_range("MIDI key outside the piano range 21-108");
            return true;
        } catch (const std::exception& error) {
            reason = error.what();
            return false;
        }
    }

    reason = pathUtf8(path.filename()) +
        ": cannot infer key/velocity; supply a CSV with file,midi,velocity";
    return false;
}

bool readMappingCsv(const std::filesystem::path& root,
                    const std::filesystem::path& mappingPath,
                    std::unordered_map<std::string, MappingValue>& output,
                    std::string& reason) {
    std::ifstream stream(mappingPath, std::ios::binary);
    if (!stream) {
        reason = "Could not open mapping CSV: " + pathUtf8(mappingPath);
        return false;
    }

    std::string line;
    if (!std::getline(stream, line)) {
        reason = "Mapping CSV is empty";
        return false;
    }
    if (line.size() >= 3 &&
        static_cast<unsigned char>(line[0]) == 0xef &&
        static_cast<unsigned char>(line[1]) == 0xbb &&
        static_cast<unsigned char>(line[2]) == 0xbf)
        line.erase(0, 3);
    if (!line.empty() && line.back() == '\r')
        line.pop_back();

    std::vector<std::string> headers;
    if (!parseCsvRow(line, headers)) {
        reason = "Mapping CSV header contains an unterminated quoted field";
        return false;
    }

    std::unordered_map<std::string, std::size_t> columns;
    for (std::size_t i = 0; i < headers.size(); ++i)
        columns.emplace(trim(headers[i]), i);
    if (columns.find("file") == columns.end() ||
        columns.find("midi") == columns.end() ||
        (columns.find("velocity") == columns.end() &&
         columns.find("layer") == columns.end())) {
        reason = "Mapping CSV requires file,midi and either velocity or layer";
        return false;
    }

    const auto rootAbsolute = std::filesystem::weakly_canonical(root);
    const std::size_t fileColumn = columns.at("file");
    const std::size_t midiColumn = columns.at("midi");
    const bool hasVelocity = columns.find("velocity") != columns.end();
    const std::size_t velocityColumn = hasVelocity
        ? columns.at("velocity") : columns.at("layer");
    std::uint64_t lineNumber = 1;
    std::vector<std::string> fields;

    while (std::getline(stream, line)) {
        ++lineNumber;
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.empty())
            continue;
        if (!parseCsvRow(line, fields)) {
            reason = "Mapping CSV line " + std::to_string(lineNumber) +
                " contains an unterminated quoted field";
            return false;
        }
        fields.resize(std::max(fields.size(), headers.size()));
        const std::string sourceName = trim(fields[fileColumn]);
        if (sourceName.empty())
            continue;

        std::string key;
        std::filesystem::path source(sourceName);
        if (source.is_absolute()) {
            std::error_code ec;
            const auto absolute = std::filesystem::weakly_canonical(source, ec);
            if (ec) {
                reason = "Could not resolve mapping path: " + sourceName;
                return false;
            }
            const auto relative = absolute.lexically_relative(rootAbsolute);
            if (relative.empty() || relative.is_absolute() ||
                (!relative.empty() && *relative.begin() == "..")) {
                reason = "Mapping file path is outside input folder: " + sourceName;
                return false;
            }
            key = normalizePathKey(pathUtf8(relative));
        } else {
            key = normalizePathKey(sourceName);
        }

        int midi = -1;
        if (!parseInteger(fields[midiColumn], midi) || midi < 21 || midi > 108) {
            reason = "MIDI key is invalid or outside 21-108 on CSV line " +
                std::to_string(lineNumber);
            return false;
        }
        int velocity = -1;
        int rawValue = -1;
        if (!parseInteger(fields[velocityColumn], rawValue)) {
            reason = "Velocity/layer value is missing or invalid on CSV line " +
                std::to_string(lineNumber);
            return false;
        }
        try {
            velocity = hasVelocity
                ? normalizeMeasurementVelocity(rawValue)
                : measurementVelocityFromLayer(rawValue);
        } catch (const std::exception& error) {
            reason = "CSV line " + std::to_string(lineNumber) + ": " + error.what();
            return false;
        }

        if (!output.emplace(key, MappingValue{midi, velocity}).second) {
            reason = "Duplicate mapping entry: " + sourceName;
            return false;
        }
    }
    return true;
}

} // namespace

int normalizeMeasurementVelocity(int value) {
    if (value < 1 || value > 127)
        throw std::out_of_range("velocity must be in the MIDI range 1-127");
    return value;
}

int measurementVelocityFromLayer(int value) {
    if (value >= 1 && value <= 4)
        return value * 32 - 16;
    if (value >= 16 && value <= 32)
        return 16;
    if (value >= 33 && value <= 64)
        return 48;
    if (value >= 65 && value <= 96)
        return 80;
    if (value >= 97 && value <= 127)
        return 112;
    throw std::out_of_range("invalid velocity/layer value: " +
                            std::to_string(value));
}

int parseMeasurementNoteToken(const std::string& token) {
    static const std::regex notePattern(
        R"((Cs|Ds|Fs|Gs|As|[A-G])(-?[0-9]+))",
        std::regex_constants::icase);
    std::smatch match;
    if (!std::regex_match(token, match, notePattern))
        throw std::invalid_argument("cannot read note name from " + token);
    const std::string name = lowerAscii(match[1].str());
    static const std::map<std::string, int> semitones {
        {"c", 0}, {"cs", 1}, {"d", 2}, {"ds", 3}, {"e", 4}, {"f", 5},
        {"fs", 6}, {"g", 7}, {"gs", 8}, {"a", 9}, {"as", 10}, {"b", 11}
    };
    const auto note = semitones.find(name);
    int octave = 0;
    if (note == semitones.end() || !parseInteger(match[2].str(), octave))
        throw std::invalid_argument("invalid note token " + token);
    const long long midi = (static_cast<long long>(octave) + 1) * 12 + note->second;
    if (midi < 0 || midi > 127)
        throw std::out_of_range("note token is outside MIDI range 0-127: " + token);
    return static_cast<int>(midi);
}

ProfileScanResult discoverAudioProfiles(
    const ProfileScanOptions& options,
    const ProfileScanCallback& progress,
    const std::atomic<bool>* cancel) {
    ProfileScanResult result;
    std::error_code ec;
    if (options.inputFolder.empty() ||
        !std::filesystem::is_directory(options.inputFolder, ec) || ec) {
        result.errors.push_back("Input folder does not exist or is not a directory.");
        return result;
    }

    const auto root = std::filesystem::weakly_canonical(options.inputFolder, ec);
    if (ec) {
        result.errors.push_back("Could not resolve input folder: " +
                                pathUtf8(options.inputFolder));
        return result;
    }

    std::unordered_map<std::string, MappingValue> mapping;
    if (options.mappingCsv.has_value()) {
        std::string reason;
        if (!readMappingCsv(root, *options.mappingCsv, mapping, reason)) {
            result.errors.push_back(std::move(reason));
            return result;
        }
    }

    ProfileScanProgress state;
    state.stage = "Scanning audio files";
    auto notify = [&] {
        if (progress)
            progress(state);
    };
    notify();

    std::vector<std::filesystem::path> audioFiles;
    std::filesystem::recursive_directory_iterator iterator(
        root, std::filesystem::directory_options::skip_permission_denied, ec);
    const std::filesystem::recursive_directory_iterator end;
    while (!ec && iterator != end) {
        if (cancel != nullptr && cancel->load(std::memory_order_relaxed)) {
            result.cancelled = true;
            state.stage = "Cancelled";
            notify();
            return result;
        }
        std::error_code fileError;
        if (iterator->is_regular_file(fileError) && !fileError &&
            isSupportedAudioExtension(iterator->path())) {
            audioFiles.push_back(iterator->path());
            if (audioFiles.size() > options.maximumAudioFiles) {
                result.errors.push_back(
                    "The library contains more than the configured " +
                    std::to_string(options.maximumAudioFiles) +
                    " audio files. Increase the scan limit only after reviewing "
                    "the library contents.");
                return result;
            }
        }
        iterator.increment(ec);
    }
    if (ec) {
        result.errors.push_back("Folder scan failed: " + ec.message());
        return result;
    }

    std::sort(audioFiles.begin(), audioFiles.end(),
        [&root](const auto& left, const auto& right) {
            return pathUtf8(left.lexically_relative(root)) <
                   pathUtf8(right.lexically_relative(root));
        });

    state.totalFiles = audioFiles.size();
    state.stage = "Mapping note recordings";
    notify();

    std::set<std::pair<int, int>> assignedProfiles;
    for (const auto& source : audioFiles) {
        if (cancel != nullptr && cancel->load(std::memory_order_relaxed)) {
            result.cancelled = true;
            state.stage = "Cancelled";
            notify();
            return result;
        }
        const auto relative = source.lexically_relative(root);
        const std::string relativeName = pathUtf8(relative);
        const std::string relativeKey = normalizePathKey(relativeName);
        state.currentFile = relativeName;
        ++state.completedFiles;

        int midi = -1;
        int velocity = -1;
        bool mapped = false;
        if (options.mappingCsv.has_value()) {
            auto entry = mapping.find(relativeKey);
            if (entry == mapping.end())
                entry = mapping.find(normalizePathKey(pathUtf8(source.filename())));
            if (entry != mapping.end()) {
                midi = entry->second.first;
                velocity = entry->second.second;
                mapped = true;
            }
        } else {
            std::string reason;
            mapped = inferFromStem(source, midi, velocity, reason);
            if (!mapped && result.errors.size() < 30)
                result.errors.push_back(std::move(reason));
        }

        if (mapped) {
            if (!assignedProfiles.emplace(midi, velocity).second) {
                if (result.errors.size() < 30) {
                    result.errors.push_back(
                        "More than one recording maps to MIDI " +
                        std::to_string(midi) + " velocity " +
                        std::to_string(velocity) + ".");
                }
            } else {
                result.profiles.push_back(
                    AudioProfile{source, relativeName, midi, velocity});
                ++state.mappedProfiles;
            }
        }
        state.failedFiles = result.errors.size();
        notify();
    }

    if (!result.errors.empty())
        return result;
    if (result.profiles.empty()) {
        result.errors.push_back(
            "No mapped supported lossless audio profiles were found in the selected folder.");
        return result;
    }

    state.stage = "Profile discovery complete";
    state.currentFile.clear();
    notify();
    result.success = true;
    return result;
}

} // namespace fmvst::measurement
