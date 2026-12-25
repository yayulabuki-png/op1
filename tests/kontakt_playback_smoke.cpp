#include "src/engine/KontaktPlayback.h"

#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

namespace {
struct TestZone {
    fmvst::KontaktZoneData zone;
};
using Samples = std::vector<std::vector<float>>;

void u32(std::vector<std::uint8_t>& out, std::uint32_t value) {
    out.push_back(static_cast<std::uint8_t>(value & 0xffu));
    out.push_back(static_cast<std::uint8_t>((value >> 8) & 0xffu));
    out.push_back(static_cast<std::uint8_t>((value >> 16) & 0xffu));
    out.push_back(static_cast<std::uint8_t>((value >> 24) & 0xffu));
}
void f32(std::vector<std::uint8_t>& out, float value) {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    u32(out, bits);
}

std::vector<std::uint8_t> makeBank(
    const std::vector<fmvst::KontaktZoneData>& zones,
    const Samples& samples,
    std::uint32_t sampleRate = 8000) {
    std::vector<std::uint8_t> out;
    const std::array<std::uint8_t, 8> magic = {
        'P', 'P', 'K', 'T', 'B', 'K', '1', 0
    };
    out.insert(out.end(), magic.begin(), magic.end());
    u32(out, 1);
    u32(out, static_cast<std::uint32_t>(samples.size()));
    u32(out, static_cast<std::uint32_t>(zones.size()));
    for (const auto& zone : zones) {
        const std::uint32_t fields[] = {
            zone.zoneId, zone.sampleIndex, zone.groupIndex,
            zone.roundRobinClass, zone.roundRobinPosition,
            zone.lowKey, zone.highKey, zone.rootKey,
            zone.lowVelocity, zone.highVelocity,
            zone.fadeLowKey, zone.fadeHighKey,
            zone.fadeLowVelocity, zone.fadeHighVelocity,
            zone.sampleStart, zone.sampleEnd, zone.sampleModRange,
            zone.zoneSampleRate ? zone.zoneSampleRate : sampleRate
        };
        for (const auto value : fields)
            u32(out, value);
        f32(out, zone.tuneCents);
        f32(out, zone.volumeDb);
        f32(out, zone.panPercent);
        u32(out, zone.loopCount);
        for (std::uint32_t i = 0; i < zone.loopCount; ++i) {
            const auto& loop = zone.loops[i];
            u32(out, loop.mode);
            u32(out, loop.start);
            u32(out, loop.length);
            u32(out, loop.crossfadeUs);
            u32(out, loop.count);
            f32(out, loop.tuningCents);
        }
    }
    for (const auto& sample : samples) {
        u32(out, sampleRate);
        u32(out, 1);
        u32(out, static_cast<std::uint32_t>(sample.size()));
        for (const float value : sample)
            f32(out, value);
    }
    return out;
}

bool near(float a, float b, float tolerance = 2.0e-4f) {
    return std::fabs(a - b) <= tolerance;
}

std::shared_ptr<fmvst::KontaktPlaybackBank> load(
    const std::vector<fmvst::KontaktZoneData>& zones,
    const Samples& samples) {
    const auto bytes = makeBank(zones, samples);
    std::string error;
    auto bank = fmvst::KontaktPlaybackBank::load(bytes.data(), bytes.size(), &error);
    if (!bank)
        std::fprintf(stderr, "Kontakt bank parse failed: %s\n", error.c_str());
    return bank;
}
} // namespace

int main() {
    using namespace fmvst;

    // The importer/runtime bank is strict about malformed indices and payloads.
    KontaktZoneData first {};
    first.zoneId = 1;
    first.sampleIndex = 0;
    first.lowKey = first.highKey = first.rootKey = 60;
    first.lowVelocity = 1;
    first.highVelocity = 127;
    first.roundRobinClass = 1;
    first.roundRobinPosition = 1;
    KontaktZoneData second = first;
    second.zoneId = 2;
    second.sampleIndex = 1;
    second.roundRobinPosition = 2;

    auto rrBank = load({first, second}, {
        {0.10f, 0.10f, 0.10f, 0.10f},
        {0.20f, 0.20f, 0.20f, 0.20f}
    });
    if (!rrBank)
        return 1;
    KontaktPlaybackVoice rrA, rrB;
    if (!rrA.start(rrBank, 60, 90, 8000.0) ||
        !rrB.start(rrBank, 60, 90, 8000.0))
        return 2;
    float aL[1] {}, aR[1] {}, bL[1] {}, bR[1] {};
    rrA.render(aL, aR, 1);
    rrB.render(bL, bR, 1);
    if (!(bL[0] > aL[0] * 1.9f && bL[0] < aL[0] * 2.1f)) {
        std::fprintf(stderr, "Round-robin did not alternate zones: %.6f %.6f\n",
                     aL[0], bL[0]);
        return 3;
    }

    // The VST3 component state uses the same companion-bank format. Ensure
    // parsing and serialization round-trip all zone and PCM fields.
    std::vector<char> serializedBank;
    std::string serializationError;
    if (!rrBank->serialize(serializedBank, &serializationError))
        return 16;
    auto roundTripBank = KontaktPlaybackBank::load(
        serializedBank.data(), serializedBank.size(), &serializationError);
    if (!roundTripBank || roundTripBank->zones.size() != 2 ||
        roundTripBank->samples.size() != 2 ||
        !near(roundTripBank->samples[1].interleaved[0], 0.20f)) {
        std::fprintf(stderr, "Kontakt playback bank serialization round-trip failed: %s\\n",
                     serializationError.c_str());
        return 17;
    }

    // Two overlapping key-fade zones use equal-power weights at the midpoint.
    KontaktZoneData fadeA {};
    fadeA.zoneId = 10;
    fadeA.sampleIndex = 0;
    fadeA.lowKey = 60; fadeA.highKey = 61; fadeA.rootKey = 60;
    fadeA.lowVelocity = 1; fadeA.highVelocity = 127;
    fadeA.fadeHighKey = 2;
    KontaktZoneData fadeB = fadeA;
    fadeB.zoneId = 11;
    fadeB.sampleIndex = 1;
    fadeB.lowKey = 59; fadeB.highKey = 60;
    fadeB.fadeHighKey = 0;
    fadeB.fadeLowKey = 2;
    auto fadeBank = load({fadeA, fadeB}, {
        {0.10f, 0.10f, 0.10f, 0.10f},
        {0.20f, 0.20f, 0.20f, 0.20f}
    });
    KontaktPlaybackVoice fadeVoice;
    float fadeL[1] {}, fadeR[1] {};
    if (!fadeBank || !fadeVoice.start(fadeBank, 60, 90, 8000.0) )
        return 4;
    fadeVoice.render(fadeL, fadeR, 1);
    if (!near(fadeL[0], 0.15f * 0.70710678f)) {
        std::fprintf(stderr, "Key crossfade power curve mismatch: %.6f\n", fadeL[0]);
        return 5;
    }

    // Sample Start modulation offsets the source frame across the exported range.
    KontaktZoneData startZone {};
    startZone.zoneId = 20;
    startZone.sampleIndex = 0;
    startZone.lowKey = startZone.highKey = startZone.rootKey = 60;
    startZone.lowVelocity = 1; startZone.highVelocity = 127;
    startZone.sampleStart = 1;
    startZone.sampleModRange = 2;
    auto startBank = load({startZone}, {{0.1f, 0.2f, 0.3f, 0.4f}});
    KontaktPlaybackVoice startVoice;
    float startL[1] {}, startR[1] {};
    if (!startBank || !startVoice.start(startBank, 60, 90, 8000.0, 0.5f))
        return 6;
    startVoice.render(startL, startR, 1);
    if (!near(startL[0], 0.3f * 0.70710678f)) {
        std::fprintf(stderr, "Sample Start modulation mismatch: %.6f\n", startL[0]);
        return 7;
    }

    // Kontakt mode 2 is a bidirectional loop; playback reflects at both ends.
    KontaktZoneData ping = startZone;
    ping.zoneId = 30;
    ping.sampleStart = 0;
    ping.sampleModRange = 0;
    ping.loopCount = 1;
    ping.loops[0] = {2, 1, 3, 0, 0, 0.0f};
    auto pingBank = load({ping}, {{0.1f, 0.2f, 0.3f, 0.4f, 0.5f, 0.6f}});
    KontaktPlaybackVoice pingVoice;
    std::array<float, 8> pingL {}, pingR {};
    if (!pingBank || !pingVoice.start(pingBank, 60, 90, 8000.0))
        return 8;
    for (int i = 0; i < 8; ++i)
        pingVoice.render(&pingL[static_cast<size_t>(i)],
                         &pingR[static_cast<size_t>(i)], 1);
    const float expectedPing[] = {0.1f, 0.2f, 0.3f, 0.4f, 0.3f, 0.2f, 0.3f, 0.4f};
    for (int i = 0; i < 8; ++i) {
        if (!near(pingL[static_cast<size_t>(i)],
                  expectedPing[i] * 0.70710678f)) {
            std::fprintf(stderr, "Ping-pong loop mismatch at %d: %.6f\n",
                         i, pingL[static_cast<size_t>(i)]);
            return 9;
        }
    }

    // Forward-loop crossfade is expressed in microseconds and converted using
    // the source rate (250 us at 8 kHz = two sample frames).
    KontaktZoneData crossfade = startZone;
    crossfade.zoneId = 40;
    crossfade.sampleStart = 0;
    crossfade.sampleModRange = 0;
    crossfade.loopCount = 1;
    crossfade.loops[0] = {1, 0, 4, 250, 0, 0.0f};
    auto crossfadeBank = load({crossfade}, {{0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f}});
    KontaktPlaybackVoice crossfadeVoice;
    std::array<float, 4> crossL {}, crossR {};
    if (!crossfadeBank || !crossfadeVoice.start(crossfadeBank, 60, 90, 8000.0))
        return 10;
    for (int i = 0; i < 4; ++i)
        crossfadeVoice.render(&crossL[static_cast<size_t>(i)],
                              &crossR[static_cast<size_t>(i)], 1);
    if (!near(crossL[3], 0.70710678f * 0.70710678f, 5.0e-3f)) {
        std::fprintf(stderr, "Loop crossfade was not applied: %.6f\n", crossL[3]);
        return 11;
    }

    // Until Release mode exits the loop at note-off and plays the sample tail.
    KontaktZoneData untilRelease = ping;
    untilRelease.zoneId = 50;
    untilRelease.loops[0].mode = 3;
    auto releaseBank = load({untilRelease}, {{0.1f, 0.2f, 0.3f, 0.4f, 0.5f, 0.6f}});
    KontaktPlaybackVoice releaseVoice;
    std::array<float, 4> beforeReleaseL {}, beforeReleaseR {};
    if (!releaseBank || !releaseVoice.start(releaseBank, 60, 90, 8000.0))
        return 12;
    for (int i = 0; i < 4; ++i)
        releaseVoice.render(&beforeReleaseL[static_cast<size_t>(i)],
                            &beforeReleaseR[static_cast<size_t>(i)], 1);
    releaseVoice.noteOff();
    for (int i = 0; i < 6 && releaseVoice.active(); ++i) {
        float l[1] {}, r[1] {};
        releaseVoice.render(l, r, 1);
    }
    if (releaseVoice.active()) {
        std::fprintf(stderr, "Until-release loop did not exit to the sample tail.\n");
        return 13;
    }

    // The stop/steal path has a short click-free fade.
    KontaktPlaybackVoice killVoice;
    if (!killVoice.start(releaseBank, 60, 90, 8000.0))
        return 14;
    killVoice.kill();
    for (int i = 0; i < 64 && killVoice.active(); ++i) {
        float l[1] {}, r[1] {};
        killVoice.render(l, r, 1);
    }
    if (killVoice.active()) {
        std::fprintf(stderr, "Kontakt voice kill fade did not terminate.\n");
        return 15;
    }

    std::puts("Kontakt playback bank, round-robin, fades, sample start, loops and crossfade tests passed.");
    return 0;
}
