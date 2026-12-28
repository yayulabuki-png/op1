#include "src/measurement/KontaktMap.h"

#include "src/measurement/AudioFile.h"
#include "src/measurement/Sfz.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cctype>
#include <cstring>
#include <cwchar>
#include <fstream>
#include <iterator>
#include <limits>
#include <map>
#include <set>
#include <sstream>
#include <unordered_map>
#include <utility>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace fmvst::measurement {
namespace {

constexpr double kKontaktPi = 3.141592653589793238462643383279502884;
constexpr std::size_t kZoneFields = 22;
constexpr std::size_t kMaximumLoopsPerZone = 8;
constexpr std::uint32_t kMinimumMidi = 21;
constexpr std::uint32_t kMaximumMidi = 108;
constexpr std::uint64_t kMaximumDecodedSourceBytes = 128ull * 1024 * 1024;

void addError(KontaktMapResult& result, std::string message) {
    if (result.errors.size() < 64)
        result.errors.push_back(std::move(message));
}

std::string lowerAscii(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(),
        [](unsigned char c) {
            return static_cast<char>(
                c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
        });
    return value;
}

std::string pathUtf8(const std::filesystem::path& path) {
    const auto text = path.u8string();
    return std::string(text.begin(), text.end());
}

bool samePathComponent(const std::filesystem::path& left,
                       const std::filesystem::path& right) {
#if defined(_WIN32)
    return _wcsicmp(left.c_str(), right.c_str()) == 0;
#else
    return left == right;
#endif
}

bool pathIsWithin(const std::filesystem::path& child,
                  const std::filesystem::path& parent) {
    auto c = child.begin();
    auto p = parent.begin();
    for (; p != parent.end(); ++p, ++c) {
        if (c == child.end() || !samePathComponent(*c, *p))
            return false;
    }
    return true;
}

bool parsePipeRow(const std::string& line, std::vector<std::string>& fields,
                  std::string& error) {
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
        } else if (c == '"') {
            if (!field.empty()) {
                error = "quote appeared inside an unquoted Kontakt field";
                return false;
            }
            quoted = true;
        } else if (c == '|') {
            fields.push_back(std::move(field));
            field.clear();
        } else {
            field.push_back(c);
        }
    }
    if (quoted) {
        error = "unterminated quoted Kontakt field";
        return false;
    }
    fields.push_back(std::move(field));
    return true;
}

bool parseInteger(const std::string& text, const char* label,
                  std::int32_t& value, std::string& error) {
    try {
        std::size_t used = 0;
        const double parsed = std::stod(text, &used);
        while (used < text.size() &&
               std::isspace(static_cast<unsigned char>(text[used])))
            ++used;
        if (used != text.size() || !std::isfinite(parsed) ||
            std::trunc(parsed) != parsed ||
            parsed < static_cast<double>(std::numeric_limits<std::int32_t>::min()) ||
            parsed > static_cast<double>(std::numeric_limits<std::int32_t>::max())) {
            error = std::string("Kontakt map has an invalid ") + label + ": " + text;
            return false;
        }
        value = static_cast<std::int32_t>(parsed);
        return true;
    } catch (...) {
        error = std::string("Kontakt map has an invalid ") + label + ": " + text;
        return false;
    }
}

bool parseUnsigned(const std::string& text, const char* label,
                   std::uint32_t& value, std::string& error) {
    std::int32_t parsed = 0;
    if (!parseInteger(text, label, parsed, error))
        return false;
    if (parsed < 0) {
        error = std::string("Kontakt map has a negative ") + label;
        return false;
    }
    value = static_cast<std::uint32_t>(parsed);
    return true;
}

bool parseZone(const std::vector<std::string>& row, std::size_t rowNumber,
               KontaktZone& zone, std::string& error) {
    if (row.size() != kZoneFields) {
        error = "Kontakt map row " + std::to_string(rowNumber) +
            ": expected 22 ZONE fields, got " + std::to_string(row.size()) + ".";
        return false;
    }
    std::int32_t* signedFields[] = {
        &zone.tuneRaw, &zone.volumeRaw, &zone.panRaw
    };
    const std::size_t signedIndices[] = {14, 15, 16};
    const char* signedLabels[] = {"zone tune", "zone volume", "zone pan"};
    for (std::size_t i = 0; i < 3; ++i) {
        if (!parseInteger(row[signedIndices[i]], signedLabels[i],
                          *signedFields[i], error))
            return false;
    }

    std::uint32_t* fields[] = {
        &zone.zoneIndex, &zone.zoneId,
        &zone.lowKey, &zone.highKey, &zone.rootKey,
        &zone.lowVelocity, &zone.highVelocity,
        &zone.fadeLowKey, &zone.fadeHighKey,
        &zone.fadeLowVelocity, &zone.fadeHighVelocity,
        &zone.groupIndex, &zone.sampleStart, &zone.sampleEnd,
        &zone.sampleModRange, &zone.sampleRate
    };
    const std::size_t indices[] = {
        1, 2, 5, 6, 7, 8, 9, 10, 11, 12, 13, 17, 18, 19, 20, 21
    };
    const char* labels[] = {
        "zone index", "zone id", "low key", "high key", "root key",
        "low velocity", "high velocity", "low-key fade", "high-key fade",
        "low-velocity fade", "high-velocity fade", "group index",
        "sample start", "sample end", "sample modulation range", "sample rate"
    };
    for (std::size_t i = 0; i < std::size(fields); ++i) {
        if (!parseUnsigned(row[indices[i]], labels[i], *fields[i], error))
            return false;
    }

    zone.samplePath = row[3];
    zone.sampleExtension = lowerAscii(row[4]);
    if (!zone.sampleExtension.empty() && zone.sampleExtension.front() != '.')
        zone.sampleExtension.insert(zone.sampleExtension.begin(), '.');

    if (zone.lowKey > zone.highKey || zone.highKey > 127 ||
        zone.rootKey > 127) {
        error = "Kontakt zone " + std::to_string(zone.zoneId) +
            " has an invalid key range or root key.";
        return false;
    }
    if (zone.lowVelocity < 1 || zone.lowVelocity > zone.highVelocity ||
        zone.highVelocity > 127) {
        error = "Kontakt zone " + std::to_string(zone.zoneId) +
            " has an invalid velocity range.";
        return false;
    }
    if (zone.tuneRaw < -3600 || zone.tuneRaw > 3600 ||
        zone.volumeRaw < -3600 || zone.volumeRaw > 3600 ||
        zone.panRaw < -1000 || zone.panRaw > 1000) {
        error = "Kontakt zone " + std::to_string(zone.zoneId) +
            " contains tune/volume/pan values outside the supported KSP range.";
        return false;
    }
    if (zone.sampleStart > 100000000u || zone.sampleEnd > 100000000u ||
        zone.sampleModRange > 100000000u ||
        (zone.sampleEnd != 0 && zone.sampleStart >= zone.sampleEnd)) {
        error = "Kontakt zone " + std::to_string(zone.zoneId) +
            " contains an invalid sample start/end/modulation range.";
        return false;
    }
    return true;
}

bool parseLoop(const std::vector<std::string>& row, std::size_t rowNumber,
               std::uint32_t& zoneId, KontaktLoop& loop,
               std::uint32_t& loopIndex, std::string& error) {
    if (row.size() != 9) {
        error = "Kontakt map row " + std::to_string(rowNumber) +
            ": expected 9 LOOP fields, got " + std::to_string(row.size()) + ".";
        return false;
    }
    std::uint32_t* fields[] = {
        &zoneId, &loopIndex, &loop.mode, &loop.start,
        &loop.length, &loop.crossfadeUs, &loop.count
    };
    const char* labels[] = {
        "loop zone id", "loop index", "loop mode", "loop start",
        "loop length", "loop crossfade", "loop count"
    };
    for (std::size_t i = 0; i < std::size(fields); ++i) {
        if (!parseUnsigned(row[i + 1], labels[i], *fields[i], error))
            return false;
    }
    std::int32_t tuning = 0;
    if (!parseInteger(row[8], "loop tuning", tuning, error))
        return false;
    loop.tuningCents = tuning;
    if (loop.mode > 4 || loopIndex >= kMaximumLoopsPerZone ||
        loop.length == 0 || loop.start > 100000000u ||
        loop.length > 100000000u ||
        std::uint64_t(loop.start) + loop.length > 100000000u ||
        loop.crossfadeUs > 10000000u ||
        tuning < -3600 || tuning > 3600) {
        error = "Kontakt map row " + std::to_string(rowNumber) +
            ": loop metadata is outside the supported playback range.";
        return false;
    }
    return true;
}

bool supportedKontaktSampleExtension(const std::filesystem::path& path) {
    const std::string extension = lowerAscii(path.extension().string());
    // This list is aligned with AudioFileReader's native lossless allowlist,
    // including the separately validated standalone NCW subset.
    static const char* allowed[] = {
        ".wav", ".wave", ".rf64", ".w64", ".aif", ".aiff",
        ".aifc", ".caf", ".au", ".flac", ".ncw"
    };
    return std::any_of(std::begin(allowed), std::end(allowed),
        [&extension](const char* item) { return extension == item; });
}

bool resolveSample(const std::filesystem::path& root,
                   KontaktZone& zone, std::string& error) {
    std::string raw = zone.samplePath;
    std::replace(raw.begin(), raw.end(), '\\', '/');
    const std::filesystem::path candidate =
        std::filesystem::u8path(raw);
    std::error_code ec;
    const auto rootCanonical = std::filesystem::canonical(root, ec);
    if (ec) {
        error = "Could not resolve the selected Kontakt sample folder: " +
            ec.message();
        return false;
    }

    auto accept = [&](const std::filesystem::path& path) {
        const auto canonical = std::filesystem::canonical(path, ec);
        if (ec) {
            ec.clear();
            return false;
        }
        if (!pathIsWithin(canonical, rootCanonical) ||
            !supportedKontaktSampleExtension(canonical))
            return false;
        zone.resolvedSample = canonical;
        return true;
    };

    // The KSP exporter records Kontakt's absolute source path. When a user
    // has copied an authorized PCM export into the selected folder, that old
    // path may no longer exist or may be outside the selection. In that case
    // only the basename is used for a unique, sandboxed same-stem lookup below.
    if (candidate.is_absolute() && accept(candidate))
        return true;

    const std::filesystem::path relativeCandidate = candidate.is_absolute()
        ? candidate.filename() : candidate;
    const auto direct = rootCanonical / relativeCandidate;
    const auto directNormal = direct.lexically_normal();
    if (!pathIsWithin(directNormal, rootCanonical)) {
        error = "Kontakt zone " + std::to_string(zone.zoneId) +
            ": sample path is not inside the selected folder: " + raw;
        return false;
    }
    const auto directCanonical = std::filesystem::canonical(direct, ec);
    if (!ec && !pathIsWithin(directCanonical, rootCanonical)) {
        error = "Kontakt zone " + std::to_string(zone.zoneId) +
            ": sample path is not inside the selected folder: " + raw;
        return false;
    }
    ec.clear();
    if (accept(direct))
        return true;

    // Kontakt can export the same sample as WAV/AIFF while retaining the NCW
    // basename in the zone map. A unique accessible same-stem export is safe.
    const std::string wantedStem = lowerAscii(candidate.stem().string());
    std::vector<std::filesystem::path> matches;
    std::error_code iterError;
    std::uint64_t visited = 0;
    for (std::filesystem::recursive_directory_iterator it(
             rootCanonical,
             std::filesystem::directory_options::skip_permission_denied,
             iterError), end;
         it != end && !iterError; it.increment(iterError)) {
        if (++visited > 100000) {
            error = "Kontakt sample lookup exceeded the 100000-file scan limit.";
            return false;
        }
        if (!it->is_regular_file(iterError) || iterError) {
            iterError.clear();
            continue;
        }
        if (!supportedKontaktSampleExtension(it->path()) ||
            lowerAscii(it->path().stem().string()) != wantedStem)
            continue;
        if (accept(it->path()))
            matches.push_back(zone.resolvedSample);
    }
    if (matches.size() == 1) {
        zone.resolvedSample = matches.front();
        return true;
    }
    if (matches.size() > 1) {
        error = "Kontakt zone " + std::to_string(zone.zoneId) +
            ": multiple accessible WAV/AIFF exports match " + raw +
            ". Use unique sample basenames.";
    } else {
        error = "Kontakt zone " + std::to_string(zone.zoneId) +
            ": accessible lossless audio was not found for " + raw;
    }
    return false;
}

bool readSourceAudio(const KontaktZone& zone,
                     std::uint64_t maximumBytes,
                     std::vector<double>& audio,
                     AudioFileInfo& info, std::string& error,
                     const std::atomic<bool>* cancel) {
    AudioFileError audioError;
    auto reader = AudioFileReader::open(zone.resolvedSample, audioError);
    if (!reader) {
        error = pathUtf8(zone.resolvedSample) + ": " + audioError.message;
        return false;
    }
    info = reader->info();
    if ((info.channels != 1 && info.channels != 2) ||
        info.sampleRate < 22050 || info.sampleRate > 192000 ||
        info.frames == 0 || info.encoding == AudioEncoding::Unknown) {
        error = pathUtf8(zone.resolvedSample) +
            ": Kontakt source must be non-empty mono/stereo PCM or IEEE float at 22.05-192 kHz.";
        return false;
    }
    if (info.frames > std::numeric_limits<std::size_t>::max() / info.channels ||
        info.frames > maximumBytes /
            (static_cast<std::uint64_t>(info.channels) * sizeof(double))) {
        error = pathUtf8(zone.resolvedSample) +
            ": decoded Kontakt source exceeds the configured per-sample memory limit.";
        return false;
    }
    audio.resize(static_cast<std::size_t>(info.frames) * info.channels);
    std::uint64_t processed = 0;
    while (processed < info.frames) {
        if (cancel != nullptr && cancel->load(std::memory_order_relaxed)) {
            error = "Kontakt sample decoding was cancelled.";
            return false;
        }
        const std::uint64_t request =
            std::min<std::uint64_t>(65536, info.frames - processed);
        std::uint64_t received = 0;
        if (!reader->readFrames(
                audio.data() + static_cast<std::size_t>(processed) * info.channels,
                request, received, audioError)) {
            error = pathUtf8(zone.resolvedSample) + ": " + audioError.message;
            return false;
        }
        if (received == 0) {
            error = pathUtf8(zone.resolvedSample) +
                ": source ended before the declared frame count.";
            return false;
        }
        processed += received;
    }
    return true;
}

void writeU32Le(std::ostream& stream, std::uint32_t value) {
    const unsigned char bytes[4] = {
        static_cast<unsigned char>(value & 0xffu),
        static_cast<unsigned char>((value >> 8) & 0xffu),
        static_cast<unsigned char>((value >> 16) & 0xffu),
        static_cast<unsigned char>((value >> 24) & 0xffu)
    };
    stream.write(reinterpret_cast<const char*>(bytes), sizeof(bytes));
}

bool writeFloat32Le(std::ostream& stream, float value) {
    if (!std::isfinite(value))
        return false;
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    writeU32Le(stream, bits);
    return stream.good();
}

} // namespace

KontaktMapResult prepareKontaktProfiles(
    const KontaktMapOptions& options,
    const KontaktMapProgressCallback& progress,
    const std::atomic<bool>* cancel) {
    KontaktMapResult result;
    auto fail = [&](const std::string& message) {
        addError(result, message);
        result.success = false;
        return result;
    };
    if (options.mapPath.empty() || options.sampleRoot.empty() ||
        options.temporaryRoot.empty())
        return fail("Kontakt map path, sample folder and temporary folder are required.");

    std::error_code ec;
    const auto mapSize = std::filesystem::file_size(options.mapPath, ec);
    if (ec || mapSize == 0 || mapSize > options.maximumMapBytes)
        return fail("Kontakt map is missing, empty or exceeds the 16 MiB parsing limit.");
    std::ifstream input(options.mapPath, std::ios::binary);
    if (!input)
        return fail("Could not open Kontakt map: " + pathUtf8(options.mapPath));
    std::string text(static_cast<std::size_t>(mapSize), '\0');
    input.read(text.data(), static_cast<std::streamsize>(text.size()));
    if (!input || static_cast<std::size_t>(input.gcount()) != text.size())
        return fail("Kontakt map was truncated while reading.");

    if (text.size() >= 3 &&
        static_cast<unsigned char>(text[0]) == 0xef &&
        static_cast<unsigned char>(text[1]) == 0xbb &&
        static_cast<unsigned char>(text[2]) == 0xbf)
        text.erase(0, 3);

    std::istringstream lines(text);
    std::string line;
    std::vector<std::string> fields;
    std::map<std::uint32_t, KontaktZone> zones;
    std::map<std::uint32_t, std::uint32_t> groupClasses;
    struct PendingLoop {
        std::uint32_t zoneId = 0;
        std::uint32_t loopIndex = 0;
        KontaktLoop loop;
    };
    std::vector<PendingLoop> loops;
    bool foundMagic = false;
    std::size_t rowNumber = 0;
    while (std::getline(lines, line)) {
        ++rowNumber;
        if (line.empty())
            continue;
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        std::string rowError;
        if (!parsePipeRow(line, fields, rowError))
            return fail("Kontakt map row " + std::to_string(rowNumber) + ": " + rowError);
        if (fields.empty())
            continue;
        if (!foundMagic) {
            if (fields.size() >= 2 &&
                fields[0] == "PURE_PIANO_KONTAKT_MAP" && fields[1] == "1") {
                foundMagic = true;
                continue;
            }
            continue;
        }
        const std::string kind = fields[0];
        if (kind == "ZONE") {
            KontaktZone zone;
            if (!parseZone(fields, rowNumber, zone, rowError))
                return fail(rowError);
            if (zones.find(zone.zoneId) != zones.end())
                return fail("Duplicate Kontakt zone ID: " + std::to_string(zone.zoneId));
            if (!zone.samplePath.empty() &&
                zone.lowKey <= kMaximumMidi && zone.highKey >= kMinimumMidi) {
                if (zones.size() >= options.maximumProfiles)
                    return fail("Kontakt map contains too many zones.");
                if (!resolveSample(options.sampleRoot, zone, rowError))
                    return fail(rowError);
                zones.emplace(zone.zoneId, std::move(zone));
            }
        } else if (kind == "GROUP") {
            if (fields.size() != 3)
                return fail("Kontakt map row " + std::to_string(rowNumber) +
                    ": expected 3 GROUP fields.");
            std::uint32_t group = 0, cycleClass = 0;
            if (!parseUnsigned(fields[1], "group index", group, rowError) ||
                !parseUnsigned(fields[2], "round-robin cycle class", cycleClass, rowError))
                return fail(rowError);
            if (cycleClass >= 4096)
                return fail("Kontakt round-robin class exceeds the native playback-bank limit.");
            if (!groupClasses.emplace(group, cycleClass).second)
                return fail("Duplicate Kontakt group metadata: " + std::to_string(group));
        } else if (kind == "LOOP") {
            PendingLoop pending;
            if (!parseLoop(fields, rowNumber, pending.zoneId,
                           pending.loop, pending.loopIndex, rowError))
                return fail(rowError);
            loops.push_back(std::move(pending));
        } else {
            return fail("Kontakt map row " + std::to_string(rowNumber) +
                ": unknown record type '" + kind + "'.");
        }
    }
    if (!foundMagic)
        return fail("This is not a PURE PIANO Kontakt zone map. Export it with the shipped KSP zone-map exporter.");
    if (zones.empty())
        return fail("Kontakt map contains no assigned zones overlapping MIDI keys 21-108.");

    std::map<std::uint32_t, std::vector<std::uint32_t>> groupsByClass;
    for (const auto& item : zones) {
        const auto group = groupClasses.find(item.second.groupIndex);
        // The KSP exporter emits GROUP records only for cycle-round-robin
        // groups. Class zero is a valid first Kontakt cycle class.
        if (group != groupClasses.end())
            groupsByClass[group->second].push_back(item.second.groupIndex);
    }
    for (auto& item : groupsByClass) {
        auto& indices = item.second;
        std::sort(indices.begin(), indices.end());
        indices.erase(std::unique(indices.begin(), indices.end()), indices.end());
        for (std::size_t i = 0; i < indices.size(); ++i) {
            const std::uint32_t groupIndex = indices[i];
            const auto group = groupClasses.find(groupIndex);
            if (group != groupClasses.end()) {
                for (auto& zone : zones) {
                    if (zone.second.groupIndex == groupIndex) {
                        zone.second.roundRobinClass = item.first + 1;
                        zone.second.roundRobinPosition =
                            static_cast<std::uint32_t>(i + 1);
                    }
                }
            }
        }
    }

    std::vector<PendingLoop> orderedLoops = loops;
    std::sort(orderedLoops.begin(), orderedLoops.end(),
        [](const PendingLoop& left, const PendingLoop& right) {
            if (left.zoneId != right.zoneId)
                return left.zoneId < right.zoneId;
            return left.loopIndex < right.loopIndex;
        });
    for (std::size_t i = 0; i < orderedLoops.size(); ++i) {
        const auto& pending = orderedLoops[i];
        if (i > 0 && orderedLoops[i - 1].zoneId == pending.zoneId &&
            orderedLoops[i - 1].loopIndex == pending.loopIndex)
            return fail("Duplicate Kontakt loop index " +
                std::to_string(pending.loopIndex) + " for zone " +
                std::to_string(pending.zoneId) + ".");
        auto found = zones.find(pending.zoneId);
        if (found == zones.end())
            continue;
        auto& zoneLoops = found->second.loops;
        if (zoneLoops.size() >= kMaximumLoopsPerZone)
            return fail("Kontakt zone " + std::to_string(pending.zoneId) +
                " has more than eight loop records.");
        zoneLoops.push_back(pending.loop);
    }

    std::set<std::filesystem::path> uniqueSamples;
    for (const auto& item : zones)
        uniqueSamples.insert(item.second.resolvedSample);
    if (uniqueSamples.size() > 65536)
        return fail("Kontakt map references more than 65536 unique source samples.");

    if (progress)
        progress({"Resolving Kontakt zones", "", 0, 0, 0});

    std::error_code createError;
    std::filesystem::create_directories(options.temporaryRoot, createError);
    if (createError)
        return fail("Could not create temporary Kontakt analysis folder: " +
            createError.message());

    std::uint64_t totalProfiles = 0;
    for (const auto& item : zones) {
        const KontaktZone& zone = item.second;
        const std::uint32_t firstKey = std::max(zone.lowKey, kMinimumMidi);
        const std::uint32_t lastKey = std::min(zone.highKey, kMaximumMidi);
        if (firstKey <= lastKey)
            totalProfiles += static_cast<std::uint64_t>(lastKey - firstKey + 1u);
        if (totalProfiles > options.maximumProfiles)
            return fail("Expanded Kontakt zone map exceeds the profile-count limit.");
    }
    std::uint64_t totalTemporaryBytes = 0;
    std::uint64_t completed = 0;
    if (progress)
        progress({"Preparing Kontakt zones", "", 0, totalProfiles, 0});
    for (const auto& item : zones) {
        const KontaktZone& zone = item.second;
        const std::uint32_t firstKey = std::max(zone.lowKey, kMinimumMidi);
        const std::uint32_t lastKey = std::min(zone.highKey, kMaximumMidi);
        const std::uint32_t velocity =
            std::clamp((zone.lowVelocity + zone.highVelocity) / 2u, 1u, 127u);
        std::vector<double> sourceAudio;
        AudioFileInfo sourceInfo;
        std::string sourceError;
        if (!readSourceAudio(zone, options.maximumSourceBytes,
                             sourceAudio, sourceInfo, sourceError, cancel))
            return fail(sourceError);
        const std::uint64_t zoneStart = zone.sampleStart;
        const std::uint64_t zoneEnd = zone.sampleEnd == 0
            ? sourceInfo.frames : zone.sampleEnd;
        if (zoneStart >= zoneEnd || zoneEnd > sourceInfo.frames)
            return fail("Kontakt zone " + std::to_string(zone.zoneId) +
                " sample start/end is outside the source sample frame range.");
        for (const auto& loop : zone.loops) {
            if (loop.start < zoneStart ||
                loop.start >= zoneEnd ||
                std::uint64_t(loop.start) + loop.length > zoneEnd)
                return fail("Kontakt zone " + std::to_string(zone.zoneId) +
                    " loop range is outside its sample start/end range.");
        }
        const std::size_t firstSample =
            static_cast<std::size_t>(zoneStart) * sourceInfo.channels;
        const std::size_t endSample =
            static_cast<std::size_t>(zoneEnd) * sourceInfo.channels;
        // Crop the decoded source in place so a large Kontakt sample does not
        // require a second full-sized PCM allocation.
        sourceAudio.erase(
            sourceAudio.begin() + static_cast<std::ptrdiff_t>(endSample),
            sourceAudio.end());
        sourceAudio.erase(
            sourceAudio.begin(),
            sourceAudio.begin() + static_cast<std::ptrdiff_t>(firstSample));
        std::vector<double> analysisSource = std::move(sourceAudio);
        const std::uint64_t analysisSourceFrames = zoneEnd - zoneStart;
        const double zonePan = std::clamp(
            static_cast<double>(zone.panRaw) / 1000.0, -1.0, 1.0);
        for (std::uint32_t midi = firstKey; midi <= lastKey; ++midi) {
            if (cancel != nullptr && cancel->load(std::memory_order_relaxed))
                return fail("Kontakt zone rendering was cancelled.");
            if (result.profiles.size() >= options.maximumProfiles)
                return fail("Expanded Kontakt zone map exceeds the profile-count limit.");

            const AudioFileInfo& info = sourceInfo;
            std::string transformError;

            const double semitones =
                (static_cast<double>(midi) - zone.rootKey) +
                static_cast<double>(zone.tuneRaw) / 100.0;
            const double ratio = std::pow(2.0, semitones / 12.0);
            if (!std::isfinite(ratio) || ratio <= 0.0)
                return fail("Kontakt zone " + std::to_string(zone.zoneId) +
                    " has an invalid pitch ratio.");
            std::uint32_t up = 1, down = 1;
            limitMeasurementResampleRatio(ratio, 8192, up, down);
            std::vector<double> resampled;
            const std::uint64_t sourceFrames = analysisSourceFrames;
            const std::uint64_t expectedFrames =
                (sourceFrames * static_cast<std::uint64_t>(down) + up - 1) / up;
            const std::uint64_t maximumFrames =
                options.maximumProfileBytes / (2u * sizeof(double));
            if (expectedFrames == 0 || expectedFrames > maximumFrames)
                return fail("Kontakt zone " + std::to_string(zone.zoneId) +
                    " exceeds the transformed profile memory limit.");
            if (std::abs(semitones) > 1e-6) {
                if (!resampleMeasurementAudio(analysisSource, info.channels, up, down,
                        maximumFrames, resampled, transformError, cancel))
                    return fail("Kontakt zone " + std::to_string(zone.zoneId) +
                        ": " + transformError);
            } else {
                resampled = analysisSource;
            }

            // Kontakt playback applies pan and volume to the authorized source.
            // Analysis copy is normalized to stereo using the same constant-power
            // mono pan and stereo balance rules as the legacy measurement engine.
            const double volumeGain = std::pow(
                10.0, static_cast<double>(zone.volumeRaw) / 100.0 / 20.0);
            const double pan = zonePan;
            if (!std::isfinite(volumeGain))
                return fail("Kontakt zone " + std::to_string(zone.zoneId) +
                    " contains invalid gain.");
            const std::uint64_t outputFrames =
                resampled.size() / info.channels;
            if (outputFrames > options.maximumProfileBytes / (2u * sizeof(double)))
                return fail("Kontakt transformed stereo profile exceeds the per-profile limit.");
            std::vector<double> stereo;
            stereo.resize(static_cast<std::size_t>(outputFrames) * 2);
            if (info.channels == 1) {
                const double angle = (pan + 1.0) * kKontaktPi / 4.0;
                const double leftGain = volumeGain * std::cos(angle);
                const double rightGain = volumeGain * std::sin(angle);
                for (std::uint64_t frame = 0; frame < outputFrames; ++frame) {
                    const double sample = resampled[static_cast<std::size_t>(frame)];
                    stereo[static_cast<std::size_t>(frame) * 2] = sample * leftGain;
                    stereo[static_cast<std::size_t>(frame) * 2 + 1] = sample * rightGain;
                }
            } else {
                const double leftGain = pan > 0.0
                    ? volumeGain * std::cos(pan * kKontaktPi / 2.0) : volumeGain;
                const double rightGain = pan < 0.0
                    ? volumeGain * std::cos(std::abs(pan) * kKontaktPi / 2.0) : volumeGain;
                for (std::uint64_t frame = 0; frame < outputFrames; ++frame) {
                    stereo[static_cast<std::size_t>(frame) * 2] =
                        resampled[static_cast<std::size_t>(frame) * 2] * leftGain;
                    stereo[static_cast<std::size_t>(frame) * 2 + 1] =
                        resampled[static_cast<std::size_t>(frame) * 2 + 1] * rightGain;
                }
            }

            const std::string filename =
                "kontakt-zone-" + std::to_string(zone.zoneIndex) +
                "-id-" + std::to_string(zone.zoneId) +
                "-midi-" + std::to_string(midi) +
                "-velocity-" + std::to_string(velocity) + ".wav";
            const auto destination = options.temporaryRoot / filename;
            std::uint64_t bytesWritten = 0;
            if (!writeMeasurementFloat64Wave(destination, stereo, info.sampleRate, 2,
                    options.maximumProfileBytes, bytesWritten, transformError))
                return fail("Kontakt zone " + std::to_string(zone.zoneId) +
                    ": " + transformError);
            if (bytesWritten > options.maximumTemporaryBytes -
                    std::min(options.maximumTemporaryBytes, totalTemporaryBytes))
                return fail("Kontakt temporary analysis audio exceeded the 4 GiB total limit.");
            totalTemporaryBytes += bytesWritten;

            AudioProfile profile;
            profile.sourcePath = destination;
            profile.relativePath = filename;
            profile.midi = static_cast<int>(midi);
            profile.velocity = static_cast<int>(velocity);
            result.profiles.push_back(std::move(profile));
            ++completed;
            if (progress)
                progress({"Rendering Kontakt zone map", filename, completed,
                          totalProfiles, totalTemporaryBytes});
        }
        result.zones.push_back(zone);
    }

    // Playback bank writing uses bounded chunk reads and does not retain PCM in memory.
    result.temporaryBytes = totalTemporaryBytes;
    result.success = true;
    return result;
}

bool writeKontaktPlaybackBank(
    const KontaktMapResult& mapping,
    const std::filesystem::path& presetPath,
    const KontaktMapOptions& options,
    std::string& error) {
    error.clear();
    if (!mapping.success || mapping.zones.empty()) {
        error = "Cannot write a Kontakt playback bank without a successful zone map.";
        return false;
    }
    auto output = presetPath;
    output.replace_extension(".kontaktbank");
    const auto temporary = std::filesystem::path(output.wstring() + L".tmp");
    std::error_code ec;
    std::filesystem::remove(temporary, ec);
    ec.clear();

    std::map<std::filesystem::path, std::uint32_t> sampleIndices;
    std::vector<std::filesystem::path> samples;
    for (const auto& zone : mapping.zones) {
        const auto source = zone.resolvedSample;
        if (sampleIndices.find(source) == sampleIndices.end()) {
            if (samples.size() >= 65536) {
                error = "Kontakt playback bank exceeds the 65536-sample limit.";
                return false;
            }
            sampleIndices[source] = static_cast<std::uint32_t>(samples.size());
            samples.push_back(source);
        }
    }
    std::uint64_t totalFrames = 0;
    std::uint64_t totalPcmBytes = 0;
    std::vector<AudioFileInfo> sampleInfo;
    sampleInfo.reserve(samples.size());
    for (const auto& sample : samples) {
        AudioFileError audioError;
        auto reader = AudioFileReader::open(sample, audioError);
        if (!reader) {
            error = pathUtf8(sample) + ": " + audioError.message;
            return false;
        }
        const auto info = reader->info();
        if (info.channels < 1 || info.channels > 2 ||
            info.frames == 0 || info.frames > options.maximumSampleFrames ||
            info.sampleRate < 22050 || info.sampleRate > 192000) {
            error = pathUtf8(sample) + ": unsupported Kontakt playback sample dimensions.";
            return false;
        }
        for (const auto& zone : mapping.zones) {
            if (zone.resolvedSample != sample)
                continue;
            if (zone.sampleStart >= info.frames ||
                (zone.sampleEnd != 0 && zone.sampleEnd > info.frames)) {
                error = "Kontakt zone " + std::to_string(zone.zoneId) +
                    " has sample bounds outside the source PCM payload.";
                return false;
            }
            const std::uint64_t zoneEnd = zone.sampleEnd == 0
                ? info.frames : zone.sampleEnd;
            for (const auto& loop : zone.loops) {
                if (loop.start < zone.sampleStart ||
                    loop.start >= zoneEnd ||
                    std::uint64_t(loop.start) + loop.length > zoneEnd) {
                    error = "Kontakt zone " + std::to_string(zone.zoneId) +
                        " has loop metadata outside its sample start/end range.";
                    return false;
                }
            }
        }
        if (totalFrames > options.maximumTotalPlaybackFrames - info.frames) {
            error = "Kontakt playback bank exceeds the total sample-frame limit.";
            return false;
        }
        totalFrames += info.frames;
        const std::uint64_t pcmBytes =
            info.frames * info.channels * sizeof(float);
        if (pcmBytes > options.maximumPlaybackPcmBytes -
                std::min(options.maximumPlaybackPcmBytes, totalPcmBytes)) {
            error = "Kontakt playback bank exceeds the 900 MiB PCM limit.";
            return false;
        }
        totalPcmBytes += pcmBytes;
        sampleInfo.push_back(info);
    }

    std::ofstream stream(temporary, std::ios::binary | std::ios::trunc);
    if (!stream) {
        error = "Could not create Kontakt playback bank: " + pathUtf8(output);
        return false;
    }
    std::uint64_t bytesWritten = 0;
    const std::uint64_t maximumBytes = 1024ull * 1024 * 1024;
    auto reserveBytes = [&](std::uint64_t bytes) {
        if (bytes > maximumBytes - std::min(maximumBytes, bytesWritten)) {
            error = "Kontakt playback bank exceeds the 1 GiB total size limit.";
            return false;
        }
        bytesWritten += bytes;
        return true;
    };
    auto writeU32 = [&](std::uint32_t value) {
        if (!reserveBytes(4))
            return false;
        writeU32Le(stream, value);
        return stream.good();
    };
    auto writeF32 = [&](double value) {
        if (!std::isfinite(value) ||
            value < -static_cast<double>(std::numeric_limits<float>::max()) ||
            value > static_cast<double>(std::numeric_limits<float>::max())) {
            error = "Kontakt playback bank contains a non-finite/out-of-range float.";
            return false;
        }
        if (!reserveBytes(4))
            return false;
        return writeFloat32Le(stream, static_cast<float>(value));
    };
    static constexpr char magic[8] = {'P','P','K','T','B','K','1','\0'};
    if (!reserveBytes(sizeof(magic))) {
        stream.close();
        std::filesystem::remove(temporary, ec);
        return false;
    }
    stream.write(magic, sizeof(magic));
    if (!stream.good() || !writeU32(1) ||
        !writeU32(static_cast<std::uint32_t>(samples.size())) ||
        !writeU32(static_cast<std::uint32_t>(mapping.zones.size()))) {
        error = "Could not write the Kontakt playback bank header.";
        stream.close();
        std::filesystem::remove(temporary, ec);
        return false;
    }
    for (const auto& zone : mapping.zones) {
        const std::uint32_t fields[] = {
            zone.zoneId, sampleIndices.at(zone.resolvedSample), zone.groupIndex,
            zone.roundRobinClass, zone.roundRobinPosition,
            zone.lowKey, zone.highKey, zone.rootKey,
            zone.lowVelocity, zone.highVelocity,
            zone.fadeLowKey, zone.fadeHighKey,
            zone.fadeLowVelocity, zone.fadeHighVelocity,
            zone.sampleStart, zone.sampleEnd, zone.sampleModRange,
            zone.sampleRate
        };
        for (std::uint32_t value : fields) {
            if (!writeU32(value))
                goto write_failed;
        }
        if (!writeF32(zone.tuneRaw) ||
            !writeF32(static_cast<double>(zone.volumeRaw) / 100.0) ||
            !writeF32(static_cast<double>(zone.panRaw) / 10.0) ||
            !writeU32(static_cast<std::uint32_t>(zone.loops.size())))
            goto write_failed;
        for (const auto& loop : zone.loops) {
            if (!writeU32(loop.mode) || !writeU32(loop.start) ||
                !writeU32(loop.length) || !writeU32(loop.crossfadeUs) ||
                !writeU32(loop.count) || !writeF32(loop.tuningCents))
                goto write_failed;
        }
    }

    for (std::size_t index = 0; index < samples.size(); ++index) {
        const auto& info = sampleInfo[index];
        if (info.frames > std::numeric_limits<std::uint32_t>::max() ||
            !writeU32(info.sampleRate) || !writeU32(info.channels) ||
            !writeU32(static_cast<std::uint32_t>(info.frames)))
            goto write_failed;
        AudioFileError audioError;
        auto reader = AudioFileReader::open(samples[index], audioError);
        if (!reader) {
            error = pathUtf8(samples[index]) + ": " + audioError.message;
            goto write_failed;
        }
        std::vector<double> decoded(65536 * info.channels);
        std::vector<unsigned char> encoded;
        encoded.resize(65536 * info.channels * sizeof(float));
        std::uint64_t frames = 0;
        while (frames < info.frames) {
            const std::uint64_t request =
                std::min<std::uint64_t>(65536, info.frames - frames);
            std::uint64_t received = 0;
            if (!reader->readFrames(decoded.data(), request, received, audioError) ||
                received == 0) {
                error = pathUtf8(samples[index]) + ": " + audioError.message;
                goto write_failed;
            }
            const std::size_t values =
                static_cast<std::size_t>(received) * info.channels;
            const std::size_t bytes = values * sizeof(float);
            for (std::size_t i = 0; i < values; ++i) {
                const double sample = decoded[i];
                if (!std::isfinite(sample) ||
                    sample < -static_cast<double>(std::numeric_limits<float>::max()) ||
                    sample > static_cast<double>(std::numeric_limits<float>::max())) {
                    error = pathUtf8(samples[index]) +
                        ": sample contains non-finite or out-of-range PCM.";
                    goto write_failed;
                }
                const float value = static_cast<float>(sample);
                std::uint32_t bits = 0;
                std::memcpy(&bits, &value, sizeof(bits));
                encoded[i * 4] = static_cast<unsigned char>(bits & 0xffu);
                encoded[i * 4 + 1] = static_cast<unsigned char>((bits >> 8) & 0xffu);
                encoded[i * 4 + 2] = static_cast<unsigned char>((bits >> 16) & 0xffu);
                encoded[i * 4 + 3] = static_cast<unsigned char>((bits >> 24) & 0xffu);
            }
            if (!reserveBytes(bytes))
                goto write_failed;
            stream.write(reinterpret_cast<const char*>(encoded.data()),
                         static_cast<std::streamsize>(bytes));
            if (!stream.good())
                goto write_failed;
            frames += received;
        }
    }

    stream.flush();
    if (!stream.good()) {
        error = "Could not flush Kontakt playback bank.";
        stream.close();
        std::filesystem::remove(temporary, ec);
        return false;
    }
    stream.close();
#if defined(_WIN32)
    if (!MoveFileExW(temporary.c_str(), output.c_str(),
            MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        error = "Could not atomically publish Kontakt playback bank (Windows error " +
            std::to_string(GetLastError()) + ").";
        std::filesystem::remove(temporary, ec);
        return false;
    }
#else
    std::filesystem::rename(temporary, output, ec);
    if (ec) {
        error = "Could not atomically publish Kontakt playback bank: " + ec.message();
        std::filesystem::remove(temporary, ec);
        return false;
    }
#endif
    return true;

write_failed:
    if (error.empty())
        error = "Could not write Kontakt playback bank.";
    stream.close();
    std::filesystem::remove(temporary, ec);
    return false;
}

} // namespace fmvst::measurement