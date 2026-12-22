// sample_fx.h - Offline Whole-Sample Character FX Renderer (Lo-Fi, Drive, 36 dB LP Filter)
// for Vellum BT Sampler.
//
// SPDX-License-Identifier: MIT
//
// Mirrors the exact real-time voice FX chain in BTSampler.cpp so exported WAVs & .xpm kits
// sound identical to what you dial in on the SAMPLE tab ("What You Hear = What You Export").
// Strictly worker-thread only (never called inside process()).

#ifndef BTS_SAMPLE_FX_H
#define BTS_SAMPLE_FX_H

#include "dsp/math.h"
#include "dsp/svf.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace bts {

struct SampleFxParams
{
    float cutoffHz = 20000.0f;
    float resoPct  = 0.0f;
    float drivePct = 0.0f;
    float lofiPct  = 0.0f;

    bool isBypassed() const
    {
        return (cutoffHz >= 19200.0f) && (resoPct <= 4.5f) && (drivePct <= 0.5f) && (lofiPct <= 1.0f);
    }
};

// Render Lo-Fi -> Analog Drive -> 36 dB LP Filter offline onto interleaved stereo int16 PCM.
// Returns true if processing was applied (false if bypassed, in which case dst is a direct copy).
inline bool renderSampleFxOffline(const int16_t* srcInterleaved, size_t numFrames, double sampleRate,
                                  const SampleFxParams& fx, std::vector<int16_t>& dstInterleaved)
{
    if (!srcInterleaved || numFrames == 0)
    {
        dstInterleaved.clear();
        return false;
    }
    if (fx.isBypassed())
    {
        dstInterleaved.assign(srcInterleaved, srcInterleaved + numFrames * 2);
        return false;
    }

    const double sr = (sampleRate > 8000.0) ? sampleRate : 44100.0;
    const float cutoffHz = std::clamp(fx.cutoffHz, 80.0f, (float)(sr * 0.45));
    const float reso01   = std::clamp(fx.resoPct / 90.0f, 0.0f, 1.0f);
    const float reso1    = reso01 * 0.96f;
    const float reso2    = reso01 * 0.65f;
    const float reso3    = reso01 * 0.30f;
    const float filterPreGain = 1.0f / (1.0f + reso01 * 0.55f);
    const bool filterActive = (cutoffHz < 19200.0f || reso01 > 0.05f);

    const float drive01   = std::clamp(fx.drivePct * 0.01f, 0.0f, 1.0f);
    const float driveAmt  = 1.0f + drive01 * 5.0f;
    const float driveNorm = 1.0f / std::max(0.01f, mpc::dsp::fastTanh(driveAmt));

    const float lofi01    = std::clamp(fx.lofiPct * 0.01f, 0.0f, 1.0f);
    const float srDiv     = 1.0f + lofi01 * lofi01 * 9.0f;
    const float bitLevels = (lofi01 > 0.01f) ? std::pow(2.0f, 12.0f - lofi01 * 6.0f) : 0.0f;

    mpc::dsp::SVF fltL1, fltL2, fltL3, fltR1, fltR2, fltR3;
    fltL1.setSampleRate(sr); fltL2.setSampleRate(sr); fltL3.setSampleRate(sr);
    fltR1.setSampleRate(sr); fltR2.setSampleRate(sr); fltR3.setSampleRate(sr);
    fltL1.set(cutoffHz, reso1); fltR1.set(cutoffHz, reso1);
    fltL2.set(cutoffHz, reso2); fltR2.set(cutoffHz, reso2);
    fltL3.set(cutoffHz, reso3); fltR3.set(cutoffHz, reso3);

    dstInterleaved.resize(numFrames * 2);
    float srPhase = 0.0f;
    float holdL = 0.0f, holdR = 0.0f;
    constexpr float kInv32768 = 1.0f / 32768.0f;

    for (size_t i = 0; i < numFrames; ++i)
    {
        float sL = (float)srcInterleaved[i * 2 + 0] * kInv32768;
        float sR = (float)srcInterleaved[i * 2 + 1] * kInv32768;

        if (lofi01 > 0.01f)
        {
            srPhase += 1.0f;
            if (srPhase >= srDiv)
            {
                srPhase -= srDiv;
                if (bitLevels > 0.0f)
                {
                    sL = std::round(sL * bitLevels) / bitLevels;
                    sR = std::round(sR * bitLevels) / bitLevels;
                }
                holdL = sL;
                holdR = sR;
            }
            sL = holdL;
            sR = holdR;
        }

        if (drive01 > 0.005f)
        {
            sL = mpc::dsp::fastTanh(sL * driveAmt) * driveNorm;
            sR = mpc::dsp::fastTanh(sR * driveAmt) * driveNorm;
        }

        if (filterActive)
        {
            sL *= filterPreGain;
            sR *= filterPreGain;
            sL = fltL1.process(sL, mpc::dsp::SVF::Mode::Lowpass);
            sL = fltL2.process(sL, mpc::dsp::SVF::Mode::Lowpass);
            sL = fltL3.process(sL, mpc::dsp::SVF::Mode::Lowpass);

            sR = fltR1.process(sR, mpc::dsp::SVF::Mode::Lowpass);
            sR = fltR2.process(sR, mpc::dsp::SVF::Mode::Lowpass);
            sR = fltR3.process(sR, mpc::dsp::SVF::Mode::Lowpass);
        }

        sL = std::clamp(sL, -1.0f, 1.0f);
        sR = std::clamp(sR, -1.0f, 1.0f);
        dstInterleaved[i * 2 + 0] = (int16_t)std::lrint(sL * 32767.0f);
        dstInterleaved[i * 2 + 1] = (int16_t)std::lrint(sR * 32767.0f);
    }
    return true;
}

} // namespace bts

#endif // BTS_SAMPLE_FX_H
