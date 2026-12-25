#include "src/dsp/Effects.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <initializer_list>

namespace {
bool near(float a, float b, float tolerance = 2.0e-5f) {
    return std::isfinite(a) && std::isfinite(b) &&
           std::fabs(a - b) <= tolerance * std::max(1.0f, std::fabs(b));
}
}

int main() {
    for (int step = 0; step <= 100; ++step) {
        const float t = float(step) / 100.0f;
        const auto polynomial = [](float x) {
            return 0.37f * x * x - 0.21f * x + 0.8f;
        };
        const float actual = fmvst::detail::cubicHermite(
            polynomial(-1.0f), polynomial(0.0f),
            polynomial(1.0f), polynomial(2.0f), t);
        if (!near(actual, polynomial(t), 8.0e-5f)) {
            std::fprintf(stderr, "Cubic delay interpolation regression at t=%g\n", t);
            return 1;
        }
    }

    for (double rate : {44100.0, 48000.0, 96000.0, 192000.0}) {
        fmvst::Chorus chorus;
        fmvst::Echo echo;
        chorus.prepare(rate);
        echo.prepare(rate);
        chorus.set(0.73, 0.007, 0.018, 0.2);
        echo.set(0.217, 0.319, 0.54);
        float maxMagnitude = 0.0f;
        for (int i = 0; i < int(rate * 0.25); ++i) {
            const float input = i == 0 ? 0.8f :
                0.11f * std::sin(float(6.283185307179586 * 997.0 * i / rate));
            float left = input;
            float right = input;
            chorus.process(input, left, right);
            echo.process(input, left, right);
            if (!std::isfinite(left) || !std::isfinite(right)) {
                std::fprintf(stderr, "Non-finite effect output at %.0f Hz\n", rate);
                return 2;
            }
            maxMagnitude = std::max(maxMagnitude, std::max(std::fabs(left), std::fabs(right)));
        }
        if (maxMagnitude > 16.0f) {
            std::fprintf(stderr, "Unbounded effect output at %.0f Hz\n", rate);
            return 3;
        }
    }

    std::puts("Fractional-delay DSP tests passed.");
    return 0;
}
