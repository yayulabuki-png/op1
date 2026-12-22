// Shared send effects: stereo chorus and a feedback-delay-network room reverb.
#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <vector>

namespace fmvst {
class Chorus {
public:
    void prepare(double rate) { sr = rate; buf.assign((size_t)(rate * .08) + 4, 0.f); wr = 0; phase = 0; fed = 0; }
    void set(double hz, double depthSec, double delaySec, double feed) {
        lfo = std::clamp(hz, .05, 10.0); depth = std::clamp(depthSec, 0.0, .01);
        base = std::clamp(delaySec, .001, .06); feedback = (float)std::clamp(feed, 0.0, .8);
    }
    void process(float in, float& l, float& r) {
        buf[wr] = in + fed * feedback;
        phase += lfo / sr; if (phase >= 1) phase -= 1;
        const float a = tap(base + depth * std::sin(6.283185307 * phase));
        const float b = tap(base + .003 + depth * std::cos(6.283185307 * phase));
        l += a; r += b; fed = (a + b) * .5f;
        wr = (wr + 1) % (int)buf.size();
    }
private:
    float tap(double sec) const {
        const int n = (int)buf.size();
        double p = wr - sec * sr; if (p < 0) p += n;
        const int i = (int)p; const float f = (float)(p - i);
        return buf[i % n] * (1 - f) + buf[(i + 1) % n] * f;
    }
    std::vector<float> buf;
    double sr = 48000, phase = 0, lfo = .8, depth = .004, base = .012;
    float feedback = 0, fed = 0;
    int wr = 0;
};

class Echo {
public:
    void prepare(double rate) { sr = rate; for (auto& b : buf) b.assign((size_t)(rate * 1.6) + 4, 0.f); wr = 0; lp[0] = lp[1] = 0; }
    void set(double left, double right, double feed) {
        timeL = std::clamp(left, .005, 1.5); timeR = std::clamp(right, .005, 1.5); feedback = (float)std::clamp(feed, 0.0, .85);
    }
    void process(float in, float& l, float& r) {
        const int n = (int)buf[0].size();
        const float a = read(0, timeL), b = read(1, timeR);
        lp[0] += .45f * (a - lp[0]); lp[1] += .45f * (b - lp[1]);
        buf[0][wr] = in + lp[1] * feedback;
        buf[1][wr] = in + lp[0] * feedback;
        l += a; r += b; wr = (wr + 1) % n;
    }
private:
    float read(int c, double sec) const {
        const int n = (int)buf[0].size();
        double p = wr - sec * sr; while (p < 0) p += n;
        const int i = (int)p; const float f = (float)(p - i);
        return buf[(size_t)c][(size_t)i % n] * (1 - f) + buf[(size_t)c][(size_t)(i + 1) % n] * f;
    }
    std::vector<float> buf[2];
    double sr = 48000, timeL = .25, timeR = .375;
    float feedback = .35f, lp[2] = {0, 0};
    int wr = 0;
};

class Reverb {
public:
    void prepare(double rate, double t60 = 2.4, double dampHz = 4500) {
        sr = rate;
        static const double ms[8] = {31.3, 37.1, 41.9, 47.3, 53.7, 59.9, 67.1, 73.3};
        for (int i = 0; i < 8; ++i) {
            line[i].set((int)(ms[i] * .001 * rate));
            gain[i] = (float)std::pow(10.0, -3.0 * ms[i] * .001 / t60);
        }
        damp = (float)(1 - std::exp(-6.283185307 * dampHz / rate));
        lineMs = {31.3, 37.1, 41.9, 47.3, 53.7, 59.9, 67.1, 73.3};
        input.set((int)(.05 * rate));
        static const double early[2][4] = {{7.1, 13.7, 19.9, 29.3}, {9.3, 15.1, 23.3, 31.9}};
        for (int c = 0; c < 2; ++c) for (int k = 0; k < 4; ++k) tap[c][k] = (int)(early[c][k] * .001 * rate);
    }
    void tune(double t60, double dampHz) {
        for (int i = 0; i < 8; ++i) gain[i] = (float)std::pow(10.0, -3.0 * lineMs[(size_t)i] * .001 / std::clamp(t60, .2, 12.0));
        damp = (float)(1 - std::exp(-6.283185307 * std::clamp(dampHz, 800.0, 16000.0) / sr));
    }
    void process(float in, float& l, float& r) {
        input.put(in);
        float er[2] = {0, 0};
        for (int c = 0; c < 2; ++c)
            for (int k = 0; k < 4; ++k) er[c] += input.ago(tap[c][k]) * (.34f - .06f * k);
        const float pre = input.ago((int)input.buf.size() - 1) * .22f;
        float v[8];
        for (int i = 0; i < 8; ++i) {
            line[i].store += damp * (line[i].buf[line[i].pos] - line[i].store);
            v[i] = line[i].store * gain[i];
        }
        l += er[0] * .5f + .55f * (v[0] - v[2] + v[4] - v[6]);
        r += er[1] * .5f + .55f * (v[1] - v[3] + v[5] - v[7]);
        for (int step = 1; step < 8; step <<= 1)
            for (int i = 0; i < 8; ++i)
                if (!(i & step)) { const float a = v[i], b = v[i + step]; v[i] = a + b; v[i + step] = a - b; }
        for (int i = 0; i < 8; ++i) line[i].put(v[i] * .35355339f + pre * ((i & 2) ? -1.f : 1.f));
    }
private:
    struct Delay {
        std::vector<float> buf; int pos = 0; float store = 0;
        void set(int n) { buf.assign((size_t)std::max(1, n), 0.f); pos = 0; store = 0; }
        void put(float x) { buf[pos] = x; pos = (pos + 1) % (int)buf.size(); }
        float ago(int n) const { const int size = (int)buf.size(); return buf[(pos - n - 1 + 2 * size) % size]; }
    };
    Delay line[8], input;
    float gain[8] {}, damp = .5f;
    double sr = 48000;
    std::array<double, 8> lineMs {};
    int tap[2][4] {};
};
} // namespace fmvst