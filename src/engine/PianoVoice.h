// Time-varying Meta Piano additive voice.
// Each partial follows measured amplitude/frequency trajectories, while
// measured transient envelope, noise bands, stereo balance and body-mode
// excitation are rendered continuously at the host sample rate.
#pragma once
#include "DataInterface.h"
#include "ParametricAcoustics.h"
#include "KontaktPlayback.h"
#include "PianoTone.h"
#include "../dsp/SimdKernels.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace fmvst {

class PianoVoice {
public:
    static constexpr int kOsc = PianoModel::partials() * 2;
    static constexpr int kBody = PianoModel::bodyModes();
    // Measured pitch/stereo trajectories are smooth; refresh expensive
    // oscillator sin/cos coefficients at 96-sample intervals in steady state,
    // while retaining 32-sample updates during pitch glide and for audio kernels.
    static constexpr int kOscillatorRefreshPeriodSamples = 96;
    // Rebase the SIMD float oscillator state from a double-precision phase
    // accumulator every 256 samples to bound long-note phase/amplitude drift.
    static constexpr int kPhaseCorrectionPeriodSamples = 256;

    bool active = false, held = false, sustained = false, dying = false;
    int channel = 0, note = 0;
    uint64_t age = 0;
    float level = 0.f;

    double glide = 1.0, glideTime = 0.0, glideAge = 0.0;
    double detune = 1.0;

    void setRealtimeOscillatorRefreshPeriod(int samples) noexcept {
        oscillatorRefreshPeriodSamples =
            std::clamp(samples, kChunk, kChunk * 8);
    }

    void prepare(double rate) {
        (void)dsp::avx2FmaActive(); // Resolve CPU dispatch before audio rendering.
        PianoModel::preload();
        sr = (std::isfinite(rate) && rate >= 8000.0 && rate <= 384000.0)
            ? rate : 48000.0;
        radiansPerHz = 6.283185307179586 / sr;
        active = held = sustained = dying = damping = false;
        sostenutoLatched = false;
        for (auto& eventVoice : eventVoices_)
            eventVoice.prepare(sr);
        kontaktPlayback_.reset();
        kontaktPlaybackMode_ = false;
        pendingKontaktRelease_ = false;
        age = 0;
        level = 0.f;
        t = 0;
        envelopeCurveSegment = partialCurveSegment = 0;
        count = used = blocks = 0;
        samplesSinceOscillatorRefresh = 0;
        phaseCorrectionSamples = 0;
        // Keep the correction interval near 5.33 ms at every host sample
        // rate (256 samples at 48 kHz, 512 at 96 kHz, and so on). This
        // preserves a time-based phase-error bound without multiplying
        // trigonometric work at higher sample rates.
        const int correctionChunks = std::max(
            1, int(std::ceil(sr * double(kPhaseCorrectionPeriodSamples) /
                             (48000.0 * kChunk))));
        phaseCorrectionPeriodSamples = correctionChunks * kChunk;
#if defined(FMVST_ENABLE_TEST_HOOKS)
        maxPhaseCorrectionError = 0.0;
#endif
        oscillatorRefreshPeriodSamples = kOscillatorRefreshPeriodSamples;
#if defined(FMVST_ENABLE_TEST_HOOKS)
        oscillatorFrequencyUpdateCount = 0;
#endif
        fade = 1.f;
        fadeStep = 0.f;
        masterGain = 0.f;
        softAmt = 0.f;
        sustainAmount = 0.f;
        glide = glideCurrent = glideStart = glideTarget = 1.0;
        glideTime = glideAge = 0.0;
        oscillatorFrequenciesFrozen = false;
        for (auto& z : band)
            z = {};
    }

    int oscillators() const { return used; }

#if defined(FMVST_ENABLE_TEST_HOOKS)
    // Diagnostic fingerprint used by engine regression tests to confirm that
    // a frozen oscillator bank stays stable and a new glide refreshes it.
    bool oscillatorFrequencyBankFrozen() const {
        return oscillatorFrequenciesFrozen;
    }

    int oscillatorFrequencyUpdateCountForTesting() const {
        return oscillatorFrequencyUpdateCount;
    }

    double maxPhaseCorrectionErrorForTesting() const {
        return maxPhaseCorrectionError;
    }

    int phaseCorrectionPeriodSamplesForTesting() const {
        return phaseCorrectionPeriodSamples;
    }

    void setOscillatorRefreshPeriodForTesting(int samples) {
        oscillatorRefreshPeriodSamples =
            std::clamp(samples, kChunk, kChunk * 8);
        samplesSinceOscillatorRefresh = 0;
        oscillatorFrequenciesFrozen = false;
    }

    void setOscillatorBankTimeForTesting(float seconds) {
        if (!std::isfinite(seconds) || seconds < 0.f)
            return;
        t = static_cast<long>(double(seconds) * sr);
        samplesSinceOscillatorRefresh = 0;
        updateOscillatorFrequencies(seconds);
    }

    double oscillatorBankCoefficientChecksum() const {
        double checksum = 0.0;
        for (int i = 0; i < count; ++i) {
            const double weight = 1.0 + 0.001 * double(i);
            checksum += weight * (double(cr[i]) + 1.37 * double(ci[i]));
        }
        return checksum;
    }

#endif

    // Damper closure uses three fixed frequency bands. Expose the bucket
    // mapping so its exact boundaries can be parity-tested independently.
    static int damperT60BandIndex(float frequency) {
        if (frequency < 420.f)
            return 0;
        if (frequency < 1800.f)
            return 1;
        return 2;
    }

    void start(int ch, int n, int velocity, const PianoTone& tone,
               uint64_t stamp, float softPedal = 0.f,
               float sampleStartModulation = 0.f) {
        n = std::clamp(n, 21, 108);
        velocity = std::clamp(velocity, 1, 127);
        channel = ch;
        note = n;
        age = stamp;
        active = held = true;
        for (auto& eventVoice : eventVoices_)
            eventVoice.prepare(sr);
        sustained = dying = damping = false;
        sostenutoLatched = false;
        pendingKontaktRelease_ = false;
        kontaktPlayback_.reset();
        kontaktPlaybackMode_ = false;
        sustainAmount = 0.f;
        t = 0;
        envelopeCurveSegment = partialCurveSegment = 0;
        count = 0;
        activePartialCount = 0;
        samplesSinceOscillatorRefresh = 0;
        phaseCorrectionSamples = 0;
#if defined(FMVST_ENABLE_TEST_HOOKS)
        maxPhaseCorrectionError = 0.0;
        oscillatorFrequencyUpdateCount = 0;
#endif
        oscillatorFrequenciesFrozen = false;
        blocks = 0;
        fade = 1.f;
        rng = (uint32_t(stamp) * 2654435761u) | 1u;
        softAmt = std::clamp(softPedal, 0.f, 1.f);
        const auto kontaktBank = PianoModel::kontaktPlaybackBank();
        // A loaded Kontakt instrument owns its key map. If no zone matches a
        // note, that note is silent rather than falling back to the factory
        // parametric piano model.
        kontaktPlaybackMode_ = static_cast<bool>(kontaktBank);
        if (kontaktPlaybackMode_)
            kontaktPlayback_.start(
                kontaktBank, n, velocity, sr, sampleStartModulation);

        // The measured velocity split remains the principal source of dynamics.
        // The felt soft pedal makes a small layer shift and trims the excitation.
        const int effectiveVelocity = std::clamp(
            velocity - int(std::lround(8.f * softAmt)), 1, 127);

        measured = PianoModel::lookup(n, effectiveVelocity);
        f0 = 440.0 * std::pow(
            2.0, (n - 69) / 12.0 + measured.cents / 1200.0);
        // The partial ratio and stereo trajectories share one time axis.
        // Resolve their segment once and reuse the bank for oscillators and dampers.
        float partialStartRatios[PianoModel::partials()];
        float partialStartStereo[PianoModel::partials()];
        PianoModel::partialRatioAndStereo(
            measured, 0.16f, partialStartRatios, partialStartStereo);
        // Restore the measured absolute note RMS to the normalized synthesis
        // partials, noise bands and resonant-body model.
        masterGain = measured.rms * measured.sustainGain * (1.f - 0.18f * softAmt);
        {
            double totalWidthEnergy = 0.0;
            double sideWidthEnergy = 0.0;
            constexpr float calibrationTime = 0.33f;
            float calibrationAmplitude[PianoModel::partials()];
            float calibrationStereo[PianoModel::partials()];
            PianoModel::partialAmplitudeAndStereo(
                measured, calibrationTime, calibrationAmplitude, calibrationStereo);
            for (int h = 0; h < PianoModel::partials(); ++h) {
                const double amplitude = calibrationAmplitude[h];
                const double pan = calibrationStereo[h];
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
        prepareDamperSteps(partialStartRatios);
        updateDamperSteps(0.f);

        for (int h = 0; h < PianoModel::partials(); ++h) {
            const auto& p = measured.partial[h];
            if (p.peakAmplitude < 1e-5f)
                continue;

            const float ratio = partialStartRatios[h];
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
            const int countBeforePrimary = count;
            add(frequency, normalizer * timbreGain, h, 0.f, 1.0f,
                p.phase, partialStartStereo[h]);
            if (count > countBeforePrimary)
                activePartialIndices[activePartialCount++] = h;
            const double companionHz = frequency * std::exp2(double(splitCents) / 1200.0);
            if (unisonLevel > 0.015f && companionHz < std::min(19000.0, sr * 0.46)) {
                add(float(companionHz), unisonLevel * normalizer * timbreGain,
                    h, splitCents, -0.65f, p.secondaryPhase,
                    partialStartStereo[h]);
            }
        }

        used = (count + 7) & ~7;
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
        triggerMeasuredEvent(0, kAcousticKeyDown, velocity);
        triggerMeasuredEvent(1, kAcousticHammer, velocity);
        triggerMeasuredEvent(5, kAcousticHammerReturn, velocity);
        triggerMeasuredEvent(6, kAcousticStringContact, velocity);
        triggerMeasuredEvent(7, kAcousticMechanical, velocity);
        triggerMeasuredEvent(9, kAcousticDamperLift, velocity);
    }

    void release() {
        held = false;
        sustained = note < 90 &&
            (sustainAmount > 0.005f || sostenutoLatched);
        if (kontaktPlayback_.active()) {
            // Kontakt's sample voice sustain is independent of the acoustic
            // damper/string note-range bookkeeping below (including notes 90–108).
            if (sustainAmount > 0.005f || sostenutoLatched)
                pendingKontaktRelease_ = true;
            else
                kontaktPlayback_.noteOff();
        }
        triggerMeasuredEvent(2, kAcousticKeyUp, 80);
        triggerMeasuredEvent(4, kAcousticRelease, 80);
        // The sostenuto latch keeps this note's dampers lifted. Sustain
        // pedal depth, in contrast, is continuous: even a partly raised pedal
        // must use the corresponding interpolated damper time constant.
        if (note < 90 && !sostenutoLatched) {
            beginDamper();
            triggerMeasuredEvent(3, kAcousticDamperContact, 80);
            triggerMeasuredEvent(8, kAcousticDamperReturn, 80);
        }
        // The upper register is mapped as undamped one-shot material.
    }

    void setSustain(bool on) {
        setSustainAmount(on ? 1.f : 0.f);
    }

    void setSustainAmount(float amount) {
        const bool wasProtected = sustainAmount > 0.005f || sostenutoLatched;
        sustainAmount = std::isfinite(amount) ? std::clamp(amount, 0.f, 1.f) : 0.f;
        sustained = note < 90 && !held &&
            (sustainAmount > 0.005f || sostenutoLatched);
        if (!held && pendingKontaktRelease_ &&
            sustainAmount <= 0.005f && !sostenutoLatched) {
            kontaktPlayback_.noteOff();
            pendingKontaktRelease_ = false;
        }
        if (!held && note < 90 && !sostenutoLatched) {
            if (!damping)
                beginDamper();
            else
                updateDamperSteps(sustainAmount);

            if (wasProtected && !sustained) {
                triggerMeasuredEvent(3, kAcousticDamperContact, 80);
                triggerMeasuredEvent(8, kAcousticDamperReturn, 80);
            }
        }
    }

    void setSostenuto(bool on) {
        if (on) {
            if (held)
                sostenutoLatched = true;
            return;
        }
        const bool wasLatched = sostenutoLatched;
        sostenutoLatched = false;
        if (!wasLatched || held)
            return;
        sustained = note < 90 && sustainAmount > 0.005f;
        if (pendingKontaktRelease_ && sustainAmount <= 0.005f) {
            kontaktPlayback_.noteOff();
            pendingKontaktRelease_ = false;
        }
        if (note >= 90)
            return;
        // Once sostenuto is lifted, resume the current continuous sustain-pedal
        // depth rather than treating every nonzero value as fully open.
        if (!damping)
            beginDamper();
        else
            updateDamperSteps(sustainAmount);
        triggerMeasuredEvent(3, kAcousticDamperContact, 80);
        triggerMeasuredEvent(8, kAcousticDamperReturn, 80);
    }

    float sustainPedalAmount() const { return sustainAmount; }
    float measuredStereoWidthCorrection() const { return stereoWidthCorrection; }

    void kill() {
        if (!dying) {
            if (kontaktPlaybackMode_)
                kontaktPlayback_.kill();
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
        samplesSinceOscillatorRefresh = 0;
        oscillatorFrequenciesFrozen = false;
        if (duration <= 0.0) {
            glideCurrent = target;
            updateOscillatorFrequencies(float(double(t) / sr));
        }
    }

    void render(float* left, float* right, int n) {
        if (n <= 0 || n > kChunk || left == nullptr || right == nullptr)
            return;
        if (kontaktPlaybackMode_) {
            if (kontaktPlayback_.active())
                kontaktPlayback_.render(left, right, n);
            for (auto& eventVoice : eventVoices_)
                if (eventVoice.active())
                    eventVoice.render(left, right, n);
            float peak = 0.0f;
            for (int i = 0; i < n; ++i)
                peak = std::max(peak, std::fabs(left[i]) + std::fabs(right[i]));
            t += n;
            level = std::max(peak, level * 0.90f);
            if (!kontaktPlayback_.active() && !hasActiveTransientEvents()) {
                active = false;
                kontaktPlaybackMode_ = false;
            }
            return;
        }
        if (!held && !sustained && !damping && note < 90)
            beginDamper();

        // During a pitch glide retain the faster 32-sample update cadence;
        // use the longer steady-state cadence only when pitch is stationary.
        const int refreshPeriod = (glideTime > 0.0 && glideAge < glideTime)
            ? kChunk : oscillatorRefreshPeriodSamples;
        if (samplesSinceOscillatorRefresh >= refreshPeriod) {
            const int elapsedSamples = samplesSinceOscillatorRefresh;
            samplesSinceOscillatorRefresh = 0;
            updateGlide(elapsedSamples);
            updateOscillatorFrequencies(float(double(t) / sr));
        }

        // Partial envelopes only need to cover the SIMD-aligned active prefix.
        const int partialRenderCount = activePartialCount > 0
            ? ((activePartialIndices[activePartialCount - 1] + 8) & ~7) : 0;
        float partialEnvelope[kChunk][PianoModel::partials()];
        float noiseEnvelope[kChunk][PianoModel::noiseBands()];
        float noisePanEnvelope[kChunk][PianoModel::noiseBands()];
        float noteEnvelope[kChunk];
        float bodyDamper = bodyDamperState;
        float partialFraction[kChunk];
        float partialCommonEnvelope[kChunk];
        float partialKillGain[kChunk];
        int partialSegmentAtFrame[kChunk];
        for (int k = 0; k < n; ++k) {
            const float seconds = float(double(t + k) / sr);
            float envelopeFraction = 0.f;
            float fraction = 0.f;
            locateCurve(pianodata::kEnvelopeTimes, PianoModel::envelopePoints(),
                        seconds, envelopeCurveSegment, envelopeFraction);
            locateCurve(pianodata::kPartialTimes, PianoModel::partialPoints(),
                        seconds, partialCurveSegment, fraction);
            const float commonEnvelope = interpolateCurve(
                measured.envelope, envelopeCurveSegment, envelopeFraction);
            const float killGain = dying ? std::max(0.f, fade - fadeStep * k) : 1.f;
            const float damperGain = damping ? bodyDamper : 1.f;
            noteEnvelope[k] = commonEnvelope * killGain * damperGain;
            partialFraction[k] = fraction;
            partialCommonEnvelope[k] = commonEnvelope;
            partialKillGain[k] = killGain;
            partialSegmentAtFrame[k] = partialCurveSegment;
            for (int b = 0; b < PianoModel::noiseBands(); ++b) {
                const float residual = interpolateCurve(
                    measured.noise[b], partialCurveSegment, fraction);
                noiseEnvelope[k][b] = commonEnvelope * residual * masterGain
                                    * noiseTrim(b) * killGain * damperGain;
                noisePanEnvelope[k][b] = std::clamp(
                    interpolateCurve(measured.noisePan[b], partialCurveSegment, fraction),
                    -0.85f, 0.85f);
            }
            if (damping)
                bodyDamper *= bodyDamperStep;
        }

        // Partial curves are piecewise linear. Pack the current segment into
        // SoA arrays once, then interpolate all 128 harmonics eight at a time.
        float amplitudeBase[PianoModel::partials()];
        float amplitudeDelta[PianoModel::partials()];
        int envelopeFrame = 0;
        while (envelopeFrame < n) {
            const int segment = partialSegmentAtFrame[envelopeFrame];
            int segmentEnd = envelopeFrame + 1;
            while (segmentEnd < n &&
                   partialSegmentAtFrame[segmentEnd] == segment)
                ++segmentEnd;
            for (int h = 0; h < partialRenderCount; ++h) {
                const auto& curve = measured.partial[h].amplitude;
                amplitudeBase[h] = curve[segment];
                amplitudeDelta[h] = curve[segment + 1] - curve[segment];
            }
            dsp::renderPartialEnvelopeBank(
                partialRenderCount, segmentEnd - envelopeFrame,
                amplitudeBase, amplitudeDelta,
                partialFraction + envelopeFrame,
                partialCommonEnvelope + envelopeFrame,
                partialKillGain + envelopeFrame,
                masterGain, damping, partialDamperState.data(),
                partialDamperStep.data(),
                &partialEnvelope[envelopeFrame][0],
                PianoModel::partials());
            envelopeFrame = segmentEnd;
        }

        if (damping)
            bodyDamperState = bodyDamper;

        float accum[2][kChunk][dsp::kKernelWidth] = {};
        dsp::renderOscillatorBank(
            re.data(), im.data(), cr.data(), ci.data(), gl.data(), gr.data(),
            baseGain.data(), partialIndex.data(), &partialEnvelope[0][0],
            PianoModel::partials(), used, n, &accum[0][0][0], &accum[1][0][0],
            dsp::kKernelWidth);

        // The SIMD bank keeps its fast float recurrence, while this independent
        // double phase integrates the exact per-block angular increment. Periodic
        // rebasing bounds accumulated phase and unit-circle radius error without
        // adding trigonometric work to every audio block.
        phaseCorrectionSamples += n;
        if (phaseCorrectionSamples >= phaseCorrectionPeriodSamples) {
            constexpr double twoPi = 6.283185307179586476925286766559;
            for (int i = 0; i < count; ++i) {
                const double exactPhase = std::remainder(
                    oscillatorPhase[i] + oscillatorOmega[i] * double(n), twoPi);
#if defined(FMVST_ENABLE_TEST_HOOKS)
                const double actualPhase = std::atan2(
                    double(im[i]), double(re[i]));
                const double phaseError = std::fabs(std::remainder(
                    actualPhase - exactPhase, twoPi));
                maxPhaseCorrectionError = std::max(
                    maxPhaseCorrectionError, phaseError);
#endif
                oscillatorPhase[i] = exactPhase;
                re[i] = float(std::cos(exactPhase));
                im[i] = float(std::sin(exactPhase));
            }
            phaseCorrectionSamples = 0;
        } else {
            for (int i = 0; i < count; ++i) {
                // The voice lifetime is bounded, so an unwrapped double phase
                // is accurate enough between periodic modulo reductions.
                oscillatorPhase[i] += oscillatorOmega[i] * double(n);
            }
        }

        // Body modes are additive, so share the oscillator bank's lane
        // accumulators instead of zeroing and reducing a second buffer.
        dsp::renderBodyModes(
            kBody, n, bre.data(), bim.data(), bcr.data(), bci.data(),
            bodyLeft.data(), bodyRight.data(), noteEnvelope,
            &accum[0][0][0], &accum[1][0][0], dsp::kKernelWidth);

        float noiseLeft[kChunk];
        float noiseRight[kChunk];
        dsp::processNoiseBands(
            band.data(), PianoModel::noiseBands(), n,
            &noiseEnvelope[0][0], &noisePanEnvelope[0][0],
            PianoModel::noiseBands(), noiseLeft, noiseRight);

        float peak = 0.f;
        for (int k = 0; k < n; ++k) {
            float l = 0.f;
            float r = 0.f;
            for (int lane = 0; lane < dsp::kKernelWidth; ++lane) {
                l += accum[0][k][lane];
                r += accum[1][k][lane];
            }

            l += noiseLeft[k];
            r += noiseRight[k];

            const float additiveMid = 0.5f * (l + r);
            const float additiveSide = 0.5f * (l - r) * stereoWidthCorrection;
            l = additiveMid + additiveSide;
            r = additiveMid - additiveSide;

            // The kill ramp is already included in partial, noise, and body
            // envelopes above. Applying it again here would square the fade.
            if (dying)
                fade = std::max(0.f, fade - fadeStep);
            left[k] += l;
            right[k] += r;
            peak = std::max(peak, std::fabs(l) + std::fabs(r));
        }

        for (auto& eventVoice : eventVoices_) {
            if (eventVoice.active())
                eventVoice.render(left, right, n);
        }

        t += n;
        // Once measured curves and pitch glide are frozen, stop accumulating
        // the refresh clock so a long-running held note cannot overflow it.
        if (oscillatorFrequenciesFrozen)
            samplesSinceOscillatorRefresh = 0;
        else
            samplesSinceOscillatorRefresh += n;
        level = std::max(peak, level * 0.90f);
        if (dying && fade <= 0.f && !hasActiveTransientEvents()) {
            active = false;
        } else if (t > static_cast<long>(sr * 18.5) && level < 3e-5f &&
                   !hasActiveTransientEvents()) {
            active = false;
        } else if (++blocks >= 24) {
            blocks = 0;
            compact();
        }
    }

private:
    using Band = dsp::NoiseBandState;

    void triggerMeasuredEvent(size_t slot, std::uint32_t eventId,
                              int velocityValue) noexcept {
        if (slot >= eventVoices_.size())
            return;
        const std::uint32_t count =
            PianoModel::acousticEventVariantCount(eventId, note, velocityValue);
        const std::uint32_t seed = rng ^
            (0x9e3779b9u * std::uint32_t(eventId + 1));
        const std::uint32_t variant = count > 0 ? seed % count : 0;
        AcousticEventModel model;
        if (!PianoModel::acousticEvent(eventId, note, velocityValue, model, variant))
            return;
        eventVoices_[slot].trigger(
            model, std::clamp(float(velocityValue) / 100.0f, 0.05f, 1.2f), seed);
    }

    bool hasActiveTransientEvents() const noexcept {
        for (const auto& eventVoice : eventVoices_)
            if (eventVoice.active())
                return true;
        return false;
    }

    std::array<ParametricTransientVoice, 10> eventVoices_ {};
    KontaktPlaybackVoice kontaktPlayback_ {};
    bool kontaktPlaybackMode_ = false;
    bool pendingKontaktRelease_ = false;
    bool sostenutoLatched = false;
    PianoModel::Interp measured {};
    std::array<float, kOsc> re {}, im {}, cr {}, ci {};
    std::array<double, kOsc> frequencyBase {};
    std::array<double, kOsc> oscillatorPhase {}, oscillatorOmega {};
    std::array<float, kOsc> baseGain {}, gl {}, gr {}, panScale {};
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
    // Unique harmonic indices in ascending note-start order. Unison
    // oscillators share one entry; compaction refreshes the list as voices decay.
    std::array<int, PianoModel::partials()> activePartialIndices {};
    int activePartialCount = 0;
    std::array<float, kBody> bre {}, bim {}, bcr {}, bci {}, bodyLeft {}, bodyRight {};
    std::array<Band, PianoModel::noiseBands()> band {};
    double sr = 48000.0;
    double radiansPerHz = 6.283185307179586 / 48000.0;
    double f0 = 440.0;
    long t = 0;
    int count = 0, used = 0, blocks = 0;
    int samplesSinceOscillatorRefresh = 0;
    int phaseCorrectionSamples = 0;
    int phaseCorrectionPeriodSamples = kPhaseCorrectionPeriodSamples;
    int oscillatorRefreshPeriodSamples = kOscillatorRefreshPeriodSamples;
#if defined(FMVST_ENABLE_TEST_HOOKS)
    double maxPhaseCorrectionError = 0.0;
#endif
#if defined(FMVST_ENABLE_TEST_HOOKS)
    int oscillatorFrequencyUpdateCount = 0;
#endif
    int envelopeCurveSegment = 0, partialCurveSegment = 0;
    uint32_t rng = 1;
    float fade = 1.f, fadeStep = 0.f, masterGain = 0.f, softAmt = 0.f;
    bool damping = false;
    bool oscillatorFrequenciesFrozen = false;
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
        re[i] = im[i] = cr[i] = ci[i] = baseGain[i] = 0.f;
        frequencyBase[i] = oscillatorPhase[i] = oscillatorOmega[i] = 0.0;
        gl[i] = gr[i] = panScale[i] = 0.f;
        partialIndex[i] = -1;
    }

    void add(float hz, float gain, int harmonic, float split, float panMultiplier,
             float phase, float measuredStereo) {
        if (count >= kOsc || !std::isfinite(hz) || hz <= 0.f || gain <= 0.f)
            return;
        const int i = count++;
        // The final note-start frequency update fills cr/ci for the complete
        // oscillator bank. Defer these coefficients rather than calculating
        // trigonometric values here and immediately recalculating them below.
        // The unison split is static for the life of this voice. Fold it into
        // the base frequency once instead of evaluating exp2() every block.
        frequencyBase[i] = double(harmonic + 1) * f0 *
                           std::exp2(double(split) / 1200.0);
        oscillatorPhase[i] = double(phase);
        oscillatorOmega[i] = 0.0;
        re[i] = std::cos(phase);
        im[i] = std::sin(phase);
        baseGain[i] = gain;
        partialIndex[i] = harmonic;
        panScale[i] = std::clamp(panMultiplier, -1.f, 1.f);
        const float balance = std::clamp(
            measuredStereo * panScale[i], -0.8f, 0.8f);
        gl[i] = 1.f - balance;
        gr[i] = 1.f + balance;
    }

    void updateOscillatorFrequencies(float seconds) {
        // Both measured harmonic trajectories are constant beyond their last
        // sample. Once any glide has also completed, oscillator coefficients
        // no longer change; later audio blocks can reuse the cached bank.
        if (oscillatorFrequenciesFrozen)
            return;
#if defined(FMVST_ENABLE_TEST_HOOKS)
        ++oscillatorFrequencyUpdateCount;
#endif
        const double glideRatio = std::clamp(glideCurrent, 0.25, 4.0);
        // The unique, ordered harmonic list is built at note start and refreshed
        // after compaction. Avoid scanning duplicate unison oscillator indices
        // or clearing a full partial-sized scratch mask on every update.
        float measuredRatio[PianoModel::partials()];
        float measuredStereo[PianoModel::partials()];
        PianoModel::partialRatioAndStereoBank(
            measured, seconds, activePartialIndices.data(), activePartialCount,
            measuredRatio, measuredStereo, &partialCurveSegment);
        for (int i = 0; i < count; ++i) {
            const int harmonic = partialIndex[i];
            if (harmonic < 0 || harmonic >= PianoModel::partials())
                continue;
            const double hz = frequencyBase[i] * measuredRatio[harmonic] * glideRatio;
            const double om = hz * radiansPerHz;
            oscillatorOmega[i] = om;
            cr[i] = float(std::cos(om));
            ci[i] = float(std::sin(om));
            // A measured partial can move across the audible boundary during
            // its time-varying trajectory. Keep integrating its true phase but
            // mute it outside the renderer's supported band instead of letting
            // a high-inharmonicity trajectory fold back as an alias.
            const double maximumAudibleHz = std::min(19000.0, sr * 0.46);
            if (!std::isfinite(hz) || hz <= 0.0 || hz >= maximumAudibleHz) {
                gl[i] = 0.f;
                gr[i] = 0.f;
                continue;
            }
            const float pan = std::clamp(
                measuredStereo[harmonic] * panScale[i], -0.8f, 0.8f);
            gl[i] = 1.f - pan;
            gr[i] = 1.f + pan;
        }
        const float lastCurveTime = pianodata::kPartialTimes[
            PianoModel::partialPoints() - 1];
        const bool glideComplete = glideTime <= 0.0 || glideAge >= glideTime;
        if (seconds >= lastCurveTime && glideComplete)
            oscillatorFrequenciesFrozen = true;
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

    void prepareDamperSteps(const float* partialRatios) {
        const float openT60 = std::clamp(
            PianoModel::sympatheticT60(note), 0.80f, 7.f);
        bodyDamperClosedStep = float(std::exp(-6.90775527898 / (0.80 * sr)));
        bodyDamperOpenStep = float(
            std::exp(-6.90775527898 / (double(openT60) * sr)));
        // The closed T60 has only three possible values. Reuse its sample-rate
        // coefficients across all 128 partials instead of evaluating exp per
        // harmonic; the low-band value is already the body closed step.
        const float closedSteps[3] = {
            bodyDamperClosedStep,
            float(std::exp(-6.90775527898 / (0.63 * sr))),
            float(std::exp(-6.90775527898 / (0.46 * sr)))
        };
        for (int h = 0; h < PianoModel::partials(); ++h) {
            const float ratio = partialRatios[h];
            const float frequency = float((h + 1) * f0 * ratio);
            const float closedT60 = damperT60(frequency);
            const int closedBand = damperT60BandIndex(frequency);
            const float partialOpenT60 = std::clamp(
                measured.partial[h].decayT20 * 3.0f, closedT60, 7.f);
            partialDamperClosedStep[h] = closedSteps[closedBand];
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

    static float damperT60(float frequency) {
        static constexpr float values[3] = {0.80f, 0.63f, 0.46f};
        return values[damperT60BandIndex(frequency)];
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
        // Multiple unison oscillators can share a harmonic; batch the curve
        // lookup for all active oscillator indices with a single segment search.
        float partialAmplitudes[kOsc];
        PianoModel::partialAmplitudeBank(
            measured, seconds, partialIndex.data(), count, partialAmplitudes);
        int write = 0;
        for (int i = 0; i < count; ++i) {
            const float amplitude =
                partialAmplitudes[i] * common * masterGain * baseGain[i];
            if (amplitude < 2e-7f)
                continue;
            if (write != i) {
                re[write] = re[i];
                im[write] = im[i];
                cr[write] = cr[i];
                ci[write] = ci[i];
                frequencyBase[write] = frequencyBase[i];
                oscillatorPhase[write] = oscillatorPhase[i];
                oscillatorOmega[write] = oscillatorOmega[i];
                baseGain[write] = baseGain[i];
                gl[write] = gl[i];
                gr[write] = gr[i];
                panScale[write] = panScale[i];
                partialIndex[write] = partialIndex[i];
            }
            ++write;
        }
        count = write;
        activePartialCount = 0;
        int previousPartial = -1;
        for (int i = 0; i < count; ++i) {
            const int harmonic = partialIndex[i];
            if (harmonic < 0 || harmonic >= PianoModel::partials() ||
                harmonic == previousPartial)
                continue;
            activePartialIndices[activePartialCount++] = harmonic;
            previousPartial = harmonic;
        }
        for (int i = count; i < used; ++i)
            clearOscillator(i);
        used = (count + 7) & ~7;
    }
};

} // namespace fmvst
