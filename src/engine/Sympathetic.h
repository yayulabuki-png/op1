// Open-string sympathetic resonance (pedal / held keys / top octave).
// Driven by the sum of active voices; rings with frequency-dependent T60.
#pragma once
#include "../dsp/Simd.h"
#include <algorithm>
#include <array>
#include <cmath>

namespace fmvst {

class Sympathetic {
public:
    static constexpr int kStrings = 72;
    static constexpr int kLowest = 28;

    void prepare(double rate, double sustainScale = 1.7) {
        sr = (std::isfinite(rate) && rate >= 8000.0 && rate <= 384000.0) ? rate : 48000.0;
        scale = (std::isfinite(sustainScale) && sustainScale > 0.0)
            ? std::clamp(sustainScale, 0.1, 10.0) : 1.7;
        for (int i = 0; i < kStrings; ++i) {
            om[i] = 6.283185307179586 * 440.0 * std::pow(2.0, (kLowest + i - 69) / 12.0) / sr;
            re[i] = im[i] = 0;
            open[i] = false;
            set(i, false);
        }
    }

    template <class F>
    void update(F damperUp) {
        for (int i = 0; i < kStrings; ++i) {
            const int n = kLowest + i;
            const bool up = n >= 90 || damperUp(n);
            if (up != open[i]) set(i, up);
        }
    }

    void process(float amount, float* left, float* right, int n) {
        if (n <= 0 || n > kChunk || left == nullptr || right == nullptr) return;
        const float mix = std::isfinite(amount) ? std::clamp(amount, 0.f, 8.f) : 0.f;
        float in[kChunk];
        float acc[2][kChunk][4] = {};
        for (int k = 0; k < n; ++k) in[k] = 0.5f * (left[k] + right[k]);
        for (int i = 0; i < kStrings; i += 4) {
            F4 x = F4::load(&re[i]), y = F4::load(&im[i]);
            const F4 c = F4::load(&cr[i]), s = F4::load(&ci[i]);
            const F4 d = F4::load(&drive[i]);
            auto& out = acc[(i >> 2) & 1];
            for (int k = 0; k < n; ++k) {
                const F4 nx = x * c - y * s + F4::set(in[k]) * d;
                y = x * s + y * c; x = nx;
                (F4::load(out[k]) + y).store(out[k]);
            }
            x.store(&re[i]); y.store(&im[i]);
        }
        for (int k = 0; k < n; ++k) {
            const float a = acc[0][k][0] + acc[0][k][1] + acc[0][k][2] + acc[0][k][3];
            const float b = acc[1][k][0] + acc[1][k][1] + acc[1][k][2] + acc[1][k][3];
            left[k] += (a + 0.35f * b) * mix;
            right[k] += (b + 0.35f * a) * mix;
        }
    }

private:
    void set(int i, bool up) {
        const double t60 = up ? (5.5 - 4.0 * i / kStrings) * scale : 0.08;
        const double rad = std::exp(-6.9 / (t60 * sr));
        open[i] = up;
        cr[i] = float(rad * std::cos(om[i]));
        ci[i] = float(rad * std::sin(om[i]));
        drive[i] = up ? float((1 - rad) * 0.20) : 0.f;
    }

    std::array<float, kStrings> re {}, im {}, cr {}, ci {}, drive {};
    std::array<double, kStrings> om {};
    std::array<bool, kStrings> open {};
    double sr = 48000, scale = 1.7;
};

} // namespace fmvst
