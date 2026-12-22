// Time-varying Meta Piano additive voice.
// Each partial follows measured amplitude/frequency trajectories, while
// measured transient envelope, noise bands, stereo balance and body-mode
// excitation are rendered continuously at the host sample rate.
#pragma once
#include "DataInterface.h"
#include "MetaPianoAttackBank.h"
#include "PianoTone.h"
#include "../dsp/Simd.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace fmvst {

class PianoVoice {
public:
    static constexpr int kOsc = PianoModel::partials() * 2;
    static constexpr int kBody = PianoModel::bodyModes();

    bool active = false, held = false, sustained = false, dying = false;
    int channel = 0, note = 0;
    uint64_t age = 0;
    float level = 0.f;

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
        fade = 1.f;
        fadeStep = 0.f;
        masterGain = 0.f;
        softAmt = 0.f;
        sustainAmount = 0.f;
        glide = glideCurrent = glideStart = glideTarget = 1.0;
        glideTime = glideAge = 0.0;
        for (auto& z : band)
            z = {};
    }

    int oscillators() const { return used; }

    void start(int ch, int n, int velocity, const PianoTone& tone,
               uint64_t stamp, float softPedal = 0.f,
               const MetaPianoAttackBank* attackBank = nullptr) {
        n = std::clamp(n, 21, 108);
        velocity = std::clamp(velocity, 1, 127);
        channel = ch;
        note = n;
        age = stamp;
        active = held = true;
        sustained = dying = damping = false;
        sustainAmount = 0.f;
        t = 0;
        count = 0;
        blocks = 0;
        fade = 1.f;
        rng = (uint32_t(stamp) * 2654435761u) | 1u;
        softAmt = std::clamp(softPedal, 0.f, 1.f);

        // The measured velocity split remains the principal source of dynamics.
        // The felt soft pedal makes a small layer shift and trims the excitation.
        const int effectiveVelocity = std::clamp(
            velocity - int(std::lround(8.f * softAmt)), 1, 127);

        attackSamples[0] = attackSamples[1] = nullptr;
        attackFrames = 0;
        attackSourceFrames = 0;
        attackWeight[0] = 1.f;
        attackWeight[1] = 0.f;
        if (attackBank != nullptr && attackBank->valid()) {
            int layer0 = 0, layer1 = 0;
            float velocityBlend = 0.f;
            selectVelocityLayers(effectiveVelocity, layer0, layer1, velocityBlend);
            if (layer0 == layer1) {
                attackWeight[0] = 1.f;
                attackWeight[1] = 0.f;
            } else {
                attackWeight[0] = std::cos(velocityBlend * 1.57079632679f);
                attackWeight[1] = std::sin(velocityBlend * 1.57079632679f);
            }
            attackSamples[0] = attackBank->sample(n, layer0 + 1);
            attackSamples[1] = attackBank->sample(n, layer1 + 1);
            attackSourceFrames = attackSamples[0] != nullptr ? attackBank->frames() : 0;
            attackFrames = static_cast<int>(std::lround(
                double(attackSourceFrames) * sr / MetaPianoAttackBank::kSampleRate));
            if (layer0 != layer1 && attackSamples[1] == nullptr)
                attackWeight[1] = 0.f;
        }
        measured = PianoModel::sample(n, effectiveVelocity);
        f0 = 440.0 * std::pow(
            2.0, (n - 69) / 12.0 + measured.cents / 1200.0);
        // Partial/noise/body curves are normalized to the measured note RMS.
        // Restore that absolute RMS here so the additive sustain joins the raw
        // PCM24 attack at the same gain instead of jumping at the crossfade.
        masterGain = measured.rms * measured.sustainGain * (1.f - 0.18f * softAmt);
        {
            double totalWidthEnergy = 0.0;
            double sideWidthEnergy = 0.0;
            constexpr float calibrationTime = 0.33f;
            for (int h = 0; h < PianoModel::partials(); ++h) {
                const double amplitude = PianoModel::partialAmplitude(
                    measured, h, calibrationTime);
                const double pan = PianoModel::partialStereo(
                    measured, h, calibrationTime);
                const double energy = amplitude * amplitude;
                totalWidthEnergy += energy;
                sideWidthEnergy += energy * pan * pan;
            }
            for (int bandIndex = 0; bandIndex < PianoModel::noiseBands(); ++bandIndex) {
                const double amplitude = PianoModel::noiseAmplitude(
                    measured, bandIndex, calibrationTime);
                const double pan = PianoModel::noiseStereo(
                    measured, bandIndex, calibrationTime);
                const double energy = amplitude * amplitude;
                totalWidthEnergy += energy;
                sideWidthEnergy += energy * pan * pan;
            }
            for (int mode = 0; mode < PianoModel::bodyModes(); ++mode) {
                const double energy = measured.bodyAmp[mode] * measured.bodyAmp[mode];
                const double pan = measured.bodyPan[mode];
                totalWidthEnergy += energy;
                sideWidthEnergy += energy * pan * pan;
            }
            const float estimatedWidth = totalWidthEnergy > 1e-12
                ? float(std::sqrt(sideWidthEnergy / totalWidthEnergy)) : 0.15f;
            const float targetWidth = std::pow(10.f, measured.stereoWidthDb / 20.f);
            stereoWidthCorrection = std::clamp(
                targetWidth / std::max(estimatedWidth, 0.04f), 0.5f, 1.8f);
        }
        partialDamperState.fill(1.f);
        bodyDamperState = 1.f;
        prepareDamperSteps();
        updateDamperSteps(0.f);

        for (int h = 0; h < PianoModel::partials(); ++h) {
            const auto& p = measured.partial[h];
            float maxAmplitude = 0.f;
            for (int point = 0; point < PianoModel::partialPoints(); ++point)
                maxAmplitude = std::max(maxAmplitude, p.amplitude[point]);
            if (maxAmplitude < 1e-5f)
                continue;

            const float ratio = PianoModel::partialRatio(measured, h, 0.16f);
            const float frequency = float((h + 1) * f0 * ratio);
            if (frequency >= std::min(19000.0, sr * 0.46))
                continue;

            float splitCents = std::clamp(p.beatCents, -12.f, 12.f);
            float splitSign = splitCents < 0.f ? -1.f : 1.f;
            if (std::fabs(splitCents) < 0.05f)
                splitSign = (h & 1) ? 1.f : -1.f;
            splitCents += splitSign * 0.70f * softAmt;

            // The stable spectrum reveals the second unison-string peak.
            // Normalize the measured pair by power so adding the companion
            // preserves the note's local partial energy instead of doubling it.
            const float naturalUnison = std::clamp(p.unisonLevel, 0.f, 0.90f);
            const float unisonLevel = std::clamp(naturalUnison + 0.16f * softAmt, 0.f, 0.95f);
            const float normalizer = 1.f / std::sqrt(1.f + unisonLevel * unisonLevel);
            const float timbreGain = partialGain(frequency, tone);
            add(frequency, normalizer * timbreGain, h, 0.f, 1.0f, p.phase);
            const double companionHz = frequency * std::exp2(double(splitCents) / 1200.0);
            if (unisonLevel > 0.015f && companionHz < std::min(19000.0, sr * 0.46)) {
                add(float(companionHz), unisonLevel * normalizer * timbreGain,
                    h, splitCents, -0.65f, p.secondaryPhase);
            }
        }

        used = (count + 3) & ~3;
        for (int i = count; i < used; ++i) {
            clearOscillator(i);
        }
        for (int i = used; i < kOsc; ++i)
            clearOscillator(i);

        for (int b = 0; b < PianoModel::noiseBands(); ++b)
            configureNoiseBand(b);

        const float registerPan = std::clamp((n - 64) / 44.f, -1.f, 1.f);
        for (int m = 0; m < kBody; ++m) {
            const double modeHz = PianoModel::bodyModeHz(m);
            const double tau = std::clamp<double>(PianoModel::bodyModeTau(m), 0.06, 1.2);
            const double om = 6.283185307179586 * modeHz / sr;
            const double radius = std::exp(-1.0 / (tau * sr));
            const float amplitude = measured.bodyAmp[m] * masterGain
                                  * (0.82f + 0.34f * tone.warmth)
                                  * (1.f - 0.12f * softAmt);
            bre[m] = amplitude * std::cos(float(0.3 * random()));
            bim[m] = amplitude * std::sin(float(0.3 * random()));
            bcr[m] = float(radius * std::cos(om));
            bci[m] = float(radius * std::sin(om));
            const float modePan = std::clamp(
                measured.bodyPan[m] + 0.10f * registerPan, -0.80f, 0.80f);
            const float modePanNorm = 1.f / std::sqrt(1.f + modePan * modePan);
            bodyLeft[m] = (1.f - modePan) * modePanNorm;
            bodyRight[m] = (1.f + modePan) * modePanNorm;
        }

        fade = 1.f;
        fadeStep = 0.f;
        damping = false;
        glide = glideCurrent = glideStart = glideTarget = 1.0;
        glideTime = glideAge = 0.0;
        detune = 1.0;
        updateOscillatorFrequencies(0.f);
    }

    void release() {
        held = false;
        sustained = note < 90 && sustainAmount > 0.005f;
        if (note < 90)
            beginDamper();
        // The upper register is mapped as undamped one-shot material.
    }

    void setSustain(bool on) {
        setSustainAmount(on ? 1.f : 0.f);
    }

    void setSustainAmount(float amount) {
        sustainAmount = std::isfinite(amount) ? std::clamp(amount, 0.f, 1.f) : 0.f;
        sustained = note < 90 && !held && sustainAmount > 0.005f;
        if (!held && note < 90) {
            if (!damping)
                beginDamper();
            else
                updateDamperSteps(sustainAmount);
        }
    }

    float sustainPedalAmount() const { return sustainAmount; }
    float measuredStereoWidthCorrection() const { return stereoWidthCorrection; }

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
            updateOscillatorFrequencies(float(double(t) / sr));
        }
    }

    void render(float* left, float* right, int n) {
        if (n <= 0 || n > kChunk || left == nullptr || right == nullptr)
            return;
        if (!held && !sustained && !damping && note < 90)
            beginDamper();

        updateGlide(n);
        const float startSeconds = float(double(t) / sr);
        updateOscillatorFrequencies(startSeconds);

        float partialEnvelope[PianoModel::partials()][kChunk] {};
        float noiseEnvelope[PianoModel::noiseBands()][kChunk] {};
        float noisePanEnvelope[PianoModel::noiseBands()][kChunk] {};
        float noteEnvelope[kChunk] {};
        float bodyDamperCurve[kChunk] {};
        std::array<float, PianoModel::partials()> partialDamper = partialDamperState;
        float bodyDamper = bodyDamperState;
        int envelopeSegment = 0;
        int partialSegment = 0;
        for (int k = 0; k < n; ++k) {
            const float seconds = float(double(t + k) / sr);
            float envelopeFraction = 0.f;
            float partialFraction = 0.f;
            locateCurve(pianodata::kEnvelopeTimes, PianoModel::envelopePoints(),
                        seconds, envelopeSegment, envelopeFraction);
            locateCurve(pianodata::kPartialTimes, PianoModel::partialPoints(),
                        seconds, partialSegment, partialFraction);
            const float commonEnvelope = interpolateCurve(
                measured.envelope, envelopeSegment, envelopeFraction);
            const float killGain = dying ? std::max(0.f, fade - fadeStep * k) : 1.f;
            const float damperGain = damping ? bodyDamper : 1.f;
            bodyDamperCurve[k] = damperGain;
            const float sampleBlend = attackFrames > 0 ? attackSampleBlend(seconds) : 0.f;
            const float additiveBlend = 1.f - sampleBlend;
            noteEnvelope[k] = commonEnvelope * killGain * damperGain * additiveBlend;
            for (int h = 0; h < PianoModel::partials(); ++h) {
                const float partial = interpolateCurve(
                    measured.partial[h].amplitude, partialSegment, partialFraction);
                const float partialRelease = damping ? partialDamper[h] : 1.f;
                partialEnvelope[h][k] = commonEnvelope * partial * masterGain
                                      * partialRelease * killGain * additiveBlend;
                if (damping)
                    partialDamper[h] *= partialDamperStep[h];
            }
            for (int b = 0; b < PianoModel::noiseBands(); ++b) {
                const float residual = interpolateCurve(
                    measured.noise[b], partialSegment, partialFraction);
                noiseEnvelope[b][k] = commonEnvelope * residual * masterGain
                                    * noiseTrim(b) * killGain * damperGain * additiveBlend;
                noisePanEnvelope[b][k] = std::clamp(
                    interpolateCurve(measured.noisePan[b], partialSegment, partialFraction),
                    -0.85f, 0.85f);
            }
            if (damping)
                bodyDamper *= bodyDamperStep;
        }
        if (damping) {
            partialDamperState = partialDamper;
            bodyDamperState = bodyDamper;
        }

        float accum[2][kChunk][4] = {};
        for (int i = 0; i < used; i += 4) {
            F4 x = F4::load(&re[i]);
            F4 y = F4::load(&im[i]);
            const F4 c = F4::load(&cr[i]);
            const F4 s = F4::load(&ci[i]);
            const F4 l = F4::load(&gl[i]);
            const F4 r = F4::load(&gr[i]);
            for (int k = 0; k < n; ++k) {
                float laneGain[4] {};
                for (int lane = 0; lane < 4; ++lane) {
                    const int oscillator = i + lane;
                    const int partial = partialIndex[oscillator];
                    laneGain[lane] = partial >= 0
                        ? partialEnvelope[partial][k] * baseGain[oscillator] : 0.f;
                }
                const F4 gain = F4::load(laneGain);
                const F4 nx = x * c - y * s;
                y = x * s + y * c;
                x = nx;
                (F4::load(accum[0][k]) + y * l * gain).store(accum[0][k]);
                (F4::load(accum[1][k]) + y * r * gain).store(accum[1][k]);
            }
            x.store(&re[i]);
            y.store(&im[i]);
        }

        float peak = 0.f;
        for (int k = 0; k < n; ++k) {
            float l = accum[0][k][0] + accum[0][k][1] + accum[0][k][2] + accum[0][k][3];
            float r = accum[1][k][0] + accum[1][k][1] + accum[1][k][2] + accum[1][k][3];

            for (int m = 0; m < kBody; ++m) {
                const float mode = bim[m] * noteEnvelope[k];
                l += mode * bodyLeft[m];
                r += mode * bodyRight[m];
                const float nx = bre[m] * bcr[m] - bim[m] * bci[m];
                bim[m] = bre[m] * bci[m] + bim[m] * bcr[m];
                bre[m] = nx;
            }

            for (int b = 0; b < PianoModel::noiseBands(); ++b) {
                Band& z = band[static_cast<size_t>(b)];
                if (z.b0 == 0.f)
                    continue;
                const float input = random(z.rng);
                const float y = z.b0 * (input - z.x2) - z.a1 * z.y1 - z.a2 * z.y2;
                z.x2 = z.x1;
                z.x1 = input;
                z.y2 = z.y1;
                z.y1 = y;
                const float noise = y * noiseEnvelope[b][k];
                const float pan = noisePanEnvelope[b][k];
                const float panNorm = 1.f / std::sqrt(1.f + pan * pan);
                l += noise * (1.f - pan) * panNorm;
                r += noise * (1.f + pan) * panNorm;
            }

            const float additiveMid = 0.5f * (l + r);
            const float additiveSide = 0.5f * (l - r) * stereoWidthCorrection;
            l = additiveMid + additiveSide;
            r = additiveMid - additiveSide;

            const float seconds = float(double(t + k) / sr);
            if (attackFrames > 0) {
                const int frame = static_cast<int>(t + k);
                if (frame >= 0 && frame < attackFrames && attackSourceFrames > 0) {
                    const double sourcePosition =
                        double(frame) * MetaPianoAttackBank::kSampleRate / sr;
                    const int sourceFrame = std::clamp(
                        static_cast<int>(sourcePosition), 0, attackSourceFrames - 1);
                    const float fraction = float(sourcePosition - sourceFrame);
                    const float sampleL =
                        attackWeight[0] * interpolateAttackSample(
                            attackSamples[0], sourceFrame, 0, fraction, attackSourceFrames) +
                        attackWeight[1] * interpolateAttackSample(
                            attackSamples[1], sourceFrame, 0, fraction, attackSourceFrames);
                    const float sampleR =
                        attackWeight[0] * interpolateAttackSample(
                            attackSamples[0], sourceFrame, 1, fraction, attackSourceFrames) +
                        attackWeight[1] * interpolateAttackSample(
                            attackSamples[1], sourceFrame, 1, fraction, attackSourceFrames);
                    const float sampleDamper = bodyDamperCurve[k];
                    const float sampleBlend = attackSampleBlend(seconds);
                    l += sampleL * sampleDamper * sampleBlend * (1.f - 0.12f * softAmt);
                    r += sampleR * sampleDamper * sampleBlend * (1.f - 0.12f * softAmt);
                }
            }
            if (dying)
                fade = std::max(0.f, fade - fadeStep);
            l *= fade;
            r *= fade;
            left[k] += l;
            right[k] += r;
            peak = std::max(peak, std::fabs(l) + std::fabs(r));
        }

        t += n;
        level = std::max(peak, level * 0.90f);
        if (dying && fade <= 0.f) {
            active = false;
        } else if (t > static_cast<long>(sr * 18.5) && level < 3e-5f) {
            active = false;
        } else if (++blocks >= 24) {
            blocks = 0;
            compact();
        }
    }

private:
    struct Band {
        float b0 = 0.f, a1 = 0.f, a2 = 0.f;
        float x1 = 0.f, x2 = 0.f, y1 = 0.f, y2 = 0.f;
        uint32_t rng = 1;
    };

    PianoModel::Interp measured {};
    const int32_t* attackSamples[2] {nullptr, nullptr};
    float attackWeight[2] {1.f, 0.f};
    int attackFrames = 0;
    int attackSourceFrames = 0;
    std::array<float, kOsc> re {}, im {}, cr {}, ci {}, omega {}, radius {};
    std::array<float, kOsc> baseGain {}, gl {}, gr {}, splitCents {}, panScale {};
    std::array<float, PianoModel::partials()> partialDamperState {};
    std::array<float, PianoModel::partials()> partialDamperStep {};
    std::array<float, PianoModel::partials()> partialDamperClosedStep {};
    std::array<float, PianoModel::partials()> partialDamperOpenStep {};
    float bodyDamperState = 1.f;
    float bodyDamperStep = 1.f;
    float bodyDamperClosedStep = 1.f;
    float bodyDamperOpenStep = 1.f;
    float sustainAmount = 0.f;
    float stereoWidthCorrection = 1.f;
    std::array<int, kOsc> partialIndex {};
    std::array<float, kBody> bre {}, bim {}, bcr {}, bci {}, bodyLeft {}, bodyRight {};
    std::array<Band, PianoModel::noiseBands()> band {};
    double sr = 48000.0;
    double f0 = 440.0;
    long t = 0;
    int count = 0, used = 0, blocks = 0;
    uint32_t rng = 1;
    float fade = 1.f, fadeStep = 0.f, masterGain = 0.f, softAmt = 0.f;
    bool damping = false;
    double glideCurrent = 1.0, glideStart = 1.0, glideTarget = 1.0;

    static void locateCurve(const float* times, int count, float seconds,
                            int& segment, float& fraction) {
        if (count <= 1 || seconds <= times[0]) {
            segment = 0;
            fraction = 0.f;
            return;
        }
        while (segment < count - 2 && seconds > times[segment + 1])
            ++segment;
        if (seconds >= times[count - 1]) {
            segment = count - 2;
            fraction = 1.f;
            return;
        }
        const float span = std::max(1e-6f, times[segment + 1] - times[segment]);
        fraction = std::clamp((seconds - times[segment]) / span, 0.f, 1.f);
    }

    static float interpolateCurve(const float* values, int segment, float fraction) {
        return values[segment] + (values[segment + 1] - values[segment]) * fraction;
    }

    void clearOscillator(int i) {
        re[i] = im[i] = cr[i] = ci[i] = omega[i] = radius[i] = baseGain[i] = 0.f;
        gl[i] = gr[i] = splitCents[i] = panScale[i] = 0.f;
        partialIndex[i] = -1;
    }

    void add(float hz, float gain, int harmonic, float split, float panMultiplier, float phase) {
        if (count >= kOsc || !std::isfinite(hz) || hz <= 0.f || gain <= 0.f)
            return;
        const int i = count++;
        const double om = 6.283185307179586 * hz / sr;
        omega[i] = float(om);
        radius[i] = 1.f;
        cr[i] = float(std::cos(om));
        ci[i] = float(std::sin(om));
        re[i] = std::cos(phase);
        im[i] = std::sin(phase);
        baseGain[i] = gain;
        partialIndex[i] = harmonic;
        splitCents[i] = split;
        panScale[i] = std::clamp(panMultiplier, -1.f, 1.f);
        const float balance = std::clamp(
            PianoModel::partialStereo(measured, harmonic, 0.16f) * panScale[i], -0.8f, 0.8f);
        gl[i] = 1.f - balance;
        gr[i] = 1.f + balance;
    }

    void updateOscillatorFrequencies(float seconds) {
        const double glideRatio = std::clamp(glideCurrent, 0.25, 4.0);
        float measuredRatio[PianoModel::partials()] {};
        float measuredStereo[PianoModel::partials()] {};
        for (int h = 0; h < PianoModel::partials(); ++h) {
            measuredRatio[h] = PianoModel::partialRatio(measured, h, seconds);
            measuredStereo[h] = PianoModel::partialStereo(measured, h, seconds);
        }
        for (int i = 0; i < count; ++i) {
            const int harmonic = partialIndex[i];
            const double hz = (harmonic + 1) * f0 * measuredRatio[harmonic]
                            * std::exp2(double(splitCents[i]) / 1200.0)
                            * glideRatio;
            const double om = 6.283185307179586 * hz / sr;
            omega[i] = float(om);
            cr[i] = float(radius[i] * std::cos(om));
            ci[i] = float(radius[i] * std::sin(om));
            const float pan = std::clamp(
                measuredStereo[harmonic] * panScale[i], -0.8f, 0.8f);
            gl[i] = 1.f - pan;
            gr[i] = 1.f + pan;
        }
    }

    void updateGlide(int samples) {
        if (glideTime <= 0.0 || glideAge >= glideTime)
            return;
        glideAge = std::min(glideTime, glideAge + samples / sr);
        const double x = std::clamp(glideAge / glideTime, 0.0, 1.0);
        const double eased = x * x * (3.0 - 2.0 * x);
        glideCurrent = glideStart + (glideTarget - glideStart) * eased;
        if (glideAge >= glideTime)
            glideCurrent = glideTarget;
    }

    void beginDamper() {
        if (damping)
            return;
        damping = true;
        partialDamperState.fill(1.f);
        bodyDamperState = 1.f;
        updateDamperSteps(sustainAmount);
    }

    void prepareDamperSteps() {
        const float openT60 = std::clamp(
            PianoModel::sympatheticT60(note), 0.80f, 7.f);
        bodyDamperClosedStep = float(std::exp(-6.90775527898 / (0.80 * sr)));
        bodyDamperOpenStep = float(
            std::exp(-6.90775527898 / (double(openT60) * sr)));
        for (int h = 0; h < PianoModel::partials(); ++h) {
            const float ratio = PianoModel::partialRatio(measured, h, 0.16f);
            const float frequency = float((h + 1) * f0 * ratio);
            const float closedT60 = damperT60(frequency);
            const float partialOpenT60 = std::clamp(
                measured.partial[h].decayT20 * 3.0f, closedT60, 7.f);
            partialDamperClosedStep[h] = float(
                std::exp(-6.90775527898 / (double(closedT60) * sr)));
            partialDamperOpenStep[h] = float(
                std::exp(-6.90775527898 / (double(partialOpenT60) * sr)));
        }
    }

    void updateDamperSteps(float pedalAmount) {
        const float lift = std::clamp(pedalAmount, 0.f, 1.f);
        bodyDamperStep = bodyDamperClosedStep +
                         lift * (bodyDamperOpenStep - bodyDamperClosedStep);
        for (int h = 0; h < PianoModel::partials(); ++h) {
            partialDamperStep[h] = partialDamperClosedStep[h] +
                lift * (partialDamperOpenStep[h] - partialDamperClosedStep[h]);
        }
    }

    static void selectVelocityLayers(int velocity, int& lower, int& upper, float& blend) {
        const int value = std::clamp(velocity, 1, 127);
        blend = 0.f;
        if (value < 24) {
            lower = upper = 0;
        } else if (value < 40) {
            lower = 0; upper = 1; blend = (value - 24) / 16.f;
        } else if (value < 56) {
            lower = upper = 1;
        } else if (value < 72) {
            lower = 1; upper = 2; blend = (value - 56) / 16.f;
        } else if (value < 88) {
            lower = upper = 2;
        } else if (value < 104) {
            lower = 2; upper = 3; blend = (value - 88) / 16.f;
        } else {
            lower = upper = 3;
        }
    }

    static float attackSampleBlend(float seconds) {
        if (seconds <= 0.26f)
            return 1.f;
        const float x = std::clamp((seconds - 0.26f) / 0.14f, 0.f, 1.f);
        const float smooth = x * x * (3.f - 2.f * x);
        return 1.f - smooth;
    }

    static float interpolateAttackSample(const int32_t* source, int frame,
                                         int channel, float fraction, int frameCount) {
        if (source == nullptr || frameCount <= 0)
            return 0.f;
        const int i1 = std::clamp(frame, 0, frameCount - 1);
        const int i0 = std::max(0, i1 - 1);
        const int i2 = std::min(frameCount - 1, i1 + 1);
        const int i3 = std::min(frameCount - 1, i1 + 2);
        const auto read = [&](int index) {
            return MetaPianoAttackBank::toFloat(
                source[size_t(index) * 2u + size_t(channel)]);
        };
        const float p0 = read(i0);
        const float p1 = read(i1);
        const float p2 = read(i2);
        const float p3 = read(i3);
        const float t = std::clamp(fraction, 0.f, 1.f);
        const float a = 2.f * p1;
        const float b = -p0 + p2;
        const float c = 2.f * p0 - 5.f * p1 + 4.f * p2 - p3;
        const float d = -p0 + 3.f * p1 - 3.f * p2 + p3;
        return 0.5f * (a + b * t + c * t * t + d * t * t * t);
    }

    static float damperT60(float frequency) {
        if (frequency < 420.f)
            return 0.80f;
        if (frequency < 1800.f)
            return 0.63f;
        return 0.46f;
    }

    static float partialGain(float frequency, const PianoTone& tone) {
        const float hz = std::max(frequency, 20.f);
        const float brightnessWeight = std::clamp(
            std::log2(hz / 500.f) / 3.5f, 0.f, 1.f);
        const float warmCentre = std::log2(hz / 180.f);
        const float warmthWeight = std::exp(-0.5f * warmCentre * warmCentre / (1.25f * 1.25f));
        const float db = (tone.brightness - 0.5f) * 7.0f * brightnessWeight
                       + (tone.warmth - 0.5f) * 3.0f * warmthWeight;
        return std::pow(10.f, db / 20.f);
    }

    static float noiseTrim(int bandIndex) {
        static constexpr float trims[PianoModel::noiseBands()] = {
            0.26f, 0.30f, 0.34f, 0.40f, 0.46f, 0.44f, 0.37f, 0.29f, 0.20f, 0.12f
        };
        return trims[bandIndex];
    }

    void configureNoiseBand(int index) {
        Band& z = band[static_cast<size_t>(index)];
        z = {};
        const double lo = PianoModel::noiseHz(index);
        const double hi = std::min<double>(PianoModel::noiseHz(index + 1), sr * 0.45);
        if (!std::isfinite(lo) || !std::isfinite(hi) || hi <= lo)
            return;
        const double centre = std::sqrt(lo * hi);
        const double q = centre / (hi - lo);
        const double om = 6.283185307179586 * centre / sr;
        const double alpha = std::sin(om) / (2.0 * q);
        const double a0 = 1.0 + alpha;
        z.b0 = float(alpha / a0);
        z.a1 = float(-2.0 * std::cos(om) / a0);
        z.a2 = float((1.0 - alpha) / a0);
        z.rng = (rng ^ (0x9e3779b9u * uint32_t(index + 1))) | 1u;
    }

    float random() {
        rng ^= rng << 13;
        rng ^= rng >> 17;
        rng ^= rng << 5;
        return float(rng / 2147483648.0 - 1.0);
    }

    static float random(uint32_t& state) {
        state ^= state << 13;
        state ^= state >> 17;
        state ^= state << 5;
        return float(state / 2147483648.0 - 1.0);
    }

    void compact() {
        const float seconds = float(double(t) / sr);
        const float common = PianoModel::envelope(measured, seconds);
        int write = 0;
        for (int i = 0; i < count; ++i) {
            const int h = partialIndex[i];
            const float amplitude = (h >= 0)
                ? PianoModel::partialAmplitude(measured, h, seconds) * common
                    * masterGain * baseGain[i]
                : 0.f;
            if (amplitude < 2e-7f)
                continue;
            if (write != i) {
                re[write] = re[i];
                im[write] = im[i];
                cr[write] = cr[i];
                ci[write] = ci[i];
                omega[write] = omega[i];
                radius[write] = radius[i];
                baseGain[write] = baseGain[i];
                gl[write] = gl[i];
                gr[write] = gr[i];
                splitCents[write] = splitCents[i];
                panScale[write] = panScale[i];
                partialIndex[write] = partialIndex[i];
            }
            ++write;
        }
        count = write;
        for (int i = count; i < used; ++i)
            clearOscillator(i);
        used = (count + 3) & ~3;
    }
};

} // namespace fmvst
