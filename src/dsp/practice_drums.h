// dsp/practice_drums.h - Zero-Alloc Built-In 16-Pad Practice Drum Kit Synth
// for the Akai MPC Plugin SDK.
//
// SPDX-License-Identifier: MIT
//
// Clean-room C++17, zero external dependencies, strictly zero heap allocations in process().
// Designed so a player can drop drums on a Practice loop (STEM FOCUS = No Drums) and
// immediately finger-drum a punchy boom-bap/acoustic kit right over the track.
//
// Standard MPC Bank A Pad Map (MIDI Notes 36..51 = Pads A01..A16):
//   36 (A01) Kick (Boom-Bap)    37 (A02) Rimshot          38 (A03) Snare Main      39 (A04) Hand Clap
//   40 (A05) Snare Tight        41 (A06) Low Tom          42 (A07) Closed Hat*     43 (A08) Mid Tom
//   44 (A09) Pedal Hat*         45 (A10) High Tom         46 (A11) Open Hat        47 (A12) Shaker
//   48 (A13) Sub 808 Kick       49 (A14) Crash Cymbal     50 (A15) Cowbell         51 (A16) Ride Cymbal
//   (* Closed/Pedal Hat choke Open Hat immediately)

#ifndef MPC_DSP_PRACTICE_DRUMS_H
#define MPC_DSP_PRACTICE_DRUMS_H

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace mpc {
namespace dsp {

class PracticeDrumKit
{
public:
    static constexpr int kMaxVoices = 10;

    void prepare(double sampleRate)
    {
        sr_ = (sampleRate > 8000.0) ? sampleRate : 44100.0;
        invSr_ = 1.0 / sr_;
        reset();
    }

    void reset()
    {
        for (auto& v : voices_) v.active = false;
        rng_ = 0x9E3779B9u;
    }

    void triggerNote(int midiNote, int velocity)
    {
        if (midiNote < 36 || midiNote > 51) return;
        const int pad = midiNote - 36; // 0..15
        const float vel = std::clamp((float)velocity / 127.0f, 0.08f, 1.0f);

        // Hi-hat choke group: Closed Hat (6) and Pedal Hat (8) choke Open Hat (10)
        if (pad == 6 || pad == 8)
        {
            for (auto& v : voices_)
                if (v.active && v.pad == 10)
                    v.choking = true;
        }
        // Re-trigger same pad cleanly to prevent muddy phase stacking
        Voice* slot = nullptr;
        for (auto& v : voices_)
        {
            if (v.active && v.pad == pad)
            {
                slot = &v;
                break;
            }
        }
        if (!slot)
        {
            for (auto& v : voices_)
            {
                if (!v.active) { slot = &v; break; }
            }
        }
        if (!slot)
        {
            // Steal oldest voice
            slot = &voices_[0];
            for (auto& v : voices_)
                if (v.age > slot->age) slot = &v;
        }

        initVoice(*slot, pad, vel);
    }

    inline void nextSample(float& outL, float& outR)
    {
        float sumL = 0.0f, sumR = 0.0f;
        for (auto& v : voices_)
        {
            if (!v.active) continue;
            const float s = renderVoice(v);
            sumL += s * v.gainL;
            sumR += s * v.gainR;
        }
        outL = sumL;
        outR = sumR;
    }

    bool anyActive() const
    {
        for (const auto& v : voices_)
            if (v.active) return true;
        return false;
    }

private:
    struct Voice
    {
        bool  active = false;
        bool  choking = false;
        int   pad = 0;
        int   age = 0;
        float vel = 1.0f;
        float gainL = 0.7f;
        float gainR = 0.7f;
        float chokeEnv = 1.0f;

        // Tone oscillator state
        float phase = 0.0f;
        float phase2 = 0.0f;
        float freqStart = 120.0f;
        float freqEnd = 50.0f;
        float pitchEnv = 1.0f;
        float pitchDecay = 0.995f;
        float toneEnv = 0.0f;
        float toneDecay = 0.999f;
        float toneMix = 0.0f;

        // Noise / metallic state
        float noiseEnv = 0.0f;
        float noiseDecay = 0.999f;
        float noiseMix = 0.0f;
        float hpPrevX = 0.0f;
        float hpPrevY = 0.0f;
        float lpY = 0.0f;
        float hpAlpha = 0.85f;
        float lpAlpha = 0.5f;

        // Clap / shaker envelope shaping
        int   burstTimer = 0;
        int   burstsLeft = 0;
        float clickEnv = 0.0f;
        float clickDecay = 0.95f;
        float clickMix = 0.0f;
        bool  isMetallic = false;
        bool  isClap = false;
    };

    inline float nextNoise()
    {
        uint32_t x = rng_;
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        rng_ = x;
        return (float)(int32_t)x * (1.0f / 2147483648.0f);
    }

    inline float decayCoeff(float ms) const
    {
        const double samples = std::max(4.0, (double)ms * 0.001 * sr_);
        // Decay to -60 dB (~0.001) over `ms`
        return (float)std::exp(-6.90775527898 / samples);
    }

    void initVoice(Voice& v, int pad, float vel)
    {
        v = Voice{};
        v.active = true;
        v.pad = pad;
        v.vel = vel;
        v.chokeEnv = 1.0f;

        float pan = 0.0f; // -1..+1
        float level = 0.78f;

        switch (pad)
        {
            case 0: // A01: Punchy Boom-Bap Kick
                v.freqStart = 165.0f; v.freqEnd = 49.0f;
                v.pitchEnv = 1.0f; v.pitchDecay = decayCoeff(38.0f);
                v.toneEnv = 1.0f;  v.toneDecay = decayCoeff(260.0f); v.toneMix = 1.0f;
                v.clickEnv = 1.0f; v.clickDecay = decayCoeff(6.0f);  v.clickMix = 0.28f;
                level = 0.92f; pan = 0.0f;
                break;
            case 1: // A02: Woody Rimshot / Side-Stick
                v.freqStart = 1620.0f; v.freqEnd = 480.0f;
                v.pitchEnv = 1.0f; v.pitchDecay = decayCoeff(12.0f);
                v.toneEnv = 1.0f;  v.toneDecay = decayCoeff(48.0f); v.toneMix = 0.85f;
                v.noiseEnv = 1.0f; v.noiseDecay = decayCoeff(26.0f); v.noiseMix = 0.35f;
                v.hpAlpha = 0.75f; v.lpAlpha = 0.45f;
                level = 0.72f; pan = -0.10f;
                break;
            case 2: // A03: Main Snare (punchy body + crisp wire)
                v.freqStart = 285.0f; v.freqEnd = 178.0f;
                v.pitchEnv = 1.0f; v.pitchDecay = decayCoeff(24.0f);
                v.toneEnv = 1.0f;  v.toneDecay = decayCoeff(135.0f); v.toneMix = 0.68f;
                v.noiseEnv = 1.0f; v.noiseDecay = decayCoeff(210.0f); v.noiseMix = 0.72f;
                v.hpAlpha = 0.82f; v.lpAlpha = 0.65f;
                level = 0.85f; pan = -0.05f;
                break;
            case 3: // A04: Hand Clap (3-burst flam + tail)
                v.isClap = true;
                v.burstsLeft = 3;
                v.burstTimer = (int)(0.011 * sr_);
                v.noiseEnv = 1.0f; v.noiseDecay = decayCoeff(240.0f); v.noiseMix = 0.95f;
                v.hpAlpha = 0.84f; v.lpAlpha = 0.35f;
                level = 0.78f; pan = 0.08f;
                break;
            case 4: // A05: Tight Ghost / Secondary Snare
                v.freqStart = 340.0f; v.freqEnd = 225.0f;
                v.pitchEnv = 1.0f; v.pitchDecay = decayCoeff(16.0f);
                v.toneEnv = 1.0f;  v.toneDecay = decayCoeff(85.0f);  v.toneMix = 0.62f;
                v.noiseEnv = 1.0f; v.noiseDecay = decayCoeff(120.0f); v.noiseMix = 0.68f;
                v.hpAlpha = 0.88f; v.lpAlpha = 0.72f;
                level = 0.78f; pan = -0.12f;
                break;
            case 5: // A06: Low Floor Tom
                v.freqStart = 128.0f; v.freqEnd = 74.0f;
                v.pitchEnv = 1.0f; v.pitchDecay = decayCoeff(55.0f);
                v.toneEnv = 1.0f;  v.toneDecay = decayCoeff(340.0f); v.toneMix = 0.95f;
                v.clickEnv = 1.0f; v.clickDecay = decayCoeff(8.0f);  v.clickMix = 0.16f;
                level = 0.84f; pan = 0.28f;
                break;
            case 6: // A07: Closed Hi-Hat
                v.isMetallic = true;
                v.freqStart = 3120.0f; v.freqEnd = 4680.0f;
                v.noiseEnv = 1.0f; v.noiseDecay = decayCoeff(58.0f); v.noiseMix = 0.85f;
                v.hpAlpha = 0.94f; v.lpAlpha = 0.90f;
                level = 0.56f; pan = 0.24f;
                break;
            case 7: // A08: Mid Tom
                v.freqStart = 175.0f; v.freqEnd = 104.0f;
                v.pitchEnv = 1.0f; v.pitchDecay = decayCoeff(48.0f);
                v.toneEnv = 1.0f;  v.toneDecay = decayCoeff(290.0f); v.toneMix = 0.95f;
                v.clickEnv = 1.0f; v.clickDecay = decayCoeff(7.0f);  v.clickMix = 0.16f;
                level = 0.82f; pan = 0.06f;
                break;
            case 8: // A09: Pedal Hi-Hat
                v.isMetallic = true;
                v.freqStart = 2850.0f; v.freqEnd = 4320.0f;
                v.noiseEnv = 1.0f; v.noiseDecay = decayCoeff(95.0f); v.noiseMix = 0.78f;
                v.hpAlpha = 0.92f; v.lpAlpha = 0.85f;
                level = 0.52f; pan = 0.24f;
                break;
            case 9: // A10: High Tom
                v.freqStart = 238.0f; v.freqEnd = 148.0f;
                v.pitchEnv = 1.0f; v.pitchDecay = decayCoeff(40.0f);
                v.toneEnv = 1.0f;  v.toneDecay = decayCoeff(240.0f); v.toneMix = 0.95f;
                v.clickEnv = 1.0f; v.clickDecay = decayCoeff(6.0f);  v.clickMix = 0.15f;
                level = 0.80f; pan = -0.22f;
                break;
            case 10: // A11: Open Hi-Hat
                v.isMetallic = true;
                v.freqStart = 3180.0f; v.freqEnd = 4790.0f;
                v.noiseEnv = 1.0f; v.noiseDecay = decayCoeff(420.0f); v.noiseMix = 0.82f;
                v.hpAlpha = 0.93f; v.lpAlpha = 0.92f;
                level = 0.54f; pan = 0.26f;
                break;
            case 11: // A12: Shaker
                v.noiseEnv = 1.0f; v.noiseDecay = decayCoeff(95.0f); v.noiseMix = 0.75f;
                v.hpAlpha = 0.92f; v.lpAlpha = 0.78f;
                level = 0.45f; pan = -0.30f;
                break;
            case 12: // A13: Sub 808 Kick
                v.freqStart = 120.0f; v.freqEnd = 44.0f;
                v.pitchEnv = 1.0f; v.pitchDecay = decayCoeff(52.0f);
                v.toneEnv = 1.0f;  v.toneDecay = decayCoeff(620.0f); v.toneMix = 1.0f;
                v.clickEnv = 1.0f; v.clickDecay = decayCoeff(5.0f);  v.clickMix = 0.18f;
                level = 0.92f; pan = 0.0f;
                break;
            case 13: // A14: Crash Cymbal
                v.isMetallic = true;
                v.freqStart = 2460.0f; v.freqEnd = 3980.0f;
                v.noiseEnv = 1.0f; v.noiseDecay = decayCoeff(1250.0f); v.noiseMix = 0.82f;
                v.hpAlpha = 0.88f; v.lpAlpha = 0.95f;
                level = 0.50f; pan = -0.32f;
                break;
            case 14: // A15: Classic Cowbell (545 Hz + 815 Hz)
                v.isMetallic = true;
                v.freqStart = 545.0f; v.freqEnd = 815.0f;
                v.toneEnv = 1.0f; v.toneDecay = decayCoeff(190.0f); v.toneMix = 0.92f;
                v.hpAlpha = 0.72f; v.lpAlpha = 0.45f;
                level = 0.62f; pan = 0.16f;
                break;
            case 15: // A16: Ride Cymbal
                v.isMetallic = true;
                v.freqStart = 2940.0f; v.freqEnd = 5280.0f;
                v.toneEnv = 1.0f;  v.toneDecay = decayCoeff(380.0f); v.toneMix = 0.25f;
                v.noiseEnv = 1.0f; v.noiseDecay = decayCoeff(880.0f); v.noiseMix = 0.74f;
                v.hpAlpha = 0.91f; v.lpAlpha = 0.94f;
                level = 0.48f; pan = 0.34f;
                break;
            default:
                break;
        }

        const float p = std::clamp(pan, -1.0f, 1.0f);
        const float angle = (p * 0.5f + 0.5f) * 1.5707963f;
        v.gainL = level * vel * std::cos(angle);
        v.gainR = level * vel * std::sin(angle);
    }

    inline float renderVoice(Voice& v)
    {
        ++v.age;
        constexpr float kTwoPi = 6.28318530718f;
        float out = 0.0f;

        if (v.toneMix > 0.0f && v.toneEnv > 0.0004f)
        {
            if (v.isMetallic)
            {
                v.phase  += v.freqStart * (float)invSr_;
                v.phase2 += v.freqEnd   * (float)invSr_;
                if (v.phase  >= 1.0f) v.phase  -= 1.0f;
                if (v.phase2 >= 1.0f) v.phase2 -= 1.0f;
                const float sq = ((v.phase < 0.5f) ? 0.5f : -0.5f) + ((v.phase2 < 0.5f) ? 0.5f : -0.5f);
                out += sq * v.toneEnv * v.toneMix;
            }
            else
            {
                const float f = v.freqEnd + (v.freqStart - v.freqEnd) * v.pitchEnv;
                v.phase += f * (float)invSr_;
                if (v.phase >= 1.0f) v.phase -= 1.0f;
                const float s = std::sin(v.phase * kTwoPi);
                // Gentle warm saturation on kick/tom body
                out += std::tanh(s * 1.35f) * v.toneEnv * v.toneMix;
                v.pitchEnv *= v.pitchDecay;
            }
            v.toneEnv *= v.toneDecay;
        }

        if (v.clickMix > 0.0f && v.clickEnv > 0.0005f)
        {
            out += nextNoise() * v.clickEnv * v.clickMix;
            v.clickEnv *= v.clickDecay;
        }

        if (v.noiseMix > 0.0f && v.noiseEnv > 0.0004f)
        {
            float n = nextNoise();
            if (v.isMetallic)
            {
                v.phase  += v.freqStart * (float)invSr_;
                v.phase2 += v.freqEnd   * (float)invSr_;
                if (v.phase  >= 1.0f) v.phase  -= 1.0f;
                if (v.phase2 >= 1.0f) v.phase2 -= 1.0f;
                const float ring = ((v.phase < 0.5f) ? 1.0f : -1.0f) * ((v.phase2 < 0.5f) ? 1.0f : -1.0f);
                n = n * 0.65f + ring * 0.35f;
            }
            // Fast 1-pole high-pass + 1-pole low-pass band shaper
            const float hp = v.hpAlpha * (v.hpPrevY + n - v.hpPrevX);
            v.hpPrevX = n;
            v.hpPrevY = hp;
            v.lpY += v.lpAlpha * (hp - v.lpY);

            float env = v.noiseEnv;
            if (v.isClap && v.burstsLeft > 0)
            {
                if (--v.burstTimer <= 0)
                {
                    --v.burstsLeft;
                    v.burstTimer = (int)(0.011 * sr_);
                    v.noiseEnv = 1.0f;
                }
                else
                {
                    env *= 0.45f;
                }
            }
            out += v.lpY * env * v.noiseMix;
            v.noiseEnv *= v.noiseDecay;
        }

        if (v.choking)
        {
            v.chokeEnv -= (float)(invSr_ * 250.0); // 4 ms choke fade
            if (v.chokeEnv <= 0.0f)
            {
                v.active = false;
                return 0.0f;
            }
            out *= v.chokeEnv;
        }

        if (v.toneEnv <= 0.0004f && v.noiseEnv <= 0.0004f && v.clickEnv <= 0.0005f)
            v.active = false;

        return out;
    }

    double sr_ = 44100.0;
    double invSr_ = 1.0 / 44100.0;
    uint32_t rng_ = 0x9E3779B9u;
    std::array<Voice, kMaxVoices> voices_{};
};

} // namespace dsp
} // namespace mpc

#endif // MPC_DSP_PRACTICE_DRUMS_H
