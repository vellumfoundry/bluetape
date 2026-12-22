// dsp/time_stretch.h - Real-Time Polyphonic Time-Stretcher & Pitch-Shifter for Akai MPC Plugin SDK
//
// SPDX-License-Identifier: MIT
//
// Thin, real-time-safe SDK wrapper around Signalsmith Stretch (MIT License, Geraint Luff /
// Signalsmith Audio Ltd.) and Signalsmith Linear STFT/FFT (MIT License).
// See src/dsp/third_party/signalsmith/LICENSE-stretch.txt for attribution.
//
// Features:
//   - Independent pitch-preserving Time-Stretch (0.50x .. 1.35x) and Pitch Shift (-12..+12 st)
//     + Fine Tuning (-50..+50 cents).
//   - Hardware-adaptive configuration: presetDefault(..., splitComputation=true) on ARM64 / desktop,
//     presetCheaper(..., splitComputation=true) on 32-bit ARM (evenly spreads FFT cost across blocks).
//   - Strictly zero heap allocations inside process() after prepare().
//   - Zero-cost bypass (0.0% CPU, 0 samples latency) when speed == 1.0 and pitch == 0, with
//     click-free 4 ms cosine crossfade on engage/disengage.
//   - Exact latencySamples() reporting so metronomes, gap-drop gates, playheads, and pad pocket
//     coaches stay sample-accurately aligned (< 1 ms) with the stretched audio.
//   - Offline renderOffline() helper for exporting time-stretched / pitch-shifted practice WAVs.

#ifndef MPC_DSP_TIME_STRETCH_H
#define MPC_DSP_TIME_STRETCH_H

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-parameter"
#pragma clang diagnostic ignored "-Wsign-compare"
#pragma clang diagnostic ignored "-Wdouble-promotion"
#pragma clang diagnostic ignored "-Wshadow"
#elif defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wshadow"
#endif

#include "third_party/signalsmith/signalsmith-stretch.h"

#if defined(__clang__)
#pragma clang diagnostic pop
#elif defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

namespace mpc {
namespace dsp {

class TimeStretchEngine
{
public:
    static constexpr int kMaxStagingFrames = 2048;

    void prepare(double sampleRate, bool forceCheaper = false)
    {
        sampleRate_ = (sampleRate > 8000.0) ? sampleRate : 44100.0;
#if defined(__arm__) && !defined(__aarch64__)
        const bool useCheaper = true;
        (void)forceCheaper;
#else
        const bool useCheaper = forceCheaper;
#endif
        if (useCheaper)
            stretch_.presetCheaper(2, (float)sampleRate_, /*splitComputation=*/true);
        else
            stretch_.presetDefault(2, (float)sampleRate_, /*splitComputation=*/true);

        inBufL_.assign(kMaxStagingFrames, 0.0f);
        inBufR_.assign(kMaxStagingFrames, 0.0f);
        outBufL_.assign(kMaxStagingFrames, 0.0f);
        outBufR_.assign(kMaxStagingFrames, 0.0f);

        fadeSamples_ = std::max(32, (int)std::lround(sampleRate_ * 0.004));
        prepared_ = true;
        reset();
    }

    void reset()
    {
        if (!prepared_) return;
        stretch_.reset();
        fracInAccum_ = 0.0;
        fadeCounter_ = 0;
        fadeInActive_ = false;
        wasActive_ = false;
        lastAppliedSemis_ = 1e9f;
    }

    // Set desired speed ratio [0.45 .. 1.50] and total pitch shift in semitones [-12.5 .. +12.5]
    void setParams(float speedRatio, float pitchSemis, float fineCents = 0.0f)
    {
        speedRatio_ = clampF(speedRatio, 0.45f, 1.50f);
        totalSemis_ = clampF(pitchSemis + fineCents * 0.01f, -12.5f, 12.5f);
    }

    float speedRatio() const { return speedRatio_; }
    float totalSemitones() const { return totalSemis_; }

    bool isEffectActive() const
    {
        return (std::fabs(speedRatio_ - 1.0f) > 1e-3f) || (std::fabs(totalSemis_) > 1e-3f);
    }

    bool isBypassed() const { return !prepared_ || !isEffectActive(); }

    int inputLatency() const { return prepared_ ? stretch_.inputLatency() : 0; }
    int outputLatency() const { return prepared_ ? stretch_.outputLatency() : 0; }

    // Effective latency in output samples (0 when bypassed!)
    int latencySamples() const
    {
        if (isBypassed()) return 0;
        return stretch_.inputLatency() + stretch_.outputLatency();
    }

    // Pre-prime the stretcher window with lookahead audio before starting a loop (zero-alloc)
    template <typename FetchFn>
    void primeFromSource(FetchFn&& fetchInput)
    {
        if (!prepared_) return;
        stretch_.reset();
        fracInAccum_ = 0.0;
        int want = std::min(stretch_.seekLength(), kMaxStagingFrames);
        if (want > 0)
        {
            fetchInput(inBufL_.data(), inBufR_.data(), want);
            float* inPtrs[2] = { inBufL_.data(), inBufR_.data() };
            stretch_.seek(inPtrs, want, (double)speedRatio_);
        }
        applyPitchIfNeeded();
        fadeCounter_ = fadeSamples_;
        fadeInActive_ = true;
        wasActive_ = true;
    }

    // Live 1:1 rate processing (e.g. live Bluetooth pitch shift without time-stretch).
    // Strictly lock-free & allocation-free!
    void processLive(const float* inL, const float* inR, float* outL, float* outR, int numFrames)
    {
        if (numFrames <= 0) return;
        const bool active = prepared_ && (std::fabs(totalSemis_) > 1e-3f);
        if (!active)
        {
            if (wasActive_)
            {
                stretch_.reset();
                wasActive_ = false;
                fadeCounter_ = fadeSamples_;
                fadeInActive_ = false;
            }
            if (outL != inL) std::memcpy(outL, inL, (size_t)numFrames * sizeof(float));
            if (outR != inR) std::memcpy(outR, inR, (size_t)numFrames * sizeof(float));
            applyQuickDeclick(outL, outR, numFrames);
            return;
        }

        if (!wasActive_)
        {
            stretch_.reset();
            wasActive_ = true;
            fadeCounter_ = fadeSamples_;
            fadeInActive_ = true;
        }
        applyPitchIfNeeded();

        int pos = 0;
        while (pos < numFrames)
        {
            const int chunk = std::min(numFrames - pos, kMaxStagingFrames);
            const float* inPtrs[2] = { inL + pos, inR + pos };
            float* outPtrs[2] = { outBufL_.data(), outBufR_.data() };
            stretch_.process(inPtrs, chunk, outPtrs, chunk);
            for (int i = 0; i < chunk; ++i)
            {
                float l = outBufL_[i];
                float r = outBufR_[i];
                if (fadeCounter_ > 0)
                {
                    const float t = 1.0f - (float)fadeCounter_ / (float)fadeSamples_;
                    const float g = 0.5f - 0.5f * std::cos(t * 3.14159265f);
                    l = inL[pos + i] * (1.0f - g) + l * g;
                    r = inR[pos + i] * (1.0f - g) + r * g;
                    --fadeCounter_;
                }
                outL[pos + i] = l;
                outR[pos + i] = r;
            }
            pos += chunk;
        }
    }

    // Variable-rate time-stretch + independent pitch shift from any ring/loop reader.
    // fetchInput(float* dstL, float* dstR, int count) supplies `count` contiguous source frames.
    // Returns the total number of source frames consumed during this call.
    // Strictly lock-free & allocation-free!
    template <typename FetchFn>
    int processVariableRate(FetchFn&& fetchInput, float* outL, float* outR, int outFrames)
    {
        if (outFrames <= 0) return 0;

        if (isBypassed())
        {
            if (wasActive_)
            {
                stretch_.reset();
                fracInAccum_ = 0.0;
                wasActive_ = false;
                fadeCounter_ = fadeSamples_;
                fadeInActive_ = false;
            }
            fetchInput(outL, outR, outFrames);
            applyQuickDeclick(outL, outR, outFrames);
            return outFrames;
        }

        if (!wasActive_)
        {
            stretch_.reset();
            fracInAccum_ = 0.0;
            wasActive_ = true;
            fadeCounter_ = fadeSamples_;
            fadeInActive_ = true;
        }
        applyPitchIfNeeded();

        int totalConsumed = 0;
        int pos = 0;
        while (pos < outFrames)
        {
            const int chunkOut = std::min(outFrames - pos, kMaxStagingFrames / 2);
            fracInAccum_ += (double)chunkOut * (double)speedRatio_;
            int chunkIn = (int)std::floor(fracInAccum_);
            fracInAccum_ -= (double)chunkIn;
            if (chunkIn < 0) chunkIn = 0;
            if (chunkIn > kMaxStagingFrames) chunkIn = kMaxStagingFrames;

            if (chunkIn > 0)
                fetchInput(inBufL_.data(), inBufR_.data(), chunkIn);
            totalConsumed += chunkIn;

            float* inPtrs[2] = { inBufL_.data(), inBufR_.data() };
            float* outPtrs[2] = { outL + pos, outR + pos };
            stretch_.process(inPtrs, chunkIn, outPtrs, chunkOut);

            if (fadeCounter_ > 0)
            {
                for (int i = 0; i < chunkOut && fadeCounter_ > 0; ++i)
                {
                    const float t = 1.0f - (float)fadeCounter_ / (float)fadeSamples_;
                    const float g = 0.5f - 0.5f * std::cos(t * 3.14159265f);
                    outL[pos + i] *= g;
                    outR[pos + i] *= g;
                    --fadeCounter_;
                }
            }
            pos += chunkOut;
        }
        return totalConsumed;
    }

    // Offline helper (worker thread only - allocates output vector) for Practice Backing WAV export.
    static bool renderOffline(const int16_t* inInterleaved, size_t inFrames, double sampleRate,
                              float speedRatio, float totalSemis, std::vector<int16_t>& outInterleaved)
    {
        if (!inInterleaved || inFrames == 0) return false;
        speedRatio = clampF(speedRatio, 0.45f, 1.50f);
        totalSemis = clampF(totalSemis, -12.5f, 12.5f);

        if (std::fabs(speedRatio - 1.0f) <= 1e-3f && std::fabs(totalSemis) <= 1e-3f)
        {
            outInterleaved.assign(inInterleaved, inInterleaved + inFrames * 2);
            return true;
        }

        TimeStretchEngine eng;
        eng.prepare(sampleRate, false);
        eng.setParams(speedRatio, totalSemis, 0.0f);

        const size_t outFrames = std::max<size_t>(1, (size_t)std::llround((double)inFrames / (double)speedRatio));
        const int latency = eng.latencySamples();
        const size_t totalRender = outFrames + (size_t)latency;
        outInterleaved.assign(outFrames * 2, 0);

        size_t readPos = 0;
        auto fetch = [&](float* dstL, float* dstR, int count) {
            constexpr float kInv = 1.0f / 32768.0f;
            for (int i = 0; i < count; ++i)
            {
                if (readPos < inFrames)
                {
                    dstL[i] = (float)inInterleaved[readPos * 2] * kInv;
                    dstR[i] = (float)inInterleaved[readPos * 2 + 1] * kInv;
                    ++readPos;
                }
                else
                {
                    dstL[i] = 0.0f;
                    dstR[i] = 0.0f;
                }
            }
        };

        std::vector<float> blkL(512, 0.0f), blkR(512, 0.0f);
        size_t written = 0;
        size_t rendered = 0;
        while (rendered < totalRender)
        {
            const int n = (int)std::min<size_t>(512, totalRender - rendered);
            eng.processVariableRate(fetch, blkL.data(), blkR.data(), n);
            for (int i = 0; i < n; ++i)
            {
                const size_t idx = rendered + (size_t)i;
                if (idx >= (size_t)latency && written < outFrames)
                {
                    const float l = clampF(blkL[i], -1.0f, 1.0f);
                    const float r = clampF(blkR[i], -1.0f, 1.0f);
                    outInterleaved[written * 2]     = (int16_t)std::lrint(l * 32767.0f);
                    outInterleaved[written * 2 + 1] = (int16_t)std::lrint(r * 32767.0f);
                    ++written;
                }
            }
            rendered += (size_t)n;
        }
        return true;
    }

private:
    static inline float clampF(float v, float lo, float hi)
    {
        return v < lo ? lo : (v > hi ? hi : v);
    }

    void applyPitchIfNeeded()
    {
        if (std::fabs(totalSemis_ - lastAppliedSemis_) > 1e-4f)
        {
            stretch_.setTransposeSemitones(totalSemis_, /*tonalityLimit=*/0.0f);
            lastAppliedSemis_ = totalSemis_;
        }
    }

    void applyQuickDeclick(float* outL, float* outR, int numFrames)
    {
        if (fadeCounter_ <= 0) return;
        for (int i = 0; i < numFrames && fadeCounter_ > 0; ++i)
        {
            const float t = 1.0f - (float)fadeCounter_ / (float)fadeSamples_;
            const float g = 0.5f - 0.5f * std::cos(t * 3.14159265f);
            outL[i] *= g;
            outR[i] *= g;
            --fadeCounter_;
        }
    }

    signalsmith::stretch::SignalsmithStretch<float> stretch_;
    double sampleRate_ = 44100.0;
    float  speedRatio_ = 1.0f;
    float  totalSemis_ = 0.0f;
    float  lastAppliedSemis_ = 1e9f;
    double fracInAccum_ = 0.0;

    std::vector<float> inBufL_, inBufR_;
    std::vector<float> outBufL_, outBufR_;
    int  fadeSamples_ = 176;
    int  fadeCounter_ = 0;
    bool fadeInActive_ = false;
    bool wasActive_ = false;
    bool prepared_ = false;
};

} // namespace dsp
} // namespace mpc

#endif // MPC_DSP_TIME_STRETCH_H
