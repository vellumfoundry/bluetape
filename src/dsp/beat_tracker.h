// dsp/beat_tracker.h - Reusable Multi-Band SuperFlux Tempo, Beat-Grid & Downbeat Tracker
// for the Akai MPC Plugin SDK.
//
// SPDX-License-Identifier: MIT
//
// Algorithm synthesis (clean-room C++17, zero external dependencies):
//   1. Fast 7-tap half-band 2x decimation (>= 36 kHz -> ~22.05 kHz) + dual-packed Radix-2 FFT STFT
//      (1024-pt Hann window, 128-sample hop = ~5.8 ms / 172.3 Hz frame rate).
//   2. 40-band log-frequency filterbank with loudness-invariant log compression and
//      SuperFlux 3-bin frequency max-filter vibrato suppression (Bock & Widmer, DAFx 2013).
//   3. 4 perceptual accentuation channels (Klapuri et al., IEEE TASLP 2006):
//      Sub/Kick (30-135 Hz), Low-Mid/Snare Body (135-500 Hz), Mid/Harmonic (500-2500 Hz),
//      High/Hats (2500-10500 Hz), with adaptive local-mean whitening & outlier compression.
//   4. Simultaneous 12-bin Chroma & 10-bin Sub-Bass spectral profile extraction.
//   5. Hybrid Tempogram combining O(N log N) multi-band unbiased Autocorrelation (ACF) with
//      zero-padded Fourier Tempogram magnitude (Peeters 2005; Grosche & Muller 2011) to cancel
//      both harmonic (2x), subharmonic (0.5x), and triplet (2/3x, 3/2x) ghost peaks.
//   6. Top-K candidate verification via Gaussian-smoothed Pulse-Train Cross-Correlation
//      (Percival & Tzanetakis, IEEE TASLP 2014) + Drum Backbeat / Body-Parity Octave
//      Disambiguation (separates 70-95 BPM boom-bap/R&B with 8th/16th hats from 120-175 BPM
//      4-on-the-floor house/techno, rock/pop backbeats, and Drum & Bass without brittle cutoffs).
//   7. Dynamic Programming Beat Tracking (Ellis, JNMR 2007) + Huber-trimmed Beat Regression &
//      0.05 BPM continuous pulse-train refinement + half-beat offbeat guard.
//   8. Multi-Cue Beat-Synchronous Downbeat ("The 1") Extraction (Davies & Plumbley 2006):
//      fuses 12-bin Chroma Harmonic Change (HCDF), Bass Root-Note Change, Kick/Snare Backbeat
//      template, and 4-bar self-similarity so Beat 1 locks even on identical 4-on-the-floor kicks
//      and drumless piano/guitar recordings.
//   9. Stateful StreamingTempoTracker helper with confidence gating and octave-lock hysteresis
//      for continuous live audio streams (e.g., Bluetooth / Line-In auto-sync).
//
// IMPORTANT REALTIME RULE:
//   This header allocates std::vector scratch buffers and performs FFTs.
//   Call strictly from a background worker thread or offline loader - NEVER inside process()!
//
// Quick Usage:
//   #include "dsp/beat_tracker.h"
//   mpc::dsp::BeatTrackerConfig cfg;
//   auto res = mpc::dsp::analyzeBeats(monoFloatPtr, numFrames, sampleRate, cfg);
//   if (res.valid) { /* res.bpm, res.confidence, res.beatTimesSec, res.downbeatTimesSec */ }

#ifndef MPC_DSP_BEAT_TRACKER_H
#define MPC_DSP_BEAT_TRACKER_H

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <numeric>
#include <vector>

namespace mpc {
namespace dsp {

struct BeatTrackerConfig
{
    double minBpm = 56.0;              // Lower BPM bound (inclusive)
    double maxBpm = 190.0;             // Upper BPM bound (inclusive)
    double preferredBpm = 108.0;       // Soft perceptual center (human tactus prior)
    double priorWidthOctaves = 0.62;   // Log2-space width of prior (wide -> genre-agnostic)
    double maxAnalysisSeconds = 16.0;  // Cap analyzed span for predictable ARM CPU cost
    bool   detectDownbeats = true;     // Run Beat-Synchronous Chroma + Drum Downbeat ("The 1") lock
    bool   refineSubFrame = true;      // Run Ellis DP + Huber regression + 0.05 BPM continuous refine
    float  minConfidence = 0.28f;      // Below this, valid=false (ambient/speech/silence guard)
};

struct BeatAnalysisResult
{
    bool   valid = false;              // True if confident rhythmic pulse found
    bool   downbeatValid = false;      // True if Beat 1 ("The 1") phase confidently locked
    float  bpm = 0.0f;                 // Estimated BPM (0.0 if invalid), 0.05 BPM precision
    float  confidence = 0.0f;          // Overall rhythmic clarity & periodicity confidence [0..1]
    float  downbeatConfidence = 0.0f;  // Margin of Beat-1 phase over rival phases [0..1]
    double beatPeriodSec = 0.0;        // 60.0 / bpm
    double firstBeatSec = 0.0;         // First tracked beat timestamp (seconds from analysis start)
    double firstDownbeatSec = 0.0;     // First tracked Beat 1 timestamp (seconds from analysis start)
    int    downbeatPhase = 0;          // Beat index mod 4 that corresponds to Beat 1
    std::vector<double> beatTimesSec;      // Chronological beat instants (seconds from start)
    std::vector<double> downbeatTimesSec;  // Chronological Beat 1 instants (seconds from start)
    std::array<float, 3> topCandidatesBpm{ 0.0f, 0.0f, 0.0f };
};

struct GridAlignResult
{
    bool     locked = false;           // True if snapped to beat grid (or Beat 1)
    bool     downbeatLocked = false;   // True if locked specifically to Beat 1 ("The 1")
    uint64_t startAbs = 0;             // Aligned window start frame (absolute)
    uint64_t endAbs = 0;               // Aligned window end frame (absolute)
    double   confidence = 0.0;         // Combined lock confidence [0..1]
    double   refinedBpm = 0.0;         // Refined BPM inside alignment window
};

// ---------------------------------------------------------------------------
// Internal DSP primitives (all self-contained inside detail namespace)
// ---------------------------------------------------------------------------
namespace detail {

static constexpr double kPi = 3.14159265358979323846;
static constexpr double kTwoPi = 6.28318530717958647692;

inline float clampF(float v, float lo, float hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

inline double clampD(double v, double lo, double hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

inline size_t nextPow2(size_t n)
{
    size_t p = 1;
    while (p < n) p <<= 1;
    return p;
}

// Precomputed Radix-2 FFT plan (bit-reversal + twiddle tables) for fast repeated STFT frames.
struct FftPlan
{
    size_t n = 0;
    std::vector<size_t> bitrev;
    std::vector<float> twRe; // packed per stage: offset = len/2 - 1 + j
    std::vector<float> twIm;

    void init(size_t size)
    {
        n = size;
        bitrev.resize(n);
        for (size_t i = 0; i < n; ++i)
        {
            size_t x = i, r = 0;
            for (size_t b = 1; b < n; b <<= 1)
            {
                r = (r << 1) | (x & 1);
                x >>= 1;
            }
            bitrev[i] = r;
        }
        twRe.resize(n);
        twIm.resize(n);
        for (size_t len = 2; len <= n; len <<= 1)
        {
            const size_t half = len >> 1;
            const double angStep = -kTwoPi / (double)len;
            for (size_t j = 0; j < half; ++j)
            {
                const double a = angStep * (double)j;
                twRe[half + j] = (float)std::cos(a);
                twIm[half + j] = (float)std::sin(a);
            }
        }
    }

    void forward(std::vector<float>& re, std::vector<float>& im) const
    {
        for (size_t i = 0; i < n; ++i)
        {
            const size_t j = bitrev[i];
            if (i < j)
            {
                std::swap(re[i], re[j]);
                std::swap(im[i], im[j]);
            }
        }
        for (size_t len = 2; len <= n; len <<= 1)
        {
            const size_t half = len >> 1;
            const float* wr = twRe.data() + half;
            const float* wi = twIm.data() + half;
            for (size_t i = 0; i < n; i += len)
            {
                for (size_t j = 0; j < half; ++j)
                {
                    const size_t u = i + j;
                    const size_t v = u + half;
                    const float wRe = wr[j];
                    const float wIm = wi[j];
                    const float tRe = re[v] * wRe - im[v] * wIm;
                    const float tIm = re[v] * wIm + im[v] * wRe;
                    re[v] = re[u] - tRe;
                    im[v] = im[u] - tIm;
                    re[u] += tRe;
                    im[u] += tIm;
                }
            }
        }
    }
};

// Iterative in-place Radix-2 Cooley-Tukey FFT (forward if inverse==false, inverse with 1/N if true).
inline void fftRadix2(std::vector<float>& re, std::vector<float>& im, bool inverse)
{
    const size_t n = re.size();
    if (n <= 1) return;

    // Bit-reversal permutation
    for (size_t i = 1, j = 0; i < n; ++i)
    {
        size_t bit = n >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j)
        {
            std::swap(re[i], re[j]);
            std::swap(im[i], im[j]);
        }
    }

    const double sign = inverse ? 1.0 : -1.0;
    for (size_t len = 2; len <= n; len <<= 1)
    {
        const double ang = sign * kTwoPi / (double)len;
        const float wLenRe = (float)std::cos(ang);
        const float wLenIm = (float)std::sin(ang);
        const size_t half = len >> 1;
        for (size_t i = 0; i < n; i += len)
        {
            float wRe = 1.0f, wIm = 0.0f;
            for (size_t j = 0; j < half; ++j)
            {
                const size_t u = i + j;
                const size_t v = u + half;
                const float tRe = re[v] * wRe - im[v] * wIm;
                const float tIm = re[v] * wIm + im[v] * wRe;
                re[v] = re[u] - tRe;
                im[v] = im[u] - tIm;
                re[u] += tRe;
                im[u] += tIm;
                const float nextWRe = wRe * wLenRe - wIm * wLenIm;
                wIm = wRe * wLenIm + wIm * wLenRe;
                wRe = nextWRe;
            }
        }
    }

    if (inverse)
    {
        const float invN = 1.0f / (float)n;
        for (size_t i = 0; i < n; ++i)
        {
            re[i] *= invN;
            im[i] *= invN;
        }
    }
}

// Fast O(N log N) unbiased autocorrelation via Wiener-Khinchin FFT.
// Returns unbiased acf[0..maxLag] and optionally keeps the zero-padded FFT magnitude spectrum.
inline void computeAcfFft(const std::vector<float>& x, size_t maxLag,
                          std::vector<double>& outAcf,
                          std::vector<float>* outMagSpec = nullptr,
                          size_t minFftSize = 4096)
{
    const size_t n = x.size();
    outAcf.assign(maxLag + 1, 0.0);
    if (n < 8) return;

    const size_t nfft = nextPow2(std::max<size_t>(minFftSize, n * 2));
    std::vector<float> re(nfft, 0.0f), im(nfft, 0.0f);
    for (size_t i = 0; i < n; ++i) re[i] = x[i];

    fftRadix2(re, im, false);

    if (outMagSpec)
    {
        const size_t nBins = nfft / 2 + 1;
        outMagSpec->resize(nBins);
        for (size_t k = 0; k < nBins; ++k)
            (*outMagSpec)[k] = std::sqrt(re[k] * re[k] + im[k] * im[k]);
    }

    for (size_t k = 0; k < nfft; ++k)
    {
        const float p = re[k] * re[k] + im[k] * im[k];
        re[k] = p;
        im[k] = 0.0f;
    }

    fftRadix2(re, im, true);

    const size_t lim = std::min(maxLag, n - 1);
    for (size_t lag = 0; lag <= lim; ++lag)
    {
        // Gently damped unbiased normalization prevents noisy blow-up at very long lags
        const double denom = (double)(n - lag) + 0.08 * (double)n;
        outAcf[lag] = (double)re[lag] / denom;
    }
}

// Fast O(N log N) cross-correlation xcorr[lag] = mean_i(a[i] * b[i + lag]).
inline void computeXcorrFft(const std::vector<float>& a, const std::vector<float>& b,
                            size_t maxLag, std::vector<double>& outXcorr)
{
    const size_t n = std::min(a.size(), b.size());
    outXcorr.assign(maxLag + 1, 0.0);
    if (n < 8) return;

    const size_t nfft = nextPow2(std::max<size_t>(4096, n * 2));
    std::vector<float> ra(nfft, 0.0f), ia(nfft, 0.0f);
    std::vector<float> rb(nfft, 0.0f), ib(nfft, 0.0f);
    for (size_t i = 0; i < n; ++i)
    {
        ra[i] = a[i];
        rb[i] = b[i];
    }
    fftRadix2(ra, ia, false);
    fftRadix2(rb, ib, false);

    // IFFT(conj(A) * B) gives sum_i a[i] * b[i + lag]
    for (size_t k = 0; k < nfft; ++k)
    {
        const float re = ra[k] * rb[k] + ia[k] * ib[k];
        const float im = ra[k] * ib[k] - ia[k] * rb[k];
        ra[k] = re;
        ia[k] = im;
    }
    fftRadix2(ra, ia, true);

    const size_t lim = std::min(maxLag, n - 1);
    for (size_t lag = 0; lag <= lim; ++lag)
    {
        const double denom = (double)(n - lag) + 0.08 * (double)n;
        outXcorr[lag] = (double)ra[lag] / denom;
    }
}

inline double sampleLinear(const std::vector<double>& v, double idx)
{
    if (v.size() < 2 || idx < 0.0 || idx >= (double)(v.size() - 1)) return 0.0;
    const size_t i0 = (size_t)idx;
    const double f = idx - (double)i0;
    return v[i0] * (1.0 - f) + v[i0 + 1] * f;
}

inline float sampleLinearF(const std::vector<float>& v, double idx)
{
    if (v.size() < 2 || idx < 0.0 || idx >= (double)(v.size() - 1)) return 0.0f;
    const size_t i0 = (size_t)idx;
    const double f = idx - (double)i0;
    return (float)((double)v[i0] * (1.0 - f) + (double)v[i0 + 1] * f);
}

// Local smoothed peak around fractional lag (allows small +/- 1.0 hop micro-timing tolerance)
inline double samplePeak(const std::vector<double>& v, double center, double span = 0.85)
{
    const double p0 = sampleLinear(v, center);
    const double p1 = sampleLinear(v, center - span);
    const double p2 = sampleLinear(v, center + span);
    return std::max(p0, std::max(p1, p2));
}

// Adaptive local-mean subtraction (O(N) via prefix sums) + soft outlier clipping.
inline void whitenOnsetCurve(const std::vector<float>& src, size_t halfWin, float meanMult,
                             std::vector<float>& dst, double& outRms)
{
    const size_t n = src.size();
    dst.assign(n, 0.0f);
    outRms = 0.0;
    if (n < 4) return;

    std::vector<double> pfx(n + 1, 0.0);
    for (size_t i = 0; i < n; ++i) pfx[i + 1] = pfx[i] + (double)src[i];

    double sqSum = 0.0;
    for (size_t i = 0; i < n; ++i)
    {
        const size_t a = (i > halfWin) ? (i - halfWin) : 0;
        const size_t b = std::min(n, i + halfWin + 1);
        const double locMean = (pfx[b] - pfx[a]) / (double)(b - a);
        const float v = std::max(0.0f, src[i] - (float)(locMean * (double)meanMult));
        dst[i] = v;
        sqSum += (double)(v * v);
    }
    outRms = std::sqrt(sqSum / (double)n);
}

// Gaussian blur of a 1D onset curve (sigmaHops ~ 2.4 -> +/- 14 ms pulse capture).
inline void gaussianBlur(const std::vector<float>& src, double sigmaHops, std::vector<float>& dst)
{
    const size_t n = src.size();
    dst.assign(n, 0.0f);
    if (n == 0) return;

    const int rad = std::max(1, (int)std::ceil(sigmaHops * 2.5));
    std::vector<float> kern((size_t)(2 * rad + 1), 0.0f);
    double wSum = 0.0;
    const double inv2s2 = 1.0 / (2.0 * sigmaHops * sigmaHops);
    for (int d = -rad; d <= rad; ++d)
    {
        const double w = std::exp(-(double)(d * d) * inv2s2);
        kern[(size_t)(d + rad)] = (float)w;
        wSum += w;
    }
    const float invSum = (float)(1.0 / wSum);
    for (float& w : kern) w *= invSum;

    for (size_t i = 0; i < n; ++i)
    {
        double acc = 0.0;
        const int iInt = (int)i;
        for (int d = -rad; d <= rad; ++d)
        {
            const int j = iInt + d;
            if (j >= 0 && j < (int)n) acc += (double)src[(size_t)j] * (double)kern[(size_t)(d + rad)];
        }
        dst[i] = (float)acc;
    }
}

struct FeaturePack
{
    double origSampleRate = 44100.0;
    double procSampleRate = 22050.0;
    int    decimFactor = 2;
    size_t fftSize = 1024;
    size_t hopSize = 128;      // In decimated samples
    double hopRate = 172.265625;
    double frameCenterOffsetSec = 0.0; // Maps frame index h to exact audio time (sec)
    size_t nFrames = 0;

    std::vector<float> sub;    // 30-135 Hz (Kick / 808)
    std::vector<float> lowMid; // 135-500 Hz (Snare body / Bass / Toms)
    std::vector<float> mid;    // 500-2500 Hz (Chords / Guitar / Piano / Snare crack)
    std::vector<float> high;   // 2500-10500 Hz (Hi-hats / Cymbals / Air)
    std::vector<float> odf;    // Primary composite SuperFlux ODF
    std::vector<float> body;   // Kick + LowMid + Mid (excludes hi-hat air)
    std::vector<float> snare;  // Snare / Backbeat-focused ODF

    // Simultaneous beat-synchronous downbeat features (nFrames x 12 chroma, nFrames x 10 bass)
    std::vector<std::array<float, 12>> chroma;
    std::vector<std::array<float, 10>> bassSpec;

    double globalRms = 0.0;
    double odfActiveRatio = 0.0; // Fraction of frames with non-trivial onset flux
};

// Extract 40-band log-frequency SuperFlux + 4 Klapuri Accent Channels + 12-bin Chroma + 10-bin Bass
// in a single dual-packed Radix-2 FFT STFT pass.
inline bool extractFeaturesFromMono(const std::vector<float>& monoIn, double sampleRate, FeaturePack& fp)
{
    fp = FeaturePack{};
    if (monoIn.size() < 2048 || sampleRate < 8000.0) return false;

    // 1. Measure global RMS & reject silence immediately
    double sqSum = 0.0;
    for (float x : monoIn) sqSum += (double)(x * x);
    const double globalRms = std::sqrt(sqSum / (double)monoIn.size());
    fp.globalRms = globalRms;
    if (globalRms < 1e-5) return false;

    const float normGain = (float)(0.20 / globalRms); // Target -14 dBFS RMS for loudness invariance

    // 2. 7-tap half-band 2x decimation for >= 36 kHz -> ~22.05 kHz (linear phase, 0 dB up to 8 kHz)
    std::vector<float> sig;
    int decim = 1;
    double procSr = sampleRate;
    if (sampleRate >= 36000.0)
    {
        decim = 2;
        procSr = sampleRate * 0.5;
        const size_t nOut = monoIn.size() / 2;
        sig.resize(nOut);
        const size_t nIn = monoIn.size();
        auto at = [&](int64_t idx) -> float {
            if (idx < 0) idx = 0;
            if (idx >= (int64_t)nIn) idx = (int64_t)nIn - 1;
            return monoIn[(size_t)idx];
        };
        for (size_t i = 0; i < nOut; ++i)
        {
            const int64_t c = (int64_t)(i * 2);
            const float y = -0.03125f * (at(c - 3) + at(c + 3))
                            + 0.28125f * (at(c - 1) + at(c + 1))
                            + 0.50000f * at(c);
            sig[i] = y * normGain;
        }
    }
    else
    {
        sig.resize(monoIn.size());
        for (size_t i = 0; i < monoIn.size(); ++i) sig[i] = monoIn[i] * normGain;
    }

    // Center-pad sig by fftSize/2 on both ends (like librosa center=True) so frame h is centered
    // at EXACTLY t = h * hopSize / procSr (zero 23ms edge blind spot at t=0!).
    const size_t fftSize = 1024;
    const size_t pad = fftSize / 2;
    const size_t hopSize = (procSr >= 18000.0) ? 192 : 96; // ~8.7 ms hops (~115 Hz frame rate)
    const size_t origSigLen = sig.size();
    if (origSigLen < hopSize * 16) return false;

    std::vector<float> padded(origSigLen + fftSize, 0.0f);
    std::copy(sig.begin(), sig.end(), padded.begin() + (ptrdiff_t)pad);

    const size_t nFrames = (origSigLen + hopSize - 1) / hopSize;
    const size_t nBins = fftSize / 2 + 1;

    fp.origSampleRate = sampleRate;
    fp.procSampleRate = procSr;
    fp.decimFactor = decim;
    fp.fftSize = fftSize;
    fp.hopSize = hopSize;
    fp.hopRate = procSr / (double)hopSize;
    fp.frameCenterOffsetSec = 0.0; // Centered STFT: frame h == exact audio time h / hopRate!
    fp.nFrames = nFrames;

    // 3. Precompute Hann window
    std::vector<float> hann(fftSize);
    for (size_t i = 0; i < fftSize; ++i)
        hann[i] = 0.5f * (1.0f - (float)std::cos(kTwoPi * (double)i / (double)(fftSize - 1)));

    // 4. Precompute 40-band log-frequency triangular filterbank (30 Hz .. min(10500, 0.48*procSr))
    static constexpr int kNumBands = 40;
    const double fMin = 30.0;
    const double fMax = std::min(10500.0, procSr * 0.48);
    const double binHz = procSr / (double)fftSize;

    std::array<double, kNumBands + 2> bandHz{};
    const double logMin = std::log(fMin);
    const double logMax = std::log(fMax);
    for (int b = 0; b < kNumBands + 2; ++b)
        bandHz[(size_t)b] = std::exp(logMin + (logMax - logMin) * (double)b / (double)(kNumBands + 1));

    struct BandFilter {
        size_t kStart = 1;
        size_t kEnd = 1; // exclusive
        int group = 0;   // 0=Sub, 1=LowMid, 2=Mid, 3=High
        std::vector<float> weights;
    };
    std::array<BandFilter, kNumBands> bank{};
    for (int b = 0; b < kNumBands; ++b)
    {
        const double fL = bandHz[(size_t)b];
        const double fC = bandHz[(size_t)(b + 1)];
        const double fR = bandHz[(size_t)(b + 2)];

        // Assign band to one of 4 Klapuri perceptual accent groups
        int g = 0;
        if (fC < 135.0) g = 0;
        else if (fC < 500.0) g = 1;
        else if (fC < 2500.0) g = 2;
        else g = 3;
        bank[(size_t)b].group = g;

        size_t k0 = (size_t)std::max<int>(1, (int)std::floor(fL / binHz));
        size_t k1 = (size_t)std::min<int>((int)nBins - 1, (int)std::ceil(fR / binHz));
        if (k1 <= k0)
        {
            const size_t kc = (size_t)clampD(std::round(fC / binHz), 1.0, (double)(nBins - 1));
            bank[(size_t)b].kStart = kc;
            bank[(size_t)b].kEnd = kc + 1;
            bank[(size_t)b].weights = { 1.0f };
        }
        else
        {
            bank[(size_t)b].kStart = k0;
            bank[(size_t)b].kEnd = k1 + 1;
            bank[(size_t)b].weights.resize(k1 - k0 + 1, 0.0f);
            float wSum = 0.0f;
            for (size_t k = k0; k <= k1; ++k)
            {
                const double f = (double)k * binHz;
                double w = 0.0;
                if (f >= fL && f <= fC) w = (f - fL) / std::max(1.0, fC - fL);
                else if (f > fC && f <= fR) w = (fR - f) / std::max(1.0, fR - fC);
                bank[(size_t)b].weights[k - k0] = (float)w;
                wSum += (float)w;
            }
            if (wSum <= 1e-6f)
            {
                const size_t kc = (size_t)clampD(std::round(fC / binHz), (double)k0, (double)k1);
                bank[(size_t)b].weights[kc - k0] = 1.0f;
            }
            else
            {
                const float invW = 1.0f / wSum;
                for (float& w : bank[(size_t)b].weights) w *= invW;
            }
        }
    }

    // 5. Precompute FFT bin -> 12-bin Chroma pitch class table (65 Hz C2 .. 2100 Hz C7)
    std::vector<int> binToChroma(nBins, -1);
    for (size_t k = 1; k < nBins; ++k)
    {
        const double f = (double)k * binHz;
        if (f >= 65.0 && f <= 2100.0)
        {
            const double midi = 69.0 + 12.0 * std::log2(f / 440.0);
            int pc = ((int)std::llround(midi)) % 12;
            if (pc < 0) pc += 12;
            binToChroma[k] = pc;
        }
    }

    // 6. Dual-packed Radix-2 STFT pass using precomputed FftPlan & power-domain filterbank
    //    (2 real frames per complex FFT + only 40 sqrts/frame instead of 513!)
    FftPlan plan;
    plan.init(fftSize);
    std::vector<float> re(fftSize), im(fftSize);
    std::vector<float> pwr0(nBins), pwr1(nBins);
    std::vector<std::array<float, kNumBands>> logSpec(nFrames);
    fp.chroma.assign(nFrames, std::array<float, 12>{});
    fp.bassSpec.assign(nFrames, std::array<float, 10>{});

    // Find chroma bin range once so we only iterate active chroma bins (~95 bins vs 513)
    size_t chromaKLo = nBins, chromaKHi = 0;
    for (size_t k = 1; k < nBins; ++k)
    {
        if (binToChroma[k] >= 0)
        {
            if (k < chromaKLo) chromaKLo = k;
            if (k + 1 > chromaKHi) chromaKHi = k + 1;
        }
    }

    auto extractFrameFeatures = [&](size_t fIdx, const std::vector<float>& pwr) {
        // 40-band log RMS magnitude spectrum (1 sqrt per band -> 12x fewer sqrts!)
        auto& y = logSpec[fIdx];
        for (int b = 0; b < kNumBands; ++b)
        {
            const auto& bf = bank[(size_t)b];
            float acc = 0.0f;
            for (size_t k = bf.kStart; k < bf.kEnd; ++k)
                acc += pwr[k] * bf.weights[k - bf.kStart];
            y[(size_t)b] = std::log1p(100.0f * std::sqrt(acc));
        }
        // 12-bin Chroma (sqrt power over 65..2100 Hz)
        auto& ch = fp.chroma[fIdx];
        for (size_t k = chromaKLo; k < chromaKHi; ++k)
        {
            const int pc = binToChroma[k];
            if (pc >= 0) ch[(size_t)pc] += std::sqrt(pwr[k]);
        }
        // 10-bin Low-Bass profile (bins 2..11 -> ~43..237 Hz at 22.05 kHz)
        auto& bs = fp.bassSpec[fIdx];
        for (size_t j = 0; j < 10; ++j)
        {
            const size_t k = 2 + j;
            bs[j] = (k < nBins) ? std::sqrt(pwr[k]) : 0.0f;
        }
    };

    const float pwrScale = 1.0f / (float)(fftSize * fftSize);
    const float pwrScaleQuarter = 0.25f * pwrScale;
    const size_t half = fftSize / 2;
    for (size_t f = 0; f < nFrames; f += 2)
    {
        const size_t pos0 = f * hopSize;
        const bool hasSecond = (f + 1 < nFrames);
        const size_t pos1 = hasSecond ? ((f + 1) * hopSize) : 0;

        for (size_t i = 0; i < fftSize; ++i)
        {
            re[i] = padded[pos0 + i] * hann[i];
            im[i] = hasSecond ? (padded[pos1 + i] * hann[i]) : 0.0f;
        }

        plan.forward(re, im);

        // Unpack two real power spectra |X0|^2, |X1|^2 from Z = FFT(x0 + j*x1)
        pwr0[0] = (re[0] * re[0]) * pwrScale;
        pwr1[0] = (im[0] * im[0]) * pwrScale;
        pwr0[half] = (re[half] * re[half]) * pwrScale;
        pwr1[half] = (im[half] * im[half]) * pwrScale;

        for (size_t k = 1; k < half; ++k)
        {
            const size_t mk = fftSize - k;
            const float zr = re[k], zi = im[k];
            const float zmr = re[mk], zmi = im[mk];

            const float x0r = zr + zmr;
            const float x0i = zi - zmi;
            pwr0[k] = (x0r * x0r + x0i * x0i) * pwrScaleQuarter;

            if (hasSecond)
            {
                const float x1r = zi + zmi;
                const float x1i = zmr - zr;
                pwr1[k] = (x1r * x1r + x1i * x1i) * pwrScaleQuarter;
            }
        }

        extractFrameFeatures(f, pwr0);
        if (hasSecond) extractFrameFeatures(f + 1, pwr1);
    }

    // 7. SuperFlux (Bock & Widmer 2013): 3-bin frequency max-filter over lag=1..2 frames (~11-17 ms)
    //    suppresses vibrato & pitch modulation while cleanly capturing both 60 Hz kicks & crisp hats!
    std::vector<float> rawSub(nFrames, 0.0f), rawLowMid(nFrames, 0.0f),
                       rawMid(nFrames, 0.0f), rawHigh(nFrames, 0.0f);
    const size_t fluxLag = (fp.hopRate >= 140.0) ? 2 : 1;

    for (size_t f = fluxLag; f < nFrames; ++f)
    {
        const auto& cur = logSpec[f];
        const auto& prev = logSpec[f - fluxLag];
        float s0 = 0.0f, s1 = 0.0f, s2 = 0.0f, s3 = 0.0f;
        for (int b = 0; b < kNumBands; ++b)
        {
            const int bL = std::max(0, b - 1);
            const int bR = std::min(kNumBands - 1, b + 1);
            const float maxPrev = std::max(prev[(size_t)b], std::max(prev[(size_t)bL], prev[(size_t)bR]));
            const float diff = cur[(size_t)b] - maxPrev;
            if (diff > 0.0f)
            {
                switch (bank[(size_t)b].group)
                {
                    case 0: s0 += diff; break;
                    case 1: s1 += diff; break;
                    case 2: s2 += diff; break;
                    default: s3 += diff; break;
                }
            }
        }
        const size_t dstF = f - (fluxLag / 2);
        rawSub[dstF] = s0;
        rawLowMid[dstF] = s1;
        rawMid[dstF] = s2;
        rawHigh[dstF] = s3;
    }

    // 8. Adaptive local-mean subtraction (+/- 150 ms) + noise-floor-aware RMS normalization
    const size_t halfWin = std::max<size_t>(6, (size_t)std::llround(0.15 * fp.hopRate));
    double rms0 = 0.0, rms1 = 0.0, rms2 = 0.0, rms3 = 0.0;
    whitenOnsetCurve(rawSub,    halfWin, 0.92f, fp.sub,    rms0);
    whitenOnsetCurve(rawLowMid, halfWin, 0.98f, fp.lowMid, rms1);
    whitenOnsetCurve(rawMid,    halfWin, 1.00f, fp.mid,    rms2);
    whitenOnsetCurve(rawHigh,   halfWin, 1.08f, fp.high,   rms3);

    const double meanRms = 0.25 * (rms0 + rms1 + rms2 + rms3);
    if (meanRms < 0.015) return false; // Flat ambient / vibrato sine / silence -> rejected!

    auto normalizeBand = [&](std::vector<float>& v, double rms) {
        const float scale = (float)(1.0 / (rms + 0.14 * meanRms + 1e-6));
        for (float& x : v)
        {
            x *= scale;
            // Soft-clip extreme single-frame outliers (vinyl clicks, crash cymbals) above 4.5 sigma
            if (x > 4.5f) x = 4.5f + 1.5f * std::tanh((x - 4.5f) / 1.5f);
        }
    };
    normalizeBand(fp.sub, rms0);
    normalizeBand(fp.lowMid, rms1);
    normalizeBand(fp.mid, rms2);
    normalizeBand(fp.high, rms3);

    // 9. Build composite ODF, Body ODF (no hi-hat air), and true Percussive Snare/Clap ODF
    //    (geometric co-occurrence of mid-body AND high-wire crack rejects warm piano/Rhodes chords
    //    and pure kicks while firing strongly on snares, claps, and rimshots!)
    fp.odf.resize(nFrames);
    fp.body.resize(nFrames);
    fp.snare.resize(nFrames);
    size_t activeCnt = 0;
    for (size_t f = 0; f < nFrames; ++f)
    {
        const float s0 = fp.sub[f];
        const float s1 = fp.lowMid[f];
        const float s2 = fp.mid[f];
        const float s3 = fp.high[f];
        fp.odf[f]   = 0.34f * s0 + 0.28f * s1 + 0.24f * s2 + 0.14f * s3;
        fp.body[f]  = 0.42f * s0 + 0.34f * s1 + 0.24f * s2;
        const float midBody = std::max(0.0f, 0.58f * s1 + 0.42f * s2 - 0.24f * s0);
        fp.snare[f] = std::sqrt(midBody * std::max(0.0f, s3));
        if (fp.odf[f] > 0.25f) ++activeCnt;
    }
    fp.odfActiveRatio = (double)activeCnt / (double)nFrames;
    return true;
}

struct PulseMetrics
{
    double bpm = 0.0;
    double bestPhi = 0.0;
    double pulseScore = 0.0;
    double pulseContrast = 0.0;
    double hybridScore = 0.0;
    double acfRatio = 0.0;      // acf(L) / acf(0)

    // Parity metrics (split beats into even k=0,2,4.. vs odd k=1,3,5..)
    double bodyEven = 0.0, bodyOdd = 0.0;
    double subEven = 0.0,  subOdd = 0.0;
    double snareEven = 0.0, snareOdd = 0.0;
    double highEven = 0.0, highOdd = 0.0;

    // Offbeat ("&" = phi + 0.5*L) metrics
    double bodyOff = 0.0;
    double odfOff = 0.0;
};

// Evaluate Percival pulse-train phase alignment & drum parity metrics for one BPM candidate.
inline PulseMetrics evaluatePulseCandidate(double bpm, double hopRate,
                                           const std::vector<float>& odfBlur,
                                           const std::vector<float>& bodyBlur,
                                           const std::vector<float>& subBlur,
                                           const std::vector<float>& snareBlur,
                                           const std::vector<float>& highBlur,
                                           double meanOdfBlur)
{
    PulseMetrics pm;
    pm.bpm = bpm;
    const size_t n = odfBlur.size();
    const double L = hopRate * 60.0 / bpm;
    if (L < 8.0 || n < (size_t)(L * 2.5)) return pm;

    const int nSteps = std::max(12, std::min(160, (int)std::llround(L)));
    double bestSc = -1.0;
    double bestPhi = 0.0;
    for (int s = 0; s < nSteps; ++s)
    {
        const double phi = ((double)s / (double)nSteps) * L;
        double acc = 0.0;
        int cnt = 0;
        for (double pos = phi; pos < (double)(n - 2); pos += L)
        {
            acc += (double)sampleLinearF(odfBlur, pos);
            ++cnt;
        }
        const double sc = (cnt > 0) ? (acc / (double)cnt) : 0.0;
        if (sc > bestSc)
        {
            bestSc = sc;
            bestPhi = phi;
        }
    }

    pm.bestPhi = bestPhi;
    pm.pulseScore = bestSc;
    pm.pulseContrast = (meanOdfBlur > 1e-6) ? (bestSc / meanOdfBlur) : 0.0;

    // Measure Even vs Odd beat parity and half-beat "&" offbeat strength
    double bE = 0, bO = 0, sE = 0, sO = 0, snE = 0, snO = 0, hE = 0, hO = 0;
    double bOff = 0, oOff = 0;
    int cE = 0, cO = 0, cOff = 0;
    int k = 0;
    for (double pos = bestPhi; pos < (double)(n - 2); pos += L, ++k)
    {
        const double bv = (double)sampleLinearF(bodyBlur, pos);
        const double sv = (double)sampleLinearF(subBlur, pos);
        const double snv = (double)sampleLinearF(snareBlur, pos);
        const double hv = (double)sampleLinearF(highBlur, pos);
        if ((k & 1) == 0) { bE += bv; sE += sv; snE += snv; hE += hv; ++cE; }
        else              { bO += bv; sO += sv; snO += snv; hO += hv; ++cO; }

        const double offPos = pos + 0.5 * L;
        if (offPos < (double)(n - 2))
        {
            bOff += (double)sampleLinearF(bodyBlur, offPos);
            oOff += (double)sampleLinearF(odfBlur, offPos);
            ++cOff;
        }
    }
    if (cE > 0) { pm.bodyEven = bE / cE; pm.subEven = sE / cE; pm.snareEven = snE / cE; pm.highEven = hE / cE; }
    if (cO > 0) { pm.bodyOdd  = bO / cO; pm.subOdd  = sO / cO; pm.snareOdd  = snO / cO; pm.highOdd  = hO / cO; }
    if (cOff > 0) { pm.bodyOff = bOff / cOff; pm.odfOff = oOff / cOff; }
    return pm;
}

// Ellis (2007) Dynamic Programming beat tracker on smoothed ODF.
// Returns tracked beat positions in fractional hop indices.
inline std::vector<double> trackBeatsEllisDP(const std::vector<float>& odfBlur,
                                             const std::vector<float>& odfRaw,
                                             double beatPeriodHops,
                                             double tightnessScale = 165.0)
{
    std::vector<double> beats;
    const size_t n = odfBlur.size();
    if (n < 16 || beatPeriodHops < 6.0) return beats;

    // Normalize ODF RMS so tightness parameter is 100% scale-invariant
    double sq = 0.0;
    for (float v : odfBlur) sq += (double)(v * v);
    const double rms = std::sqrt(sq / (double)n);
    if (rms < 1e-6) return beats;
    const double invRms = 1.0 / rms;

    const int tauMin = std::max(4, (int)std::floor(beatPeriodHops * 0.55));
    const int tauMax = std::min((int)n - 1, (int)std::ceil(beatPeriodHops * 1.55));
    if (tauMax <= tauMin) return beats;

    // Precompute transition penalty table -alpha * (log(tau / L))^2
    std::vector<double> pen((size_t)(tauMax - tauMin + 1), 0.0);
    for (int tau = tauMin; tau <= tauMax; ++tau)
    {
        const double lr = std::log((double)tau / beatPeriodHops);
        pen[(size_t)(tau - tauMin)] = tightnessScale * lr * lr;
    }

    std::vector<double> cumScore(n, 0.0);
    std::vector<int> backPtr(n, -1);

    for (size_t t = 0; t < n; ++t)
    {
        const double localEv = (double)odfBlur[t] * invRms;
        double bestPrev = 0.0;
        int bestIdx = -1;

        if ((int)t >= tauMin)
        {
            bestPrev = -1e18;
            const int lim = std::min((int)t, tauMax);
            for (int tau = tauMin; tau <= lim; ++tau)
            {
                const int prev = (int)t - tau;
                const double cand = cumScore[(size_t)prev] - pen[(size_t)(tau - tauMin)];
                if (cand > bestPrev)
                {
                    bestPrev = cand;
                    bestIdx = prev;
                }
            }
            // Allow starting a fresh beat chain near the beginning of the clip
            if ((int)t < (int)std::ceil(beatPeriodHops * 1.35) && 0.0 > bestPrev)
            {
                bestPrev = 0.0;
                bestIdx = -1;
            }
        }
        cumScore[t] = localEv + bestPrev;
        backPtr[t] = bestIdx;
    }

    // Find best terminal beat in the trailing 1.45 beat periods
    const size_t tailStart = (n > (size_t)std::ceil(beatPeriodHops * 1.45))
        ? (n - (size_t)std::ceil(beatPeriodHops * 1.45)) : 0;
    size_t cur = tailStart;
    double bestEnd = -1e18;
    for (size_t t = tailStart; t < n; ++t)
    {
        if (cumScore[t] > bestEnd)
        {
            bestEnd = cumScore[t];
            cur = t;
        }
    }

    std::vector<int> rawIdx;
    while (cur < n)
    {
        rawIdx.push_back((int)cur);
        const int prev = backPtr[cur];
        if (prev < 0 || prev >= (int)cur) break;
        cur = (size_t)prev;
    }
    std::reverse(rawIdx.begin(), rawIdx.end());

    // Sub-hop parabolic peak polish on raw/blurred ODF within +/- 2 hops
    beats.reserve(rawIdx.size());
    for (int idx : rawIdx)
    {
        int bestK = idx;
        float bestV = odfRaw[(size_t)idx];
        const int lo = std::max(1, idx - 2);
        const int hi = std::min((int)n - 2, idx + 2);
        for (int k = lo; k <= hi; ++k)
        {
            if (odfRaw[(size_t)k] > bestV)
            {
                bestV = odfRaw[(size_t)k];
                bestK = k;
            }
        }
        double refined = (double)bestK;
        if (bestK > 0 && bestK + 1 < (int)n)
        {
            const double ym = (double)odfRaw[(size_t)(bestK - 1)];
            const double y0 = (double)odfRaw[(size_t)bestK];
            const double yp = (double)odfRaw[(size_t)(bestK + 1)];
            const double denom = ym - 2.0 * y0 + yp;
            if (denom < -1e-6)
                refined += clampD(0.5 * (ym - yp) / denom, -0.5, 0.5);
        }
        beats.push_back(refined);
    }
    return beats;
}

// Compute cosine distance (1 - cos) between two fixed-size non-negative feature vectors.
template <size_t D>
inline double cosineDistance(const std::array<double, D>& a, const std::array<double, D>& b)
{
    double dot = 0.0, na = 0.0, nb = 0.0;
    for (size_t i = 0; i < D; ++i)
    {
        dot += a[i] * b[i];
        na += a[i] * a[i];
        nb += b[i] * b[i];
    }
    const double denom = std::sqrt(na * nb);
    if (denom < 1e-9) return 0.0;
    return clampD(1.0 - dot / denom, 0.0, 1.0);
}

// Standardize vector to zero-mean, unit-std (returns 0s if variance is negligible,
// so uninformative cues like flat 4OTF kicks or drumless chords gracefully yield 0 weight!).
inline void zScoreFeatures(std::vector<double>& v, double minStd = 1e-4)
{
    if (v.size() < 4) { std::fill(v.begin(), v.end(), 0.0); return; }
    double mean = 0.0;
    for (double x : v) mean += x;
    mean /= (double)v.size();
    double var = 0.0;
    for (double x : v) { double d = x - mean; var += d * d; }
    const double sd = std::sqrt(var / (double)v.size());
    if (sd < minStd)
    {
        std::fill(v.begin(), v.end(), 0.0);
        return;
    }
    const double invSd = 1.0 / sd;
    for (double& x : v) x = clampD((x - mean) * invSd, -3.5, 3.5);
}

// Core analysis pipeline operating on extracted FeaturePack.
inline BeatAnalysisResult analyzeFeatures(const FeaturePack& fp, const BeatTrackerConfig& cfg)
{
    BeatAnalysisResult res;
    const size_t n = fp.nFrames;
    const double hopRate = fp.hopRate;
    const double minBpm = clampD(cfg.minBpm, 40.0, 120.0);
    const double maxBpm = clampD(cfg.maxBpm, minBpm + 20.0, 240.0);

    const double minLagD = hopRate * 60.0 / maxBpm;
    const double maxLagD = hopRate * 60.0 / minBpm;
    if (n < (size_t)(maxLagD * 1.6) || n < 120) return res;

    // -----------------------------------------------------------------------
    // 1. O(N log N) Multi-Band Autocorrelation + Zero-Padded Fourier Tempogram
    // -----------------------------------------------------------------------
    const size_t maxAcfLag = std::min(n - 16, (size_t)std::ceil(hopRate * 5.8));
    const size_t minFftSize = 8192; // 172.3 / 8192 = 0.021 Hz (~1.26 BPM bin spacing before interp)

    std::vector<double> acfComb, acfSub, acfLowMid, acfMid, acfHigh, xcorrKS;
    std::vector<float> dftMag;
    computeAcfFft(fp.odf,    maxAcfLag, acfComb, &dftMag, minFftSize);
    computeAcfFft(fp.sub,    maxAcfLag, acfSub,    nullptr, 4096);
    computeAcfFft(fp.lowMid, maxAcfLag, acfLowMid, nullptr, 4096);
    computeAcfFft(fp.mid,    maxAcfLag, acfMid,    nullptr, 4096);
    computeAcfFft(fp.high,   maxAcfLag, acfHigh,   nullptr, 4096);
    computeXcorrFft(fp.sub, fp.snare, maxAcfLag, xcorrKS);

    const size_t dftFftSize = (dftMag.size() > 1) ? ((dftMag.size() - 1) * 2) : 8192;

    // Combine composite ACF with Klapuri 4-band summed ACF
    std::vector<double> acf(maxAcfLag + 1, 0.0);
    for (size_t lag = 0; lag <= maxAcfLag; ++lag)
    {
        const double bandAcf = 0.34 * acfSub[lag] + 0.28 * acfLowMid[lag]
                             + 0.24 * acfMid[lag] + 0.14 * acfHigh[lag];
        acf[lag] = 0.55 * acfComb[lag] + 0.45 * bandAcf;
    }

    const double acfZero = std::max(1e-9, acf[0]);

    // Normalize curves across the plausible beat-lag window [minLag .. maxLag*2]
    const size_t normLo = std::max<size_t>(6, (size_t)std::floor(minLagD * 0.85));
    const size_t normHi = std::min(maxAcfLag, (size_t)std::ceil(maxLagD * 2.2));
    double maxAcf = 1e-9, maxSub = 1e-9, maxKS = 1e-9;
    for (size_t lag = normLo; lag <= normHi; ++lag)
    {
        if (acf[lag]     > maxAcf) maxAcf = acf[lag];
        if (acfSub[lag]  > maxSub) maxSub = acfSub[lag];
        if (xcorrKS[lag] > maxKS)  maxKS  = xcorrKS[lag];
    }

    // Also compute Hann-windowed zero-padded Fourier Tempogram magnitude for crisp spectral peaks!
    std::vector<float> winOdf(n, 0.0f);
    double meanOdf = 0.0;
    for (float v : fp.odf) meanOdf += (double)v;
    meanOdf /= (double)n;
    for (size_t i = 0; i < n; ++i)
    {
        const float w = 0.5f * (1.0f - (float)std::cos(kTwoPi * (double)i / (double)(n - 1)));
        winOdf[i] = (fp.odf[i] - (float)meanOdf) * w;
    }
    std::vector<double> dummyAcf;
    std::vector<float> dftWinMag;
    computeAcfFft(winOdf, 16, dummyAcf, &dftWinMag, dftFftSize);

    auto sampleDft = [&](double bpmCand) -> double {
        const double freqHz = bpmCand / 60.0;
        const double binF = freqHz * (double)dftFftSize / hopRate;
        if (binF < 1.0 || binF >= (double)(dftWinMag.size() - 2)) return 0.0;
        // 3-point local quadratic / linear envelope
        const size_t k0 = (size_t)binF;
        const double f = binF - (double)k0;
        const double lin = (double)dftWinMag[k0] * (1.0 - f) + (double)dftWinMag[k0 + 1] * f;
        const double kNear = std::round(binF);
        const size_t kn = (size_t)kNear;
        double quad = lin;
        if (kn >= 1 && kn + 1 < dftWinMag.size())
        {
            const double ym = (double)dftWinMag[kn - 1];
            const double y0 = (double)dftWinMag[kn];
            const double yp = (double)dftWinMag[kn + 1];
            const double d = binF - (double)kn;
            quad = y0 + 0.5 * d * (yp - ym) + 0.5 * d * d * (ym - 2.0 * y0 + yp);
        }
        return std::max(0.0, std::max(lin, quad));
    };

    // -----------------------------------------------------------------------
    // 2. Hybrid Tempogram Sweep (ACF Comb x Pure Fourier Tempogram)
    // -----------------------------------------------------------------------
    const int nGrid = (int)std::floor((maxBpm - minBpm) * 2.0) + 1; // 0.5 BPM grid
    std::vector<double> gridBpm((size_t)nGrid, 0.0);
    std::vector<double> gridAcf((size_t)nGrid, 0.0);
    std::vector<double> gridDft((size_t)nGrid, 0.0);
    std::vector<double> gridHyb((size_t)nGrid, 0.0);
    std::vector<double> gridPrior((size_t)nGrid, 0.0);

    double maxDftVal = 1e-9;
    for (int i = 0; i < nGrid; ++i)
    {
        const double b = minBpm + 0.5 * (double)i;
        gridBpm[(size_t)i] = b;
        const double d = sampleDft(b);
        gridDft[(size_t)i] = d;
        if (d > maxDftVal) maxDftVal = d;
    }

    auto evalAcfComb = [&](double bpmCand) -> double {
        const double L = hopRate * 60.0 / bpmCand;
        double acc = 0.0, wSum = 0.0;
        auto addTine = [&](double mult, double w) {
            const double pos = L * mult;
            if (pos >= 4.0 && pos < (double)(maxAcfLag - 2))
            {
                acc += w * std::max(0.0, samplePeak(acf, pos, 0.9) / maxAcf);
                wSum += w;
            }
        };
        addTine(1.0, 1.10);
        addTine(2.0, 1.00);
        addTine(3.0, 0.45);
        addTine(4.0, 0.90);
        if (wSum < 1.5) return 0.0;
        double comb = acc / wSum;

        // Add mild reinforcement for 2-beat sub-kick periodicity & 1-beat kick->snare backbeat
        double ks = 0.0, low2 = 0.0;
        if (L >= 4.0 && L < (double)(maxAcfLag - 2))
            ks = std::max(0.0, samplePeak(xcorrKS, L, 1.1) / maxKS);
        if (2.0 * L < (double)(maxAcfLag - 2))
            low2 = std::max(0.0, samplePeak(acfSub, 2.0 * L, 1.1) / maxSub);

        return comb + 0.14 * ks + 0.10 * low2;
    };

    const double invPref = 1.0 / std::max(50.0, cfg.preferredBpm);
    const double inv2Sig2 = 1.0 / (2.0 * cfg.priorWidthOctaves * cfg.priorWidthOctaves);
    double maxHybRaw = 1e-9;

    for (int i = 0; i < nGrid; ++i)
    {
        const double b = gridBpm[(size_t)i];
        const double a = evalAcfComb(b);
        const double d = gridDft[(size_t)i] / maxDftVal;
        gridAcf[(size_t)i] = a;
        // Geometric mean of ACF Comb and Fourier Tempogram suppresses 2x, 0.5x, AND 2/3x ghosts!
        // Include a tiny floor (0.06) on DFT so heavily syncopated one-drop grooves aren't zeroed out.
        const double hyb = std::pow(std::max(0.0, a), 0.58) * std::pow(std::max(0.0, d + 0.06), 0.42);
        gridHyb[(size_t)i] = hyb;
        if (hyb > maxHybRaw) maxHybRaw = hyb;

        const double lr = std::log2(b * invPref);
        const double prior = 0.72 + 0.28 * std::exp(-(lr * lr) * inv2Sig2);
        gridPrior[(size_t)i] = hyb * prior;
    }

    // Measure hybrid tempogram prominence (peak-to-median ratio -> rejects random bursts/noise!)
    std::vector<double> hybSorted = gridHyb;
    std::sort(hybSorted.begin(), hybSorted.end());
    const double medianHyb = hybSorted[hybSorted.size() / 2];
    const double hybProminence = (medianHyb > 1e-9) ? (maxHybRaw / medianHyb) : 0.0;

    // -----------------------------------------------------------------------
    // 3. Extract Top-K Peaks + Explicit Octave Relatives & Run Percival Pulse Evaluation
    // -----------------------------------------------------------------------
    std::vector<int> peakIdx;
    for (int i = 1; i + 1 < nGrid; ++i)
    {
        if (gridPrior[(size_t)i] >= gridPrior[(size_t)(i - 1)] &&
            gridPrior[(size_t)i] >= gridPrior[(size_t)(i + 1)] &&
            gridPrior[(size_t)i] > 0.15 * maxHybRaw)
        {
            peakIdx.push_back(i);
        }
    }
    std::sort(peakIdx.begin(), peakIdx.end(), [&](int a, int b) {
        return gridPrior[(size_t)a] > gridPrior[(size_t)b];
    });

    std::vector<double> candBpms;
    auto pushUniqueCand = [&](double b) {
        if (b < minBpm || b > maxBpm) return;
        for (double ex : candBpms)
            if (std::fabs(ex - b) / ex < 0.03) return;
        candBpms.push_back(b);
    };

    for (int idx : peakIdx)
    {
        if (candBpms.size() >= 6) break;
        pushUniqueCand(gridBpm[(size_t)idx]);
    }
    if (candBpms.empty()) return res;

    // Always include 0.5x and 2.0x octave relatives of the top 2 peaks so we test them head-to-head!
    const size_t nPrimary = std::min<size_t>(2, candBpms.size());
    for (size_t i = 0; i < nPrimary; ++i)
    {
        const double b = candBpms[i];
        pushUniqueCand(b * 0.5);
        pushUniqueCand(b * 2.0);
    }

    // Pre-blur onset curves with Gaussian kernel (~15 ms sigma) for pulse-train & DP evaluation
    const double blurSigma = std::max(1.2, 0.015 * hopRate);
    std::vector<float> odfBlur, bodyBlur, subBlur, snareBlur, highBlur;
    gaussianBlur(fp.odf,   blurSigma, odfBlur);
    gaussianBlur(fp.body,  blurSigma, bodyBlur);
    gaussianBlur(fp.sub,   blurSigma, subBlur);
    gaussianBlur(fp.snare, blurSigma, snareBlur);
    gaussianBlur(fp.high,  blurSigma, highBlur);

    double meanOdfBlur = 0.0;
    for (float v : odfBlur) meanOdfBlur += (double)v;
    meanOdfBlur /= (double)odfBlur.size();

    auto lookupHyb = [&](double b) -> double {
        const double idxF = (b - minBpm) * 2.0;
        return sampleLinear(gridHyb, clampD(idxF, 0.0, (double)(nGrid - 1)));
    };

    std::vector<PulseMetrics> evaluated;
    evaluated.reserve(candBpms.size());
    for (double b : candBpms)
    {
        PulseMetrics pm = evaluatePulseCandidate(b, hopRate, odfBlur, bodyBlur, subBlur, snareBlur, highBlur, meanOdfBlur);
        pm.hybridScore = lookupHyb(b) / maxHybRaw;
        const double L = hopRate * 60.0 / b;
        pm.acfRatio = std::max(0.0, samplePeak(acf, L, 1.0) / acfZero);
        evaluated.push_back(pm);
    }

    // Score each candidate combining Hybrid Tempogram + Percival Pulse Alignment + Perceptual Prior
    auto totalCandidateScore = [&](const PulseMetrics& pm) -> double {
        const double lr = std::log2(pm.bpm * invPref);
        const double prior = 0.78 + 0.22 * std::exp(-(lr * lr) * inv2Sig2);
        const double pulseNorm = clampD((pm.pulseContrast - 1.0) / 2.0, 0.0, 1.5);
        return (0.58 * pm.hybridScore + 0.42 * pulseNorm) * prior;
    };

    std::sort(evaluated.begin(), evaluated.end(), [&](const PulseMetrics& a, const PulseMetrics& b) {
        return totalCandidateScore(a) > totalCandidateScore(b);
    });

    for (size_t i = 0; i < std::min<size_t>(3, evaluated.size()); ++i)
        res.topCandidatesBpm[i] = (float)evaluated[i].bpm;

    PulseMetrics best = evaluated[0];

    // -----------------------------------------------------------------------
    // 4. Drum Backbeat & Body-Parity Octave Disambiguation (Slow vs Fast = 2x)
    //    Mathematically separates:
    //      - 70-95 BPM boom-bap/R&B with 8th/16th hi-hats (body energy concentrated on 1 parity)
    //      - 118-175 BPM house/techno/rock/pop/DnB (strong body on BOTH parities: K+K or K+Snare!)
    // -----------------------------------------------------------------------
    auto resolveOctavePair = [&](const PulseMetrics& slow, const PulseMetrics& fast) -> bool {
        // Returns true if FAST (2x) should win, false if SLOW (1x) should win.
        const double slotA = std::max(fast.bodyEven, fast.bodyOdd);
        const double slotB = std::min(fast.bodyEven, fast.bodyOdd);
        const double parityRatio = (slotA > 1e-6) ? (slotB / slotA) : 0.0;

        // Check classic 4/4 Kick-on-1&3 / Snare-on-2&4 alternation at FAST tempo:
        // Kick dominates one parity while Snare dominates the OPPOSITE parity!
        const bool ksAltA = (fast.subEven > fast.subOdd * 1.25 + 0.08) &&
                            (fast.snareOdd > fast.snareEven * 1.25 + 0.08);
        const bool ksAltB = (fast.subOdd > fast.subEven * 1.25 + 0.08) &&
                            (fast.snareEven > fast.snareOdd * 1.25 + 0.08);
        const bool kickSnareAlternating = ksAltA || ksAltB;

        // Check 4-on-the-floor kick on BOTH parities at FAST tempo
        const double subMin = std::min(fast.subEven, fast.subOdd);
        const double subMax = std::max(fast.subEven, fast.subOdd);
        const bool fourOnFloor = (subMax > 0.25) && (subMin >= 0.62 * subMax);

        // Even/odd averages can hide a missing subdivision: a loud syncopated
        // accent every other offbeat can look like a complete fast backbeat.
        // Require a repeated empty slot, two solid slow beats and real support
        // for the slow tempo. A skipped kick with two regular snares (DnB)
        // is not the same pattern.
        if (slow.pulseContrast >= 1.5 && slow.hybridScore >= 0.45 * fast.hybridScore)
        {
            double strength[4]{}, bass[4]{};
            int hits[4]{};
            const double period = hopRate * 60.0 / fast.bpm;
            const double radius = 0.020 * hopRate;
            int i = 0;
            for (double t = fast.bestPhi; t + radius < n - 2; t += period, ++i)
            {
                if (t < radius) continue;
                const int slot = i % 4;
                auto localPeak = [&](const std::vector<float>& band) {
                    return std::max({sampleLinearF(band, t - radius), sampleLinearF(band, t),
                                     sampleLinearF(band, t + radius)});
                };
                strength[slot] += localPeak(bodyBlur) + 0.5 * localPeak(highBlur);
                bass[slot] += localPeak(subBlur);
                ++hits[slot];
            }
            if (*std::min_element(hits, hits + 4) >= 2)
            {
                for (int j = 0; j < 4; ++j)
                {
                    strength[j] /= hits[j];
                    bass[j] /= hits[j];
                }
                const int gap = (int)(std::min_element(strength, strength + 4) - strength);
                const int first = (gap + 1) % 4, second = (gap + 3) % 4, accent = (gap + 2) % 4;
                const double weakerBeat = std::min(strength[first], strength[second]);
                if (strength[gap] < 0.35 * std::min(weakerBeat, strength[accent]) &&
                    weakerBeat > 0.40 * std::max(strength[first], strength[second]) &&
                    bass[first] + bass[second] > bass[gap] + bass[accent])
                    return false;
            }
        }

        // If FAST tempo has strong hi-hat-only offbeats (low body parity ratio, no K/S alternation, no 4OTF):
        // it is an 8th-note hi-hat octave lock -> MUST choose SLOW!
        if (!fourOnFloor && !kickSnareAlternating && parityRatio < 0.48)
            return false;

        // If FAST tempo has genuine 4-on-the-floor kicks OR clean Kick-Snare alternation AND solid pulse:
        if ((fourOnFloor || kickSnareAlternating) && fast.pulseContrast >= 1.25 && fast.hybridScore >= 0.42)
        {
            // Guard against doubling genuinely slow ballads or halftime trap if fast > 178 BPM
            if (fast.bpm <= 178.0 && slow.bpm < 95.0)
                return true;
            if (fast.bpm <= 145.0)
                return true;
        }

        // If body energy is strongly balanced across both parities (e.g. piano/guitar chords on every beat),
        // prefer the candidate closer to the perceptual center with strong hybrid + pulse support.
        if (parityRatio >= 0.65 && fast.bpm <= 155.0 && fast.hybridScore >= 0.60 * slow.hybridScore)
            return true;

        // Otherwise default to whichever had the higher combined score
        return totalCandidateScore(fast) > totalCandidateScore(slow);
    };

    // Check against half-tempo relative
    if (best.bpm * 0.5 >= minBpm)
    {
        PulseMetrics slow = evaluatePulseCandidate(best.bpm * 0.5, hopRate, odfBlur, bodyBlur, subBlur, snareBlur, highBlur, meanOdfBlur);
        slow.hybridScore = lookupHyb(slow.bpm) / maxHybRaw;
        slow.acfRatio = std::max(0.0, samplePeak(acf, hopRate * 60.0 / slow.bpm, 1.0) / acfZero);
        if (!resolveOctavePair(slow, best))
            best = slow;
    }
    // Check against double-tempo relative
    if (best.bpm * 2.0 <= maxBpm)
    {
        PulseMetrics fast = evaluatePulseCandidate(best.bpm * 2.0, hopRate, odfBlur, bodyBlur, subBlur, snareBlur, highBlur, meanOdfBlur);
        fast.hybridScore = lookupHyb(fast.bpm) / maxHybRaw;
        fast.acfRatio = std::max(0.0, samplePeak(acf, hopRate * 60.0 / fast.bpm, 1.0) / acfZero);
        if (resolveOctavePair(best, fast))
            best = fast;
    }

    // -----------------------------------------------------------------------
    // 5. Fine 0.05 BPM Continuous Refinement (Pulse-Train + Multi-Bar ACF Comb)
    // -----------------------------------------------------------------------
    double refinedBpm = best.bpm;
    if (cfg.refineSubFrame)
    {
        // Sweep +/- 1.4 BPM in 0.05 BPM steps using exact fractional multi-bar comb + pulse alignment
        double bestFineScore = -1.0;
        for (int step = -28; step <= 28; ++step)
        {
            const double cand = clampD(best.bpm + (double)step * 0.05, minBpm, maxBpm);
            const double L = hopRate * 60.0 / cand;
            // Multi-bar ACF comb up to 8 beats (2 full bars gives 2x sharper tempo peak!)
            double comb = 0.0, wSum = 0.0;
            const double mults[6]   = { 1.0, 2.0, 3.0, 4.0, 6.0, 8.0 };
            const double weights[6] = { 1.0, 1.05, 0.45, 1.15, 0.50, 0.90 };
            for (int m = 0; m < 6; ++m)
            {
                const double pos = L * mults[m];
                if (pos >= 4.0 && pos < (double)(maxAcfLag - 1))
                {
                    comb += weights[m] * sampleLinear(acf, pos);
                    wSum += weights[m];
                }
            }
            if (wSum > 0.0) comb /= wSum;
            if (comb > bestFineScore)
            {
                bestFineScore = comb;
                refinedBpm = cand;
            }
        }
    }

    // -----------------------------------------------------------------------
    // 6. Ellis (2007) Dynamic Programming Beat Tracking + Offbeat Guard
    // -----------------------------------------------------------------------
    const double Lrefined = hopRate * 60.0 / refinedBpm;
    std::vector<double> beatHops = trackBeatsEllisDP(odfBlur, fp.odf, Lrefined, 165.0);

    // Offbeat ("&") half-beat verification: ensure beats aren't locked 0.5 beats off onto open hats!
    if (beatHops.size() >= 4)
    {
        double subOn = 0.0, bodyOn = 0.0, subHalf = 0.0, bodyHalf = 0.0;
        int cnt = 0;
        for (double bh : beatHops)
        {
            const double halfBh = bh + 0.5 * Lrefined;
            if (halfBh < (double)(n - 2))
            {
                subOn    += (double)sampleLinearF(subBlur, bh);
                bodyOn   += (double)sampleLinearF(bodyBlur, bh);
                subHalf  += (double)sampleLinearF(subBlur, halfBh);
                bodyHalf += (double)sampleLinearF(bodyBlur, halfBh);
                ++cnt;
            }
        }
        if (cnt >= 3 && (subHalf > subOn * 1.22 + 0.08) && (bodyHalf >= bodyOn * 0.88))
        {
            // Shift beat grid by +0.5 beat and re-snap locally to raw ODF peak within +/- 2 hops
            std::vector<double> shifted;
            shifted.reserve(beatHops.size());
            if (beatHops[0] >= 0.5 * Lrefined + 2.0)
                shifted.push_back(beatHops[0] - 0.5 * Lrefined);
            for (double bh : beatHops)
            {
                const double nb = bh + 0.5 * Lrefined;
                if (nb < (double)(n - 2)) shifted.push_back(nb);
            }
            for (double& bh : shifted)
            {
                const int c = (int)std::llround(bh);
                int bestK = c;
                float bestV = -1.0f;
                for (int k = std::max(1, c - 3); k <= std::min((int)n - 2, c + 3); ++k)
                {
                    if (fp.body[(size_t)k] > bestV) { bestV = fp.body[(size_t)k]; bestK = k; }
                }
                bh = (double)bestK;
            }
            beatHops = std::move(shifted);
        }
    }

    // Refine BPM via Huber-trimmed linear regression over tracked beats (when >= 8 steady beats)
    double beatRegularity = 0.0;
    if (beatHops.size() >= 6)
    {
        std::vector<double> ibis;
        ibis.reserve(beatHops.size() - 1);
        int goodIbi = 0;
        for (size_t i = 1; i < beatHops.size(); ++i)
        {
            const double d = beatHops[i] - beatHops[i - 1];
            ibis.push_back(d);
            if (std::fabs(d - Lrefined) <= 0.12 * Lrefined) ++goodIbi;
        }
        beatRegularity = (double)goodIbi / (double)ibis.size();

        if (cfg.refineSubFrame && beatHops.size() >= 8 && beatRegularity >= 0.72)
        {
            // Robust least-squares line fit t_k = a + b * k (2-pass Huber weight trimming)
            const size_t M = beatHops.size();
            std::vector<double> w(M, 1.0);
            double slope = Lrefined, intercept = beatHops[0];
            for (int iter = 0; iter < 3; ++iter)
            {
                double sw = 0, sk = 0, st = 0, skk = 0, skt = 0;
                for (size_t k = 0; k < M; ++k)
                {
                    const double wk = w[k];
                    sw += wk; sk += wk * (double)k; st += wk * beatHops[k];
                    skk += wk * (double)k * (double)k; skt += wk * (double)k * beatHops[k];
                }
                const double det = sw * skk - sk * sk;
                if (det > 1e-9)
                {
                    slope = (sw * skt - sk * st) / det;
                    intercept = (st - slope * sk) / sw;
                }
                for (size_t k = 0; k < M; ++k)
                {
                    const double err = std::fabs(beatHops[k] - (intercept + slope * (double)k));
                    w[k] = (err <= 3.0) ? 1.0 : (3.0 / err);
                }
            }
            const double regBpm = hopRate * 60.0 / std::max(1.0, slope);
            // Blend regression BPM with ACF fine BPM when they agree within 1.5%
            if (std::fabs(regBpm - refinedBpm) / refinedBpm <= 0.015)
                refinedBpm = 0.55 * regBpm + 0.45 * refinedBpm;
        }
    }

    // -----------------------------------------------------------------------
    // 7. Honest Confidence Calculation & Ambient/Speech/Noise Rejection
    // -----------------------------------------------------------------------
    const double finalL = hopRate * 60.0 / refinedBpm;
    const PulseMetrics finalPm = evaluatePulseCandidate(refinedBpm, hopRate, odfBlur, bodyBlur, subBlur, snareBlur, highBlur, meanOdfBlur);
    const double finalAcfRatio = std::max(0.0, samplePeak(acf, finalL, 1.0) / acfZero);

    // Three independent periodicity checks (all must be healthy for rhythmic audio!)
    const double cAcf   = clampD((finalAcfRatio - 0.08) / 0.30, 0.0, 1.0);
    const double cProm  = clampD((hybProminence - 2.2) / 4.0,   0.0, 1.0);
    const double cPulse = clampD((finalPm.pulseContrast - 1.28) / 1.10, 0.0, 1.0);
    const double cReg   = clampD((beatRegularity - 0.50) / 0.45, 0.0, 1.0);

    // Geometric/weighted fusion: if ANY core metric says "not periodic", confidence drops sharply!
    const double rawConf = std::sqrt(cAcf * cPulse) * (0.55 + 0.45 * cProm) * (0.60 + 0.40 * cReg);
    res.confidence = clampF((float)rawConf, 0.0f, 1.0f);

    if (res.confidence < cfg.minConfidence || finalAcfRatio < 0.09 || finalPm.pulseContrast < 1.30 || beatHops.size() < 4)
    {
        res.valid = false;
        res.bpm = 0.0f;
        return res;
    }

    res.valid = true;
    res.bpm = clampF((float)(std::round(refinedBpm * 20.0) * 0.05), (float)minBpm, (float)maxBpm);
    res.beatPeriodSec = 60.0 / (double)res.bpm;

    // Convert tracked beats to timestamps (seconds from start of analyzed audio)
    res.beatTimesSec.reserve(beatHops.size());
    for (double bh : beatHops)
    {
        const double tSec = std::max(0.0, bh / hopRate + fp.frameCenterOffsetSec);
        res.beatTimesSec.push_back(tSec);
    }
    res.firstBeatSec = res.beatTimesSec.front();

    // -----------------------------------------------------------------------
    // 8. Multi-Cue Beat-Synchronous Downbeat ("The 1") Extraction
    //    Fuses:
    //      (a) 12-bin Chroma Harmonic Change (HCDF) between beat k-1 and beat k
    //      (b) 10-bin Sub-Bass Root-Note Change between beat k-1 and beat k
    //      (c) Kick (Sub) on 1 & 3 vs Snare/Backbeat on 2 & 4
    //      (d) Broadband downbeat onset accent (crash cymbals, chord stabs)
    //      (e) 4-beat bar self-similarity (chord progression / riff repeating at k+4)
    // -----------------------------------------------------------------------
    if (cfg.detectDownbeats && beatHops.size() >= 6)
    {
        const size_t M = beatHops.size();
        const int peakRad = std::max(2, (int)std::llround(0.022 * hopRate));

        auto localMaxAt = [&](const std::vector<float>& v, double hPos) -> double {
            const int c = (int)std::llround(hPos);
            double mx = 0.0;
            for (int d = -peakRad; d <= peakRad; ++d)
            {
                const int j = c + d;
                if (j >= 0 && j < (int)v.size() && (double)v[(size_t)j] > mx)
                    mx = (double)v[(size_t)j];
            }
            return mx;
        };

        std::vector<double> fSub(M, 0.0), fSnare(M, 0.0), fFull(M, 0.0);
        std::vector<std::array<double, 12>> beatChroma(M);
        std::vector<std::array<double, 10>> beatBass(M);

        for (size_t k = 0; k < M; ++k)
        {
            fSub[k]   = localMaxAt(fp.sub,   beatHops[k]);
            fSnare[k] = localMaxAt(fp.snare, beatHops[k]);
            fFull[k]  = localMaxAt(fp.odf,   beatHops[k]);

            // Beat-synchronous window: [beat_k + 15% .. beat_{k+1} - 10%] (clean harmonic sustain!)
            const double span = (k + 1 < M) ? (beatHops[k + 1] - beatHops[k]) : finalL;
            const size_t hA = (size_t)clampD(beatHops[k] + 0.12 * span, 0.0, (double)(n - 1));
            const size_t hB = (size_t)clampD(beatHops[k] + 0.90 * span, (double)(hA + 1), (double)n);

            beatChroma[k].fill(0.0);
            beatBass[k].fill(0.0);
            const double invLen = 1.0 / (double)std::max<size_t>(1, hB - hA);
            for (size_t h = hA; h < hB; ++h)
            {
                for (size_t c = 0; c < 12; ++c) beatChroma[k][c] += (double)fp.chroma[h][c] * invLen;
                for (size_t b = 0; b < 10; ++b) beatBass[k][b]   += (double)fp.bassSpec[h][b] * invLen;
            }
        }

        // Compute beat-to-beat Harmonic Change (Chroma distance weighted by chroma energy so chord
        // *entrances* on Beat 1 outscore chord *decays* into Beat 2!) & Bass Root Change
        std::vector<double> chromaNorm(M, 0.0);
        double meanChromaNorm = 0.0;
        for (size_t k = 0; k < M; ++k)
        {
            double s = 0.0;
            for (size_t c = 0; c < 12; ++c) s += beatChroma[k][c] * beatChroma[k][c];
            chromaNorm[k] = std::sqrt(s);
            meanChromaNorm += chromaNorm[k];
        }
        meanChromaNorm /= (double)std::max<size_t>(1, M);

        std::vector<double> fHarm(M, 0.0), fBassChg(M, 0.0);
        for (size_t k = 1; k < M; ++k)
        {
            const double hc1 = cosineDistance(beatChroma[k - 1], beatChroma[k]);
            const double bc1 = cosineDistance(beatBass[k - 1],   beatBass[k]);
            const double energyWeight = (meanChromaNorm > 1e-6)
                ? clampD(chromaNorm[k] / meanChromaNorm, 0.20, 1.60) : 1.0;
            fHarm[k] = hc1 * energyWeight;
            fBassChg[k] = bc1;
        }
        // Estimate k=0 from k=4 if available so first beat doesn't bias against phase 0
        if (M > 4)
        {
            fHarm[0] = fHarm[4];
            fBassChg[0] = fBassChg[4];
        }

        // Standardize all 5 cues (any constant/uninformative cue automatically becomes 0!)
        zScoreFeatures(fSub,     0.06);
        zScoreFeatures(fSnare,   0.06);
        zScoreFeatures(fFull,    0.06);
        zScoreFeatures(fHarm,    0.012);
        zScoreFeatures(fBassChg, 0.012);

        // Score all 4 possible 4/4 bar phases b in {0, 1, 2, 3}
        std::array<double, 4> phaseScore{ 0.0, 0.0, 0.0, 0.0 };
        for (int b = 0; b < 4; ++b)
        {
            double acc = 0.0;
            int cnt = 0;
            for (size_t k = (size_t)b; k + 3 < M; k += 4)
            {
                // 1. Backbeat separation ({1, 3} vs {2, 4}):
                const double drumBackbeat =
                    + 1.35 * fSub[k]       // Beat 1: primary kick anchor
                    + 0.75 * fSub[k + 2]   // Beat 3: secondary kick
                    - 0.65 * fSub[k + 1]   // Beat 2: not primary kick
                    - 0.65 * fSub[k + 3]   // Beat 4: not primary kick
                    + 1.15 * fSnare[k + 1] // Beat 2: snare/clap backbeat
                    + 1.15 * fSnare[k + 3] // Beat 4: snare/clap backbeat
                    - 0.60 * fSnare[k]     // Beat 1: not snare backbeat
                    - 0.40 * fSnare[k + 2];

                // 2. Beat-1 vs Beat-3 Harmonic & Bass Change Anchor (the killer cue for 4OTF & real music!):
                const double harmonicAnchor =
                    + 2.25 * fHarm[k]          // Chord changes overwhelmingly on Beat 1!
                    + 0.20 * fHarm[k + 2]      // Secondary harmonic change possible on Beat 3
                    - 0.75 * fHarm[k + 1]      // Rare on Beat 2
                    - 0.75 * fHarm[k + 3]      // Rare on Beat 4
                    + 1.25 * fBassChg[k]       // Bass root moves on Beat 1!
                    - 0.35 * fBassChg[k + 1]
                    - 0.35 * fBassChg[k + 3];

                // 3. Downbeat general energy accent (crash cymbal, chord stab, vocal/phrase start)
                const double accentAnchor =
                    + 0.80 * fFull[k]
                    - 0.25 * fFull[k + 1]
                    - 0.25 * fFull[k + 3];

                acc += drumBackbeat + harmonicAnchor + accentAnchor;
                ++cnt;
            }
            if (cnt > 0) phaseScore[(size_t)b] = acc / (double)cnt;
        }

        int bestB = 0;
        double bestVal = -1e18;
        double secondVal = -1e18;
        for (int b = 0; b < 4; ++b)
        {
            if (phaseScore[(size_t)b] > bestVal)
            {
                secondVal = bestVal;
                bestVal = phaseScore[(size_t)b];
                bestB = b;
            }
            else if (phaseScore[(size_t)b] > secondVal)
            {
                secondVal = phaseScore[(size_t)b];
            }
        }

        const double margin = bestVal - secondVal;
        res.downbeatPhase = bestB;
        res.downbeatConfidence = clampF((float)(margin / 2.2), 0.0f, 1.0f);
        res.downbeatValid = (margin > 0.22);

        for (size_t k = (size_t)bestB; k < M; k += 4)
            res.downbeatTimesSec.push_back(res.beatTimesSec[k]);
        if (!res.downbeatTimesSec.empty())
            res.firstDownbeatSec = res.downbeatTimesSec.front();
    }

    return res;
}

} // namespace detail

// ---------------------------------------------------------------------------
// Public API Overloads
// ---------------------------------------------------------------------------

// Analyze a flat mono float buffer.
inline BeatAnalysisResult analyzeBeats(const float* mono, size_t numFrames,
                                       double sampleRate,
                                       const BeatTrackerConfig& cfg = BeatTrackerConfig{})
{
    if (!mono || numFrames < 2048 || sampleRate < 8000.0) return BeatAnalysisResult{};
    const size_t maxFrames = (size_t)std::llround(cfg.maxAnalysisSeconds * sampleRate);
    const size_t useFrames = std::min(numFrames, std::max<size_t>(4096, maxFrames));
    std::vector<float> buf(mono, mono + useFrames);

    detail::FeaturePack fp;
    if (!detail::extractFeaturesFromMono(buf, sampleRate, fp))
        return BeatAnalysisResult{};
    return detail::analyzeFeatures(fp, cfg);
}

// Analyze split stereo float buffers.
inline BeatAnalysisResult analyzeBeatsStereo(const float* left, const float* right, size_t numFrames,
                                             double sampleRate,
                                             const BeatTrackerConfig& cfg = BeatTrackerConfig{})
{
    if (!left || numFrames < 2048 || sampleRate < 8000.0) return BeatAnalysisResult{};
    const size_t maxFrames = (size_t)std::llround(cfg.maxAnalysisSeconds * sampleRate);
    const size_t useFrames = std::min(numFrames, std::max<size_t>(4096, maxFrames));
    std::vector<float> buf(useFrames);
    if (right)
    {
        for (size_t i = 0; i < useFrames; ++i) buf[i] = 0.5f * (left[i] + right[i]);
    }
    else
    {
        for (size_t i = 0; i < useFrames; ++i) buf[i] = left[i];
    }

    detail::FeaturePack fp;
    if (!detail::extractFeaturesFromMono(buf, sampleRate, fp))
        return BeatAnalysisResult{};
    return detail::analyzeFeatures(fp, cfg);
}

// Analyze interleaved stereo int16 PCM (flat when ringCapFrames == 0, or circular ring buffer).
inline BeatAnalysisResult analyzeBeatsInt16(const int16_t* interleaved, size_t numFrames,
                                            uint64_t ringStartAbs, size_t ringCapFrames,
                                            double sampleRate,
                                            const BeatTrackerConfig& cfg = BeatTrackerConfig{})
{
    if (!interleaved || numFrames < 2048 || sampleRate < 8000.0) return BeatAnalysisResult{};
    const size_t maxFrames = (size_t)std::llround(cfg.maxAnalysisSeconds * sampleRate);
    const size_t useFrames = std::min(numFrames, std::max<size_t>(4096, maxFrames));
    std::vector<float> buf(useFrames);
    constexpr float kInv = 0.5f / 32768.0f;

    if (ringCapFrames > 0)
    {
        const uint64_t cap = (uint64_t)ringCapFrames;
        for (size_t i = 0; i < useFrames; ++i)
        {
            const size_t idx = (size_t)((ringStartAbs + (uint64_t)i) % cap) * 2;
            buf[i] = ((float)interleaved[idx] + (float)interleaved[idx + 1]) * kInv;
        }
    }
    else
    {
        for (size_t i = 0; i < useFrames; ++i)
        {
            buf[i] = ((float)interleaved[i * 2] + (float)interleaved[i * 2 + 1]) * kInv;
        }
    }

    detail::FeaturePack fp;
    if (!detail::extractFeaturesFromMono(buf, sampleRate, fp))
        return BeatAnalysisResult{};
    return detail::analyzeFeatures(fp, cfg);
}

// ---------------------------------------------------------------------------
// Universal Beat/Downbeat Window Alignment (for Samplers & Loopers)
// ---------------------------------------------------------------------------
// Aligns [startAbs, endAbs] in a circular stereo int16 history buffer onto the closest prior
// Beat 1 ("The 1") - or within +22% of a beat forward if the user tapped just before Beat 1.
// When knownBpm is provided (> 40), constrains tempo search tightly (+/- 3%) around knownBpm
// so the beat grid stays synchronized with the user's chosen/detected BPM!
// When allowFullBarShift is false (e.g. surgical zoom), snaps to the closest single beat.
inline GridAlignResult alignWindowToBeatGrid(const int16_t* ringInterleaved, size_t ringCapFrames,
                                             uint64_t startAbs, uint64_t endAbs,
                                             uint64_t oldestAbs, uint64_t totalWritten,
                                             double knownBpm, double sampleRate,
                                             bool allowFullBarShift = true)
{
    GridAlignResult out;
    out.startAbs = startAbs;
    out.endAbs = endAbs;
    if (!ringInterleaved || ringCapFrames == 0 || sampleRate < 8000.0) return out;
    if (endAbs <= startAbs + 4096) return out;

    const uint64_t grabFrames = endAbs - startAbs;
    const double safeBpm = (knownBpm >= 45.0 && knownBpm <= 210.0) ? knownBpm : 108.0;
    const double beatFrames = (60.0 / safeBpm) * sampleRate;
    const double barFrames = 4.0 * beatFrames;

    // Look back 1.35 bars so we cleanly capture the prior Beat 1 and preceding harmonic context!
    const uint64_t lookback = allowFullBarShift
        ? (uint64_t)std::llround(barFrames * 1.35)
        : (uint64_t)std::llround(beatFrames * 0.85);
    const uint64_t lookahead = (uint64_t)std::llround(beatFrames * 0.65);

    const uint64_t anaStart = (startAbs > oldestAbs + lookback) ? (startAbs - lookback) : oldestAbs;
    uint64_t anaEnd = std::min<uint64_t>(totalWritten, endAbs + lookahead);
    // Cap analysis span to ~16 s while keeping startAbs well inside
    const uint64_t maxSpan = (uint64_t)std::llround(16.0 * sampleRate);
    if (anaEnd > anaStart + maxSpan)
        anaEnd = anaStart + maxSpan;
    if (anaEnd <= anaStart + (uint64_t)(beatFrames * 3.5)) return out;

    const size_t anaFrames = (size_t)(anaEnd - anaStart);
    BeatTrackerConfig cfg;
    if (knownBpm >= 45.0 && knownBpm <= 210.0)
    {
        // Constrain tightly around the caller's chosen/detected BPM so we align strictly to their grid
        cfg.minBpm = std::max(45.0, knownBpm * 0.94);
        cfg.maxBpm = std::min(210.0, knownBpm * 1.06);
        cfg.preferredBpm = knownBpm;
        cfg.priorWidthOctaves = 0.08;
    }
    cfg.maxAnalysisSeconds = 17.0;
    cfg.detectDownbeats = true;
    cfg.refineSubFrame = true;

    const BeatAnalysisResult ba = analyzeBeatsInt16(ringInterleaved, anaFrames, anaStart, ringCapFrames, sampleRate, cfg);
    out.confidence = (double)ba.confidence;
    out.refinedBpm = (double)ba.bpm;
    if (!ba.valid || ba.beatTimesSec.size() < 4)
        return out;

    const uint64_t maxAllowedStart = (totalWritten > grabFrames) ? (totalWritten - grabFrames) : oldestAbs;
    bool found = false;
    uint64_t chosenAbs = startAbs;

    if (allowFullBarShift && ba.downbeatValid && !ba.downbeatTimesSec.empty())
    {
        const uint64_t forwardSlack = (uint64_t)std::llround(beatFrames * 0.22);
        const uint64_t ceilingAbs = std::min<uint64_t>(maxAllowedStart, startAbs + forwardSlack);

        // Closest prior Beat 1 (<= startAbs + 22% beat)
        for (double tSec : ba.downbeatTimesSec)
        {
            const uint64_t candAbs = anaStart + (uint64_t)std::llround(tSec * sampleRate);
            if (candAbs < oldestAbs || candAbs > maxAllowedStart) continue;
            if (candAbs <= ceilingAbs)
            {
                chosenAbs = candAbs;
                found = true;
            }
        }
        // Edge case: user is near the very beginning of buffer -> take earliest valid Beat 1 within 1 bar
        if (!found)
        {
            for (double tSec : ba.downbeatTimesSec)
            {
                const uint64_t candAbs = anaStart + (uint64_t)std::llround(tSec * sampleRate);
                if (candAbs >= oldestAbs && candAbs <= maxAllowedStart && candAbs <= startAbs + (uint64_t)barFrames)
                {
                    chosenAbs = candAbs;
                    found = true;
                    break;
                }
            }
        }
        out.downbeatLocked = found;
    }

    // Fallback (or surgical zoom): lock to nearest beat within +/- 50% of a beat
    if (!found)
    {
        const double maxDist = beatFrames * 0.55;
        double bestDist = maxDist + 1.0;
        for (double tSec : ba.beatTimesSec)
        {
            const uint64_t candAbs = anaStart + (uint64_t)std::llround(tSec * sampleRate);
            if (candAbs < oldestAbs || candAbs > maxAllowedStart) continue;
            const double dist = std::fabs((double)candAbs - (double)startAbs);
            if (dist < bestDist)
            {
                bestDist = dist;
                chosenAbs = candAbs;
                found = true;
            }
        }
        out.downbeatLocked = false;
    }

    if (!found) return out;

    // Micro-polish onto the exact attack lead-in within +/- 18 ms (2 ms hops, 1.5 ms pre-roll)
    {
        const uint64_t radius = (uint64_t)std::llround(0.018 * sampleRate);
        const uint32_t hop = std::max<uint32_t>(32, (uint32_t)std::llround(sampleRate * 0.002));
        const uint64_t s0 = (chosenAbs > oldestAbs + radius) ? (chosenAbs - radius) : oldestAbs;
        const uint64_t s1 = std::min<uint64_t>(totalWritten, chosenAbs + radius);
        if (s1 > s0 + hop * 4)
        {
            const size_t nH = (size_t)((s1 - s0) / hop);
            std::vector<float> env(nH, 0.0f);
            for (size_t h = 0; h < nH; ++h)
            {
                double sq = 0.0;
                const uint64_t base = s0 + (uint64_t)h * hop;
                for (uint32_t k = 0; k < hop; ++k)
                {
                    const size_t idx = (size_t)((base + k) % (uint64_t)ringCapFrames) * 2;
                    const float m = 0.5f * ((float)ringInterleaved[idx] + (float)ringInterleaved[idx + 1]) * (1.0f / 32768.0f);
                    sq += (double)(m * m);
                }
                env[h] = std::log1p(24.0f * std::sqrt((float)(sq / (double)hop)));
            }
            float avgD = 0.0f, bestD = 0.0f;
            size_t bestH = 0;
            for (size_t h = 1; h < nH; ++h)
            {
                const float d = std::max(0.0f, env[h] - env[h - 1]);
                avgD += d;
                if (d > bestD) { bestD = d; bestH = h; }
            }
            avgD /= (float)std::max<size_t>(1, nH - 1);
            if (bestD >= avgD * 2.0f && bestD >= 0.035f)
            {
                const uint64_t preRoll = (uint64_t)std::llround(0.0015 * sampleRate);
                const uint64_t onsetAbs = s0 + (uint64_t)bestH * hop;
                const uint64_t polished = (onsetAbs > oldestAbs + preRoll) ? (onsetAbs - preRoll) : oldestAbs;
                if (polished >= oldestAbs && polished <= maxAllowedStart)
                    chosenAbs = polished;
            }
        }
    }

    out.locked = true;
    out.startAbs = chosenAbs;
    out.endAbs = std::min<uint64_t>(totalWritten, chosenAbs + grabFrames);
    return out;
}

// ---------------------------------------------------------------------------
// Stateful Live-Stream Tempo Stabilizer (for continuous Bluetooth / Line-In)
// ---------------------------------------------------------------------------
// Prevents sudden 2x / 0.5x flips during brief breakdowns while locking quickly onto new songs.
class StreamingTempoTracker
{
public:
    void reset()
    {
        hasLock_ = false;
        lockedBpm_ = 0.0f;
        lockedConf_ = 0.0f;
        pendingBpm_ = 0.0f;
        pendingVotes_ = 0;
    }

    // Feed a new periodic BeatAnalysisResult (e.g., every 4-6 s from background worker).
    // Returns true if lockedBpm() changed meaningfully (>= 0.3 BPM).
    bool update(const BeatAnalysisResult& r)
    {
        if (!r.valid || r.bpm < 45.0f || r.confidence < 0.30f)
            return false;

        if (!hasLock_)
        {
            hasLock_ = true;
            lockedBpm_ = r.bpm;
            lockedConf_ = r.confidence;
            pendingVotes_ = 0;
            return true;
        }

        const float relDiff = std::fabs(r.bpm - lockedBpm_) / lockedBpm_;
        // Same tempo family (within +/- 3.5%): smooth EMA refinement!
        if (relDiff <= 0.035f)
        {
            const float prev = lockedBpm_;
            const float alpha = detail::clampF(0.35f + 0.35f * r.confidence, 0.35f, 0.70f);
            lockedBpm_ = (float)(std::round((lockedBpm_ * (1.0f - alpha) + r.bpm * alpha) * 10.0f) * 0.1f);
            lockedConf_ = std::max(lockedConf_ * 0.9f, r.confidence);
            pendingVotes_ = 0;
            return std::fabs(lockedBpm_ - prev) >= 0.3f;
        }

        // Different tempo or octave flip: require 2 consistent votes (or overwhelming confidence jump)
        // so a single noisy breakdown never jerks the user's BPM!
        const bool isOctaveRel = (std::fabs(r.bpm - lockedBpm_ * 2.0f) / (lockedBpm_ * 2.0f) <= 0.04f) ||
                                 (std::fabs(r.bpm - lockedBpm_ * 0.5f) / (lockedBpm_ * 0.5f) <= 0.04f);

        if (pendingVotes_ > 0 && std::fabs(r.bpm - pendingBpm_) / pendingBpm_ <= 0.04f)
        {
            ++pendingVotes_;
            pendingBpm_ = 0.5f * (pendingBpm_ + r.bpm);
        }
        else
        {
            pendingBpm_ = r.bpm;
            pendingVotes_ = 1;
        }

        const int neededVotes = isOctaveRel ? 2 : 2;
        const bool overwhelmingNewSong = (!isOctaveRel && r.confidence >= 0.72f && r.confidence > lockedConf_ + 0.15f);
        if (pendingVotes_ >= neededVotes || overwhelmingNewSong)
        {
            lockedBpm_ = (float)(std::round(pendingBpm_ * 10.0f) * 0.1f);
            lockedConf_ = r.confidence;
            pendingVotes_ = 0;
            return true;
        }
        return false;
    }

    bool  hasLock() const { return hasLock_; }
    float bpm() const { return lockedBpm_; }
    float confidence() const { return lockedConf_; }

private:
    bool  hasLock_ = false;
    float lockedBpm_ = 0.0f;
    float lockedConf_ = 0.0f;
    float pendingBpm_ = 0.0f;
    int   pendingVotes_ = 0;
};

} // namespace dsp
} // namespace mpc

#endif // MPC_DSP_BEAT_TRACKER_H
