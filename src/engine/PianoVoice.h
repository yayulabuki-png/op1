// Meta Piano additive voice: measured partials, time-varying decay, stereo spread,
// 10 measured body modes, three-band damper, soft pedal and continuous portamento.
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
    static constexpr int kOsc = PianoModel::partials() * 3;
    static constexpr int kBody = PianoModel::bodyModes();

    bool active = false, held = false, sustained = false, dying = false;
    int channel = 0, note = 0;
    uint64_t age = 0;
    float level = 0.f;

    // Kept public for the existing host/engine API.
    double glide = 1.0, glideTime = 0.0, glideAge = 0.0;
    double detune = 1.0;

    void prepare(double rate) {
        sr = (std::isfinite(rate) && rate >= 8000.0 && rate <= 384000.0)
            ? rate : 48000.0;
        active = held = sustained = dying = damping = false;
        age = 0;
        level = 0.f;
        t = 0;
        count = used = blocks = 0;
        attack = 0.f;
        attackStep = 1.f;
        fade = 1.f;
        fadeStep = 0.f;
        softAmt = 0.f;
        glide = glideCurrent = glideStart = glideTarget = 1.0;
        glideTime = glideAge = 0.0;
    }

    int oscillators() const { return used; }

    void start(int ch, int n, int velocity, const PianoTone& tone,
               uint64_t stamp, float softPedal = 0.f) {
        n = std::clamp(n, 21, 108);
        velocity = std::clamp(velocity, 1, 127);
        channel = ch;
        note = n;
        age = stamp;
        active = held = true;
        sustained = dying = damping = false;
        t = 0;
        count = 0;
        level = 1.f;
        fade = 1.f;
        rng = (uint32_t(stamp) * 2654435761u) | 1u;
        softAmt = std::clamp(softPedal, 0.f, 1.f);

        // The felt soft pedal shifts the excitation towards the quieter
        // measured layer and lowers the level; it never fabricates a new sample.
        const int effectiveVelocity = std::clamp(
            velocity - int(std::lround(9.f * softAmt)), 1, 127);
        const auto data = PianoModel::sample(n, effectiveVelocity);
        const double f0 = 440.0 * std::pow(
            2.0, (n - 69) / 12.0 + data.cents / 1200.0);
        const double B = std::exp(data.logB);
        (void)B; // Retained as the measured per-key string parameter for diagnostics.

        const float treble = std::clamp((n - 72) / 36.f, 0.f, 1.f);
        const float mid = std::clamp((n - 30) / 10.f, 0.f, 1.f)
                        * std::clamp((76 - n) / 10.f, 0.f, 1.f);
        float tonalPower = 0.f;
        float loudest = 0.f;

        for (int h = 1; h <= PianoModel::partials(); ++h) {
            const auto& p = data.partial[h - 1];
            if (p.a1 + p.a2 <= 1e-8f)
                continue;
            const double frequency = h * f0 * std::clamp<double>(p.ratio, 0.85, 1.20);
            if (frequency >= std::min(18000.0, sr * 0.46))
                break;

            const float presence = gainFor(float(frequency), tone);
            float a1 = p.a1 * presence * (1.f - 0.16f * softAmt);
            float a2 = p.a2 * presence * (1.f - 0.16f * softAmt);
            float t1 = std::clamp(p.t1, 0.035f, 8.f);
            float t2 = std::clamp(p.t2, 0.035f, 12.f);

            // The measured stereo partial balance is softened slightly so the
            // note remains mono-compatible in a host's mono output configuration.
            const float balance = std::clamp(p.balance * 0.72f, -0.65f, 0.65f);
            const float beatCents = std::clamp(p.beat, 0.f, 8.f);
            const float spreadCents = std::clamp(
                0.12f + 0.20f * beatCents + 0.48f * softAmt,
                0.08f, h <= 8 ? 2.4f : 1.25f);
            const float phase = 0.6f * random();

            loudest = std::max(loudest, a1 + a2);
            tonalPower += 0.5f * (a1 + a2) * (a1 + a2);
            add(float(frequency * std::exp2(-0.36 * spreadCents / 1200.0)),
                0.95f * a1, t1, balance, phase);
            add(float(frequency * std::exp2(0.22 * spreadCents / 1200.0)),
                0.90f * a2, t2, 0.4f * balance, phase + 0.13f);
            if (h <= 8) {
                add(float(frequency * std::exp2(-0.92 * spreadCents / 1200.0)),
                    0.18f * a2, t2 * 0.82f, -balance * 0.65f,
                    phase + 0.5f * random());
            }
        }
        for (int i = count; i < kOsc; ++i) {
            re[i] = im[i] = cr[i] = ci[i] = omega[i] = radius[i] = baseHz[i] = 0.f;
            gl[i] = gr[i] = 0.f;
        }
        used = (count + 3) & ~3;

        std::array<float, PianoModel::noiseBands()> noiseLevels {};
        float noisePower = 0.f;
        for (int b = 0; b < PianoModel::noiseBands(); ++b) {
            const float centre = std::sqrt(PianoModel::noiseHz(b) *
                                           PianoModel::noiseHz(b + 1));
            const float spectralGain = gainFor(centre, tone);
            const float registerTrim = b < 2 ? 0.9f : (b < 5 ? 0.48f : 0.20f);
            noiseLevels[b] = data.noise[b] * spectralGain * registerTrim
                           * (1.f - 0.25f * softAmt);
            noisePower += noiseLevels[b] * noiseLevels[b];
        }
        const float noiseLimit = std::min(
            1.f, 0.20f * std::sqrt(tonalPower / (noisePower + 1e-12f)));
        for (int b = 0; b < PianoModel::noiseBands(); ++b)
            setBand(b, noiseLevels[b] * noiseLimit);

        const float bodyGain = std::sqrt(tonalPower) *
            (0.075f + 0.11f * tone.warmth) *
            (1.f - 0.72f * treble) * (1.f - 0.22f * softAmt);
        for (int m = 0; m < kBody; ++m) {
            const double modeHz = PianoModel::bodyModeHz(m) * (1.0 + 0.002 * random());
            const double tau = std::clamp<double>(PianoModel::bodyModeTau(m), 0.06, 0.45);
            const double om = 6.283185307179586 * modeHz / sr;
            const double r = std::exp(-1.0 / (tau * sr));
            bre[m] = bodyGain * (1.f - 0.035f * m);
            bim[m] = 0.f;
            bcr[m] = float(r * std::cos(om));
            bci[m] = float(r * std::sin(om));
        }

        const float attackSeconds = std::clamp(data.attack * (1.f - 0.12f * mid),
                                               0.006f, 0.12f);
        attack = 0.f;
        attackStep = float(1.0 / (attackSeconds * sr));
        glide = glideCurrent = glideStart = glideTarget = 1.0;
        glideTime = glideAge = 0.0;
        detune = 1.0;
    }

    void release() {
        held = false;
        if (!sustained && note < 90)
            damp(0.80);
        // MIDI 90 and above are recorded as undamped one-shots in the source map.
    }

    void setSustain(bool on) {
        sustained = on;
        if (!on && !held && note < 90 && !damping)
            damp(0.80);
    }

    void kill() {
        if (!dying) {
            dying = true;
            fadeStep = float(1.0 / (0.006 * sr));
        }
    }

    void setGlide(double ratio, double seconds) {
        const double target = (std::isfinite(ratio) && ratio > 0.0)
            ? std::clamp(ratio, 0.25, 4.0) : 1.0;
        const double duration = (std::isfinite(seconds) && seconds > 0.0)
            ? std::clamp(seconds, 0.001, 10.0) : 0.0;
        glideStart = glideCurrent;
        glideTarget = target;
        glide = target;
        glideTime = duration;
        glideAge = 0.0;
        if (duration <= 0.0) {
            glideCurrent = target;
            applyGlideCoefficients();
        }
    }

    void render(float* left, float* right, int n) {
        if (n <= 0 || n > kChunk || left == nullptr || right == nullptr)
            return;
        if (!held && !sustained && !damping && note < 90)
            damp(0.80);

        updateGlide(n);
        float acc[2][kChunk][4] = {};
        for (int i = 0; i < used; i += 4) {
            F4 x = F4::load(&re[i]);
            F4 y = F4::load(&im[i]);
            const F4 c = F4::load(&cr[i]);
            const F4 s = F4::load(&ci[i]);
            const F4 l = F4::load(&gl[i]);
            const F4 r = F4::load(&gr[i]);
            for (int k = 0; k < n; ++k) {
                const F4 nx = x * c - y * s;
                y = x * s + y * c;
                x = nx;
                (F4::load(acc[0][k]) + y * l).store(acc[0][k]);
                (F4::load(acc[1][k]) + y * r).store(acc[1][k]);
            }
            x.store(&re[i]);
            y.store(&im[i]);
        }

        const bool hammer = t < 0.10 * sr;
        float peak = 0.f;
        for (int k = 0; k < n; ++k) {
            float l = acc[0][k][0] + acc[0][k][1] + acc[0][k][2] + acc[0][k][3];
            float r = acc[1][k][0] + acc[1][k][1] + acc[1][k][2] + acc[1][k][3];

            if (t < 1.5 * sr) {
                float body = 0.f;
                for (int m = 0; m < kBody; ++m) {
                    const float nx = bre[m] * bcr[m] - bim[m] * bci[m];
                    bim[m] = bre[m] * bci[m] + bim[m] * bcr[m];
                    bre[m] = nx;
                    body += bim[m];
                }
                l += body;
                r += body;
            }

            if (hammer) {
                const float noise = random();
                float transient = 0.f;
                for (auto& z : band) {
                    const float y = z.b0 * (noise - z.x2)
                                  - z.a1 * z.y1 - z.a2 * z.y2;
                    z.x2 = z.x1;
                    z.x1 = noise;
                    z.y2 = z.y1;
                    z.y1 = y;
                    transient += y * z.env;
                    z.env *= z.decay;
                }
                l += transient;
                r += transient;
            }

            attack = std::min(1.f, attack + attackStep);
            if (dying)
                fade = std::max(0.f, fade - fadeStep);
            l *= attack * fade;
            r *= attack * fade;
            left[k] += l;
            right[k] += r;
            peak = std::max(peak, std::fabs(l) + std::fabs(r));
            ++t;
        }

        level = std::max(peak, level * 0.9f);
        if ((dying && fade <= 0.f) || (t > sr / 4 && level < 6e-5f))
            active = false;
        else if (++blocks >= 24) {
            blocks = 0;
            compact();
        }
    }

private:
    struct Band {
        float b0 = 0.f, a1 = 0.f, a2 = 0.f;
        float x1 = 0.f, x2 = 0.f, y1 = 0.f, y2 = 0.f;
        float env = 0.f, decay = 0.f;
    };

    std::array<float, kOsc> re {}, im {}, cr {}, ci {}, omega {}, radius {}, baseHz {}, gl {}, gr {};
    std::array<float, kBody> bre {}, bim {}, bcr {}, bci {};
    std::array<Band, PianoModel::noiseBands()> band {};
    double sr = 48000.0;
    long t = 0;
    int count = 0, used = 0, blocks = 0;
    uint32_t rng = 1;
    float attack = 0.f, attackStep = 1.f, fade = 1.f, fadeStep = 0.f;
    float softAmt = 0.f;
    bool damping = false;
    double glideCurrent = 1.0, glideStart = 1.0, glideTarget = 1.0;

    void updateGlide(int samples) {
        if (glideTime <= 0.0 || glideAge >= glideTime)
            return;
        glideAge = std::min(glideTime, glideAge + samples / sr);
        const double x = std::clamp(glideAge / glideTime, 0.0, 1.0);
        const double eased = x * x * (3.0 - 2.0 * x);
        glideCurrent = glideStart + (glideTarget - glideStart) * eased;
        applyGlideCoefficients();
        if (glideAge >= glideTime)
            glideCurrent = glideTarget;
    }

    void applyGlideCoefficients() {
        const double ratio = std::clamp(glideCurrent, 0.25, 4.0);
        for (int i = 0; i < count; ++i) {
            const double angle = omega[i] * ratio;
            cr[i] = float(radius[i] * std::cos(angle));
            ci[i] = float(radius[i] * std::sin(angle));
        }
    }

    void setBand(int index, float rmsLevel) {
        Band& z = band[static_cast<size_t>(index)];
        z = {};
        const double lo = PianoModel::noiseHz(index);
        const double hi = std::min<double>(PianoModel::noiseHz(index + 1), sr * 0.45);
        if (!std::isfinite(rmsLevel) || rmsLevel <= 0.f ||
            !std::isfinite(hi) || hi <= lo)
            return;
        const double fc = std::sqrt(lo * hi);
        const double q = fc / (hi - lo);
        const double om = 6.283185307179586 * fc / sr;
        const double alpha = std::sin(om) / (2.0 * q);
        const double a0 = 1.0 + alpha;
        z.b0 = float(alpha / a0);
        z.a1 = float(-2.0 * std::cos(om) / a0);
        z.a2 = float((1.0 - alpha) / a0);
        const double tau = index < 3 ? 0.024 : (index < 5 ? 0.010 : 0.004);
        const double window = std::sqrt(tau / 0.06 * (1.0 - std::exp(-0.06 / tau)));
        z.env = float(rmsLevel /
            (std::max(0.02, std::sqrt(2.0 * (hi - lo) / sr / 3.0)) * window));
        z.decay = float(std::exp(-1.0 / (tau * sr)));
    }

    float random() {
        rng ^= rng << 13;
        rng ^= rng >> 17;
        rng ^= rng << 5;
        return float(rng / 2147483648.0 - 1.0);
    }

    void add(float hz, float amplitude, float tau, float balance, float phase) {
        if (count >= kOsc || !std::isfinite(hz) || hz <= 0.f || amplitude <= 0.f)
            return;
        const int i = count++;
        const double om = 6.283185307179586 * hz / sr;
        const double r = std::exp(-1.0 / (std::max(0.035, double(tau)) * sr));
        omega[i] = float(om);
        radius[i] = float(r);
        baseHz[i] = hz;
        cr[i] = float(r * std::cos(om));
        ci[i] = float(r * std::sin(om));
        re[i] = amplitude * std::cos(phase);
        im[i] = amplitude * std::sin(phase);
        balance = std::clamp(balance, -0.8f, 0.8f);
        gl[i] = 1.f - balance;
        gr[i] = 1.f + balance;
    }

    void compact() {
        int write = 0;
        for (int i = 0; i < count; ++i) {
            if ((re[i] * re[i] + im[i] * im[i]) < 4e-11f)
                continue;
            re[write] = re[i];
            im[write] = im[i];
            cr[write] = cr[i];
            ci[write] = ci[i];
            omega[write] = omega[i];
            radius[write] = radius[i];
            baseHz[write] = baseHz[i];
            gl[write] = gl[i];
            gr[write] = gr[i];
            ++write;
        }
        count = write;
        for (int i = count; i < used; ++i) {
            re[i] = im[i] = cr[i] = ci[i] = omega[i] = radius[i] = baseHz[i] = 0.f;
            gl[i] = gr[i] = 0.f;
        }
        used = (count + 3) & ~3;
    }

    void damp(double releaseSeconds) {
        if (damping)
            return;
        damping = true;
        for (int i = 0; i < count; ++i) {
            const float frequency = baseHz[i];
            // Felt dampers shorten high partials faster than bass partials.
            const double bandScale = frequency < 420.f ? 1.00 :
                                     frequency < 1800.f ? 0.76 : 0.52;
            const double t60 = std::clamp(releaseSeconds * bandScale, 0.18, 1.1);
            const double g = std::exp(-6.90775527898 / (t60 * sr));
            radius[i] = float(radius[i] * g);
            cr[i] = float(radius[i] * std::cos(omega[i] * glideCurrent));
            ci[i] = float(radius[i] * std::sin(omega[i] * glideCurrent));
        }
    }

    static float gainFor(float hz, const PianoTone& tone) {
        auto bump = [hz](float centre, float octaves) {
            const float x = std::log2(std::max(hz, 1.f) / centre) / octaves;
            return std::exp(-x * x);
        };
        const float above = std::max(0.f, std::log2(std::max(hz, 1.f) / 1100.f));
        const float db = 2.5f
                       + (1.f + (tone.warmth - 0.5f) * 6.f) * bump(150.f, 1.5f)
                       + 0.8f * bump(700.f, 0.8f)
                       - 0.8f * bump(2600.f, 0.9f)
                       - std::min(15.f, (1.8f - (tone.brightness - 0.5f) * 6.f) * above);
        return std::pow(10.f, db / 20.f);
    }
};

} // namespace fmvst
