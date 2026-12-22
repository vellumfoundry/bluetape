// dsp/practice_trainer.h - Deliberate Practice Coach, Bookmarks, Step-It-Up, Gap-Drop,
// Beat-Locked Click/Drone Synth, Pad Pocket Timing Coach & Hands-Free MIDI Remote
// for the Akai MPC Plugin SDK.
//
// SPDX-License-Identifier: MIT
//
// Clean-room C++17, zero external dependencies, 100% real-time safe (0 allocations in process()).
//
// Components:
//   - PracticeBookmarkBank: 4 section slots (A: Intro, B: Verse, C: Chorus, D: Solo) with
//     optional Beat-1 quantized switching.
//   - StepUpTrainer: Anytune-style automated tempo ramping (+2/+5/+10% every 1/2/4/8 loops up
//     to target ceiling).
//   - GapDropTrainer: Benny Greb / Victor Wooten silent-bar pocket trainer (3+1B, 2+2B, 1+1B,
//     7+1B, Random 25%) with smooth 15 ms anti-click gain gating that slams back on Beat 1.
//   - PracticeClickAndDrone: Sample-accurate Beat-1 woodblock/rimshot click + Count-In (1B/2B)
//     + warm low-passed Reference Tuning Drone (Key Root or A440, fine-cents aware).
//   - PadPocketCoach: Latency-compensated Melodics-style MIDI pad timing grader (+/- ms + %).
//   - PracticeMidiRemote: Hands-free MIDI CC footswitch (standard CC 64 sustain pedal single/
//     double-tap + CC 80..87) & physical MPC Pad Remote (Pads A01..A12).

#ifndef MPC_DSP_PRACTICE_TRAINER_H
#define MPC_DSP_PRACTICE_TRAINER_H

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace mpc {
namespace dsp {

enum class GapDropMode : int
{
    Off     = 0,
    Bar3_1  = 1, // 3 bars ON, 1 bar DROP
    Bar2_2  = 2, // 2 bars ON, 2 bars DROP
    Bar1_1  = 3, // 1 bar ON, 1 bar DROP
    Bar7_1  = 4, // 7 bars ON, 1 bar DROP
    Rand25  = 5  // 25% random drop bars (never drops Bar 0 so you establish pulse first)
};

enum class ClickMode : int
{
    Off     = 0,
    CountIn = 1, // Click only during pre-roll Count-In
    Quarter = 2, // Beat-1 accented quarter-note click
    Eighth  = 3, // Quarter + soft 8th-note subdivisions
    GapOnly = 4  // Click plays ONLY during Gap-Drop silent bars (or Count-In)
};

enum class DroneMode : int
{
    Off     = 0,
    KeyRoot = 1, // Warm drone locked to detected transposed song key root + fine cents
    A440    = 2  // Concert A440 (220 Hz warm octave + 440 Hz overtone) + fine cents
};

enum class StepUpInc : int
{
    Off   = 0,
    Plus2 = 1, // +2%
    Plus5 = 2, // +5%
    Plus10 = 3 // +10%
};

enum class PracticeRemoteCmd : int
{
    None = 0,
    ToggleLoop,
    RestartWithCountIn,
    JumpBookmarkA,
    JumpBookmarkB,
    JumpBookmarkC,
    JumpBookmarkD,
    ResetStepUp,
    SpeedDown5,
    SpeedUp5,
    CycleStemFocus,
    ToggleGapDrop,
    ToggleClick,
    ToggleDrone,
    NudgeBack1Bar,
    NudgeFwd1Bar,
    SetStemFull,
    SetStemNoVocal,
    SetStemVocals,
    SetStemNoBass,
    SetStemBassSolo,
    SetStemBassOctave,
    SetStemDrumsOnly,
    SetStemNoDrums
};

// ---------------------------------------------------------------------------
// 1. A-D Song Section Bookmark Bank
// ---------------------------------------------------------------------------
struct PracticeBookmark
{
    bool     valid = false;
    uint64_t startAbs = 0;
    uint64_t endAbs = 0;
    int      barsIdx = 2;       // default 4B
    float    bpm = 120.0f;
    float    speedPct = 100.0f;
    float    pitchSemis = 0.0f;
};

class PracticeBookmarkBank
{
public:
    static constexpr int kNumSlots = 4;

    void clearAll()
    {
        for (auto& s : slots_) s = PracticeBookmark{};
        activeSlot_ = -1;
        queuedSlot_ = -1;
    }

    void store(int slot, uint64_t startAbs, uint64_t endAbs, int barsIdx,
               float bpm, float speedPct, float pitchSemis)
    {
        if (slot < 0 || slot >= kNumSlots || endAbs <= startAbs) return;
        auto& b = slots_[slot];
        b.valid = true;
        b.startAbs = startAbs;
        b.endAbs = endAbs;
        b.barsIdx = barsIdx;
        b.bpm = bpm;
        b.speedPct = speedPct;
        b.pitchSemis = pitchSemis;
        activeSlot_ = slot;
        queuedSlot_ = -1;
    }

    bool hasValid(int slot) const
    {
        return slot >= 0 && slot < kNumSlots && slots_[slot].valid;
    }

    const PracticeBookmark& slot(int idx) const { return slots_[std::clamp(idx, 0, kNumSlots - 1)]; }
    int activeSlot() const { return activeSlot_; }
    int queuedSlot() const { return queuedSlot_; }

    void setActiveSlot(int idx) { activeSlot_ = (idx >= 0 && idx < kNumSlots) ? idx : -1; }

    // Queue a bookmark switch for the next Beat 1 (or return immediately if quantized == false)
    bool requestJump(int slot, bool quantizedToBar)
    {
        if (!hasValid(slot)) return false;
        if (quantizedToBar)
        {
            queuedSlot_ = slot;
            return true;
        }
        activeSlot_ = slot;
        queuedSlot_ = -1;
        return true;
    }

    // Called on Beat 1 bar boundary; returns slot index to switch to or -1 if none queued
    int consumeQueuedJump()
    {
        if (queuedSlot_ >= 0 && hasValid(queuedSlot_))
        {
            activeSlot_ = queuedSlot_;
            queuedSlot_ = -1;
            return activeSlot_;
        }
        queuedSlot_ = -1;
        return -1;
    }

    // 0 = Empty, 1 = Saved (gold), 2 = Active (cyan) - matches 3-frame FilmStrip
    int visualState(int slot) const
    {
        if (!hasValid(slot)) return 0;
        return (slot == activeSlot_ || slot == queuedSlot_) ? 2 : 1;
    }

private:
    std::array<PracticeBookmark, kNumSlots> slots_{};
    int activeSlot_ = -1;
    int queuedSlot_ = -1;
};

// ---------------------------------------------------------------------------
// 2. Step-It-Up Automated Speed Trainer (Anytune style)
// ---------------------------------------------------------------------------
class StepUpTrainer
{
public:
    void configure(StepUpInc incMode, int everyNLoops, float targetPct)
    {
        incMode_ = incMode;
        everyN_ = std::max(1, everyNLoops);
        targetPct_ = std::clamp(targetPct, 50.0f, 130.0f);
    }

    void startSession(float startSpeedPct)
    {
        startSpeedPct_ = std::clamp(startSpeedPct, 50.0f, 130.0f);
        currentSpeedPct_ = startSpeedPct_;
        repsAtCurrent_ = 0;
        totalReps_ = 0;
    }

    // Call whenever user manually turns SPEED knob
    void syncManualSpeed(float speedPct)
    {
        currentSpeedPct_ = std::clamp(speedPct, 50.0f, 130.0f);
        startSpeedPct_ = currentSpeedPct_;
        repsAtCurrent_ = 0;
    }

    float resetToStart()
    {
        currentSpeedPct_ = startSpeedPct_;
        repsAtCurrent_ = 0;
        return currentSpeedPct_;
    }

    // Call on each completed loop wrap. Returns true if speed stepped up!
    bool onLoopComplete(float& outNewSpeedPct)
    {
        ++totalReps_;
        if (incMode_ == StepUpInc::Off)
        {
            outNewSpeedPct = currentSpeedPct_;
            return false;
        }
        ++repsAtCurrent_;
        if (repsAtCurrent_ < everyN_)
        {
            outNewSpeedPct = currentSpeedPct_;
            return false;
        }
        repsAtCurrent_ = 0;
        const float step = (incMode_ == StepUpInc::Plus2) ? 2.0f
                         : (incMode_ == StepUpInc::Plus5) ? 5.0f : 10.0f;
        if (currentSpeedPct_ < targetPct_ - 0.05f)
        {
            currentSpeedPct_ = std::min(targetPct_, currentSpeedPct_ + step);
            outNewSpeedPct = currentSpeedPct_;
            return true;
        }
        outNewSpeedPct = currentSpeedPct_;
        return false;
    }

    float currentSpeedPct() const { return currentSpeedPct_; }
    float startSpeedPct() const { return startSpeedPct_; }
    float targetPct() const { return targetPct_; }
    int repsAtCurrent() const { return repsAtCurrent_; }
    int everyN() const { return everyN_; }
    bool isActive() const { return incMode_ != StepUpInc::Off; }

private:
    StepUpInc incMode_ = StepUpInc::Off;
    int   everyN_ = 2;
    float startSpeedPct_ = 75.0f;
    float currentSpeedPct_ = 75.0f;
    float targetPct_ = 100.0f;
    int   repsAtCurrent_ = 0;
    int   totalReps_ = 0;
};

// ---------------------------------------------------------------------------
// 3. Gap-Drop Silent-Bar Pocket Trainer (Benny Greb / Victor Wooten)
// ---------------------------------------------------------------------------
class GapDropTrainer
{
public:
    void prepare(double sampleRate)
    {
        sampleRate_ = (sampleRate > 8000.0) ? sampleRate : 44100.0;
        // 15 ms anti-click ramp
        rampStep_ = 1.0f / std::max(1.0f, (float)(sampleRate_ * 0.015));
        reset();
    }

    void reset()
    {
        barCounter_ = 0;
        inGapBar_ = false;
        currentGain_ = 1.0f;
        rngState_ = 0x5EED1234u;
    }

    void setMode(GapDropMode mode, float ghostFloorLin = 0.0f)
    {
        mode_ = mode;
        ghostFloor_ = std::clamp(ghostFloorLin, 0.0f, 0.25f);
        if (mode_ == GapDropMode::Off) inGapBar_ = false;
    }

    // Call on every Beat-1 bar boundary inside the playing loop
    void onNewBar(int barIndexFromStart)
    {
        barCounter_ = barIndexFromStart;
        switch (mode_)
        {
            case GapDropMode::Off:    inGapBar_ = false; break;
            case GapDropMode::Bar3_1: inGapBar_ = ((barIndexFromStart % 4) == 3); break;
            case GapDropMode::Bar2_2: inGapBar_ = ((barIndexFromStart % 4) >= 2); break;
            case GapDropMode::Bar1_1: inGapBar_ = ((barIndexFromStart % 2) == 1); break;
            case GapDropMode::Bar7_1: inGapBar_ = ((barIndexFromStart % 8) == 7); break;
            case GapDropMode::Rand25:
            {
                if (barIndexFromStart == 0) { inGapBar_ = false; break; }
                // Fast deterministic Xorshift32
                uint32_t x = rngState_;
                x ^= x << 13; x ^= x >> 17; x ^= x << 5;
                rngState_ = x;
                inGapBar_ = ((x & 3u) == 0u); // 25% probability
                break;
            }
        }
    }

    bool isInGap() const { return inGapBar_ && mode_ != GapDropMode::Off; }

    // Per-sample smooth gain multiplier (1.0 when playing, ghostFloor when in gap)
    inline float nextGain()
    {
        const float target = isInGap() ? ghostFloor_ : 1.0f;
        if (currentGain_ < target)
            currentGain_ = std::min(target, currentGain_ + rampStep_);
        else if (currentGain_ > target)
            currentGain_ = std::max(target, currentGain_ - rampStep_);
        return currentGain_;
    }

private:
    double sampleRate_ = 44100.0;
    GapDropMode mode_ = GapDropMode::Off;
    float ghostFloor_ = 0.0f;
    float rampStep_ = 0.0015f;
    float currentGain_ = 1.0f;
    int   barCounter_ = 0;
    bool  inGapBar_ = false;
    uint32_t rngState_ = 0x5EED1234u;
};

// ---------------------------------------------------------------------------
// 4. Synthesized Woodblock Click + Count-In + Warm Key-Root / A440 Tuning Drone
// ---------------------------------------------------------------------------
class PracticeClickAndDrone
{
public:
    void prepare(double sampleRate)
    {
        sampleRate_ = (sampleRate > 8000.0) ? sampleRate : 44100.0;
        // Drone warmth 1-pole LP (~620 Hz)
        droneLpCoeff_ = 1.0f - std::exp(-2.0f * 3.14159265f * 620.0f / (float)sampleRate_);
        reset();
    }

    void reset()
    {
        clickEnv_ = 0.0f;
        clickPhase_ = 0.0f;
        dronePhase1_ = 0.0;
        dronePhase2_ = 0.0;
        dronePhase5_ = 0.0;
        droneLpL_ = 0.0f;
        droneLpR_ = 0.0f;
        droneGainSm_ = 0.0f;
        noiseState_ = 0x13579BDFu;
    }

    // Trigger woodblock/rim click: accent=0 (Beat 1), 1 (Beats 2-4), 2 (8th subdivision)
    void triggerClick(int accent)
    {
        if (accent == 0)
        {
            clickFreq_ = 1280.0f;
            clickAmp_ = 0.90f;
            clickDecay_ = std::exp(-1.0f / (float)(sampleRate_ * 0.018));
        }
        else if (accent == 1)
        {
            clickFreq_ = 840.0f;
            clickAmp_ = 0.62f;
            clickDecay_ = std::exp(-1.0f / (float)(sampleRate_ * 0.015));
        }
        else
        {
            clickFreq_ = 1850.0f;
            clickAmp_ = 0.30f;
            clickDecay_ = std::exp(-1.0f / (float)(sampleRate_ * 0.008));
        }
        clickPhase_ = 0.0f;
        clickEnv_ = 1.0f;
    }

    // Synthesize 1 sample of click + optional reference tuning drone
    inline void nextSample(DroneMode droneMode, double droneRootHz, float clickGainLin,
                           float& outL, float& outR)
    {
        float c = 0.0f;
        if (clickEnv_ > 1e-4f)
        {
            // Short woody sine + crisp 3 ms attack tick
            const float tone = std::sin(clickPhase_);
            clickPhase_ += 2.0f * 3.14159265f * clickFreq_ / (float)sampleRate_;
            if (clickPhase_ > 6.2831853f) clickPhase_ -= 6.2831853f;
            uint32_t x = noiseState_;
            x ^= x << 13; x ^= x >> 17; x ^= x << 5;
            noiseState_ = x;
            const float n = ((float)(int32_t)x * (1.0f / 2147483648.0f)) * 0.20f * (clickEnv_ * clickEnv_);
            c = (tone + n) * clickEnv_ * clickAmp_ * clickGainLin;
            clickEnv_ *= clickDecay_;
        }

        const float targetDrone = (droneMode != DroneMode::Off) ? (0.28f * clickGainLin) : 0.0f;
        droneGainSm_ += (targetDrone - droneGainSm_) * 0.002f;

        float dL = 0.0f, dR = 0.0f;
        if (droneGainSm_ > 1e-4f)
        {
            const double f0 = (droneRootHz > 40.0 && droneRootHz < 880.0) ? droneRootHz : 110.0;
            const double dt1 = (f0 * 0.9985) / sampleRate_;
            const double dt2 = (f0 * 1.0015) / sampleRate_;
            const double dt5 = (f0 * 1.4983) / sampleRate_; // pure fifth harmonic
            dronePhase1_ += dt1; if (dronePhase1_ >= 1.0) dronePhase1_ -= 1.0;
            dronePhase2_ += dt2; if (dronePhase2_ >= 1.0) dronePhase2_ -= 1.0;
            dronePhase5_ += dt5; if (dronePhase5_ >= 1.0) dronePhase5_ -= 1.0;

            // Warm saw+sine cello/harmonium blend
            const float s1 = 0.65f * std::sin((float)(dronePhase1_ * 6.28318530718))
                           + 0.35f * (2.0f * (float)dronePhase1_ - 1.0f);
            const float s2 = 0.65f * std::sin((float)(dronePhase2_ * 6.28318530718))
                           + 0.35f * (2.0f * (float)dronePhase2_ - 1.0f);
            const float s5 = 0.28f * std::sin((float)(dronePhase5_ * 6.28318530718));

            droneLpL_ += (s1 + s5 - droneLpL_) * droneLpCoeff_;
            droneLpR_ += (s2 + s5 - droneLpR_) * droneLpCoeff_;
            dL = droneLpL_ * droneGainSm_;
            dR = droneLpR_ * droneGainSm_;
        }

        outL = c + dL;
        outR = c + dR;
    }

private:
    double sampleRate_ = 44100.0;
    float  clickFreq_ = 1000.0f;
    float  clickAmp_ = 0.8f;
    float  clickDecay_ = 0.999f;
    float  clickPhase_ = 0.0f;
    float  clickEnv_ = 0.0f;
    uint32_t noiseState_ = 0x13579BDFu;

    double dronePhase1_ = 0.0, dronePhase2_ = 0.0, dronePhase5_ = 0.0;
    float  droneLpCoeff_ = 0.08f;
    float  droneLpL_ = 0.0f, droneLpR_ = 0.0f;
    float  droneGainSm_ = 0.0f;
};

// ---------------------------------------------------------------------------
// 5. Real-Time Pad Pocket Timing Coach (Melodics-inspired, MIDI Note-On)
// ---------------------------------------------------------------------------
class PadPocketCoach
{
public:
    void reset()
    {
        lastErrorMs_ = 0.0f;
        avgBiasMs_ = 0.0f;
        pocketScorePct_ = 100.0f;
        hitCount_ = 0;
    }

    // Record a pad hit at `audibleBeatPhase` (continuous beat units, e.g. 2.98 beats)
    // and current `effectiveBpm` (originalBpm * speedRatio).
    // Evaluates distance to nearest 16th-note (0.25 beat) subdivision!
    void recordHit(double audibleBeatPos, double effectiveBpm)
    {
        if (effectiveBpm < 30.0 || effectiveBpm > 300.0) return;
        const double subUnits = audibleBeatPos * 4.0; // 16th-note grid
        const double nearest = std::round(subUnits);
        const double deltaSub = subUnits - nearest;   // negative = EARLY, positive = LATE
        const double secPerSub = 60.0 / (effectiveBpm * 4.0);
        float errMs = (float)(deltaSub * secPerSub * 1000.0);
        errMs = std::clamp(errMs, -50.0f, 50.0f);

        lastErrorMs_ = errMs;
        const float absErr = std::fabs(errMs);
        // <= 10 ms = 100% dead-on pocket; linearly scales down to 0% at 45 ms
        const float hitScore = std::clamp(100.0f * (1.0f - std::max(0.0f, absErr - 8.0f) / 37.0f), 0.0f, 100.0f);

        if (hitCount_ == 0)
        {
            avgBiasMs_ = errMs;
            pocketScorePct_ = hitScore;
        }
        else
        {
            avgBiasMs_ = avgBiasMs_ * 0.72f + errMs * 0.28f;
            pocketScorePct_ = pocketScorePct_ * 0.80f + hitScore * 0.20f;
        }
        ++hitCount_;
    }

    float lastErrorMs() const { return lastErrorMs_; }
    float avgBiasMs() const { return avgBiasMs_; }
    float pocketScorePct() const { return pocketScorePct_; }
    int   hitCount() const { return hitCount_; }

    // Normalized [0..1] for horizontal OLED slider: 0.0 = -40ms Early, 0.5 = Dead-On, 1.0 = +40ms Late
    float normalizedMeterPos() const
    {
        if (hitCount_ == 0) return 0.5f;
        return std::clamp(0.5f + (lastErrorMs_ / 80.0f), 0.02f, 0.98f);
    }

private:
    float lastErrorMs_ = 0.0f;
    float avgBiasMs_ = 0.0f;
    float pocketScorePct_ = 100.0f;
    int   hitCount_ = 0;
};

// ---------------------------------------------------------------------------
// 6. Hands-Free MIDI Footswitch (CC 64 + CC 80..87) & Physical Pad Remote
// ---------------------------------------------------------------------------
class PracticeMidiRemote
{
public:
    void reset()
    {
        prevSustainDown_ = false;
        lastSustainTapMs_ = -10000;
        prevCcDown_.fill(false);
    }

    // Handle MIDI CC event on audio thread; returns a PracticeRemoteCmd (or None)
    PracticeRemoteCmd handleCC(int cc, int value, int64_t nowMs)
    {
        const bool down = (value >= 64);
        if (cc == 64)
        {
            const bool rising = down && !prevSustainDown_;
            prevSustainDown_ = down;
            if (!rising) return PracticeRemoteCmd::None;
            if (nowMs - lastSustainTapMs_ <= 400)
            {
                lastSustainTapMs_ = -10000; // consume double-tap
                return PracticeRemoteCmd::RestartWithCountIn;
            }
            lastSustainTapMs_ = nowMs;
            return PracticeRemoteCmd::ToggleLoop;
        }
        if (cc >= 80 && cc <= 87)
        {
            const int idx = cc - 80;
            const bool rising = down && !prevCcDown_[idx];
            prevCcDown_[idx] = down;
            if (!rising) return PracticeRemoteCmd::None;
            switch (cc)
            {
                case 80: return PracticeRemoteCmd::JumpBookmarkA;
                case 81: return PracticeRemoteCmd::JumpBookmarkB;
                case 82: return PracticeRemoteCmd::JumpBookmarkC;
                case 83: return PracticeRemoteCmd::JumpBookmarkD;
                case 84: return PracticeRemoteCmd::ResetStepUp;
                case 85: return PracticeRemoteCmd::SpeedDown5;
                case 86: return PracticeRemoteCmd::SpeedUp5;
                case 87: return PracticeRemoteCmd::CycleStemFocus;
                default: break;
            }
        }
        return PracticeRemoteCmd::None;
    }

    // Handle physical MPC Pad Note-On when PADS: REMOTE mode is active (Chromatic C1: 36..51 = A01..A16)
    //   Row 1 (A01..A04): Play/Pause, Restart, -1 Bar, +1 Bar
    //   Row 2 (A05..A08): Jump Bookmarks A (Intro), B (Verse), C (Chorus), D (Solo)
    //   Row 3 (A09..A12): Direct Stem Focus: Full, No Vocals, Vocals, No Bass
    //   Row 4 (A13..A16): Direct Stem Focus: Bass+, Bass+8v, Drums Only, No Drums
    static PracticeRemoteCmd handlePadRemoteNote(int midiNote)
    {
        switch (midiNote)
        {
            case 36: return PracticeRemoteCmd::ToggleLoop;         // Pad A01: Play / Pause
            case 37: return PracticeRemoteCmd::RestartWithCountIn; // Pad A02: Restart
            case 38: return PracticeRemoteCmd::NudgeBack1Bar;      // Pad A03: -1 Bar
            case 39: return PracticeRemoteCmd::NudgeFwd1Bar;       // Pad A04: +1 Bar
            case 40: return PracticeRemoteCmd::JumpBookmarkA;      // Pad A05: BM A (Intro)
            case 41: return PracticeRemoteCmd::JumpBookmarkB;      // Pad A06: BM B (Verse)
            case 42: return PracticeRemoteCmd::JumpBookmarkC;      // Pad A07: BM C (Chorus)
            case 43: return PracticeRemoteCmd::JumpBookmarkD;      // Pad A08: BM D (Solo)
            case 44: return PracticeRemoteCmd::SetStemFull;        // Pad A09: Stem Full
            case 45: return PracticeRemoteCmd::SetStemNoVocal;     // Pad A10: Stem No Vocals
            case 46: return PracticeRemoteCmd::SetStemVocals;      // Pad A11: Stem Vocals
            case 47: return PracticeRemoteCmd::SetStemNoBass;      // Pad A12: Stem No Bass
            case 48: return PracticeRemoteCmd::SetStemBassSolo;    // Pad A13: Stem Bass+
            case 49: return PracticeRemoteCmd::SetStemBassOctave;  // Pad A14: Stem Bass+8v
            case 50: return PracticeRemoteCmd::SetStemDrumsOnly;   // Pad A15: Stem Drums Only
            case 51: return PracticeRemoteCmd::SetStemNoDrums;     // Pad A16: Stem No Drums
            default: return PracticeRemoteCmd::None;
        }
    }

private:
    bool prevSustainDown_ = false;
    int64_t lastSustainTapMs_ = -10000;
    std::array<bool, 8> prevCcDown_{};
};

} // namespace dsp
} // namespace mpc

#endif // MPC_DSP_PRACTICE_TRAINER_H
