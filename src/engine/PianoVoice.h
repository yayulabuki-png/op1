// Enhanced single-tone grand-piano voice.
// Additive partials (measured) + unison detune + 2-stage decay + hammer noise
// + soundboard body modes + frequency-dependent damper + soft-pedal support.
// Data comes only through DataInterface / PianoData.h so new measurements can be dropped in.
#pragma once
#include "DataInterface.h"
#include "PianoTone.h"
#include "../dsp/Simd.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace fmvst {

class PianoVoice {
public:
    static constexpr int kOsc  = PianoModel::partials() * 3;
    static constexpr int kBody = 10;

    bool active = false, held = false, sustained = false, dying = false;
    int channel = 0, note = 0;
    uint64_t age = 0;
    float level = 0;

    void prepare(double rate) {
        sr = (std::isfinite(rate) && rate >= 8000.0 && rate <= 384000.0) ? rate : 48000.0;
        active = held = sustained = dying = damping = false;
        age = 0; level = 0; t = 0;
        count = used = blocks = 0;
        attack = 0; attackStep = 1; fade = 1; fadeStep = 0;
        glide = 1; glideTime = glideAge = 0; tuned = 1; softAmt = 0;
    }

    int oscillators() const { return used; }

    void start(int ch, int n, int velocity, const PianoTone& tone, uint64_t stamp, float softPedal = 0.f) {
        n = std::clamp(n, 21, 108);
        velocity = std::clamp(velocity, 1, 127);
        channel = ch; note = n; age = stamp;
        active = held = true; sustained = dying = false;
        tuned = 1; detune = 1; glide = 1; glideTime = glideAge = 0;
        damping = false; t = 0; count = 0; level = 1; fade = 1;
        rng = (uint32_t)stamp * 2654435761u | 1u;
        softAmt = std::clamp(softPedal, 0.f, 1.f);

        auto data = PianoModel::sample(n, velocity);
        const float soft = data.soft * (1.f - 0.35f * softAmt);
        const double B = std::min<double>(std::exp(data.logB),
                                          0.00012 * std::pow(2.0, std::max(0, n - 40) / 13.0));
        const double f0 = 440.0 * std::pow(2.0, (n - 69) / 12.0
                          + std::clamp(data.cents * 0.4f, -14.f, 14.f) / 1200.0)
                          / std::sqrt(1.0 + B);

        const float treble = std::clamp((n - 72) / 36.f, 0.f, 1.f);
        const float mid = std::clamp((n - 30) / 10.f, 0.f, 1.f)
                        * std::clamp((76 - n) / 10.f, 0.f, 1.f);
        const float x = std::clamp((n - 52) / 26.f, 0.f, 1.f);
        const float decayScale = 1.f - 0.25f * x * x * (3.f - 2.f * x);

        float loudest = 0, tonalPower = 0;
        for (int h = 1; h <= PianoModel::partials(); ++h) {
            const double f = h * f0 * std::sqrt(1.0 + B * h * h);
            if (f > std::min(16000.0, sr * 0.45)) break;

            const auto& p = data.partial[h - 1];
            float a1, a2, t1, t2, beat, bal;
            if (p.a1 > 0) {
                const float presence = gainFor((float)f, tone) * soft;
                a1 = p.a1 * presence; a2 = p.a2 * presence;
                t1 = p.t1;
                t2 = std::min(0.85f * p.t2, 34.f / (1.f + (float)f / 800.f));
                beat = p.beat; bal = p.balance;
                if (h >= 2 && h <= 10) a1 *= 1.f + 0.32f * mid;
                t2 *= decayScale;
            } else if (h == 1) {
                a1 = 0.03f * soft; a2 = 0.015f * soft;
                t1 = 0.2f; t2 = 1.f; beat = 0.5f; bal = 0;
            } else continue;

            if (h <= 3) {
                t1 = std::max(t1, 0.12f);
                t2 = std::max(t2, (1.6f - 1.1f * treble) / h * decayScale);
                if (h == 1) a2 = std::max(a2, a1 * 0.6f * treble);
            }
            if (h == 1 && treble > 0) {
                a1 = std::max(a1, 0.06f * treble * soft);
                a2 = std::max(a2, 0.03f * treble * soft);
            }

            loudest = std::max(loudest, a1 + a2);
            if (h > 3 && a1 + a2 < loudest * 6e-4f) continue;
            tonalPower += 0.5f * (a1 + a2) * (a1 + a2);

            const float spread = (float)std::min(f * 0.00045 * (1 + 0.6 * random()), 2.2);
            const float det = std::clamp(0.22f * std::min(beat, 1.2f) + 0.25f * spread
                                       + 0.15f * softAmt, 0.04f, h <= 6 ? 0.65f : 0.35f);
            const float phase = 0.6f * random();
            bal *= 0.6f;

            add((float)f - 0.3f * det, 0.95f * a1, t1, bal, phase);
            add((float)f + 0.2f * det, 0.90f * a2, t2, 0.4f * bal + (h & 1 ? 0.12f : -0.12f), phase);
            if (h <= 8)
                add((float)f - 0.8f * det, 0.20f * a2, t2 * 0.8f,
                    -bal - (h & 1 ? 0.2f : -0.2f), phase + 0.5f * random());
        }
        for (int i = count; i < kOsc; ++i) re[i] = im[i] = cr[i] = ci[i] = gl[i] = gr[i] = 0;
        used = (count + 3) & ~3;

        float noisePower = 0;
        std::array<float, PianoModel::noiseBands()> levels {};
        for (int b = 0; b < PianoModel::noiseBands(); ++b) {
            levels[b] = data.noise[b] * soft
                      * gainFor(std::sqrt(PianoModel::noiseHz(b) * PianoModel::noiseHz(b + 1)), tone)
                      * (b < 2 ? 0.8f * (1.f + 0.7f * mid) : b < 4 ? 0.22f : 0.15f);
            noisePower += levels[b] * levels[b];
        }
        const float limit = std::min(1.f, 0.12f * (1.f + 0.4f * mid)
                           * std::sqrt(tonalPower / (noisePower + 1e-12f)));
        for (int b = 0; b < PianoModel::noiseBands(); ++b) setBand(b, levels[b] * limit);

        static const float modeHz[kBody] = {
            52.f, 78.f, 105.f, 138.f, 180.f, 235.f, 305.f, 400.f, 520.f, 680.f
        };
        const float blow = std::sqrt(tonalPower) * (0.10f + 0.12f * tone.warmth)
                         * (1.f - 0.75f * treble) * 1.5f * (1.f - 0.25f * softAmt);
        for (int m = 0; m < kBody; ++m) {
            const double om = 6.283185307179586 * modeHz[m] * (1.0 + 0.03 * random()) / sr;
            const double tau = (0.18 - 0.012 * m) * 1.7;
            const double r = std::exp(-1.0 / (tau * sr));
            bre[m] = blow * (1.f - 0.06f * m);
            bim[m] = 0;
            bcr[m] = float(r * std::cos(om));
            bci[m] = float(r * std::sin(om));
        }

        const double atkSec = (0.0045 - 0.0025 * velocity / 127.0) * (1.0 - 0.45 * mid);
        attack = 0;
        attackStep = float(1.0 / (std::max(0.001, atkSec) * sr));
    }

    void release() {
        held = false;
        if (!sustained) damp(damperSeconds());
    }

    void setSustain(bool on) {
        sustained = on;
        if (!on && !held && !damping) damp(damperSeconds());
    }

    void kill() {
        if (!dying) {
            dying = true;
            fadeStep = float(1.0 / (0.006 * sr));
        }
    }

    void setGlide(double ratio, double seconds) {
        glide = (std::isfinite(ratio) && ratio > 0.0) ? ratio : 1.0;
        glideTime = (std::isfinite(seconds) && seconds > 0.0) ? seconds : 0.0;
        glideAge = 0;
    }

    void render(float* left, float* right, int n) {
        if (n <= 0 || n > kChunk || left == nullptr || right == nullptr) return;
        if (!held && !sustained && !damping && note < 90) damp(damperSeconds());

        if (glideTime > 0 && glideAge < glideTime) {
            const double progress = std::min(1.0, (glideAge + n / sr) / glideTime);
            const double target = tuned * (1.0 + (glide - 1.0) * progress);
            const double scale = target / tuned;
            if (std::abs(scale - 1.0) > 1e-6) {
                for (int i = 0; i < count; ++i) {
                    const double ang = std::atan2(ci[i], cr[i]);
                    const double rad = std::sqrt(double(cr[i]) * cr[i] + double(ci[i]) * ci[i]);
                    const double newAng = ang * scale;
                    cr[i] = float(rad * std::cos(newAng));
                    ci[i] = float(rad * std::sin(newAng));
                }
                tuned = target;
            }
            glideAge += n / sr;
        }

        float acc[2][kChunk][4] = {};
        for (int i = 0; i < used; i += 4) {
            F4 x = F4::load(&re[i]), y = F4::load(&im[i]);
            const F4 c = F4::load(&cr[i]), s = F4::load(&ci[i]);
            const F4 l = F4::load(&gl[i]), r = F4::load(&gr[i]);
            for (int k = 0; k < n; ++k) {
                const F4 nx = x * c - y * s;
                y = x * s + y * c; x = nx;
                (F4::load(acc[0][k]) + y * l).store(acc[0][k]);
                (F4::load(acc[1][k]) + y * r).store(acc[1][k]);
            }
            x.store(&re[i]); y.store(&im[i]);
        }

        const bool hammer = t < 0.12 * sr;
        float peak = 0;
        for (int k = 0; k < n; ++k) {
            float l = acc[0][k][0] + acc[0][k][1] + acc[0][k][2] + acc[0][k][3];
            float r = acc[1][k][0] + acc[1][k][1] + acc[1][k][2] + acc[1][k][3];

            if (t < sr) {
                float body = 0;
                for (int m = 0; m < kBody; ++m) {
                    const float nx = bre[m] * bcr[m] - bim[m] * bci[m];
                    bim[m] = bre[m] * bci[m] + bim[m] * bcr[m];
                    bre[m] = nx;
                    body += bim[m];
                }
                l += body; r += body;
            }

            if (hammer) {
                const float noise = random();
                float s = 0;
                for (auto& z : band) {
                    const float y = z.b0 * (noise - z.x2) - z.a1 * z.y1 - z.a2 * z.y2;
                    z.x2 = z.x1; z.x1 = noise; z.y2 = z.y1; z.y1 = y;
                    s += y * z.env; z.env *= z.decay;
                }
                l += s; r += s;
            }

            attack = std::min(1.f, attack + attackStep);
            if (dying) fade = std::max(0.f, fade - fadeStep);
            l *= attack * fade; r *= attack * fade;
            left[k] += l; right[k] += r;
            peak = std::max(peak, std::fabs(l) + std::fabs(r));
            ++t;
        }
        level = std::max(peak, level * 0.9f);
        if ((dying && fade <= 0) || (t > sr / 4 && level < 6e-5f)) active = false;
        else if (++blocks >= 24) { blocks = 0; compact(); }
    }

private:
    struct Band { float b0, a1, a2, x1, x2, y1, y2, env, decay; };
    std::array<float, kOsc> re {}, im {}, cr {}, ci {}, gl {}, gr {};
    std::array<float, kBody> bre {}, bim {}, bcr {}, bci {};
    std::array<Band, PianoModel::noiseBands()> band {};
    double sr = 48000;
    long t = 0;
    int count = 0, used = 0, blocks = 0;
    uint32_t rng = 1;
    float attack = 0, attackStep = 1, fade = 1, fadeStep = 0;
    float softAmt = 0;
    bool damping = false;

public:
    double glide = 1, glideTime = 0, glideAge = 0;
    double detune = 1;
private:
    double tuned = 1;

    void setBand(int b, float rms) {
        Band& z = band[b];
        z = {};
        const double lo = PianoModel::noiseHz(b);
        const double hi = std::min<double>(PianoModel::noiseHz(b + 1), sr * 0.45);
        if (!std::isfinite(rms) || rms <= 0.f || !std::isfinite(hi) || hi <= lo)
            return; // This band lies above Nyquist at the active sample rate.

        const double fc = std::sqrt(lo * hi);
        const double q = fc / (hi - lo);
        if (!std::isfinite(fc) || !std::isfinite(q) || q <= 0.0) return;
        const double om = 6.283185307179586 * fc / sr;
        const double alpha = std::sin(om) / (2 * q), a0 = 1 + alpha;
        z.b0 = float(alpha / a0);
        z.a1 = float(-2 * std::cos(om) / a0);
        z.a2 = float((1 - alpha) / a0);
        const double tau = b < 3 ? 0.028 : b < 5 ? 0.011 : 0.004;
        const double window = std::sqrt(tau / 0.06 * (1 - std::exp(-0.06 / tau)));
        z.env = float(rms / (std::max(0.02, std::sqrt(2 * (hi - lo) / sr / 3.0)) * window));
        z.decay = float(std::exp(-1.0 / (tau * sr)));
    }

    float random() {
        rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
        return (float)(rng / 2147483648.0 - 1.0);
    }

    void add(float hz, float amp, float tau, float bal, float phase) {
        if (count >= kOsc) return;
        const int i = count++;
        const double om = 6.283185307179586 * hz / sr;
        const double r = std::exp(-1.0 / (tau * sr));
        cr[i] = float(r * std::cos(om));
        ci[i] = float(r * std::sin(om));
        re[i] = amp * std::cos(phase);
        im[i] = amp * std::sin(phase);
        bal = std::clamp(bal, -0.8f, 0.8f);
        gl[i] = 1 - bal; gr[i] = 1 + bal;
    }

    void compact() {
        int w = 0;
        for (int i = 0; i < count; ++i) {
            if ((re[i] * re[i] + im[i] * im[i]) < 4e-11f) continue;
            re[w] = re[i]; im[w] = im[i];
            cr[w] = cr[i]; ci[w] = ci[i];
            gl[w] = gl[i]; gr[w] = gr[i];
            ++w;
        }
        count = w;
        for (int i = count; i < used; ++i) re[i] = im[i] = cr[i] = ci[i] = gl[i] = gr[i] = 0;
        used = (count + 3) & ~3;
    }

    double damperSeconds() const {
        return std::clamp(0.65 - (note - 21) * 0.0065, 0.12, 0.65) * 1.6;
    }

    void damp(double t60) {
        if (damping) return;
        damping = true;
        const float gLow = float(std::exp(-6.9 / (t60 * sr)));
        const float gMid = float(std::exp(-6.9 * 1.6 / (t60 * sr)));
        const float gHigh = float(std::exp(-6.9 * 3.0 / (t60 * sr)));
        for (int i = 0; i < count; ++i) {
            float k = gHigh;
            if (i < 24) k = gLow;
            else if (i < 48) k = gMid;
            cr[i] *= k; ci[i] *= k;
        }
    }

    static float gainFor(float hz, const PianoTone& tone) {
        auto bump = [hz](float centre, float octaves) {
            const float x = std::log2(hz / centre) / octaves;
            return std::exp(-x * x);
        };
        const float above = std::max(0.f, std::log2(hz / 1100.f));
        const float db = 3.5f
                       + (1.f + (tone.warmth - 0.5f) * 8.f) * bump(150.f, 1.5f)
                       + 1.0f * bump(700.f, 0.8f)
                       - 1.0f * bump(2600.f, 0.9f)
                       - std::min(18.f, (2.f - (tone.brightness - 0.5f) * 7.f) * above);
        return std::pow(10.f, db / 20.f);
    }
};

} // namespace fmvst