// Measured piano data interface.
// CMake extracts src/data/PianoData.zip into the generated include directory.
// The engine only depends on the constants and structures declared here / in PianoData.h.
#pragma once
#include "PianoData.h"
#include <algorithm>
#include <cmath>

namespace fmvst {

struct PianoModel {
    static constexpr int keys()       { return pianodata::kKeys; }
    static constexpr int layers()     { return pianodata::kLayers; }
    static constexpr int partials()   { return pianodata::kPartials; }
    static constexpr int noiseBands() { return pianodata::kNoiseBands; }

    static int midi(int i)       { return pianodata::kMidi[i]; }
    static float velocity(int i) { return pianodata::kVelocity[i]; }
    static float noiseHz(int i) { return pianodata::kNoiseHz[i]; }

    struct Interp {
        float cents = 0.f;
        float logB = 0.f;
        struct P {
            float a1 = 0.f, a2 = 0.f, t1 = 0.f, t2 = 0.f;
            float beat = 0.f, balance = 0.f;
        } partial[pianodata::kPartials] {};
        float noise[pianodata::kNoiseBands] {};
        float soft = 1.f;
    };

    static Interp sample(int note, int vel) {
        Interp out;
        const int key = std::clamp(note, 21, 108);
        int k0 = 0;
        while (k0 < keys() - 2 && key >= midi(k0 + 1)) ++k0;
        const float kx = std::clamp((key - midi(k0)) / float(midi(k0 + 1) - midi(k0)), 0.f, 1.f);

        const int boundedVelocity = std::clamp(vel, 0, 127);
        int v0 = 0;
        while (v0 < layers() - 2 && boundedVelocity >= velocity(v0 + 1)) ++v0;
        const float vx = std::clamp((boundedVelocity - velocity(v0)) / (velocity(v0 + 1) - velocity(v0)), 0.f, 1.f);
        out.soft = boundedVelocity < velocity(0)
            ? std::pow(boundedVelocity / velocity(0), 1.4f) : 1.f;

        const auto& model = pianodata::kNotes;
        const pianodata::Note* src[4] = {
            &model[k0][v0], &model[k0 + 1][v0],
            &model[k0][v0 + 1], &model[k0 + 1][v0 + 1]
        };
        const float w[4] = {(1 - kx) * (1 - vx), kx * (1 - vx), (1 - kx) * vx, kx * vx};

        for (int i = 0; i < 4; ++i) {
            out.cents += w[i] * src[i]->cents;
            out.logB += w[i] * std::log(src[i]->inharmonicity);
        }
        for (int h = 0; h < partials(); ++h) {
            float la1 = 0, la2 = 0, lt1 = 0, lt2 = 0, beat = 0, bal = 0, sum = 0;
            for (int i = 0; i < 4; ++i) {
                const auto& p = src[i]->partial[h];
                if (p.a1 <= 0) continue;
                sum += w[i];
                la1 += w[i] * std::log(p.a1); la2 += w[i] * std::log(p.a2);
                lt1 += w[i] * std::log(p.t1); lt2 += w[i] * std::log(p.t2);
                beat += w[i] * p.beat; bal += w[i] * p.balance;
            }
            if (sum >= .05f) {
                out.partial[h] = {
                    std::exp(la1 / sum), std::exp(la2 / sum),
                    std::exp(lt1 / sum), std::exp(lt2 / sum),
                    beat / sum, std::clamp(bal / sum, -.6f, .6f)
                };
            }
        }
        for (int b = 0; b < noiseBands(); ++b)
            for (int i = 0; i < 4; ++i) out.noise[b] += w[i] * src[i]->noise[b];
        return out;
    }
};

} // namespace fmvst
