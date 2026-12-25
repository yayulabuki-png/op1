#include "src/engine/Piano.h"
#include "src/engine/ParametricAcoustics.h"

#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <vector>

namespace {

void writeU32(std::ostream& output, std::uint32_t value) {
    const unsigned char bytes[4] = {
        static_cast<unsigned char>(value),
        static_cast<unsigned char>(value >> 8),
        static_cast<unsigned char>(value >> 16),
        static_cast<unsigned char>(value >> 24)
    };
    output.write(reinterpret_cast<const char*>(bytes), 4);
}

void writeFloat(std::ostream& output, float value) {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    writeU32(output, bits);
}

template <size_t N>
void writeArray(std::ostream& output, const float (&values)[N]) {
    for (float value : values)
        writeFloat(output, value);
}

void writeNote(std::ostream& output, const fmvst::pianodata::Note& note) {
    writeFloat(output, note.cents);
    writeFloat(output, note.inharmonicity);
    writeFloat(output, note.attack);
    writeFloat(output, note.decayT20);
    writeFloat(output, note.rms);
    writeFloat(output, note.sustainGain);
    writeFloat(output, note.stereoCorr);
    writeFloat(output, note.stereoWidthDb);

    writeArray(output, note.envelope);
    for (const auto& band : note.noise)
        writeArray(output, band);
    for (const auto& band : note.noisePan)
        writeArray(output, band);
    writeArray(output, note.bodyAmp);
    writeArray(output, note.bodyPan);

    for (const auto& partial : note.partial) {
        writeFloat(output, partial.phase);
        writeFloat(output, partial.secondaryPhase);
        writeFloat(output, partial.beatCents);
        writeFloat(output, partial.unisonLevel);
        writeFloat(output, partial.decayT20);
        writeArray(output, partial.amplitude);
        writeArray(output, partial.ratio);
        writeArray(output, partial.stereo);
        writeU32(output, partial.hasAmplitude ? 1u : 0u);
    }
}

bool writePreset(const std::filesystem::path& path, float cents,
                 bool aliasSweep = false, std::uint32_t formatVersion = 2) {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output)
        return false;

    const char magic[8] = {
        'F', 'M', 'V', 'S', 'T', 'P',
        static_cast<char>(formatVersion == 1 ? '1' : '2'), '\0'
    };
    output.write(magic, sizeof(magic));
    for (std::uint32_t value : {
            formatVersion, 88u, 4u, 128u, 27u, 22u, 10u, 24u, 1u})
        writeU32(output, value);

    const std::string name = "Preset smoke test";
    writeU32(output, static_cast<std::uint32_t>(name.size()));
    writeU32(output, 1u); // Same body-mode family as the factory bank.
    output.write(name.data(), static_cast<std::streamsize>(name.size()));
    writeFloat(output, fmvst::pianodata::kReferenceRms);
    for (float value : fmvst::pianodata::kBodyHz)
        writeFloat(output, value);
    for (float value : fmvst::pianodata::kBodyTau)
        writeFloat(output, value);

    constexpr std::uint32_t midi = 60;
    constexpr std::uint32_t layer = 2; // Velocity-80 layer.
    writeU32(output, midi);
    writeU32(output, layer);
    auto custom = fmvst::pianodata::kNotes[midi - 21][layer];
    custom.cents = cents;
    custom.inharmonicity = 0.06f;
    // Prove that high-inharmonicity partial ratios survive binary loading;
    // the previous 0.90..1.10 clamp silently discarded this information.
    custom.partial[12].ratio[10] = formatVersion == 1 ? 6.55f : 64.006f;
    custom.partial[13].ratio[10] = 0.40f;
    custom.partial[14].ratio[10] = formatVersion == 1 ? 40.55f : 70.0f;
    if (aliasSweep) {
        custom.inharmonicity = 0.06f;
        for (auto& band : custom.noise)
            for (float& value : band) value = 0.f;
        for (auto& band : custom.noisePan)
            for (float& value : band) value = 0.f;
        for (float& value : custom.bodyAmp) value = 0.f;
        for (float& value : custom.bodyPan) value = 0.f;
        for (auto& partial : custom.partial) {
            for (float& value : partial.amplitude) value = 0.f;
            for (float& value : partial.stereo) value = 0.f;
            partial.hasAmplitude = false;
            partial.unisonLevel = 0.f;
        }
        auto& swept = custom.partial[100];
        for (float& value : swept.amplitude) value = 0.25f;
        for (float& value : swept.ratio) value = 0.50f;
        for (int point = 10; point < 22; ++point)
            swept.ratio[point] = 4.0f;
        swept.hasAmplitude = true;
        swept.unisonLevel = 0.f;
    }
    writeNote(output, custom);
    output.close();
    return output.good();
}


bool writeDynamicVelocityPreset(const std::filesystem::path& path) {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output)
        return false;
    const char magic[8] = {'F','M','V','S','T','P','3','\0'};
    output.write(magic, sizeof(magic));
    for (std::uint32_t value : {
            3u, 88u, 10u, 128u, 27u, 22u, 10u, 24u, 10u})
        writeU32(output, value);
    const std::string name = "Ten velocity profile test";
    writeU32(output, static_cast<std::uint32_t>(name.size()));
    writeU32(output, 1u);
    output.write(name.data(), static_cast<std::streamsize>(name.size()));
    writeFloat(output, fmvst::pianodata::kReferenceRms);
    for (float value : fmvst::pianodata::kBodyHz)
        writeFloat(output, value);
    for (float value : fmvst::pianodata::kBodyTau)
        writeFloat(output, value);

    constexpr std::uint32_t velocities[10] = {
        8u, 20u, 32u, 44u, 56u, 68u, 80u, 92u, 104u, 116u
    };
    for (std::uint32_t velocity : velocities) {
        writeU32(output, 60u);
        writeU32(output, velocity);
        auto custom = fmvst::pianodata::kNotes[39][2];
        custom.cents = 0.1f * float(velocity);
        custom.inharmonicity = 0.06f;
        custom.partial[12].ratio[10] = 64.006f;
        custom.partial[13].ratio[10] = 0.40f;
        custom.partial[14].ratio[10] = 70.0f;
        writeNote(output, custom);
    }
    output.close();
    return output.good();
}


void writeString(std::ostream& output, const std::string& value) {
    writeU32(output, static_cast<std::uint32_t>(value.size()));
    output.write(value.data(), static_cast<std::streamsize>(value.size()));
}

bool writeAcousticPreset(const std::filesystem::path& path) {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output)
        return false;
    const char magic[8] = {'F','M','V','S','T','P','4','\0'};
    output.write(magic, sizeof(magic));
    for (std::uint32_t value : {
            4u, 88u, 1u, 128u, 27u, 22u, 10u, 24u, 1u})
        writeU32(output, value);
    writeU32(output, 2u); // Two measured hammer variants.
    writeU32(output, 2u); // Two independently measured microphone profiles.

    const std::string name = "Acoustic v4 test";
    writeU32(output, static_cast<std::uint32_t>(name.size()));
    writeU32(output, 1u);
    output.write(name.data(), static_cast<std::streamsize>(name.size()));
    writeFloat(output, fmvst::pianodata::kReferenceRms);
    for (float value : fmvst::pianodata::kBodyHz)
        writeFloat(output, value);
    for (float value : fmvst::pianodata::kBodyTau)
        writeFloat(output, value);

    writeU32(output, 60u);
    writeU32(output, 80u);
    auto note = fmvst::pianodata::kNotes[39][2];
    note.cents = 1.25f;
    writeNote(output, note);

    const auto writeHammer = [&output](std::uint32_t variant, float gain,
                                        float modeFrequency) {
        writeU32(output, fmvst::kAcousticHammer);
        writeU32(output, 60u);
        writeU32(output, 80u);
        writeU32(output, variant);
        writeFloat(output, gain);
        writeFloat(output, variant == 0 ? 0.002f : 0.006f);
        writeFloat(output, 0.35f);
        writeFloat(output, 0.12f);
        writeU32(output, 2u);
        writeFloat(output, 0.0f);
        writeFloat(output, 0.004f);
        writeFloat(output, 0.2f);
        writeFloat(output, 1.0f);
        writeU32(output, 1u);
        writeFloat(output, 900.0f);
        writeFloat(output, 0.5f);
        writeFloat(output, 0.12f);
        writeFloat(output, -0.2f);
        writeU32(output, 1u);
        writeFloat(output, modeFrequency);
        writeFloat(output, 0.4f);
        writeFloat(output, 20.0f);
        writeFloat(output, 0.1f);
    };
    writeHammer(0u, 0.25f, 1200.0f);
    writeHammer(1u, 0.50f, 1350.0f);

    const auto writeMicrophone = [&output](
        const std::string& id, const std::string& type,
        const std::string& model, const std::string& directivity,
        const std::string& position, float distance, float azimuth,
        float elevation, bool reference, float gainDb, float delayMs,
        float bandGainDb) {
        writeString(output, id);
        writeString(output, type);
        writeString(output, model);
        writeString(output, directivity);
        writeString(output, position);
        writeFloat(output, distance);
        writeFloat(output, azimuth);
        writeFloat(output, elevation);
        writeU32(output, reference ? 1u : 0u);
        writeFloat(output, gainDb);
        writeFloat(output, delayMs);
        writeU32(output, 1u);
        writeFloat(output, 1000.0f);
        writeFloat(output, bandGainDb);
    };
    writeMicrophone("close", "condenser", "test close", "cardioid",
                    "under lid", 0.25f, 15.0f, 20.0f,
                    true, 0.0f, 0.0f, 0.0f);
    writeMicrophone("room", "omnidirectional pair", "test room", "omni",
                    "room", 3.0f, 0.0f, 0.0f,
                    false, -6.0f, 1.25f, 3.0f);
    output.close();
    return output.good();
}

bool near(float a, float b, float epsilon = 1e-4f) {
    return std::fabs(a - b) <= epsilon;
}

bool hasCents(float expected) {
    const float noteCents = fmvst::PianoModel::lookup(60, 80).cents;
    const float sympatheticCents =
        fmvst::PianoModel::sympatheticParameters(60).cents;
    const float noteB = fmvst::PianoModel::lookup(60, 80).inharmonicity;
    const float sympatheticB =
        fmvst::PianoModel::sympatheticParameters(60).inharmonicity;
    return near(noteCents, expected) && near(sympatheticCents, expected) &&
           near(noteB, 0.06f) && near(sympatheticB, 0.06f);
}

bool hasExtendedRatios() {
    const auto measured = fmvst::PianoModel::lookup(60, 80);
    return near(measured.partial[12].ratio[10], 64.006f) &&
           near(measured.partial[13].ratio[10], 0.40f) &&
           near(measured.partial[14].ratio[10], 65.0f);
}

bool hasLegacyRatios() {
    const auto measured = fmvst::PianoModel::lookup(60, 80);
    return near(measured.partial[12].ratio[10], 6.55f) &&
           near(measured.partial[13].ratio[10], 0.40f) &&
           near(measured.partial[14].ratio[10], 32.0f);
}

} // namespace

int main() {
    using fmvst::PianoModel;
    using fmvst::detail::RuntimePresetStore;
    using fmvst::AcousticEventModel;
    using fmvst::AcousticMicrophoneProfile;
    using fmvst::MicrophoneTransferModel;
    using fmvst::kAcousticHammer;

    const auto temp = std::filesystem::temp_directory_path();
    const auto pathA = temp / "fmvst-measured-preset-instance-a.fmpreset";
    const auto pathB = temp / "fmvst-measured-preset-instance-b.fmpreset";
    const auto invalidPath = temp / "fmvst-measured-preset-invalid.fmpreset";
    const auto aliasPath = temp / "fmvst-measured-preset-alias-sweep.fmpreset";
    const auto legacyPath = temp / "fmvst-measured-preset-v1-legacy.fmpreset";
    const auto dynamicPath = temp / "fmvst-measured-preset-ten-velocity.fmpreset";
    const auto acousticPath = temp / "fmvst-measured-preset-acoustic-v4.fmpreset";

    constexpr float expectedA = 7.25f;
    constexpr float expectedB = -4.50f;
    if (!writePreset(pathA, expectedA) || !writePreset(pathB, expectedB) ||
        !writePreset(aliasPath, 0.0f, true) ||
        !writePreset(legacyPath, 0.0f, false, 1) ||
        !writeDynamicVelocityPreset(dynamicPath) ||
        !writeAcousticPreset(acousticPath)) {
        std::cerr << "Could not write measured preset fixtures.\n";
        return 1;
    }

    PianoModel::resetPreset();
    const float factoryCents = PianoModel::lookup(60, 80).cents;
    RuntimePresetStore instanceA;
    RuntimePresetStore instanceB;
    RuntimePresetStore stateRestore;

    std::string error;
    {
        PianoModel::PresetScope scope(instanceA);
        if (!PianoModel::loadPresetFromFile(pathA, &error) ||
            !hasCents(expectedA) || !hasExtendedRatios()) {
            std::cerr << "Instance A preset did not load: " << error << "\n";
            return 2;
        }
    }
    RuntimePresetStore legacyStore;
    {
        PianoModel::PresetScope scope(legacyStore);
        if (!PianoModel::loadPresetFromFile(legacyPath, &error) ||
            !hasLegacyRatios()) {
            std::cerr << "Legacy v1 preset was not preserved: " << error << "\n";
            return 13;
        }
    }
    {
        PianoModel::PresetScope scope(instanceB);
        if (!PianoModel::loadPresetFromFile(pathB, &error) || !hasCents(expectedB)) {
            std::cerr << "Instance B preset did not load: " << error << "\n";
            return 3;
        }
    }
    {
        PianoModel::PresetScope scope(instanceA);
        if (!hasCents(expectedA)) {
            std::cerr << "Loading instance B changed instance A.\n";
            return 4;
        }
    }
    RuntimePresetStore dynamicStore;
    {
        PianoModel::PresetScope scope(dynamicStore);
        if (!PianoModel::loadPresetFromFile(dynamicPath, &error)) {
            std::cerr << "Ten-velocity v3 preset did not load: " << error << "\n";
            return 14;
        }
        const auto exact = PianoModel::lookup(60, 80);
        const auto blended = PianoModel::lookup(60, 86);
        const auto top = PianoModel::lookup(60, 116);
        if (!near(exact.cents, 8.0f) || !near(blended.cents, 8.6f) ||
            !near(top.cents, 11.6f) ||
            !near(exact.partial[12].ratio[10], 64.006f) ||
            !near(exact.partial[14].ratio[10], 65.0f)) {
            std::cerr << "Variable velocity profile lookup/interpolation failed.\\n";
            return 15;
        }
    }


    RuntimePresetStore acousticStore;
    {
        PianoModel::PresetScope scope(acousticStore);
        if (!PianoModel::loadPresetFromFile(acousticPath, &error)) {
            std::cerr << "Acoustic v4 preset did not load: " << error << "\n";
            return 16;
        }
        AcousticEventModel hammer;
        AcousticMicrophoneProfile roomMic;
        MicrophoneTransferModel roomTransfer;
        if (!near(PianoModel::lookup(60, 80).cents, 1.25f) ||
            PianoModel::acousticEventVariantCount(kAcousticHammer, 60, 80) != 2 ||
            !PianoModel::acousticEvent(kAcousticHammer, 60, 80, hammer, 0) ||
            !near(hammer.masterGain, 0.25f) ||
            !near(hammer.modes[0].frequencyHz, 1200.0f) ||
            !PianoModel::acousticEvent(kAcousticHammer, 60, 80, hammer, 1) ||
            !near(hammer.masterGain, 0.50f) ||
            !near(hammer.onsetDelaySeconds, 0.006f) ||
            !near(hammer.modes[0].frequencyHz, 1350.0f) ||
            PianoModel::microphoneCount() != 2 ||
            PianoModel::referenceMicrophoneIndex() != 0 ||
            !PianoModel::microphoneProfile(1, roomMic) ||
            roomMic.id != "room" ||
            !PianoModel::microphoneTransfer(1, roomTransfer) ||
            !near(roomTransfer.relativeGainDb, -6.0f) ||
            !near(roomTransfer.relativeDelayMs, 1.25f) ||
            !near(roomTransfer.bandGainDb[0], 3.0f)) {
            std::cerr << "Acoustic v4 mismatch: cents=" << PianoModel::lookup(60, 80).cents
                      << " variants=" << PianoModel::acousticEventVariantCount(kAcousticHammer, 60, 80)
                      << " event0=" << hammer.masterGain
                      << " eventDelay=" << hammer.onsetDelaySeconds
                      << " mode=" << hammer.modes[0].frequencyHz
                      << " microphones=" << PianoModel::microphoneCount()
                      << " refIndex=" << PianoModel::referenceMicrophoneIndex()
                      << " roomId=" << roomMic.id
                      << " roomGain=" << roomTransfer.relativeGainDb
                      << " roomDelay=" << roomTransfer.relativeDelayMs
                      << " roomBand=" << roomTransfer.bandGainDb[0] << "\\n";
            return 17;
        }
    }

    if (!near(PianoModel::lookup(60, 80).cents, factoryCents)) {
        std::cerr << "A plug-in instance changed the standalone factory bank.\n";
        return 5;
    }

    // A measured high partial begins in-band and then sweeps above the
    // render ceiling. It must be audible before the crossing and muted after.
    RuntimePresetStore aliasStore;
    {
        PianoModel::PresetScope scope(aliasStore);
        if (!PianoModel::loadPresetFromFile(aliasPath, &error)) {
            std::cerr << "Alias-sweep preset did not load: " << error << "\n";
            return 11;
        }
        fmvst::PianoVoice sweptVoice;
        sweptVoice.prepare(48000.0);
        sweptVoice.start(0, 60, 80, fmvst::PianoTone{}, 1234);
        float earlyPeak = 0.f, latePeak = 0.f;
        bool finite = true;
        const int totalBlocks = static_cast<int>(1.25 * 48000.0 / fmvst::kChunk);
        const int lateStart = static_cast<int>(1.0 * 48000.0 / fmvst::kChunk);
        for (int block = 0; block < totalBlocks; ++block) {
            float left[fmvst::kChunk] = {};
            float right[fmvst::kChunk] = {};
            sweptVoice.render(left, right, fmvst::kChunk);
            for (int i = 0; i < fmvst::kChunk; ++i) {
                finite = finite && std::isfinite(left[i]) && std::isfinite(right[i]);
                const float peak = std::max(std::fabs(left[i]), std::fabs(right[i]));
                if (block < lateStart) earlyPeak = std::max(earlyPeak, peak);
                else latePeak = std::max(latePeak, peak);
            }
        }
        if (!finite || earlyPeak <= 1e-9f || latePeak >= 1e-9f) {
            std::cerr << "High-partial sweep failed: early=" << earlyPeak
                      << " late=" << latePeak << "\n";
            return 12;
        }
        PianoModel::resetPreset();
    }

    {
        std::ofstream invalid(invalidPath, std::ios::binary | std::ios::trunc);
        invalid << "not a preset";
    }
    {
        PianoModel::PresetScope scope(instanceA);
        if (PianoModel::loadPresetFromFile(invalidPath, &error)) {
            std::cerr << "Invalid preset unexpectedly loaded.\n";
            return 6;
        }
        if (!hasCents(expectedA)) {
            std::cerr << "A failed load changed the active instance preset.\n";
            return 7;
        }
    }

    // VST component state restores the same scalar bank from in-memory bytes.
    std::vector<char> bytes;
    {
        std::ifstream input(pathB, std::ios::binary);
        bytes.assign(std::istreambuf_iterator<char>(input),
                     std::istreambuf_iterator<char>());
    }
    {
        PianoModel::PresetScope scope(stateRestore);
        if (bytes.empty() ||
            !PianoModel::loadPresetFromBytes(bytes.data(), bytes.size(), &error) ||
            !hasCents(expectedB)) {
            std::cerr << "In-memory preset state restore failed: " << error << "\n";
            return 8;
        }
    }

    {
        PianoModel::PresetScope scope(instanceA);
        PianoModel::resetPreset();
        if (!near(PianoModel::lookup(60, 80).cents, factoryCents)) {
            std::cerr << "Instance A factory restore failed.\n";
            return 9;
        }
    }
    {
        PianoModel::PresetScope scope(instanceB);
        if (!hasCents(expectedB)) {
            std::cerr << "Restoring instance A changed instance B.\n";
            return 10;
        }
        PianoModel::resetPreset();
    }
    {
        PianoModel::PresetScope scope(stateRestore);
        PianoModel::resetPreset();
    }

    std::error_code ignored;
    std::filesystem::remove(pathA, ignored);
    std::filesystem::remove(pathB, ignored);
    std::filesystem::remove(invalidPath, ignored);
    std::filesystem::remove(aliasPath, ignored);
    std::filesystem::remove(dynamicPath, ignored);
    std::filesystem::remove(acousticPath, ignored);
    std::cout << "Per-instance preset isolation, memory-state restore, invalid-file rejection, and factory restore passed.\n";
    return 0;
}
