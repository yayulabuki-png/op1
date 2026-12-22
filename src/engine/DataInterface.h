// Meta Piano measured-data interface.
// The generated bank is derived from all 352 full-quality CC0 source WAV masters.
// Instrument-specific measurements stay behind PianoModel so the DSP core remains
// independent of the source library layout.
#pragma once
#include "MetaPianoData.h"
#include <algorithm>
#include <cmath>

namespace fmvst {

struct PianoModel {
    static constexpr int keys() { return pianodata::kKeys; }
    static constexpr int layers() { return pianodata::kLayers; }
    static constexpr int partials() { return pianodata::kPartials; }
    static constexpr int noiseBands() { return pianodata::kNoiseBands; }
    static constexpr int bodyModes() { return pianodata::kBodyModes; }

    static int midi(int i) { return pianodata::kMidi[i]; }
    static int velocity(int i) { return pianodata::kVelocity[i]; }
    static float noiseHz(int i) { return pianodata::kNoiseHz[i]; }
    static float bodyModeHz(int i) { return pianodata::kBodyHz[i]; }
    static float bodyModeTau(int i) { return pianodata::kBodyTau[i]; }

    struct Partial {
        float ratio = 1.f;
        float a1 = 0.f;
        float a2 = 0.f;
        float t1 = 0.5f;
        float t2 = 1.0f;
        float beat = 0.f;
        float balance = 0.f;
    };

    struct Interp {
        float cents = 0.f;
        float logB = std::log(0.0002f);
        float attack = 0.028f;
        float releaseT20 = 2.5f;
        float rms = 0.f;
        Partial partial[pianodata::kPartials] {};
        float noise[pianodata::kNoiseBands] {};
    };

    static Interp sample(int note, int velocityValue) {
        Interp out;
        out.cents = out.attack = out.releaseT20 = out.rms = 0.f;
        out.logB = 0.f;
        const int key = std::clamp(note, midi(0), midi(keys() - 1));
        int k0 = 0;
        while (k0 < keys() - 2 && key >= midi(k0 + 1))
            ++k0;
        const int k1 = k0 + 1;
        const float kx = std::clamp(
            (key - midi(k0)) / float(midi(k1) - midi(k0)), 0.f, 1.f);

        // The source SFZ uses four layers with equal-power crossfades around
        // the 32/64/96 velocity boundaries. The parameter bank stores layer
        // centres at 16/48/80/112; interpolate only across the split windows.
        const int v = std::clamp(velocityValue, 1, 127);
        int v0 = 0;
        int v1 = 0;
        float vx = 0.f;
        if (v < 24) {
            v0 = v1 = 0;
        } else if (v < 40) {
            v0 = 0; v1 = 1; vx = (v - 24) / 16.f;
        } else if (v < 56) {
            v0 = v1 = 1;
        } else if (v < 72) {
            v0 = 1; v1 = 2; vx = (v - 56) / 16.f;
        } else if (v < 88) {
            v0 = v1 = 2;
        } else if (v < 104) {
            v0 = 2; v1 = 3; vx = (v - 88) / 16.f;
        } else {
            v0 = v1 = 3;
        }

        const float vLower = std::cos(vx * 1.57079632679f);
        const float vUpper = std::sin(vx * 1.57079632679f);
        const float w[4] = {
            (1.f - kx) * vLower,
            kx * vLower,
            (1.f - kx) * vUpper,
            kx * vUpper
        };
        const pianodata::Note* src[4] = {
            &pianodata::kNotes[k0][v0],
            &pianodata::kNotes[k1][v0],
            &pianodata::kNotes[k0][v1],
            &pianodata::kNotes[k1][v1]
        };

        for (int i = 0; i < 4; ++i) {
            out.cents += w[i] * src[i]->cents;
            out.logB += w[i] * std::log(std::max(src[i]->inharmonicity, 1e-7f));
            out.attack += w[i] * src[i]->attack;
            out.releaseT20 += w[i] * src[i]->releaseT20;
            out.rms += w[i] * src[i]->rms;
        }

        for (int h = 0; h < partials(); ++h) {
            Partial p {};
            float ratio = 0.f, a1 = 0.f, a2 = 0.f, t1 = 0.f, t2 = 0.f;
            float beat = 0.f, balance = 0.f;
            float validWeight = 0.f;
            for (int i = 0; i < 4; ++i) {
                const auto& q = src[i]->partial[h];
                if (q.a1 + q.a2 <= 0.f)
                    continue;
                validWeight += w[i];
                ratio += w[i] * q.ratio;
                a1 += w[i] * q.a1;
                a2 += w[i] * q.a2;
                t1 += w[i] * q.t1;
                t2 += w[i] * q.t2;
                beat += w[i] * q.beat;
                balance += w[i] * q.balance;
            }
            if (validWeight > 1e-5f) {
                const float inv = 1.f / validWeight;
                p.ratio = std::clamp(ratio * inv, 0.85f, 1.20f);
                p.a1 = a1 * inv;
                p.a2 = a2 * inv;
                p.t1 = std::clamp(t1 * inv, 0.035f, 8.f);
                p.t2 = std::clamp(t2 * inv, 0.035f, 12.f);
                p.beat = beat * inv;
                p.balance = std::clamp(balance * inv, -0.75f, 0.75f);
            }
            out.partial[h] = p;
        }
        for (int b = 0; b < noiseBands(); ++b) {
            float value = 0.f;
            for (int i = 0; i < 4; ++i)
                value += w[i] * src[i]->noise[b];
            out.noise[b] = std::max(0.f, value);
        }
        out.attack = std::clamp(out.attack, 0.006f, 0.12f);
        out.releaseT20 = std::clamp(out.releaseT20, 0.15f, 18.f);
        out.logB = std::clamp(out.logB, std::log(1e-7f), std::log(0.03f));
        return out;
    }

    static float inharmonicity(int note) {
        const int key = std::clamp(note, midi(0), midi(keys() - 1));
        const int index = key - midi(0);
        float sum = 0.f;
        for (int layer = 0; layer < layers(); ++layer)
            sum += pianodata::kNotes[index][layer].inharmonicity;
        return std::clamp(sum / layers(), 1e-7f, 0.03f);
    }

    static float decayT20(int note) {
        const int key = std::clamp(note, midi(0), midi(keys() - 1));
        const int index = key - midi(0);
        float sum = 0.f;
        for (int layer = 0; layer < layers(); ++layer)
            sum += pianodata::kNotes[index][layer].releaseT20;
        return std::clamp(sum / layers(), 0.15f, 18.f);
    }

    static float sympatheticT60(int note) {
        // T20 is measured from the recorded note tail; use a conservative
        // 1.5x conversion for the coupled-string resonator and clamp extremes.
        return std::clamp(decayT20(note) * 1.5f, 0.45f, 7.0f);
    }
};

} // namespace fmvst
