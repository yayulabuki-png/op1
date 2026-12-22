#include "src/engine/Piano.h"
#include "src/dsp/Effects.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace {
int failures = 0;
void check(bool condition, const char* message) {
    if (!condition) { std::fprintf(stderr, "FAIL: %s\n", message); ++failures; }
}
bool finiteBuffer(const float* values, int count) {
    for (int i = 0; i < count; ++i) if (!std::isfinite(values[i])) return false;
    return true;
}
}

int main() {
    using namespace fmvst;
    for (int note = 0; note <= 127; ++note) {
        for (int velocity : {0, 1, 30, 62, 94, 126, 127, 200, -10}) {
            const auto sample = PianoModel::sample(note, velocity);
            check(std::isfinite(sample.cents) && std::isfinite(sample.logB), "sample pitch parameters are finite");
            for (int h = 0; h < PianoModel::partials(); ++h) {
                const auto& p = sample.partial[h];
                check(std::isfinite(p.a1) && std::isfinite(p.a2) && std::isfinite(p.t1)
                      && std::isfinite(p.t2) && std::isfinite(p.beat) && std::isfinite(p.balance),
                      "interpolated partial parameters are finite");
            }
        }
    }

    PianoTone tone;
    PianoVoice voice;
    voice.prepare(48000.0);
    voice.start(0, 60, 96, tone, 1);
    check(voice.active && voice.held && voice.note == 60, "starting a note activates the voice");

    float peak = 0;
    for (int block = 0; block < 24; ++block) {
        float left[kChunk] = {}, right[kChunk] = {};
        voice.render(left, right, kChunk);
        check(finiteBuffer(left, kChunk) && finiteBuffer(right, kChunk), "voice output remains finite");
        for (int i = 0; i < kChunk; ++i)
            peak = std::max(peak, std::max(std::fabs(left[i]), std::fabs(right[i])));
    }
    check(peak > 1e-6f, "a played note produces audible output");
    voice.release();
    check(!voice.held, "release clears the held state");

    voice.start(0, 67, 80, tone, 2);
    voice.setSustain(true);
    voice.release();
    check(voice.sustained, "sustain holds a released note");
    voice.setSustain(false);
    check(!voice.sustained, "releasing sustain clears the pedal state");

    voice.start(0, -12, 90, tone, 3);
    check(voice.note == 21, "low notes clamp to the lowest measured key");
    voice.start(0, 200, 90, tone, 4);
    check(voice.note == 108, "high notes clamp to the highest measured key");

    voice.prepare(0.0);
    voice.start(0, 60, 90, tone, 5);
    float oversizedLeft[kChunk + 1] = {}, oversizedRight[kChunk + 1] = {};
    oversizedLeft[kChunk] = 123.f;
    voice.render(oversizedLeft, oversizedRight, kChunk + 1);
    check(oversizedLeft[kChunk] == 123.f, "oversized voice blocks are rejected safely");

    Sympathetic sympathetic;
    sympathetic.prepare(0.0, -1.0);
    sympathetic.update([](int note) { return note == 60; });
    float left[kChunk] = {}, right[kChunk] = {};
    left[0] = right[0] = 0.25f;
    sympathetic.process(1.5f, left, right, kChunk);
    check(finiteBuffer(left, kChunk) && finiteBuffer(right, kChunk), "sympathetic output remains finite");

    Chorus chorus;
    chorus.prepare(48000.0); chorus.set(0.8, 0.003, 0.012, 0.2);
    Echo echo;
    echo.prepare(48000.0); echo.set(0.24, 0.31, 0.3);
    Reverb reverb;
    reverb.prepare(48000.0);
    float effectLeft = 0, effectRight = 0;
    for (int i = 0; i < 20000; ++i) {
        const float input = i == 0 ? 0.5f : 0.f;
        chorus.process(input, effectLeft, effectRight);
        echo.process(input, effectLeft, effectRight);
        reverb.process(input, effectLeft, effectRight);
    }
    check(std::isfinite(effectLeft) && std::isfinite(effectRight), "send effects remain finite after an impulse");

    if (failures != 0) { std::fprintf(stderr, "%d engine smoke test(s) failed\n", failures); return 1; }
    std::puts("all engine smoke tests passed");
    return 0;
}