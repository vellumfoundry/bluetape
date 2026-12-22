// dsp/stem_focus.h - Real-Time "Stem-Lite" Instrument Focus & Isolation Engine
// for the Akai MPC Plugin SDK.
//
// SPDX-License-Identifier: MIT
//
// Clean-room C++17, zero external dependencies, strictly zero heap allocations in process().
//
// A 1024-point STFT (256-sample hop) combines stereo center estimation
// (Avendano, WASPAA 2003), causal harmonic/percussive medians (FitzGerald,
// DAFx 2010), and a bass crossover. Short attack envelopes distinguish
// broadband impacts from sustained vocal noise. Full bypass skips the STFT.

#ifndef MPC_DSP_STEM_FOCUS_H
#define MPC_DSP_STEM_FOCUS_H

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

namespace mpc {
namespace dsp {

enum class StemFocusMode : int
{
    Full       = 0, // Bypass (0% CPU, 0 latency)
    NoVocal    = 1, // Center suppression including upper vocal consonants
    Vocals     = 2, // Avendano center-panning + causal HPSS harmonic + vocal formant isolation (lyric clarity!)
    LeadSolo   = 2, // Back-compat alias for Vocals
    NoBass     = 3, // Harmonic bass suppression (<240 Hz) keeping percussive kick intact
    BassSolo   = 4, // Bass fundamental and lower harmonics
    BassOctave = 5, // BassSolo + signals caller to apply +12 st octave-up clarity shift
    DrumsOnly  = 6, // Causal HPSS percussive Wiener mask
    NoDrums    = 7  // Causal HPSS harmonic Wiener mask (instant drumless backing track)
};

class StemFocusProcessor
{
public:
    static constexpr int kFftSize = 1024;
    static constexpr int kHopSize = 256;
    static constexpr int kNumBins = kFftSize / 2 + 1; // 513
    static constexpr int kMedTime = 11;               // 11 frames (~64 ms causal window)
    static constexpr int kMedFreq = 11;               // 11 bins (~474 Hz vertical window)

    static bool modeWantsOctaveUp(StemFocusMode m) { return m == StemFocusMode::BassOctave; }

    void prepare(double sampleRate)
    {
        sampleRate_ = (sampleRate > 8000.0) ? sampleRate : 44100.0;
        initFftTables();

        // Analysis/synthesis sqrt-Hann window scaled for 75% overlap (4x overlap -> sum w^2 = 2.0)
        win_.resize(kFftSize);
        for (int i = 0; i < kFftSize; ++i)
        {
            const double h = 0.5 * (1.0 - std::cos(2.0 * 3.14159265358979323846 * (double)i / (double)kFftSize));
            win_[i] = (float)std::sqrt(h * 0.5);
        }

        // Precompute per-bin frequency weights.
        binHz_.resize(kNumBins);
        vocalBandW_.resize(kNumBins);
        rejectBandW_.resize(kNumBins);
        vocalPresenceW_.resize(kNumBins);
        bassBandW_.resize(kNumBins);
        bassAttackW_.resize(kNumBins);
        for (int k = 0; k < kNumBins; ++k)
        {
            const float hz = (float)((double)k * sampleRate_ / (double)kFftSize);
            binHz_[k] = hz;
            // A narrower passband for Vocals than the rejection band for NoVocal.
            const float vLo = smoothstep(145.0f, 230.0f, hz);
            const float vHi = 1.0f - smoothstep(6000.0f, 8400.0f, hz);
            vocalBandW_[k] = vLo * vHi;
            rejectBandW_[k] = vLo * (1.0f - smoothstep(11500.0f, 15500.0f, hz));
            // Consonant intelligibility presence shelf (1.8..4.5 kHz) for Vocals isolation clarity
            vocalPresenceW_[k] = smoothstep(1500.0f, 2200.0f, hz) * (1.0f - smoothstep(4000.0f, 5400.0f, hz));
            // Smooth bass fundamental band.
            const float bLo = smoothstep(25.0f, 42.0f, hz);
            const float bHi = 1.0f - smoothstep(190.0f, 280.0f, hz);
            bassBandW_[k] = bLo * bHi;
            // Gentle shelf for bass articulation.
            bassAttackW_[k] = smoothstep(210.0f, 270.0f, hz) * (1.0f - smoothstep(340.0f, 430.0f, hz));
        }

        inRingL_.assign(kFftSize, 0.0f);
        inRingR_.assign(kFftSize, 0.0f);
        outRingL_.assign(kFftSize * 2, 0.0f);
        outRingR_.assign(kFftSize * 2, 0.0f);

        reL_.assign(kFftSize, 0.0f);
        imL_.assign(kFftSize, 0.0f);
        reR_.assign(kFftSize, 0.0f);
        imR_.assign(kFftSize, 0.0f);

        magHist_.assign((size_t)kMedTime * (size_t)kNumBins, 0.0f);
        smoothMaskL_.assign(kNumBins, 1.0f);
        smoothMaskR_.assign(kNumBins, 1.0f);

        fadeSamples_ = std::max(32, (int)std::lround(sampleRate_ * 0.004));
        impactDecay_ = (float)std::exp(-kHopSize / (sampleRate_ * 0.032));
        kickDecay_ = (float)std::exp(-kHopSize / (sampleRate_ * 0.070));
        prepared_ = true;
        reset();
    }

    void reset()
    {
        if (!prepared_) return;
        std::fill(inRingL_.begin(), inRingL_.end(), 0.0f);
        std::fill(inRingR_.begin(), inRingR_.end(), 0.0f);
        std::fill(outRingL_.begin(), outRingL_.end(), 0.0f);
        std::fill(outRingR_.begin(), outRingR_.end(), 0.0f);
        std::fill(magHist_.begin(), magHist_.end(), 0.0f);
        std::fill(smoothMaskL_.begin(), smoothMaskL_.end(), 1.0f);
        std::fill(smoothMaskR_.begin(), smoothMaskR_.end(), 1.0f);
        inWritePos_ = 0;
        hopCounter_ = 0;
        outReadPos_ = 0;
        // The first frame already contains FFT size minus one hop of zero
        // padding. Start its output at the first hop for exactly one FFT of delay.
        outWritePos_ = kHopSize;
        impact_ = kick_ = 0.0f;
        histHead_ = 0;
        fadeCounter_ = 0;
        wasActive_ = false;
    }

    void setParams(StemFocusMode mode, float amount01)
    {
        mode_ = mode;
        amount_ = clampF(amount01, 0.0f, 1.0f);
    }

    StemFocusMode mode() const { return mode_; }
    float amount() const { return amount_; }

    bool isBypassed() const
    {
        return !prepared_ || mode_ == StemFocusMode::Full || amount_ <= 0.001f;
    }

    // Exact processing latency in output samples (0 when bypassed!)
    int latencySamples() const
    {
        return isBypassed() ? 0 : kFftSize;
    }

    // Real-time stereo block processor (in-place safe, 0 heap allocations!)
    void process(const float* inL, const float* inR, float* outL, float* outR, int numFrames)
    {
        if (numFrames <= 0) return;
        if (isBypassed())
        {
            if (wasActive_)
            {
                reset();
                fadeCounter_ = fadeSamples_;
            }
            if (outL != inL) std::memcpy(outL, inL, (size_t)numFrames * sizeof(float));
            if (outR != inR) std::memcpy(outR, inR, (size_t)numFrames * sizeof(float));
            if (fadeCounter_ > 0)
            {
                for (int i = 0; i < numFrames && fadeCounter_ > 0; ++i)
                {
                    const float t = 1.0f - (float)fadeCounter_ / (float)fadeSamples_;
                    const float g = 0.5f - 0.5f * std::cos(t * 3.14159265f);
                    outL[i] *= g;
                    outR[i] *= g;
                    --fadeCounter_;
                }
            }
            return;
        }

        if (!wasActive_)
        {
            reset();
            wasActive_ = true;
            fadeCounter_ = fadeSamples_;
        }

        constexpr int kInMask = kFftSize - 1;
        constexpr int kOutMask = kFftSize * 2 - 1;

        for (int i = 0; i < numFrames; ++i)
        {
            const float dryL = inL[i];
            const float dryR = inR[i];

            inRingL_[inWritePos_] = dryL;
            inRingR_[inWritePos_] = dryR;
            inWritePos_ = (inWritePos_ + 1) & kInMask;

            if (++hopCounter_ >= kHopSize)
            {
                hopCounter_ = 0;
                processStftFrame();
            }

            float wetL = outRingL_[outReadPos_];
            float wetR = outRingR_[outReadPos_];
            outRingL_[outReadPos_] = 0.0f;
            outRingR_[outReadPos_] = 0.0f;
            outReadPos_ = (outReadPos_ + 1) & kOutMask;

            if (fadeCounter_ > 0)
            {
                const float t = 1.0f - (float)fadeCounter_ / (float)fadeSamples_;
                const float g = 0.5f - 0.5f * std::cos(t * 3.14159265f);
                wetL = dryL * (1.0f - g) + wetL * g;
                wetR = dryR * (1.0f - g) + wetR * g;
                --fadeCounter_;
            }

            // Removal can expose peaks that previously cancelled in the mix.
            // Round only the top 5% and keep L/R linked before 16-bit export.
            const float peak = std::max(std::fabs(wetL), std::fabs(wetR));
            if (peak > 0.95f)
            {
                const float excess = peak - 0.95f;
                const float gain = (0.95f + excess / (1.0f + 20.0f * excess)) / peak;
                wetL *= gain;
                wetR *= gain;
            }
            outL[i] = wetL;
            outR[i] = wetR;
        }
    }

    // Offline helper (worker thread only) for exporting Stem-Focused Practice Backing WAVs
    static bool renderOffline(const int16_t* inInterleaved, size_t numFrames, double sampleRate,
                              StemFocusMode mode, float amount01, std::vector<int16_t>& outInterleaved)
    {
        if (!inInterleaved || numFrames == 0) return false;
        if (mode == StemFocusMode::Full || amount01 <= 0.001f)
        {
            outInterleaved.assign(inInterleaved, inInterleaved + numFrames * 2);
            return true;
        }

        StemFocusProcessor proc;
        proc.prepare(sampleRate);
        proc.setParams(mode, amount01);
        const int lat = proc.latencySamples();
        const size_t total = numFrames + (size_t)lat;
        outInterleaved.assign(numFrames * 2, 0);

        std::vector<float> inL(512), inR(512), outL(512), outR(512);
        constexpr float kInv = 1.0f / 32768.0f;
        size_t pos = 0, written = 0;
        while (pos < total)
        {
            const int n = (int)std::min<size_t>(512, total - pos);
            for (int i = 0; i < n; ++i)
            {
                const size_t src = pos + (size_t)i;
                if (src < numFrames)
                {
                    inL[i] = (float)inInterleaved[src * 2] * kInv;
                    inR[i] = (float)inInterleaved[src * 2 + 1] * kInv;
                }
                else
                {
                    inL[i] = 0.0f;
                    inR[i] = 0.0f;
                }
            }
            proc.process(inL.data(), inR.data(), outL.data(), outR.data(), n);
            for (int i = 0; i < n; ++i)
            {
                const size_t idx = pos + (size_t)i;
                if (idx >= (size_t)lat && written < numFrames)
                {
                    outInterleaved[written * 2]     = (int16_t)std::lrint(clampF(outL[i], -1.0f, 1.0f) * 32767.0f);
                    outInterleaved[written * 2 + 1] = (int16_t)std::lrint(clampF(outR[i], -1.0f, 1.0f) * 32767.0f);
                    ++written;
                }
            }
            pos += (size_t)n;
        }
        return true;
    }

private:
    static inline float clampF(float v, float lo, float hi)
    {
        return v < lo ? lo : (v > hi ? hi : v);
    }

    static inline float smoothstep(float e0, float e1, float x)
    {
        const float t = clampF((x - e0) / (e1 - e0), 0.0f, 1.0f);
        return t * t * (3.0f - 2.0f * t);
    }

    // Fast median of 11 floats on stack (zero alloc, cache-friendly insertion sort)
    static inline float median11(float a[11])
    {
        for (int i = 1; i < 11; ++i)
        {
            const float key = a[i];
            int j = i - 1;
            while (j >= 0 && a[j] > key)
            {
                a[j + 1] = a[j];
                --j;
            }
            a[j + 1] = key;
        }
        return a[5];
    }

    void initFftTables()
    {
        bitRev_.resize(kFftSize);
        int bits = 0;
        while ((1 << bits) < kFftSize) ++bits;
        for (int i = 0; i < kFftSize; ++i)
        {
            int r = 0;
            for (int b = 0; b < bits; ++b)
                if (i & (1 << b)) r |= (1 << (bits - 1 - b));
            bitRev_[i] = r;
        }
        twCos_.resize(kFftSize / 2);
        twSin_.resize(kFftSize / 2);
        for (int i = 0; i < kFftSize / 2; ++i)
        {
            const double ang = -2.0 * 3.14159265358979323846 * (double)i / (double)kFftSize;
            twCos_[i] = (float)std::cos(ang);
            twSin_[i] = (float)std::sin(ang);
        }
    }

    void runFft(float* re, float* im, bool inverse)
    {
        for (int i = 0; i < kFftSize; ++i)
        {
            const int j = bitRev_[i];
            if (i < j)
            {
                std::swap(re[i], re[j]);
                std::swap(im[i], im[j]);
            }
        }
        const float sign = inverse ? -1.0f : 1.0f;
        for (int len = 2; len <= kFftSize; len <<= 1)
        {
            const int half = len >> 1;
            const int step = kFftSize / len;
            for (int i = 0; i < kFftSize; i += len)
            {
                int tw = 0;
                for (int j = 0; j < half; ++j)
                {
                    const float wRe = twCos_[tw];
                    const float wIm = twSin_[tw] * sign;
                    tw += step;
                    const float tRe = wRe * re[i + j + half] - wIm * im[i + j + half];
                    const float tIm = wRe * im[i + j + half] + wIm * re[i + j + half];
                    re[i + j + half] = re[i + j] - tRe;
                    im[i + j + half] = im[i + j] - tIm;
                    re[i + j] += tRe;
                    im[i + j] += tIm;
                }
            }
        }
        if (inverse)
        {
            const float invN = 1.0f / (float)kFftSize;
            for (int i = 0; i < kFftSize; ++i)
            {
                re[i] *= invN;
                im[i] *= invN;
            }
        }
    }

    // HPSS treats sustained hiss and the start of every syllable as percussion.
    // Compare three broad bands over two hops. An impact normally rises across
    // bands together; give a treble-only onset less weight and a short tail.
    void updateImpacts(const float* current)
    {
        const int prev = (histHead_ + kMedTime - 2) % kMedTime;
        const float* earlier = magHist_.data() + prev * kNumBins;
        float now[3] = {}, before[3] = {};
        constexpr float limits[] = {300.0f, 1800.0f, 14000.0f};
        int bin = 1;
        for (int band = 0; band < 3; ++band)
            for (; bin < kNumBins && binHz_[bin] < limits[band]; ++bin)
            {
                now[band] += current[bin];
                before[band] += earlier[bin];
            }
        // Window leakage alone can double the magnitude of a nearly empty
        // band. Use a floor relative to the whole frame so quiet hits still count.
        const float floor = 0.003f * (now[0] + now[1] + now[2]) + 1e-6f;
        auto rise = [&](int b) {
            return smoothstep(0.16f, 0.58f, (now[b] - before[b]) / (now[b] + floor));
        };
        const float low = rise(0), body = rise(1), high = rise(2);
        const float hit = std::max(std::min(low, body), high * (0.32f + 0.68f * std::max(low, body)));
        impact_ = std::max(hit, impact_ * impactDecay_);
        kick_ = std::max(low * (0.5f + 0.5f * std::max(body, high)), kick_ * kickDecay_);
    }

    void processStftFrame()
    {
        constexpr int kInMask = kFftSize - 1;
        // 1. Copy windowed stereo frame from circular input ring
        for (int i = 0; i < kFftSize; ++i)
        {
            const int idx = (inWritePos_ + i) & kInMask;
            const float w = win_[i];
            reL_[i] = inRingL_[idx] * w;
            imL_[i] = 0.0f;
            reR_[i] = inRingR_[idx] * w;
            imR_[i] = 0.0f;
        }

        // 2. Forward FFT (L & R)
        runFft(reL_.data(), imL_.data(), false);
        runFft(reR_.data(), imR_.data(), false);

        // 3. Store the stereo magnitude history. Full already bypassed processStftFrame.
        float* curHistRow = &magHist_[(size_t)histHead_ * (size_t)kNumBins];
        for (int k = 0; k < kNumBins; ++k)
        {
            const float mL = std::sqrt(reL_[k] * reL_[k] + imL_[k] * imL_[k]);
            const float mR = std::sqrt(reR_[k] * reR_[k] + imR_[k] * imR_[k]);
            curHistRow[k] = 0.5f * (mL + mR);
        }
        if (mode_ == StemFocusMode::NoVocal || mode_ == StemFocusMode::DrumsOnly)
            updateImpacts(curHistRow);
        else
            impact_ = kick_ = 0.0f;

        // 4. Compute per-bin Mid/Side soft target masks (Avendano M/S panning + power-3 HPSS + Bass crossover)
        // The squared dry fraction controls blend, not guaranteed stem isolation.
        const float amt = amount_;
        const float oneMinusAmt = 1.0f - amt;
        const float effAmt = 1.0f - oneMinusAmt * oneMinusAmt;
        const float alpha = (mode_ == StemFocusMode::DrumsOnly) ? 0.30f : 0.52f;

        for (int k = 0; k < kNumBins; ++k)
        {
            const float lr = reL_[k], li = imL_[k];
            const float rr = reR_[k], ri = imR_[k];

            // Complex Mid / Side decomposition (exact cancellation of center vocals in Side, stereo sides in Mid)
            const float mr = 0.5f * (lr + rr), mi = 0.5f * (li + ri);
            const float sr = 0.5f * (lr - rr), si = 0.5f * (li - ri);
            const float pMid = mr * mr + mi * mi;
            const float pSide = sr * sr + si * si;
            const float centerRatio = pMid / (pMid + pSide + 1e-12f);

            // Causal 11-frame horizontal median (harmonic) & 11-bin vertical median (percussive)
            float tBuf[kMedTime];
            for (int t = 0; t < kMedTime; ++t)
                tBuf[t] = magHist_[(size_t)t * (size_t)kNumBins + (size_t)k];
            const float H = median11(tBuf);

            float fBuf[kMedFreq];
            for (int d = -5; d <= 5; ++d)
            {
                int b = k + d;
                if (b < 0) b = 0;
                else if (b >= kNumBins) b = kNumBins - 1;
                fBuf[d + 5] = curHistRow[b];
            }
            const float P = median11(fBuf);

            // Power-3 Wiener masks for crisp harmonic vs. percussive separation
            const float h3 = H * H * H;
            const float p3 = P * P * P;
            const float denom3 = h3 + p3 + 1e-18f;
            const float mHarm = h3 / denom3;

            float targetMid = 1.0f;
            float targetSide = 1.0f;

            if (mode_ == StemFocusMode::NoVocal)
            {
                // Consonants are often broadband, centered and non-harmonic.
                // Let a short snare attack through but do not boost stereo hiss.
                const float center = smoothstep(0.48f, 0.78f, centerRatio);
                const float protect = 0.65f * impact_ * (1.0f - mHarm);
                const float cancel = effAmt * rejectBandW_[k] * center * (1.0f - protect);
                targetMid = 1.0f - 0.985f * cancel;
                targetSide = 1.0f - 0.20f * cancel;
            }
            else if (mode_ == StemFocusMode::Vocals)
            {
                // Favor center-panned harmonic vocals in Mid while suppressing
                // stereo Side instruments, sub-bass/kick, hi-hat air, and center snare transients.
                const float vBand = vocalBandW_[k];
                const float centerDom = smoothstep(0.54f, 0.88f, centerRatio);
                const float harmWeight = 0.08f + 0.92f * mHarm;
                const float presenceLift = 1.0f + 0.35f * effAmt * vocalPresenceW_[k];
                const float keepMid = clampF((0.015f + 0.985f * vBand * centerDom * harmWeight) * presenceLift,
                                             0.015f, 1.38f);
                const float keepSide = 0.02f + 0.08f * vBand * mHarm;
                targetMid = 1.0f - effAmt * (1.0f - keepMid);
                targetSide = 1.0f - effAmt * (1.0f - keepSide);
            }
            else if (mode_ == StemFocusMode::DrumsOnly)
            {
                const float pBoost = (1.15f * P);
                const float p3b = pBoost * pBoost * pBoost;
                const float mPercSharp = p3b / (h3 + p3b + 1e-18f);
                // Keep the low drum body longer than the upper-band attack.
                // Reduce sustained leakage more in Mid than on the stereo sides.
                const float bass = bassBandW_[k];
                const float drum = mPercSharp * (0.12f + 0.88f * impact_);
                const float keep = 0.015f + 0.985f * std::max(drum, bass * kick_);
                targetMid = 1.0f - effAmt * (1.0f - keep);
                targetSide = targetMid + effAmt * 0.18f * mPercSharp * (1.0f - impact_) * (1.0f - bass);
            }
            else if (mode_ == StemFocusMode::NoDrums)
            {
                const float hBoost = (1.10f * H);
                const float h3b = hBoost * hBoost * hBoost;
                const float mHarmSharp = h3b / (h3b + p3 + 1e-18f);
                const float keep = 0.015f + 0.985f * mHarmSharp;
                targetMid = 1.0f - effAmt * (1.0f - keep);
                targetSide = targetMid;
            }
            else if (mode_ == StemFocusMode::NoBass)
            {
                // Carve out harmonic bass (<240 Hz) while letting percussive kick transients punch through
                const float bassHarm = bassBandW_[k] * (0.15f + 0.85f * mHarm);
                targetMid = 1.0f - effAmt * (0.985f * bassHarm);
                targetSide = targetMid;
            }
            else // BassSolo or BassOctave
            {
                // Keep bass fundamental and lower harmonics;
                // strongly suppress upper instruments and stereo sides above the bass band.
                const float bassKeep = bassBandW_[k] * (0.30f + 0.70f * mHarm)
                                     + 0.22f * bassAttackW_[k] * mHarm;
                const float keepMid = clampF(0.015f + 0.985f * bassKeep, 0.015f, 1.15f);
                const float keepSide = clampF(0.015f + 0.985f * bassBandW_[k] * (0.25f + 0.75f * mHarm),
                                              0.015f, 1.05f);
                targetMid = 1.0f - effAmt * (1.0f - keepMid);
                targetSide = 1.0f - effAmt * (1.0f - keepSide);
            }

            const float mMid  = smoothMaskL_[k] * alpha + targetMid  * (1.0f - alpha);
            const float mSide = smoothMaskR_[k] * alpha + targetSide * (1.0f - alpha);
            smoothMaskL_[k] = mMid;
            smoothMaskR_[k] = mSide;

            const float outMr = mr * mMid,  outMi = mi * mMid;
            const float outSr = sr * mSide, outSi = si * mSide;

            reL_[k] = outMr + outSr;
            imL_[k] = outMi + outSi;
            reR_[k] = outMr - outSr;
            imR_[k] = outMi - outSi;

            // Mirror Hermitian symmetry for inverse real FFT
            if (k > 0 && k < kFftSize / 2)
            {
                const int mk = kFftSize - k;
                reL_[mk] =  reL_[k];
                imL_[mk] = -imL_[k];
                reR_[mk] =  reR_[k];
                imR_[mk] = -imR_[k];
            }
        }

        histHead_ = (histHead_ + 1) % kMedTime;

        // 5. Inverse FFT + Overlap-Add into output ring
        runFft(reL_.data(), imL_.data(), true);
        runFft(reR_.data(), imR_.data(), true);

        constexpr int kOutMask = kFftSize * 2 - 1;
        for (int i = 0; i < kFftSize; ++i)
        {
            const int idx = (outWritePos_ + i) & kOutMask;
            const float w = win_[i];
            outRingL_[idx] += reL_[i] * w;
            outRingR_[idx] += reR_[i] * w;
        }
        outWritePos_ = (outWritePos_ + kHopSize) & kOutMask;
    }

    double sampleRate_ = 44100.0;
    StemFocusMode mode_ = StemFocusMode::Full;
    float amount_ = 0.75f;

    std::vector<int>   bitRev_;
    std::vector<float> twCos_, twSin_;
    std::vector<float> win_;
    std::vector<float> binHz_, vocalBandW_, rejectBandW_, vocalPresenceW_, bassBandW_, bassAttackW_;

    std::vector<float> inRingL_, inRingR_;
    std::vector<float> outRingL_, outRingR_;
    std::vector<float> reL_, imL_, reR_, imR_;
    std::vector<float> magHist_;
    std::vector<float> smoothMaskL_, smoothMaskR_;

    int  inWritePos_ = 0;
    int  hopCounter_ = 0;
    int  outReadPos_ = 0;
    int  outWritePos_ = kHopSize;
    float impact_ = 0.0f, kick_ = 0.0f;
    float impactDecay_ = 0.0f, kickDecay_ = 0.0f;
    int  histHead_ = 0;
    int  fadeSamples_ = 176;
    int  fadeCounter_ = 0;
    bool wasActive_ = false;
    bool prepared_ = false;
};

} // namespace dsp
} // namespace mpc

#endif // MPC_DSP_STEM_FOCUS_H
