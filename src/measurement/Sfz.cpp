#include "src/measurement/Sfz.h"

#include "src/measurement/AudioFile.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <limits>
#include <map>
#include <regex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

namespace fmvst::measurement {
namespace {

constexpr std::uint64_t kMaximumSfzTextBytes = 128ull * 1024 * 1024;
constexpr std::size_t kMaximumIncludeDepth = 16;
constexpr int kMinimumMidi = 21;
constexpr int kMaximumMidi = 108;
constexpr double kPi = 3.1415926535897932384626433832795;
constexpr double kKaiserBeta = 5.0;
constexpr std::uint64_t kMaximumExpandedProfiles = 100000;

using OpcodeMap = std::unordered_map<std::string, std::string>;

void addError(SfzMapResult& result, std::string message) {
    if (result.errors.size() < 30)
        result.errors.push_back(std::move(message));
}

std::string pathUtf8(const std::filesystem::path& path) {
    const auto value = path.u8string();
    return std::string(value.begin(), value.end());
}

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

bool isWithin(const std::filesystem::path& child,
              const std::filesystem::path& root) {
    const auto relative = child.lexically_relative(root);
    if (relative.empty() || relative.is_absolute())
        return false;
    const auto first = relative.begin();
    return first == relative.end() || *first != "..";
}

bool readTextFile(const std::filesystem::path& path,
                  std::uint64_t maximumBytes, std::string& text,
                  std::string& error) {
    std::error_code ec;
    const auto bytes = std::filesystem::file_size(path, ec);
    if (ec) {
        error = "Could not inspect SFZ source file: " + pathUtf8(path);
        return false;
    }
    if (bytes > maximumBytes) {
        error = "SFZ source exceeds the 128 MiB parser limit: " + pathUtf8(path);
        return false;
    }
    std::ifstream stream(path, std::ios::binary);
    if (!stream) {
        error = "Could not open SFZ source file: " + pathUtf8(path);
        return false;
    }
    text.assign(std::istreambuf_iterator<char>(stream),
                std::istreambuf_iterator<char>());
    if (!stream.eof() && stream.fail()) {
        error = "Could not read SFZ source file: " + pathUtf8(path);
        return false;
    }
    if (text.size() >= 3 &&
        static_cast<unsigned char>(text[0]) == 0xef &&
        static_cast<unsigned char>(text[1]) == 0xbb &&
        static_cast<unsigned char>(text[2]) == 0xbf)
        text.erase(0, 3);
    return true;
}

bool stripComments(const std::string& source, std::string& output,
                   std::string& error) {
    output.clear();
    output.reserve(source.size());
    char quote = 0;
    bool escaped = false;
    bool blockComment = false;
    bool lineComment = false;
    for (std::size_t i = 0; i < source.size(); ++i) {
        const char ch = source[i];
        const char next = i + 1 < source.size() ? source[i + 1] : '\0';
        if (lineComment) {
            if (ch == '\n') {
                output.push_back(ch);
                lineComment = false;
            }
            continue;
        }
        if (blockComment) {
            if (ch == '*' && next == '/') {
                blockComment = false;
                ++i;
            } else if (ch == '\n') {
                output.push_back(ch);
            }
            continue;
        }
        if (quote != 0) {
            output.push_back(ch);
            if (escaped) {
                escaped = false;
            } else if (ch == '\\') {
                escaped = true;
            } else if (ch == quote) {
                quote = 0;
            }
            continue;
        }
        if (ch == '"' || ch == '\'') {
            quote = ch;
            output.push_back(ch);
        } else if (ch == '/' && next == '/') {
            lineComment = true;
            ++i;
        } else if (ch == '/' && next == '*') {
            blockComment = true;
            ++i;
        } else {
            output.push_back(ch);
        }
    }
    if (blockComment) {
        error = "SFZ contains an unterminated /* comment */ block";
        return false;
    }
    return true;
}

bool loadTextWithIncludes(const std::filesystem::path& input,
                          const std::filesystem::path& root,
                          std::vector<std::filesystem::path>& active,
                          std::string& expanded,
                          std::string& error,
                          std::uint64_t& bytesRead) {
    std::error_code ec;
    const auto resolved = std::filesystem::weakly_canonical(input, ec);
    if (ec || !isWithin(resolved, root)) {
        error = "SFZ include escapes the selected library folder: " +
            pathUtf8(input);
        return false;
    }
    if (std::find(active.begin(), active.end(), resolved) != active.end()) {
        error = "recursive SFZ #include cycle: " + pathUtf8(resolved);
        return false;
    }
    if (active.size() >= kMaximumIncludeDepth) {
        error = "SFZ include nesting exceeds 16 files";
        return false;
    }

    std::string source;
    if (!readTextFile(resolved, kMaximumSfzTextBytes, source, error))
        return false;
    bytesRead += source.size();
    if (bytesRead > kMaximumSfzTextBytes) {
        error = "Expanded SFZ sources exceed the 128 MiB parser limit";
        return false;
    }

    active.push_back(resolved);
    std::istringstream lines(source);
    std::string line;
    const std::regex includePattern(
        R"(^\s*#include\s+["']([^"']+)["']\s*$)",
        std::regex_constants::icase);
    const std::regex macroPattern(
        R"(^\s*#(?:define|undef)\b)",
        std::regex_constants::icase);
    while (std::getline(lines, line)) {
        std::smatch match;
        if (std::regex_match(line, match, includePattern)) {
            const auto includePath = resolved.parent_path() /
                std::filesystem::u8path(match[1].str());
            if (!loadTextWithIncludes(includePath, root, active,
                                      expanded, error, bytesRead)) {
                active.pop_back();
                return false;
            }
            expanded.push_back('\n');
        } else if (std::regex_search(line, macroPattern)) {
            error = "SFZ #define/#undef macros are not supported; expand the map "
                    "with your SFZ editor and retry.";
            active.pop_back();
            return false;
        } else {
            expanded += line;
            expanded.push_back('\n');
        }
    }
    active.pop_back();
    return true;
}

bool parseFiniteDouble(const std::string& value, double& result) {
    try {
        std::size_t consumed = 0;
        result = std::stod(trim(value), &consumed);
        return consumed == trim(value).size() && std::isfinite(result);
    } catch (...) {
        return false;
    }
}

bool parseInteger(const std::string& value, std::int64_t& result) {
    try {
        const std::string cleaned = trim(value);
        std::size_t consumed = 0;
        const double parsed = std::stod(cleaned, &consumed);
        if (consumed != cleaned.size() || !std::isfinite(parsed) ||
            parsed < static_cast<double>(std::numeric_limits<std::int64_t>::min()) ||
            parsed > static_cast<double>(std::numeric_limits<std::int64_t>::max()))
            return false;
        result = static_cast<std::int64_t>(parsed);
        return true;
    } catch (...) {
        return false;
    }
}

bool parseMidiKey(const std::string& text, const char* label, int& result,
                  std::string& error) {
    const std::string value = trim(text);
    std::int64_t numeric = 0;
    if (parseInteger(value, numeric)) {
        if (numeric < 0 || numeric > 127) {
            error = std::string("invalid SFZ ") + label + ": " + value;
            return false;
        }
        result = static_cast<int>(numeric);
        return true;
    }
    static const std::regex notePattern(
        R"(^([A-Ga-g])([#b]?)(-?[0-9]+)$)");
    std::smatch match;
    if (!std::regex_match(value, match, notePattern)) {
        error = std::string("invalid SFZ ") + label + ": " + value;
        return false;
    }
    const std::string letter = lowerAscii(match[1].str());
    const std::string accidental = match[2].str();
    std::int64_t octave = 0;
    if (!parseInteger(match[3].str(), octave)) {
        error = std::string("invalid SFZ ") + label + ": " + value;
        return false;
    }
    static const std::map<std::string, int> semitones {
        {"c", 0}, {"d", 2}, {"e", 4}, {"f", 5},
        {"g", 7}, {"a", 9}, {"b", 11}
    };
    const int semitone = semitones.at(letter) +
        (accidental == "#" ? 1 : (accidental == "b" ? -1 : 0));
    const std::int64_t midi = (octave + 1) * 12 + semitone;
    if (midi < 0 || midi > 127) {
        error = std::string("invalid SFZ ") + label + ": " + value;
        return false;
    }
    result = static_cast<int>(midi);
    return true;
}

std::unordered_map<std::string, std::string> parseOpcodePairs(
    const std::string& text) {
    static const std::regex opcodeStart(
        R"((^|\s)([A-Za-z_][A-Za-z0-9_]*)\s*=)");
    std::vector<std::pair<std::size_t, std::string>> starts;
    for (std::sregex_iterator it(text.begin(), text.end(), opcodeStart), end;
         it != end; ++it) {
        const auto& match = *it;
        const std::size_t valueStart =
            static_cast<std::size_t>(match.position() + match.length());
        starts.emplace_back(valueStart, lowerAscii(match[2].str()));
    }
    std::unordered_map<std::string, std::string> result;
    for (std::size_t i = 0; i < starts.size(); ++i) {
        const std::size_t begin = starts[i].first;
        const std::size_t end = i + 1 < starts.size()
            ? static_cast<std::size_t>(
                std::sregex_iterator(text.begin() + static_cast<std::ptrdiff_t>(begin),
                                     text.end(), opcodeStart)->position()) + begin
            : text.size();
        std::string value = trim(text.substr(begin, end - begin));
        if (value.size() >= 2 &&
            ((value.front() == '"' && value.back() == '"') ||
             (value.front() == '\'' && value.back() == '\''))) {
            value = value.substr(1, value.size() - 2);
        }
        result[starts[i].second] = std::move(value);
    }
    return result;
}

void mergeOpcodes(OpcodeMap& destination, const OpcodeMap& source) {
    static const std::set<std::string> additive {
        "volume", "tune", "transpose"
    };
    for (const auto& item : source) {
        const auto existing = destination.find(item.first);
        if (additive.count(item.first) != 0 && existing != destination.end()) {
            double oldValue = 0.0;
            double newValue = 0.0;
            if (!parseFiniteDouble(existing->second, oldValue) ||
                !parseFiniteDouble(item.second, newValue)) {
                destination[item.first] = "invalid";
            } else {
                destination[item.first] = std::to_string(oldValue + newValue);
            }
        } else {
            destination[item.first] = item.second;
        }
    }
}

bool resolveSamplePath(const std::string& sampleName,
                       const std::string& defaultPath,
                       const std::filesystem::path& sfzPath,
                       const std::filesystem::path& root,
                       std::filesystem::path& resolved,
                       std::string& error) {
    std::string portable = sampleName;
    std::replace(portable.begin(), portable.end(), '\\', '/');
    const auto token = std::filesystem::u8path(portable);
    std::filesystem::path candidate;
    if (token.is_absolute()) {
        candidate = token;
    } else {
        const auto defaultToken = std::filesystem::u8path(defaultPath);
        candidate = sfzPath.parent_path() / defaultToken / token;
    }
    std::error_code ec;
    resolved = std::filesystem::weakly_canonical(candidate, ec);
    if (ec || !isWithin(resolved, root)) {
        error = "SFZ sample path escapes the selected folder: " + sampleName;
        return false;
    }
    if (!std::filesystem::is_regular_file(resolved, ec) || ec) {
        error = "SFZ sample is missing: " + sampleName +
                " (resolved to " + pathUtf8(resolved) + ")";
        return false;
    }
    return true;
}

bool parseRegions(const std::string& text,
                  const std::filesystem::path& sfzPath,
                  const std::filesystem::path& root,
                  std::vector<SfzRegion>& regions,
                  std::string& error) {
    std::string clean;
    if (!stripComments(text, clean, error))
        return false;

    OpcodeMap control;
    OpcodeMap globalOps;
    OpcodeMap masterOps;
    OpcodeMap groupOps;
    OpcodeMap regionOps;
    bool regionActive = false;
    std::string scope;

    const std::set<std::string> regionOpcodes {
        "sample", "trigger", "pitch_keycenter", "key", "lokey", "hikey",
        "lovel", "hivel", "tune", "transpose", "volume", "offset"
    };
    const std::set<std::string> metadataOpcodes {
        "label", "group_label", "region_label"
    };

    auto finishRegion = [&]() -> bool {
        if (!regionActive)
            return true;
        regionActive = false;
        const auto& op = regionOps;
        const auto sampleIt = op.find("sample");
        const std::string sampleName = sampleIt == op.end()
            ? std::string{} : trim(sampleIt->second);
        if (sampleName.empty() || lowerAscii(sampleName) == "*silence" ||
            lowerAscii(sampleName) == "*default")
            return true;

        const auto triggerIt = op.find("trigger");
        const std::string trigger = triggerIt == op.end()
            ? "attack" : lowerAscii(trim(triggerIt->second));
        if (trigger == "release")
            return true;
        if (trigger != "attack") {
            error = "SFZ region " + sampleName +
                " uses unsupported trigger=" + trigger +
                "; only static attack regions are measured.";
            return false;
        }

        std::vector<std::string> dynamic;
        for (const auto& item : op) {
            if (item.first == "seq_length" || item.first == "seq_position" ||
                item.first == "lorand" || item.first == "hirand" ||
                item.first.rfind("sw_", 0) == 0)
                dynamic.push_back(item.first);
        }
        if (!dynamic.empty()) {
            std::sort(dynamic.begin(), dynamic.end());
            std::ostringstream message;
            message << "SFZ region " << sampleName
                    << " uses dynamic selection (";
            for (std::size_t i = 0; i < dynamic.size(); ++i) {
                if (i) message << ", ";
                message << dynamic[i];
            }
            message << "); round-robin/switch maps must be flattened to static regions first.";
            error = message.str();
            return false;
        }

        std::vector<std::string> unsupported;
        for (const auto& item : op) {
            if (regionOpcodes.count(item.first) == 0 &&
                metadataOpcodes.count(item.first) == 0)
                unsupported.push_back(item.first);
        }
        if (!unsupported.empty()) {
            std::sort(unsupported.begin(), unsupported.end());
            std::ostringstream message;
            message << "SFZ region " << sampleName
                    << " uses unsupported audio/playback opcodes: ";
            for (std::size_t i = 0; i < unsupported.size(); ++i) {
                if (i) message << ", ";
                message << unsupported[i];
            }
            message << ". This measurement path supports only static sample/key/velocity/"
                       "tune/transpose/volume/offset regions.";
            error = message.str();
            return false;
        }

        SfzRegion region;
        region.sampleName = sampleName;
        const auto pitch = op.find("pitch_keycenter");
        const auto key = op.find("key");
        if (pitch != op.end()) {
            if (!parseMidiKey(pitch->second, "pitch_keycenter",
                              region.rootKey, error))
                return false;
        } else if (key != op.end()) {
            if (!parseMidiKey(key->second, "key", region.rootKey, error))
                return false;
        } else {
            error = "SFZ region " + sampleName +
                " has no pitch_keycenter/key opcode.";
            return false;
        }

        if (key != op.end()) {
            int keyValue = 0;
            if (!parseMidiKey(key->second, "key", keyValue, error))
                return false;
            region.lowKey = keyValue;
            region.highKey = keyValue;
        } else {
            region.lowKey = 0;
            region.highKey = 127;
        }
        const auto lowKey = op.find("lokey");
        const auto highKey = op.find("hikey");
        if (lowKey != op.end() &&
            !parseMidiKey(lowKey->second, "lokey", region.lowKey, error))
            return false;
        if (highKey != op.end() &&
            !parseMidiKey(highKey->second, "hikey", region.highKey, error))
            return false;
        region.lowKey = std::max(kMinimumMidi, region.lowKey);
        region.highKey = std::min(kMaximumMidi, region.highKey);
        if (region.rootKey < kMinimumMidi || region.rootKey > kMaximumMidi) {
            error = "SFZ root key is outside supported MIDI 21-108: " + sampleName;
            return false;
        }
        if (region.lowKey > region.highKey)
            return true;

        const auto lowVelocity = op.find("lovel");
        const auto highVelocity = op.find("hivel");
        std::int64_t parsedVelocity = 0;
        if (lowVelocity != op.end()) {
            if (!parseInteger(lowVelocity->second, parsedVelocity)) {
                error = "SFZ has an invalid low velocity: " + sampleName;
                return false;
            }
            region.lowVelocity = static_cast<int>(parsedVelocity);
        }
        if (highVelocity != op.end()) {
            if (!parseInteger(highVelocity->second, parsedVelocity)) {
                error = "SFZ has an invalid high velocity: " + sampleName;
                return false;
            }
            region.highVelocity = static_cast<int>(parsedVelocity);
        }
        region.lowVelocity = std::max(1, region.lowVelocity);
        region.highVelocity = std::min(127, region.highVelocity);
        if (region.lowVelocity > region.highVelocity) {
            error = "SFZ has an invalid velocity range: " + sampleName;
            return false;
        }

        const auto tune = op.find("tune");
        const auto transpose = op.find("transpose");
        const auto volume = op.find("volume");
        if (tune != op.end() &&
            !parseFiniteDouble(tune->second, region.tuneCents)) {
            error = "SFZ region has non-finite tune: " + sampleName;
            return false;
        }
        if (transpose != op.end() &&
            !parseFiniteDouble(transpose->second, region.transpose)) {
            error = "SFZ region has non-finite transpose: " + sampleName;
            return false;
        }
        if (volume != op.end() &&
            !parseFiniteDouble(volume->second, region.volumeDb)) {
            error = "SFZ region has non-finite volume: " + sampleName;
            return false;
        }
        const auto offset = op.find("offset");
        if (offset != op.end()) {
            std::int64_t parsedOffset = 0;
            if (!parseInteger(offset->second, parsedOffset) || parsedOffset < 0) {
                error = "SFZ region has a negative or invalid sample offset: " + sampleName;
                return false;
            }
            region.offset = static_cast<std::uint64_t>(parsedOffset);
        }
        const auto defaultPath = control.find("default_path");
        if (!resolveSamplePath(sampleName,
                defaultPath == control.end() ? "" : defaultPath->second,
                sfzPath, root, region.sample, error))
            return false;
        region.regionIndex = regions.size();
        regions.push_back(std::move(region));
        return true;
    };

    auto changeScope = [&](const std::string& nextScope) -> bool {
        if (nextScope == "region") {
            if (!finishRegion())
                return false;
            regionOps.clear();
            mergeOpcodes(regionOps, globalOps);
            mergeOpcodes(regionOps, masterOps);
            mergeOpcodes(regionOps, groupOps);
            regionActive = true;
            scope = "region";
        } else if (nextScope == "global") {
            if (!finishRegion())
                return false;
            globalOps.clear();
            masterOps.clear();
            groupOps.clear();
            scope = "global";
        } else if (nextScope == "master") {
            if (!finishRegion())
                return false;
            masterOps.clear();
            groupOps.clear();
            scope = "master";
        } else if (nextScope == "group") {
            if (!finishRegion())
                return false;
            groupOps.clear();
            scope = "group";
        } else if (nextScope == "control") {
            if (!finishRegion())
                return false;
            scope = "control";
        } else {
            if (!finishRegion())
                return false;
            scope = "ignore";
        }
        return true;
    };

    auto applySegment = [&](const std::string& segment) {
        const auto values = parseOpcodePairs(segment);
        if (values.empty())
            return;
        if (scope == "control")
            mergeOpcodes(control, values);
        else if (scope == "global")
            mergeOpcodes(globalOps, values);
        else if (scope == "master")
            mergeOpcodes(masterOps, values);
        else if (scope == "group")
            mergeOpcodes(groupOps, values);
        else if (scope == "region" && regionActive)
            mergeOpcodes(regionOps, values);
    };

    const std::regex tagPattern(R"(<([A-Za-z_][A-Za-z0-9_]*)>)");
    std::istringstream lineStream(clean);
    std::string line;
    while (std::getline(lineStream, line)) {
        std::size_t cursor = 0;
        for (std::sregex_iterator it(line.begin(), line.end(), tagPattern), end;
             it != end; ++it) {
            const auto& match = *it;
            const auto position = static_cast<std::size_t>(match.position());
            applySegment(line.substr(cursor, position - cursor));
            if (!changeScope(lowerAscii(match[1].str())))
                return false;
            cursor = position + static_cast<std::size_t>(match.length());
        }
        if (cursor < line.size())
            applySegment(line.substr(cursor));
    }
    if (!finishRegion())
        return false;
    if (regions.empty()) {
        error = "SFZ contains no supported attack regions with readable samples.";
        return false;
    }
    return true;
}

std::uint32_t greatestCommonDivisor(std::uint32_t a, std::uint32_t b) {
    while (b != 0) {
        const auto remainder = a % b;
        a = b;
        b = remainder;
    }
    return a;
}

void limitFraction(double value, std::uint32_t maximumRate,
                   std::uint32_t& numerator, std::uint32_t& denominator) {
    // Bound both sides of the rational ratio. Fraction.limit_denominator()
    // only limits the denominator, which can still produce a huge numerator
    // for upward pitch shifts and exceed the polyphase filter's tap budget.
    if (!std::isfinite(value) || value <= 0.0 || maximumRate == 0) {
        numerator = 0;
        denominator = 0;
        return;
    }
    if (value > static_cast<double>(maximumRate)) {
        // Preserve an explicitly unsupported value so the resampler's normal
        // range check rejects it instead of silently clamping the pitch.
        numerator = maximumRate == std::numeric_limits<std::uint32_t>::max()
            ? maximumRate : maximumRate + 1u;
        denominator = 1;
        return;
    }

    std::uint32_t denominatorLimit = maximumRate;
    if (value > 1.0) {
        denominatorLimit = std::min(
            maximumRate,
            static_cast<std::uint32_t>(std::floor(
                static_cast<double>(maximumRate) / value)));
        if (denominatorLimit == 0) {
            numerator = maximumRate == std::numeric_limits<std::uint32_t>::max()
                ? maximumRate : maximumRate + 1u;
            denominator = 1;
            return;
        }
    }

    std::uint64_t p0 = 0, q0 = 1, p1 = 1, q1 = 0;
    double x = value;
    for (int iteration = 0; iteration < 64; ++iteration) {
        const auto a = static_cast<std::uint64_t>(std::floor(x));
        const std::uint64_t p2 = a * p1 + p0;
        const std::uint64_t q2 = a * q1 + q0;
        if (q2 > denominatorLimit ||
            p2 > std::numeric_limits<std::uint32_t>::max())
            break;
        p0 = p1; q0 = q1;
        p1 = p2; q1 = q2;
        const double fraction = x - static_cast<double>(a);
        if (fraction < 1e-14)
            break;
        x = 1.0 / fraction;
    }
    if (q1 == 0) {
        numerator = static_cast<std::uint32_t>(
            std::clamp(value, 1.0, static_cast<double>(maximumRate)));
        denominator = 1;
        return;
    }
    const std::uint64_t k = (denominatorLimit - q0) / q1;
    const std::uint64_t bound1P = p0 + k * p1;
    const std::uint64_t bound1Q = q0 + k * q1;
    const double bound1Error = std::abs(
        value - static_cast<double>(bound1P) / bound1Q);
    const double bound2Error = std::abs(
        value - static_cast<double>(p1) / q1);
    if (bound1Error < bound2Error) {
        numerator = static_cast<std::uint32_t>(bound1P);
        denominator = static_cast<std::uint32_t>(bound1Q);
    } else {
        numerator = static_cast<std::uint32_t>(p1);
        denominator = static_cast<std::uint32_t>(q1);
    }
    const auto divisor = greatestCommonDivisor(numerator, denominator);
    numerator /= divisor;
    denominator /= divisor;
}

double besselI0(double value) noexcept {
    const double x = std::abs(value);
    if (x < 3.75) {
        const double y = (x / 3.75) * (x / 3.75);
        return 1.0 + y * (3.5156229 + y * (3.0899424 +
            y * (1.2067492 + y * (0.2659732 +
            y * (0.0360768 + y * 0.0045813)))));
    }
    const double y = 3.75 / x;
    return (std::exp(x) / std::sqrt(x)) *
        (0.39894228 + y * (0.01328592 + y * (0.00225319 +
        y * (-0.00157565 + y * (0.00916281 + y * (-0.02057706 +
        y * (0.02635537 + y * (-0.01647633 + y * 0.00392377))))))));
}

double sinc(double value) noexcept {
    if (std::abs(value) < 1e-14)
        return 1.0;
    const double angle = kPi * value;
    return std::sin(angle) / angle;
}

bool resamplePolyphase(const std::vector<double>& source,
                       std::uint32_t channels,
                       std::uint32_t up, std::uint32_t down,
                       std::uint64_t maxFrames,
                       std::vector<double>& output,
                       std::string& error,
                       const std::atomic<bool>* cancel) {
    if (channels == 0 || up == 0 || down == 0 ||
        source.size() % channels != 0) {
        error = "invalid SFZ resampling ratio or channel buffer";
        return false;
    }
    const std::uint64_t inputFrames = source.size() / channels;
    const std::uint64_t outputFrames =
        (inputFrames * static_cast<std::uint64_t>(down) + up - 1) / up;
    if (outputFrames == 0 || outputFrames > maxFrames ||
        outputFrames > std::numeric_limits<std::size_t>::max() / channels) {
        error = "pitch-shifted SFZ sample exceeds the per-profile memory budget";
        return false;
    }
    const std::uint64_t maximumRate = std::max(up, down);
    if (maximumRate > 8192) {
        error = "pitch ratio is outside the supported SFZ resampler range";
        return false;
    }
    const std::int64_t halfLength = static_cast<std::int64_t>(10 * maximumRate);
    const double normalizer = besselI0(kKaiserBeta);
    const double scale = static_cast<double>(up) /
        static_cast<double>(maximumRate);

    output.assign(static_cast<std::size_t>(outputFrames) * channels, 0.0);
    for (std::uint64_t frame = 0; frame < outputFrames; ++frame) {
        if (cancel != nullptr && (frame & 4095u) == 0u &&
            cancel->load(std::memory_order_relaxed)) {
            output.clear();
            error = "SFZ rendering was cancelled";
            return false;
        }
        const std::int64_t time = static_cast<std::int64_t>(frame) * down;
        const std::int64_t minSource = std::max<std::int64_t>(
            0, (time - halfLength + static_cast<std::int64_t>(up) - 1) / up);
        const std::int64_t maxSource = std::min<std::int64_t>(
            static_cast<std::int64_t>(inputFrames) - 1,
            (time + halfLength) / static_cast<std::int64_t>(up));
        for (std::uint32_t channel = 0; channel < channels; ++channel) {
            double sum = 0.0;
            for (std::int64_t sourceFrame = minSource;
                 sourceFrame <= maxSource; ++sourceFrame) {
                const std::int64_t offset = time -
                    sourceFrame * static_cast<std::int64_t>(up);
                const double normalized = static_cast<double>(offset) /
                    static_cast<double>(halfLength);
                const double window = besselI0(
                    kKaiserBeta * std::sqrt(std::max(0.0, 1.0 - normalized * normalized))) /
                    normalizer;
                const double coefficient = scale *
                    sinc(static_cast<double>(offset) /
                         static_cast<double>(maximumRate)) * window;
                sum += source[static_cast<std::size_t>(sourceFrame) * channels + channel] *
                    coefficient;
            }
            output[static_cast<std::size_t>(frame) * channels + channel] = sum;
        }
    }
    return true;
}

void writeLe16(std::ostream& stream, std::uint16_t value) {
    const unsigned char bytes[2] = {
        static_cast<unsigned char>(value & 0xffu),
        static_cast<unsigned char>((value >> 8) & 0xffu)
    };
    stream.write(reinterpret_cast<const char*>(bytes), sizeof(bytes));
}

void writeLe32(std::ostream& stream, std::uint32_t value) {
    const unsigned char bytes[4] = {
        static_cast<unsigned char>(value & 0xffu),
        static_cast<unsigned char>((value >> 8) & 0xffu),
        static_cast<unsigned char>((value >> 16) & 0xffu),
        static_cast<unsigned char>((value >> 24) & 0xffu)
    };
    stream.write(reinterpret_cast<const char*>(bytes), sizeof(bytes));
}

void writeLe64(std::ostream& stream, std::uint64_t value) {
    unsigned char bytes[8] {};
    for (unsigned i = 0; i < 8; ++i)
        bytes[i] = static_cast<unsigned char>((value >> (i * 8)) & 0xffu);
    stream.write(reinterpret_cast<const char*>(bytes), sizeof(bytes));
}

bool writeFloat64Wave(const std::filesystem::path& path,
                      const std::vector<double>& samples,
                      std::uint32_t sampleRate,
                      std::uint32_t channels,
                      std::uint64_t maximumBytes,
                      std::uint64_t& bytesWritten,
                      std::string& error) {
    if (channels == 0 || samples.size() % channels != 0) {
        error = "invalid transformed sample buffer";
        return false;
    }
    const std::uint64_t dataBytes =
        static_cast<std::uint64_t>(samples.size()) * sizeof(double);
    constexpr std::uint64_t headerBytes = 44;
    if (dataBytes + headerBytes > maximumBytes ||
        dataBytes > std::numeric_limits<std::uint32_t>::max() - 36) {
        error = "transformed SFZ WAV exceeds the 256 MiB or RIFF size limit";
        return false;
    }
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    if (!stream) {
        error = "could not create transformed SFZ sample: " + pathUtf8(path);
        return false;
    }
    const std::uint16_t blockAlign = static_cast<std::uint16_t>(channels * 8);
    stream.write("RIFF", 4);
    writeLe32(stream, static_cast<std::uint32_t>(36 + dataBytes));
    stream.write("WAVE", 4);
    stream.write("fmt ", 4);
    writeLe32(stream, 16);
    writeLe16(stream, 3);
    writeLe16(stream, static_cast<std::uint16_t>(channels));
    writeLe32(stream, sampleRate);
    writeLe32(stream, sampleRate * blockAlign);
    writeLe16(stream, blockAlign);
    writeLe16(stream, 64);
    stream.write("data", 4);
    writeLe32(stream, static_cast<std::uint32_t>(dataBytes));
    for (double sample : samples) {
        if (!std::isfinite(sample)) {
            error = "SFZ transform produced a non-finite audio sample";
            stream.close();
            std::error_code ec;
            std::filesystem::remove(path, ec);
            return false;
        }
        std::uint64_t bits = 0;
        static_assert(sizeof(bits) == sizeof(sample), "double must be 64-bit IEEE-754");
        std::memcpy(&bits, &sample, sizeof(bits));
        writeLe64(stream, bits);
    }
    stream.flush();
    if (!stream.good()) {
        error = "could not write transformed SFZ sample: " + pathUtf8(path);
        stream.close();
        std::error_code ec;
        std::filesystem::remove(path, ec);
        return false;
    }
    stream.close();
    bytesWritten = headerBytes + dataBytes;
    return true;
}

bool renderProfile(const SfzRegion& region, int targetKey,
                   const std::filesystem::path& outputPath,
                   std::uint64_t maximumSourceBytes,
                   std::uint64_t maximumProfileBytes,
                   std::uint64_t& outputBytes,
                   std::string& error,
                   const std::atomic<bool>* cancel) {
    AudioFileError audioError;
    auto reader = AudioFileReader::open(region.sample, audioError);
    if (!reader) {
        error = region.sampleName + ": " + audioError.message;
        return false;
    }
    const AudioFileInfo& info = reader->info();
    if (info.channels != 1 && info.channels != 2) {
        error = region.sampleName + ": expected mono/stereo audio";
        return false;
    }
    if (info.sampleRate < 22050 || info.sampleRate > 192000) {
        error = region.sampleName + ": expected sample rate 22.05-192 kHz";
        return false;
    }
    if (info.encoding == AudioEncoding::Unknown) {
        error = region.sampleName + ": sample encoding is not lossless PCM/IEEE float";
        return false;
    }
    const std::uint64_t decodedBytes =
        info.frames * info.channels * sizeof(double);
    if (decodedBytes == 0 || decodedBytes > maximumSourceBytes ||
        info.frames > std::numeric_limits<std::size_t>::max() / info.channels) {
        error = region.sampleName + ": decoded float64 source exceeds the 128 MiB SFZ limit";
        return false;
    }
    if (region.offset >= info.frames) {
        error = region.sampleName + ": SFZ offset consumes the entire sample";
        return false;
    }

    std::vector<double> decoded(static_cast<std::size_t>(info.frames) * info.channels);
    std::uint64_t processed = 0;
    AudioFileError readError;
    while (processed < info.frames) {
        if (cancel != nullptr && cancel->load(std::memory_order_relaxed)) {
            error = "SFZ sample decode was cancelled";
            return false;
        }
        const std::uint64_t request = std::min<std::uint64_t>(
            65536, info.frames - processed);
        std::uint64_t received = 0;
        if (!reader->readFrames(
                decoded.data() + static_cast<std::size_t>(processed) * info.channels,
                request, received, readError)) {
            error = region.sampleName + ": " + readError.message;
            return false;
        }
        if (received == 0) {
            error = region.sampleName + ": source sample is truncated";
            return false;
        }
        processed += received;
    }
    if (region.offset != 0) {
        decoded.erase(decoded.begin(),
            decoded.begin() + static_cast<std::ptrdiff_t>(region.offset * info.channels));
    }
    const std::uint64_t sourceFrames = decoded.size() / info.channels;
    if (sourceFrames == 0) {
        error = region.sampleName + ": SFZ offset consumes the entire sample";
        return false;
    }

    const double semitones = static_cast<double>(targetKey - region.rootKey) +
        region.transpose + region.tuneCents / 100.0;
    const double ratio = std::pow(2.0, semitones / 12.0);
    if (!std::isfinite(ratio) || ratio <= 0.0) {
        error = region.sampleName + ": invalid SFZ pitch ratio";
        return false;
    }

    std::vector<double> transformed;
    const std::uint64_t maximumOutputFrames =
        maximumProfileBytes / (info.channels * sizeof(double));
    if (std::abs(semitones) > 0.001) {
        std::uint32_t up = 0, down = 0;
        limitFraction(ratio, 8192, up, down);
        if (!resamplePolyphase(decoded, info.channels, up, down,
                               maximumOutputFrames, transformed, error, cancel)) {
            error = region.sampleName + ": " + error;
            return false;
        }
    } else {
        const std::uint64_t bytes = sourceFrames * info.channels * sizeof(double);
        if (bytes > maximumProfileBytes) {
            error = region.sampleName + ": transformed sample exceeds profile byte limit";
            return false;
        }
        transformed = std::move(decoded);
    }

    const double gain = std::pow(10.0, region.volumeDb / 20.0);
    if (!std::isfinite(gain)) {
        error = region.sampleName + ": invalid SFZ volume";
        return false;
    }
    if (gain != 1.0) {
        for (double& sample : transformed)
            sample *= gain;
    }

    return writeFloat64Wave(outputPath, transformed, info.sampleRate,
                            info.channels, maximumProfileBytes,
                            outputBytes, error);
}

} // namespace

SfzMapResult prepareSfzProfiles(
    const SfzMapOptions& options,
    const SfzMapProgressCallback& progress,
    const std::atomic<bool>* cancel) {
    SfzMapResult result;
    std::error_code ec;
    const auto root = std::filesystem::weakly_canonical(options.sampleRoot, ec);
    if (options.sampleRoot.empty() || ec ||
        !std::filesystem::is_directory(root, ec) || ec) {
        addError(result, "Selected SFZ sample root does not exist or is not a directory.");
        return result;
    }
    const auto sfzPath = std::filesystem::weakly_canonical(options.sfzPath, ec);
    if (options.sfzPath.empty() || ec || !isWithin(sfzPath, root) ||
        !std::filesystem::is_regular_file(sfzPath, ec) || ec) {
        addError(result,
            "Select the library folder that contains the SFZ map and its samples.");
        return result;
    }
    std::vector<std::filesystem::path> activeIncludes;
    std::string expandedText;
    std::string error;
    std::uint64_t textBytes = 0;
    if (!loadTextWithIncludes(sfzPath, root, activeIncludes,
                              expandedText, error, textBytes)) {
        addError(result, error);
        return result;
    }

    if (!parseRegions(expandedText, sfzPath, root, result.regions, error)) {
        addError(result, error);
        return result;
    }

    std::set<std::pair<int, int>> mappedKeys;
    std::vector<std::size_t> profileRegionIndices;
    profileRegionIndices.reserve(std::min<std::uint64_t>(
        options.maximumSourceFiles, kMaximumExpandedProfiles));
    std::map<int, std::vector<std::tuple<int, int, std::string>>> velocityRanges;
    for (const auto& region : result.regions) {
        const int velocity = std::clamp(
            (region.lowVelocity + region.highVelocity) / 2, 1, 127);
        for (int midi = region.lowKey; midi <= region.highKey; ++midi) {
            auto& ranges = velocityRanges[midi];
            for (const auto& previous : ranges) {
                const int low = std::get<0>(previous);
                const int high = std::get<1>(previous);
                if (std::max(low, region.lowVelocity) <=
                    std::min(high, region.highVelocity)) {
                    std::ostringstream message;
                    message << "Overlapping SFZ velocity ranges at MIDI " << midi
                            << ": '" << std::get<2>(previous) << "' ("
                            << low << "-" << high << ") and '"
                            << region.sampleName << "' ("
                            << region.lowVelocity << "-" << region.highVelocity
                            << "). Flatten or split crossfade/overlapping layers before measurement.";
                    addError(result, message.str());
                    break;
                }
            }
            if (!result.errors.empty())
                return result;
            ranges.emplace_back(region.lowVelocity, region.highVelocity,
                                region.sampleName);
            if (!mappedKeys.emplace(midi, velocity).second) {
                addError(result,
                    "Duplicate SFZ measurement anchor at MIDI " +
                    std::to_string(midi) + ", velocity " +
                    std::to_string(velocity) + ".");
                return result;
            }
            profileRegionIndices.push_back(region.regionIndex);
            if (mappedKeys.size() > options.maximumSourceFiles ||
                mappedKeys.size() > kMaximumExpandedProfiles) {
                addError(result,
                    "SFZ map expands to more than the configured profile limit.");
                return result;
            }
            result.profiles.push_back({
                {}, region.sampleName, midi, velocity
            });
        }
    }
    if (result.profiles.empty()) {
        addError(result, "SFZ contains no measurable static sample/key/velocity profiles.");
        return result;
    }

    std::filesystem::path temporaryRoot = options.temporaryRoot;
    if (temporaryRoot.empty()) {
        temporaryRoot = std::filesystem::temp_directory_path() /
            L"pure-piano-native-sfz";
    }
    std::filesystem::create_directories(temporaryRoot, ec);
    if (ec) {
        addError(result, "Could not create temporary SFZ audio directory: " + ec.message());
        return result;
    }

    std::uint64_t totalBytes = 0;
    for (std::size_t index = 0; index < result.profiles.size(); ++index) {
        if (cancel != nullptr && cancel->load(std::memory_order_relaxed)) {
            addError(result, "SFZ profile rendering was cancelled.");
            return result;
        }
        auto& profile = result.profiles[index];
        if (index >= profileRegionIndices.size() ||
            profileRegionIndices[index] >= result.regions.size()) {
            addError(result, "Internal error: SFZ profile region index is invalid.");
            return result;
        }
        const SfzRegion& region = result.regions[profileRegionIndices[index]];
        std::ostringstream filename;
        filename << "region-" << std::setw(5) << std::setfill('0')
                 << region.regionIndex << "-midi-"
                 << std::setw(3) << std::setfill('0') << profile.midi
                 << "-vel-" << std::setw(3) << std::setfill('0')
                 << profile.velocity << ".wav";
        const auto output = temporaryRoot / std::filesystem::u8path(filename.str());
        const std::uint64_t remaining = options.maximumTemporaryBytes -
            std::min(options.maximumTemporaryBytes, totalBytes);
        std::uint64_t fileBytes = 0;
        if (!renderProfile(region, profile.midi, output,
                options.maximumSourceBytes,
                std::min(options.maximumProfileBytes, remaining),
                fileBytes, error, cancel)) {
            addError(result, profile.relativePath + ": " + error);
            return result;
        }
        if (fileBytes > remaining) {
            std::filesystem::remove(output, ec);
            addError(result, "SFZ temporary transformed audio exceeds the 4 GiB per-run limit.");
            return result;
        }
        totalBytes += fileBytes;
        profile.sourcePath = output;
        if (progress) {
            progress({"Rendering SFZ-mapped notes", profile.relativePath,
                      index + 1, result.profiles.size(), totalBytes});
        }
    }

    result.temporaryBytes = totalBytes;
    result.success = true;
    return result;
}

void limitMeasurementResampleRatio(
    double ratio, std::uint32_t maximumDenominator,
    std::uint32_t& numerator, std::uint32_t& denominator) {
    limitFraction(ratio, maximumDenominator, numerator, denominator);
}

bool resampleMeasurementAudio(
    const std::vector<double>& source, std::uint32_t channels,
    std::uint32_t up, std::uint32_t down, std::uint64_t maximumFrames,
    std::vector<double>& output, std::string& error,
    const std::atomic<bool>* cancel) {
    return resamplePolyphase(source, channels, up, down, maximumFrames,
                             output, error, cancel);
}

bool writeMeasurementFloat64Wave(
    const std::filesystem::path& path, const std::vector<double>& samples,
    std::uint32_t sampleRate, std::uint32_t channels,
    std::uint64_t maximumBytes, std::uint64_t& bytesWritten,
    std::string& error) {
    return writeFloat64Wave(path, samples, sampleRate, channels,
                            maximumBytes, bytesWritten, error);
}

} // namespace fmvst::measurement
