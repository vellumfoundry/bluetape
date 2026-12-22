// bpm_detector.h - BT Sampler Beat/Tempo/Downbeat & Rolling-Tape Window Helpers.
//
// Powered by the project engine in src/dsp/beat_tracker.h
// (Multi-Band SuperFlux + Hybrid ACF/Fourier Tempogram + Percival Pulse Evaluation +
//  Backbeat Octave Disambiguation + Ellis DP Beat Tracking + Beat-Synchronous Chroma Downbeat).
//
// Designed to run strictly on a background worker thread (never in process()).
// 100% independent of any previous manual Grab BPM knob value.

#ifndef BT_SAMPLER_BPM_DETECTOR_H
#define BT_SAMPLER_BPM_DETECTOR_H

#include "dsp/beat_tracker.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace bts {

inline float clampFloat(float v, float lo, float hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

// Default BeatTracker configuration tuned for BT Sampler's 50..200 BPM knob range.
inline mpc::dsp::BeatTrackerConfig defaultBpmConfig()
{
    mpc::dsp::BeatTrackerConfig cfg;
    cfg.minBpm = 56.0;
    cfg.maxBpm = 190.0;
    cfg.preferredBpm = 108.0;
    cfg.priorWidthOctaves = 0.62;
    cfg.maxAnalysisSeconds = 16.0;
    cfg.detectDownbeats = true;
    cfg.refineSubFrame = true;
    cfg.minConfidence = 0.28f;
    return cfg;
}

// Full Beat/Tempo/Downbeat analysis on interleaved stereo int16 PCM (flat or ring-wrapped).
inline mpc::dsp::BeatAnalysisResult analyzeBpmFromSamples(const int16_t* interleaved, size_t numFrames,
                                                          uint64_t ringStartAbs, size_t ringCapFrames,
                                                          double sampleRate)
{
    if (!interleaved || sampleRate < 8000.0) return mpc::dsp::BeatAnalysisResult{};
    const uint64_t srInt = (uint64_t)std::llround(sampleRate);
    if (numFrames < srInt * 3) return mpc::dsp::BeatAnalysisResult{};

    return mpc::dsp::analyzeBeatsInt16(interleaved, numFrames, ringStartAbs, ringCapFrames,
                                       sampleRate, defaultBpmConfig());
}

// Estimates BPM from interleaved stereo int16 PCM (flat when ringCapFrames == 0,
// or circular ring buffer starting at ringStartAbs with capacity ringCapFrames).
// Returns 0.0f if audio is too short (< 3 s), silent, or non-rhythmic/ambient;
// otherwise returns BPM in [50.0, 200.0] with 0.1 BPM precision.
inline float estimateBpmFromSamples(const int16_t* interleaved, size_t numFrames,
                                    uint64_t ringStartAbs, size_t ringCapFrames,
                                    double sampleRate)
{
    const auto res = analyzeBpmFromSamples(interleaved, numFrames, ringStartAbs, ringCapFrames, sampleRate);
    if (!res.valid || res.bpm < 50.0f) return 0.0f;
    return clampFloat((float)(std::round((double)res.bpm * 10.0) * 0.1), 50.0f, 200.0f);
}

// Single source of truth for start-anchored forward N-bar Grab bounds in the 10-minute rolling buffer.
// Only clamps backward from totalWritten when tapePos is at LIVE (>= 0.992) or within N bars of LIVE.
inline void computeStartAnchoredGrabBounds(uint64_t totalWritten, uint64_t avail, float tapePos,
                                           int bars, double bpm, double sampleRate, int maxGrabSeconds,
                                           uint64_t& outStartAbs, uint64_t& outEndAbs)
{
    const uint64_t oldestAbs = totalWritten - avail;
    const double safeBpm = (bpm >= 30.0 && bpm <= 300.0) ? bpm : 120.0;
    const double wantSec = std::min<double>((double)maxGrabSeconds, (double)bars * 4.0 * (60.0 / safeBpm));
    const uint64_t maxFrames = (uint64_t)maxGrabSeconds * (uint64_t)std::llround(sampleRate);
    uint64_t grabFrames = std::min<uint64_t>((uint64_t)std::llround(wantSec * sampleRate), maxFrames);
    if (grabFrames > avail) grabFrames = avail;

    if (tapePos >= 0.992f)
    {
        outEndAbs = totalWritten;
        outStartAbs = (totalWritten > oldestAbs + grabFrames) ? (totalWritten - grabFrames) : oldestAbs;
        return;
    }

    const float clampedPos = clampFloat(tapePos, 0.0f, 1.0f);
    uint64_t startAbs = oldestAbs + (uint64_t)std::llround((double)clampedPos * (double)avail);
    uint64_t endAbs = startAbs + grabFrames;
    if (endAbs > totalWritten)
    {
        endAbs = totalWritten;
        startAbs = (endAbs > oldestAbs + grabFrames) ? (endAbs - grabFrames) : oldestAbs;
    }
    outStartAbs = startAbs;
    outEndAbs = endAbs;
}

// Computes the visible [viewStartAbs, viewEndAbs] span on the CAPTURE tape OLED for a given zoom mode:
//   zoomMode 0 = Full (full available rolling buffer)
//   zoomMode 1 = 1M  (60-second zoomed window anchored with ~22% pre-roll before anchorAbs)
//   zoomMode 2 = 15S (15-second surgical window anchored with ~22% pre-roll before anchorAbs)
inline void computeZoomedTapeView(uint64_t totalWritten, uint64_t avail, uint64_t anchorAbs,
                                  int zoomMode, double sampleRate,
                                  uint64_t& outViewStartAbs, uint64_t& outViewEndAbs)
{
    const uint64_t oldestAbs = totalWritten - avail;
    if (avail == 0 || zoomMode <= 0 || sampleRate < 8000.0)
    {
        outViewStartAbs = oldestAbs;
        outViewEndAbs = totalWritten;
        return;
    }
    const double viewSec = (zoomMode == 1) ? 60.0 : 15.0;
    const uint64_t wantSpan = (uint64_t)std::llround(viewSec * sampleRate);
    const uint64_t span = std::min<uint64_t>(avail, std::max<uint64_t>(1, wantSpan));
    if (span >= avail)
    {
        outViewStartAbs = oldestAbs;
        outViewEndAbs = totalWritten;
        return;
    }

    uint64_t clampedAnchor = std::max<uint64_t>(oldestAbs, std::min<uint64_t>(totalWritten, anchorAbs));
    uint64_t preRoll = span * 22 / 100; // ~22% left margin so forward Grab Window fills the OLED cleanly
    uint64_t vStart = (clampedAnchor > oldestAbs + preRoll) ? (clampedAnchor - preRoll) : oldestAbs;
    uint64_t vEnd = vStart + span;
    if (vEnd > totalWritten)
    {
        vEnd = totalWritten;
        vStart = (vEnd > oldestAbs + span) ? (vEnd - span) : oldestAbs;
    }
    outViewStartAbs = vStart;
    outViewEndAbs = vEnd;
}

// Searches within +/- maxRadiusMs around targetAbs in the circular history buffer for a clear
// percussive onset so GRAB Beat 1 doesn't slice through the middle of a kick attack.
// Returns targetAbs unchanged when no crisp transient stands out (e.g. smooth pads/chords).
inline uint64_t snapToNearestTransient(const int16_t* ringInterleaved, size_t ringCapFrames,
                                       uint64_t targetAbs, uint64_t oldestAbs, uint64_t totalWritten,
                                       double sampleRate, double maxRadiusMs = 65.0)
{
    if (!ringInterleaved || ringCapFrames == 0 || sampleRate < 8000.0 || totalWritten <= oldestAbs + 512)
        return targetAbs;
    const uint64_t radius = (uint64_t)std::llround(maxRadiusMs * 0.001 * sampleRate);
    const uint32_t hop = std::max<uint32_t>(32, (uint32_t)std::llround(sampleRate * 0.002)); // 2 ms hops
    uint64_t s0 = (targetAbs > oldestAbs + radius) ? (targetAbs - radius) : oldestAbs;
    uint64_t s1 = std::min<uint64_t>(totalWritten, targetAbs + radius);
    if (s1 <= s0 + hop * 4) return targetAbs;

    const size_t nHops = (size_t)((s1 - s0) / hop);
    std::vector<float> env(nHops, 0.0f);
    for (size_t h = 0; h < nHops; ++h)
    {
        double sq = 0.0;
        uint64_t base = s0 + (uint64_t)h * hop;
        for (uint32_t k = 0; k < hop; ++k)
        {
            size_t idx = (size_t)((base + k) % (uint64_t)ringCapFrames) * 2;
            float m = 0.5f * ((float)ringInterleaved[idx] + (float)ringInterleaved[idx + 1]) * (1.0f / 32768.0f);
            sq += (double)(m * m);
        }
        env[h] = std::log1p(24.0f * std::sqrt((float)(sq / (double)hop)));
    }

    float avgFlux = 0.0f;
    float bestFlux = 0.0f;
    size_t bestH = 0;
    for (size_t h = 1; h < nHops; ++h)
    {
        float d = std::max(0.0f, env[h] - env[h - 1]);
        avgFlux += d;
        if (d > bestFlux)
        {
            bestFlux = d;
            bestH = h;
        }
    }
    avgFlux /= (float)std::max<size_t>(1, nHops - 1);
    if (bestFlux < avgFlux * 2.2f || bestFlux < 0.04f)
        return targetAbs;

    const uint64_t preRoll = (uint64_t)std::llround(0.0015 * sampleRate); // 1.5 ms attack lead-in
    uint64_t onsetAbs = s0 + (uint64_t)bestH * hop;
    return (onsetAbs > oldestAbs + preRoll) ? (onsetAbs - preRoll) : oldestAbs;
}

// ---------------------------------------------------------------------------
// Downbeat ("The 1") Beat-Grid Phase Lock for Intuitive Sampling
// ---------------------------------------------------------------------------
struct DownbeatLockResult
{
    bool     locked = false;
    bool     downbeatLocked = false; // true = locked to Beat 1; false = nearest beat only
    uint64_t startAbs = 0;
    uint64_t endAbs = 0;
    double   confidence = 0.0;
    double   refinedBpm = 0.0;
};

// Delegates to mpc::dsp::alignWindowToBeatGrid (Ellis DP + Beat-Synchronous Chroma + Bass + Kick/Snare).
inline DownbeatLockResult alignGrabToDownbeat(const int16_t* ringInterleaved, size_t ringCapFrames,
                                              uint64_t startAbs, uint64_t endAbs,
                                              uint64_t oldestAbs, uint64_t totalWritten,
                                              double bpm, double sampleRate,
                                              bool allowFullBarShift = true)
{
    const mpc::dsp::GridAlignResult ga = mpc::dsp::alignWindowToBeatGrid(
        ringInterleaved, ringCapFrames,
        startAbs, endAbs, oldestAbs, totalWritten,
        bpm, sampleRate, allowFullBarShift);

    DownbeatLockResult res;
    res.locked = ga.locked;
    res.downbeatLocked = ga.downbeatLocked;
    res.startAbs = ga.startAbs;
    res.endAbs = ga.endAbs;
    res.confidence = ga.confidence;
    res.refinedBpm = ga.refinedBpm;
    return res;
}

// ---------------------------------------------------------------------------
// Beat-Snapped Practice Loop Wing Endpoints
// ---------------------------------------------------------------------------
struct WingSnapResult
{
    bool     snapped  = false;
    uint64_t startAbs = 0;
    uint64_t endAbs   = 0;
    double   bpm      = 120.0;
    int      beats    = 4;
};

// Snaps user-dragged Practice Loop [rawStartAbs..rawEndAbs] endpoints cleanly onto the
// detected beat grid (Ellis DP tracked beats + phase-locked lattice fallback) so the user
// can drag either wing roughly near a section boundary without micro-refining.
inline WingSnapResult snapPracticeLoopWingsToBeats(const int16_t* ringInterleaved, size_t ringCapFrames,
                                                   uint64_t rawStartAbs, uint64_t rawEndAbs,
                                                   uint64_t oldestAbs, uint64_t totalWritten,
                                                   double hintBpm, double sampleRate,
                                                   bool autoBpmAllowed = true)
{
    WingSnapResult out;
    out.bpm = (hintBpm >= 50.0 && hintBpm <= 200.0) ? hintBpm : 120.0;
    if (rawEndAbs < rawStartAbs) std::swap(rawStartAbs, rawEndAbs);
    rawStartAbs = std::max<uint64_t>(oldestAbs, std::min<uint64_t>(totalWritten, rawStartAbs));
    rawEndAbs   = std::max<uint64_t>(oldestAbs, std::min<uint64_t>(totalWritten, rawEndAbs));
    out.startAbs = rawStartAbs;
    out.endAbs   = rawEndAbs;

    if (!ringInterleaved || ringCapFrames == 0 || sampleRate < 8000.0 || totalWritten <= oldestAbs + 4096)
        return out;

    // Analyze context window around the dragged span (+/- 2.5 s padding, capped at 24 s)
    const uint64_t padFrames = (uint64_t)std::llround(2.5 * sampleRate);
    uint64_t anaS = (rawStartAbs > oldestAbs + padFrames) ? (rawStartAbs - padFrames) : oldestAbs;
    uint64_t anaE = std::min<uint64_t>(totalWritten, rawEndAbs + padFrames);
    const uint64_t maxAna = (uint64_t)std::llround(24.0 * sampleRate);
    if (anaE > anaS + maxAna)
    {
        uint64_t mid = rawStartAbs + (rawEndAbs - rawStartAbs) / 2;
        anaS = (mid > oldestAbs + maxAna / 2) ? (mid - maxAna / 2) : oldestAbs;
        anaE = std::min<uint64_t>(totalWritten, anaS + maxAna);
    }
    if (anaE <= anaS + 4096)
        return out;

    const auto ba = analyzeBpmFromSamples(ringInterleaved, (size_t)(anaE - anaS), anaS, ringCapFrames, sampleRate);
    double useBpm = out.bpm;
    if (autoBpmAllowed && ba.valid && ba.bpm >= 50.0f && ba.bpm <= 200.0f && ba.confidence >= 0.35f)
        useBpm = std::round((double)ba.bpm * 10.0) * 0.1;

    const double beatFrames = (60.0 / std::max(30.0, useBpm)) * sampleRate;

    // Build absolute tracked beat positions from Ellis DP
    std::vector<double> beatsAbs;
    if (ba.valid && std::fabs(ba.bpm - useBpm) < 0.02 * useBpm && !ba.beatTimesSec.empty())
    {
        beatsAbs.reserve(ba.beatTimesSec.size());
        for (double tSec : ba.beatTimesSec)
        {
            double fAbs = (double)anaS + tSec * sampleRate;
            if (fAbs >= (double)oldestAbs && fAbs <= (double)totalWritten)
                beatsAbs.push_back(fAbs);
        }
    }

    // Compute a robust phase anchor (circular mean of beat phases modulo beatFrames)
    double anchorAbs = (double)rawStartAbs;
    bool hasGrid = false;
    if (beatsAbs.size() >= 2)
    {
        double sumSin = 0.0, sumCos = 0.0;
        const double twoPi = 6.2831853071795864769;
        for (double bAbs : beatsAbs)
        {
            double ph = std::fmod(bAbs - (double)anaS, beatFrames);
            if (ph < 0.0) ph += beatFrames;
            double ang = (ph / beatFrames) * twoPi;
            sumSin += std::sin(ang);
            sumCos += std::cos(ang);
        }
        double meanAng = std::atan2(sumSin, sumCos);
        if (meanAng < 0.0) meanAng += twoPi;
        anchorAbs = (double)anaS + (meanAng / twoPi) * beatFrames;
        hasGrid = true;
    }

    // Helper: snap an arbitrary position to the nearest tracked beat (or phase-locked lattice beat)
    auto snapPosToNearestBeat = [&](double targetAbs) -> double {
        double bestBeat = targetAbs;
        double bestDist = 1e18;
        for (double bAbs : beatsAbs)
        {
            double d = std::fabs(bAbs - targetAbs);
            if (d < bestDist) { bestDist = d; bestBeat = bAbs; }
        }
        if (bestDist <= beatFrames * 0.55)
            return bestBeat;
        if (hasGrid)
        {
            double k = std::round((targetAbs - anchorAbs) / beatFrames);
            return anchorAbs + k * beatFrames;
        }
        return (double)snapToNearestTransient(ringInterleaved, ringCapFrames,
                                              (uint64_t)std::llround(targetAbs),
                                              oldestAbs, totalWritten, sampleRate, 65.0);
    };

    double snappedStartD = snapPosToNearestBeat((double)rawStartAbs);
    snappedStartD = std::max<double>((double)oldestAbs, std::min<double>((double)totalWritten - beatFrames, snappedStartD));

    // Snap End onto a musical beat count (favoring clean 4-beat bars when within +/-0.36 beats, else nearest integer beat)
    const double rawSpanBeats = std::max(0.5, ((double)rawEndAbs - snappedStartD) / beatFrames);
    int beatCount = std::max(1, (int)std::lround(rawSpanBeats));
    if (rawSpanBeats >= 3.0)
    {
        int nearestBarBeats = std::max(4, (int)std::lround(rawSpanBeats / 4.0) * 4);
        if (std::fabs(rawSpanBeats - (double)nearestBarBeats) <= 0.36)
            beatCount = nearestBarBeats;
    }
    double idealEndD = snappedStartD + (double)beatCount * beatFrames;

    // If a tracked beat sits right on idealEndD (within +/-22 ms), lock onto that exact transient
    double bestEndD = idealEndD;
    double bestEndErr = 0.022 * sampleRate;
    for (double bAbs : beatsAbs)
    {
        double err = std::fabs(bAbs - idealEndD);
        if (err < bestEndErr) { bestEndErr = err; bestEndD = bAbs; }
    }

    if (bestEndD > (double)totalWritten)
    {
        // Use the same 22 ms tolerance at the live edge as for a tracked
        // transient. A few milliseconds of tempo rounding must not cost a beat.
        const double limit = (double)totalWritten + 0.022 * sampleRate;
        while (beatCount > 1 && snappedStartD + (double)beatCount * beatFrames > limit)
            --beatCount;
        bestEndD = std::min<double>((double)totalWritten, snappedStartD + (double)beatCount * beatFrames);
    }

    uint64_t sOut = (uint64_t)std::llround(std::max<double>((double)oldestAbs, snappedStartD));
    uint64_t eOut = (uint64_t)std::llround(std::min<double>((double)totalWritten, bestEndD));
    if (eOut <= sOut + 2048)
    {
        eOut = std::min<uint64_t>(totalWritten, sOut + (uint64_t)std::llround(beatFrames));
        beatCount = 1;
    }

    out.snapped  = hasGrid || (eOut != rawEndAbs || sOut != rawStartAbs);
    out.startAbs = sOut;
    out.endAbs   = eOut;
    out.bpm      = useBpm;
    out.beats    = std::max(1, beatCount);
    return out;
}

} // namespace bts

#endif // BT_SAMPLER_BPM_DETECTOR_H
