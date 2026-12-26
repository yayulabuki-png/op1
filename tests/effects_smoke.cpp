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

    // A malformed sample must not poison a delay line after it has left the
    // input. Exercise each effect beyond its longest configured tap so this
    // catches delayed and feedback-propagated NaN/Inf, not just immediate output.
    {
        constexpr double rate = 48000.0;
        fmvst::Chorus chorus;
        fmvst::Echo echo;
        fmvst::Reverb reverb;
        chorus.prepare(rate);
        chorus.set(0.8, 0.004, 0.012, 0.35);
        echo.prepare(rate);
        echo.set(0.20, 0.31, 0.60);
        reverb.prepare(rate, 2.4, 4500.0);

        for (int i = 0; i < int(rate * 2.0); ++i) {
            const float input = i == 0 ? NAN :
                (i == 1 ? INFINITY : (i == 2 ? -INFINITY : 0.f));
            float chorusL = 0.f, chorusR = 0.f;
            float echoL = 0.f, echoR = 0.f;
            float reverbL = 0.f, reverbR = 0.f;
            chorus.process(input, chorusL, chorusR);
            echo.process(input, echoL, echoR);
            reverb.process(input, reverbL, reverbR);

            if (!std::isfinite(chorusL) || !std::isfinite(chorusR)) {
                std::fprintf(stderr, "Chorus retained a non-finite input in its delay state.\\n");
                return 4;
            }
            if (!std::isfinite(echoL) || !std::isfinite(echoR)) {
                std::fprintf(stderr, "Echo retained a non-finite input in its feedback state.\\n");
                return 5;
            }
            if (!std::isfinite(reverbL) || !std::isfinite(reverbR)) {
                std::fprintf(stderr, "Reverb retained a non-finite input in its feedback network.\\n");
                return 6;
            }
        }
    }

    std::puts("Fractional-delay DSP tests passed.");
    return 0;
}
