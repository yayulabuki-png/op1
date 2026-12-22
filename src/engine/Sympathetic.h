// Meta Piano sympathetic response.
// Retains the existing 72-string resonator bank but derives pitch stiffness and
// open-string decay from measured Meta Piano key data.
#pragma once
#include "DataInterface.h"
#include "../dsp/Simd.h"
#include <algorithm>
#include <array>
#include <cmath>

namespace fmvst {

class Sympathetic {
public:
    static constexpr int kStrings = PianoModel::keys();
    static constexpr int kLowest = 21;

    void prepare(double rate, double sustainScale = 1.0) {
        sr = (std::isfinite(rate) && rate >= 8000.0 && rate <= 384000.0)
            ? rate : 48000.0;
        scale = (std::isfinite(sustainScale) && sustainScale > 0.0)
            ? std::clamp(sustainScale, 0.1, 5.0) : 1.0;
        for (int i = 0; i < kStrings; ++i) {
            const int note = kLowest + i;
            const double cents = PianoModel::pitchCents(note);
            const double b = PianoModel::inharmonicity(note);
            const double base = 440.0 * std::pow(
                2.0, (note - 69) / 12.0 + cents / 1200.0);
            // Keep the measured fundamental tuning and add a small stiffness
            // correction to the resonator's effective centre frequency.
            const double f = base * std::sqrt((1.0 + b) / (1.0 + 0.35 * b));
            om[i] = 6.283185307179586 * f / sr;
            const auto measuredNote = PianoModel::lookup(note, 80);
            const float fundamentalExcitation = PianoModel::partialAmplitude(measuredNote, 0, 0.40f);
            coupling[i] = std::clamp(0.20f + 0.80f * fundamentalExcitation, 0.12f, 0.95f);
            const double closedRadius = std::exp(-6.90775527898 / (0.075 * sr));
            const double openT60 = std::clamp(
                PianoModel::sympatheticT60(note) * scale, 0.45, 7.0);
            const double openRadius = std::exp(-6.90775527898 / (openT60 * sr));
            closedCr[i] = float(closedRadius * std::cos(om[i]));
            closedCi[i] = float(closedRadius * std::sin(om[i]));
            openCr[i] = float(openRadius * std::cos(om[i]));
            openCi[i] = float(openRadius * std::sin(om[i]));
            openDrive[i] = float((1.0 - openRadius) * 0.30 * coupling[i]);
            re[i] = im[i] = 0.f;
            lift[i] = 0.f;
            set(i, 0.f);
            cr[i] = targetCr[i];
            ci[i] = targetCi[i];
            drive[i] = targetDrive[i];
        }
    }

    template <class F>
    void update(F damperLift) {
        for (int i = 0; i < kStrings; ++i) {
            const int note = kLowest + i;
            const float amount = note >= 90 ? 1.f :
                std::clamp(static_cast<float>(damperLift(note)), 0.f, 1.f);
            if (std::fabs(amount - lift[i]) > 0.001f)
                set(i, amount);
        }
    }

    void process(float amount, float* left, float* right, int n) {
        if (n <= 0 || n > kChunk || left == nullptr || right == nullptr)
            return;
        const float mix = std::isfinite(amount) ? std::clamp(amount, 0.f, 8.f) : 0.f;
        float input[kChunk] {};
        float acc[2][kChunk][4] = {};
        for (int k = 0; k < n; ++k)
            input[k] = 0.5f * (left[k] + right[k]);

        const float ramp = 1.f - std::exp(-float(n) / float(0.012 * sr));
        for (int i = 0; i < kStrings; ++i) {
            const float inv = ramp / float(n);
            stepCr[i] = (targetCr[i] - cr[i]) * inv;
            stepCi[i] = (targetCi[i] - ci[i]) * inv;
            stepDrive[i] = (targetDrive[i] - drive[i]) * inv;
        }

        for (int i = 0; i < kStrings; i += 4) {
            F4 x = F4::load(&re[i]);
            F4 y = F4::load(&im[i]);
            const F4 c0 = F4::load(&cr[i]);
            const F4 s0 = F4::load(&ci[i]);
            const F4 d0 = F4::load(&drive[i]);
            const F4 dc = F4::load(&stepCr[i]);
            const F4 ds = F4::load(&stepCi[i]);
            const F4 dd = F4::load(&stepDrive[i]);
            auto& out = acc[(i >> 2) & 1];
            for (int k = 0; k < n; ++k) {
                const F4 position = F4::set(float(k + 1));
                const F4 c = c0 + dc * position;
                const F4 s = s0 + ds * position;
                const F4 d = d0 + dd * position;
                const F4 nx = x * c - y * s + F4::set(input[k]) * d;
                y = x * s + y * c;
                x = nx;
                (F4::load(out[k]) + y).store(out[k]);
            }
            x.store(&re[i]);
            y.store(&im[i]);
            for (int lane = 0; lane < 4; ++lane) {
                const int index = i + lane;
                cr[index] += stepCr[index] * float(n);
                ci[index] += stepCi[index] * float(n);
                drive[index] += stepDrive[index] * float(n);
            }
        }
        for (int k = 0; k < n; ++k) {
            const float a = acc[0][k][0] + acc[0][k][1] + acc[0][k][2] + acc[0][k][3];
            const float b = acc[1][k][0] + acc[1][k][1] + acc[1][k][2] + acc[1][k][3];
            left[k] += (a + 0.30f * b) * mix;
            right[k] += (b + 0.30f * a) * mix;
        }
    }

private:
    void set(int i, float damperLift) {
        const float liftAmount = std::clamp(damperLift, 0.f, 1.f);
        lift[i] = liftAmount;
        targetCr[i] = closedCr[i] + liftAmount * (openCr[i] - closedCr[i]);
        targetCi[i] = closedCi[i] + liftAmount * (openCi[i] - closedCi[i]);
        targetDrive[i] = liftAmount * openDrive[i];
    }

    std::array<float, kStrings> re {}, im {}, cr {}, ci {}, drive {};
    std::array<float, kStrings> targetCr {}, targetCi {}, targetDrive {};
    std::array<float, kStrings> closedCr {}, closedCi {}, openCr {}, openCi {}, openDrive {};
    std::array<float, kStrings> stepCr {}, stepCi {}, stepDrive {};
    std::array<float, kStrings> coupling {};
    std::array<double, kStrings> om {};
    std::array<float, kStrings> lift {};
    double sr = 48000.0;
    double scale = 1.0;
};

} // namespace fmvst
