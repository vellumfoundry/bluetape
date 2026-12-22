// slicer.h - Grid & Transient Auto-Slicing engine for Vellum BT Sampler.
//
// Runs strictly on the background worker thread or prepare(), never inside process().

#ifndef BT_SAMPLER_SLICER_H
#define BT_SAMPLER_SLICER_H

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace bts {

static constexpr int kMaxSlices = 64;

struct SliceDef
{
    uint32_t start = 0;
    uint32_t end = 0;
};

struct SliceTable
{
    int count = 16;
    std::array<SliceDef, kMaxSlices> slices{};
    std::array<int, kMaxSlices> padMap{}; // padIdx -> sliceIdx (always linear!)
};

inline int sliceCountFromChoice(int choice)
{
    static const int kCounts[4] = { 8, 16, 32, 64 };
    if (choice < 0) choice = 0;
    if (choice > 3) choice = 3;
    return kCounts[choice];
}

// Snaps a frame index to the nearest mono-sum zero-crossing within +/- maxRadiusFrames
// so slices start and end cleanly without clicks on native MPC Drum Programs.
inline uint32_t snapFrameToZeroCrossing(const int16_t* interleaved, uint32_t totalFrames,
                                        uint32_t frame, uint32_t maxRadiusFrames)
{
    if (!interleaved || totalFrames < 4 || frame == 0 || frame >= totalFrames - 1 || maxRadiusFrames == 0)
        return frame;

    auto monoAt = [&](uint32_t f) -> int32_t {
        return (int32_t)interleaved[(size_t)f * 2 + 0] + (int32_t)interleaved[(size_t)f * 2 + 1];
    };

    const uint32_t lo = (frame > maxRadiusFrames) ? (frame - maxRadiusFrames) : 1u;
    const uint32_t hi = std::min<uint32_t>(totalFrames - 2, frame + maxRadiusFrames);
    if (std::abs(monoAt(frame)) <= 16) return frame;

    for (uint32_t d = 1; d <= maxRadiusFrames; ++d)
    {
        if (frame >= lo + d)
        {
            uint32_t f = frame - d;
            int32_t a = monoAt(f - 1);
            int32_t b = monoAt(f);
            if ((a <= 0 && b >= 0) || (a >= 0 && b <= 0))
                return (std::abs(a) < std::abs(b)) ? (f - 1) : f;
        }
        if (frame + d <= hi)
        {
            uint32_t f = frame + d;
            int32_t a = monoAt(f - 1);
            int32_t b = monoAt(f);
            if ((a <= 0 && b >= 0) || (a >= 0 && b <= 0))
                return (std::abs(a) < std::abs(b)) ? (f - 1) : f;
        }
    }
    return frame;
}

// Snaps an internal grid boundary within +/- maxRadiusMs onto a crisp percussive onset
// (preserving equal rhythmic lengths while keeping live/swung hits cleanly on the attack).
inline uint32_t snapGridPointToTransient(const int16_t* interleaved, uint32_t totalFrames,
                                         uint32_t sampleRate, uint32_t frame, double maxRadiusMs = 22.0)
{
    if (!interleaved || totalFrames < 512 || sampleRate < 8000) return frame;
    const uint32_t radius = (uint32_t)std::llround(maxRadiusMs * 0.001 * (double)sampleRate);
    const uint32_t hop = std::max<uint32_t>(32, (uint32_t)std::llround((double)sampleRate * 0.002)); // 2 ms hops
    const uint32_t s0 = (frame > radius) ? (frame - radius) : 0u;
    const uint32_t s1 = std::min<uint32_t>(totalFrames, frame + radius);
    if (s1 <= s0 + hop * 4) return frame;

    const size_t nHops = (size_t)((s1 - s0) / hop);
    std::vector<float> env(nHops, 0.0f);
    const double invH = 1.0 / (double)hop;
    for (size_t h = 0; h < nHops; ++h)
    {
        double sq = 0.0;
        uint32_t base = s0 + (uint32_t)h * hop;
        for (uint32_t k = 0; k < hop && base + k < totalFrames; ++k)
        {
            float m = 0.5f * ((float)interleaved[(size_t)(base + k) * 2 + 0]
                            + (float)interleaved[(size_t)(base + k) * 2 + 1]) * (1.0f / 32768.0f);
            sq += (double)(m * m);
        }
        env[h] = std::log1p(24.0f * std::sqrt((float)(sq * invH)));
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
        return frame;

    const uint32_t preRoll = (uint32_t)std::llround(0.0015 * (double)sampleRate); // 1.5 ms attack lead-in
    uint32_t onset = s0 + (uint32_t)bestH * hop;
    return (onset > preRoll) ? (onset - preRoll) : 0u;
}

// Computes equal-grid or multi-band transient-detected slice boundaries on interleaved int16 stereo PCM,
// snapping internal chop boundaries to zero-crossings for click-free MPC Drum Program playback.
// Pad mapping is ALWAYS linear (optional cyclic start offset only when flip==true on short/demo fallback).
inline void buildSlicesFromPcm(const int16_t* interleaved, uint32_t totalFrames, uint32_t sampleRate,
                               int sliceMode, int slicesChoice, float sensitivity,
                               bool flip, uint32_t flipSeed, SliceTable& out)
{
    const int nSlices = sliceCountFromChoice(slicesChoice);
    out.count = nSlices;
    const uint32_t total = totalFrames;
    if (!interleaved || total < (uint32_t)nSlices * 64)
    {
        for (int i = 0; i < kMaxSlices; ++i)
        {
            out.slices[(size_t)i] = { 0, total };
            out.padMap[(size_t)i] = i;
        }
        return;
    }

    const uint32_t zcRadiusAuto = std::max<uint32_t>(32, (sampleRate * 3u) / 1000u); // +/- 3 ms
    const uint32_t zcRadiusGrid = std::max<uint32_t>(24, (sampleRate * 2u) / 1000u); // +/- 2 ms

    if (sliceMode == 1) // Multi-Band Log-Compressed Auto Transient Detection
    {
        const uint32_t hop = std::max<uint32_t>(128, sampleRate / 200); // ~5 ms hops
        const size_t nHops = total / hop;
        const float lpAlpha = 1.0f - std::exp(-6.2831853f * 180.0f / (float)std::max<uint32_t>(8000, sampleRate));
        const float hpAlpha = 1.0f - std::exp(-6.2831853f * 2500.0f / (float)std::max<uint32_t>(8000, sampleRate));
        float lpState = 0.0f;
        float hpLowState = 0.0f;

        std::vector<float> eLow(nHops, 0.0f), eHigh(nHops, 0.0f), eFull(nHops, 0.0f);
        for (size_t h = 0; h < nHops; ++h)
        {
            double sLo = 0.0, sHi = 0.0, sFu = 0.0;
            uint32_t base = (uint32_t)(h * hop);
            for (uint32_t k = 0; k < hop && base + k < total; ++k)
            {
                float l = (float)interleaved[(size_t)(base + k) * 2 + 0] * (1.0f / 32768.0f);
                float r = (float)interleaved[(size_t)(base + k) * 2 + 1] * (1.0f / 32768.0f);
                float m = 0.5f * (l + r);
                lpState += lpAlpha * (m - lpState);
                hpLowState += hpAlpha * (m - hpLowState);
                float hi = m - hpLowState;
                sLo += (double)(lpState * lpState);
                sHi += (double)(hi * hi);
                sFu += (double)(m * m);
            }
            const double invN = 1.0 / (double)hop;
            eLow[h]  = std::log1p(24.0f * std::sqrt((float)(sLo * invN)));
            eHigh[h] = std::log1p(24.0f * std::sqrt((float)(sHi * invN)));
            eFull[h] = std::log1p(18.0f * std::sqrt((float)(sFu * invN)));
        }

        // Weighted multi-band half-wave onset flux
        std::vector<float> rawFlux(nHops, 0.0f);
        for (size_t h = 1; h < nHops; ++h)
        {
            float dLo = std::max(0.0f, eLow[h]  - eLow[h - 1]);
            float dHi = std::max(0.0f, eHigh[h] - eHigh[h - 1]);
            float dFu = std::max(0.0f, eFull[h] - eFull[h - 1]);
            rawFlux[h] = 2.2f * dLo + 1.4f * dHi + 0.8f * dFu;
        }

        // Adaptive local mean subtraction (+/- 120 ms) suppresses sustained chords/vocals
        std::vector<float> flux(nHops, 0.0f);
        float avgFlux = 0.0f;
        const size_t locWin = 24;
        for (size_t h = 1; h < nHops; ++h)
        {
            size_t a = h > locWin ? (h - locWin) : 0;
            size_t b = std::min(nHops, h + locWin + 1);
            double loc = 0.0;
            for (size_t j = a; j < b; ++j) loc += (double)rawFlux[j];
            loc /= (double)(b - a);
            float v = std::max(0.0f, rawFlux[h] - (float)loc * 0.95f);
            flux[h] = v;
            avgFlux += v;
        }
        if (nHops > 1) avgFlux /= (float)(nHops - 1);

        // Sensitivity 0..100 maps threshold multiplier 2.8 down to 0.45
        float sens01 = std::max(0.0f, std::min(1.0f, sensitivity * 0.01f));
        float thresh = avgFlux * (2.8f - sens01 * 2.35f) + 0.015f;
        size_t minGapHops = std::max<size_t>(12, (size_t)(0.075 * sampleRate / hop)); // ~75 ms

        struct Peak { size_t h; float score; };
        std::vector<Peak> peaks;
        size_t lastH = 0;
        for (size_t h = 2; h + 1 < nHops; ++h)
        {
            if (flux[h] > thresh && flux[h] >= flux[h - 1] && flux[h] >= flux[h + 1])
            {
                if (peaks.empty() || (h - lastH) >= minGapHops)
                {
                    peaks.push_back({ h, flux[h] });
                    lastH = h;
                }
                else if (flux[h] > peaks.back().score)
                {
                    peaks.back() = { h, flux[h] };
                    lastH = h;
                }
            }
        }

        // Keep strongest (nSlices - 1) peaks, then sort chronologically
        std::vector<uint32_t> starts;
        starts.push_back(0);
        if ((int)peaks.size() > nSlices - 1)
        {
            std::partial_sort(peaks.begin(), peaks.begin() + (nSlices - 1), peaks.end(),
                              [](const Peak& a, const Peak& b) { return a.score > b.score; });
            peaks.resize((size_t)(nSlices - 1));
        }
        std::sort(peaks.begin(), peaks.end(), [](const Peak& a, const Peak& b) { return a.h < b.h; });

        const uint32_t preRoll = sampleRate / 500; // 2 ms attack preservation
        for (const auto& pk : peaks)
        {
            uint32_t f = (uint32_t)(pk.h * hop);
            f = f > preRoll ? (f - preRoll) : 0;
            f = snapFrameToZeroCrossing(interleaved, total, f, zcRadiusAuto);
            if (f > starts.back() + 256 && f < total - 256)
                starts.push_back(f);
        }

        // If fewer transients than requested slices, subdivide the longest segments evenly
        while ((int)starts.size() < nSlices)
        {
            size_t bestIdx = 0;
            uint32_t bestLen = 0;
            for (size_t k = 0; k < starts.size(); ++k)
            {
                uint32_t segEnd = (k + 1 < starts.size()) ? starts[k + 1] : total;
                uint32_t segLen = segEnd - starts[k];
                if (segLen > bestLen) { bestLen = segLen; bestIdx = k; }
            }
            if (bestLen < 512) break;
            uint32_t segEnd = (bestIdx + 1 < starts.size()) ? starts[bestIdx + 1] : total;
            uint32_t mid = starts[bestIdx] + (segEnd - starts[bestIdx]) / 2;
            mid = snapFrameToZeroCrossing(interleaved, total, mid, zcRadiusGrid);
            if (mid <= starts[bestIdx] + 64 || mid >= segEnd - 64)
                mid = starts[bestIdx] + (segEnd - starts[bestIdx]) / 2;
            starts.insert(starts.begin() + (ptrdiff_t)(bestIdx + 1), mid);
        }

        out.count = (int)starts.size();
        for (int i = 0; i < kMaxSlices; ++i)
        {
            if (i < out.count)
            {
                uint32_t s = starts[(size_t)i];
                uint32_t e = (i + 1 < out.count) ? starts[(size_t)(i + 1)] : total;
                out.slices[(size_t)i] = { s, e };
            }
            else
            {
                out.slices[(size_t)i] = out.slices[(size_t)(i % out.count)];
            }
        }
    }
    else // Beat-Locked Equal Grid (also used for Keys mode): +/- 22ms micro-transient attack polish + +/- 2ms zero-crossing
    {
        std::vector<uint32_t> bounds((size_t)nSlices + 1, 0);
        bounds[0] = 0;
        bounds[(size_t)nSlices] = total;
        const uint32_t minStep = std::max<uint32_t>(128, total / (uint32_t)(nSlices * 3));
        for (int idx = 1; idx < nSlices; ++idx)
        {
            uint32_t raw = (uint32_t)(((uint64_t)idx * total) / (uint64_t)nSlices);
            uint32_t micro = snapGridPointToTransient(interleaved, total, sampleRate, raw, 22.0);
            uint32_t zc = snapFrameToZeroCrossing(interleaved, total, micro, zcRadiusGrid);
            if (zc > bounds[(size_t)(idx - 1)] + minStep && zc < total - minStep)
                bounds[(size_t)idx] = zc;
            else
                bounds[(size_t)idx] = raw;
        }
        for (int i = 0; i < kMaxSlices; ++i)
        {
            int idx = i % nSlices;
            out.slices[(size_t)i] = { bounds[(size_t)idx], bounds[(size_t)(idx + 1)] };
        }
    }

    // Pad mapping: ALWAYS linear (optional cyclic start offset only when flipping on a short bank)
    for (int i = 0; i < kMaxSlices; ++i) out.padMap[(size_t)i] = i % out.count;
    if (flip && out.count > 1)
    {
        int rot = (int)(flipSeed % (uint32_t)out.count);
        for (int i = 0; i < kMaxSlices; ++i)
            out.padMap[(size_t)i] = (i + rot) % out.count;
    }
}

} // namespace bts

#endif // BT_SAMPLER_SLICER_H
