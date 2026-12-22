// dsp/key_chord_detector.h - Musical Key, Relative Scale & Beat-Synchronous Chord Recognizer
// for the Akai MPC Plugin SDK.
//
// SPDX-License-Identifier: MIT
//
// Clean-room C++17, zero external dependencies.
//
// Algorithm synthesis:
//   1. 7-tap half-band 2x decimation (>= 36 kHz -> ~22.05 kHz) + 2048-pt Hann STFT (512-sample hop,
//      ~23 ms frame rate) for sharp low-frequency pitch resolution down to 41 Hz (E1 bass).
//   2. Dual Pitch-Class Profiles (Chroma):
//        - Full Harmonic Chroma (65 Hz C2 .. 2200 Hz C7) with Gaussian soft pitch-bin weighting
//          and loudness-invariant log compression.
//        - Sub-Bass Chroma (40 Hz E1 .. 250 Hz B3) for accurate bass-root tie-breaking.
//   3. 24-Key Detection fusing Temperley (2007) + Krumhansl-Schmuckler (1990) probe-tone profiles
//      via Pearson correlation, with Sub-Bass Root & Cadence Tie-Breaking to cleanly separate
//      relative Major/Minor pairs (e.g. C Major vs A Minor).
//   4. Beat-Synchronous 72-Template Chord Recognition (12 roots x {Maj, Min, 7, Maj7, Min7, Sus4})
//      weighted by sub-bass root energy + lightweight Viterbi / Diatonic-Key transition smoothing.
//   5. Transpose-aware key, relative scale, pentatonic hint, and chord formatting so shifting
//      a track by +/- semitones immediately updates the displayed fretboard/keyboard key!
//
// IMPORTANT REALTIME RULE:
//   Runs strictly on a background worker thread or offline loader - NEVER inside process()!

#ifndef MPC_DSP_KEY_CHORD_DETECTOR_H
#define MPC_DSP_KEY_CHORD_DETECTOR_H

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace mpc {
namespace dsp {

enum class ChordQuality : uint8_t
{
    None = 0,
    Major = 1,
    Minor = 2,
    Dom7 = 3,
    Maj7 = 4,
    Min7 = 5,
    Sus4 = 6
};

struct BeatChordEvent
{
    double       timeSec = 0.0;
    int          rootPc = -1;     // 0=C .. 11=B, -1=N.C.
    ChordQuality quality = ChordQuality::None;
    float        confidence = 0.0f;
};

struct KeyChordResult
{
    bool  valid = false;
    int   keyRootPc = 0;          // 0=C .. 11=B
    bool  isMinor = false;        // false=Major, true=Minor
    float keyConfidence = 0.0f;   // 0..1
    std::array<float, 12> globalChroma{};
    std::vector<BeatChordEvent> chords;

    // Look up active chord at timeSec (seconds from analysis start)
    BeatChordEvent chordAtTime(double tSec) const
    {
        if (chords.empty()) return {};
        if (tSec <= chords.front().timeSec) return chords.front();
        // Upper bound binary search
        size_t lo = 0, hi = chords.size();
        while (lo + 1 < hi)
        {
            const size_t mid = lo + (hi - lo) / 2;
            if (chords[mid].timeSec <= tSec) lo = mid;
            else hi = mid;
        }
        return chords[lo];
    }
};

namespace key_detail {

static constexpr double kPi = 3.14159265358979323846;

inline int wrapPc(int pc)
{
    int m = pc % 12;
    return m < 0 ? m + 12 : m;
}

inline bool preferFlatsForKey(int rootPc, bool isMinor)
{
    rootPc = wrapPc(rootPc);
    if (!isMinor)
    {
        // F(5), Bb(10), Eb(3), Ab(8), Db(1), Gb(6)
        return (rootPc == 5 || rootPc == 10 || rootPc == 3 || rootPc == 8 || rootPc == 1 || rootPc == 6);
    }
    // D(2), G(7), C(0), F(5), Bb(10), Eb(3)
    return (rootPc == 2 || rootPc == 7 || rootPc == 0 || rootPc == 5 || rootPc == 10 || rootPc == 3);
}

inline const char* noteName(int pc, bool useFlats)
{
    static constexpr const char* kSharps[12] = { "C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B" };
    static constexpr const char* kFlats[12]  = { "C", "Db", "D", "Eb", "E", "F", "Gb", "G", "Ab", "A", "Bb", "B" };
    pc = wrapPc(pc);
    return useFlats ? kFlats[pc] : kSharps[pc];
}

inline const char* qualitySuffix(ChordQuality q)
{
    switch (q)
    {
        case ChordQuality::Major: return "";
        case ChordQuality::Minor: return "m";
        case ChordQuality::Dom7:  return "7";
        case ChordQuality::Maj7:  return "maj7";
        case ChordQuality::Min7:  return "m7";
        case ChordQuality::Sus4:  return "sus4";
        default:                  return "";
    }
}

// Fast iterative Radix-2 FFT (self-contained, MIT)
inline void fftRadix2(std::vector<double>& re, std::vector<double>& im)
{
    const size_t n = re.size();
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
    for (size_t len = 2; len <= n; len <<= 1)
    {
        const double ang = -2.0 * kPi / (double)len;
        const double wRe = std::cos(ang);
        const double wIm = std::sin(ang);
        for (size_t i = 0; i < n; i += len)
        {
            double uRe = 1.0, uIm = 0.0;
            const size_t half = len >> 1;
            for (size_t j = 0; j < half; ++j)
            {
                const double tRe = uRe * re[i + j + half] - uIm * im[i + j + half];
                const double tIm = uRe * im[i + j + half] + uIm * re[i + j + half];
                re[i + j + half] = re[i + j] - tRe;
                im[i + j + half] = im[i + j] - tIm;
                re[i + j] += tRe;
                im[i + j] += tIm;
                const double nextRe = uRe * wRe - uIm * wIm;
                uIm = uRe * wIm + uIm * wRe;
                uRe = nextRe;
            }
        }
    }
}

inline double pearson12(const double* x, const double* y)
{
    double sx = 0.0, sy = 0.0, sxy = 0.0, sxx = 0.0, syy = 0.0;
    for (int i = 0; i < 12; ++i)
    {
        sx += x[i]; sy += y[i];
        sxy += x[i] * y[i];
        sxx += x[i] * x[i];
        syy += y[i] * y[i];
    }
    const double num = sxy - (sx * sy / 12.0);
    const double dx = sxx - (sx * sx / 12.0);
    const double dy = syy - (sy * sy / 12.0);
    if (dx <= 1e-12 || dy <= 1e-12) return 0.0;
    return num / std::sqrt(dx * dy);
}

inline bool isDiatonicChord(int chordRoot, ChordQuality q, int keyRoot, bool keyMinor)
{
    const int rel = wrapPc(chordRoot - keyRoot);
    if (!keyMinor)
    {
        // Major key: I(Maj/Maj7), ii(Min/Min7), iii(Min/Min7), IV(Maj/Maj7), V(Maj/7/Sus4), vi(Min/Min7)
        if (rel == 0 || rel == 5) return (q == ChordQuality::Major || q == ChordQuality::Maj7 || q == ChordQuality::Sus4);
        if (rel == 7)             return (q == ChordQuality::Major || q == ChordQuality::Dom7 || q == ChordQuality::Sus4);
        if (rel == 2 || rel == 4 || rel == 9) return (q == ChordQuality::Minor || q == ChordQuality::Min7);
        return false;
    }
    // Natural + harmonic minor: i(m/m7), III(Maj/Maj7), iv(m/m7), v(m/m7) or V(Maj/7), VI(Maj/Maj7), VII(Maj/7)
    if (rel == 0 || rel == 5) return (q == ChordQuality::Minor || q == ChordQuality::Min7 || q == ChordQuality::Sus4);
    if (rel == 7)             return (q == ChordQuality::Minor || q == ChordQuality::Min7 || q == ChordQuality::Major || q == ChordQuality::Dom7);
    if (rel == 3 || rel == 8 || rel == 10) return (q == ChordQuality::Major || q == ChordQuality::Maj7 || q == ChordQuality::Dom7);
    return false;
}

} // namespace key_detail

// Format transposed key label, e.g. "F#m (A Maj)" or "Eb Maj (Cm)"
inline std::string formatTransposedKey(const KeyChordResult& res, int transposeSemis = 0)
{
    if (!res.valid) return "KEY --";
    const int root = key_detail::wrapPc(res.keyRootPc + transposeSemis);
    const bool flats = key_detail::preferFlatsForKey(root, res.isMinor);
    const int relRoot = key_detail::wrapPc(root + (res.isMinor ? 3 : -3));
    char buf[48];
    if (res.isMinor)
        std::snprintf(buf, sizeof(buf), "%sm (%s)", key_detail::noteName(root, flats), key_detail::noteName(relRoot, flats));
    else
        std::snprintf(buf, sizeof(buf), "%s (%sm)", key_detail::noteName(root, flats), key_detail::noteName(relRoot, flats));
    return std::string(buf);
}

// Format transposed chord name, e.g. "Bm7", "Ebmaj7", "N.C."
inline std::string formatTransposedChord(const BeatChordEvent& ev, int keyRootPc, bool keyMinor, int transposeSemis = 0)
{
    if (ev.rootPc < 0 || ev.quality == ChordQuality::None) return "N.C.";
    const int tKey = key_detail::wrapPc(keyRootPc + transposeSemis);
    const bool flats = key_detail::preferFlatsForKey(tKey, keyMinor);
    const int root = key_detail::wrapPc(ev.rootPc + transposeSemis);
    return std::string(key_detail::noteName(root, flats)) + key_detail::qualitySuffix(ev.quality);
}

// Format practical pentatonic scale notes for instant fretboard/keyboard jamming
inline std::string formatScaleHint(const KeyChordResult& res, int transposeSemis = 0)
{
    if (!res.valid) return "";
    const int root = key_detail::wrapPc(res.keyRootPc + transposeSemis);
    const bool flats = key_detail::preferFlatsForKey(root, res.isMinor);
    const int intervals[5] = { 0, res.isMinor ? 3 : 2, res.isMinor ? 5 : 4, 7, res.isMinor ? 10 : 9 };
    std::string out = res.isMinor ? "mPENT: " : "PENT: ";
    for (int i = 0; i < 5; ++i)
    {
        if (i > 0) out += ' ';
        out += key_detail::noteName(root + intervals[i], flats);
    }
    return out;
}

// Reference MIDI note (C2..B2 range, 48..59) for the detected transposed song key root (for tuning drone)
inline double keyRootFrequencyHz(const KeyChordResult& res, int transposeSemis = 0, float fineCents = 0.0f)
{
    const int pc = res.valid ? key_detail::wrapPc(res.keyRootPc + transposeSemis) : 9; // default A
    // Map pitch class into warm C2..B2 cello/bass drone register (~65..123 Hz), shifted up to ~110..220 Hz for small speakers
    const double midi = 48.0 + (double)pc + (double)fineCents * 0.01;
    return 440.0 * std::pow(2.0, (midi - 69.0) / 12.0);
}

// Main worker-thread analyzer (mono float input + optional tracked beat timestamps in seconds)
inline KeyChordResult analyzeKeyAndChords(const float* mono, size_t numFrames, double sampleRate,
                                          const std::vector<double>& beatTimesSec = {})
{
    KeyChordResult out;
    if (!mono || numFrames < 2048 || sampleRate < 8000.0) return out;

    // Cap analysis span to 24 s for predictable ARM worker speed
    const size_t maxFrames = (size_t)(sampleRate * 24.0);
    const size_t useFrames = std::min(numFrames, maxFrames);

    // 1. Optional 2x decimation (>= 36 kHz -> ~22.05 kHz) with 7-tap half-band filter
    std::vector<float> sig;
    double workSr = sampleRate;
    if (sampleRate >= 36000.0)
    {
        static constexpr float h[7] = { -0.041f, 0.0f, 0.291f, 0.500f, 0.291f, 0.0f, -0.041f };
        const size_t decN = useFrames / 2;
        sig.resize(decN);
        for (size_t i = 0; i < decN; ++i)
        {
            const int c = (int)(i * 2);
            float acc = 0.0f;
            for (int k = -3; k <= 3; ++k)
            {
                int idx = c + k;
                if (idx < 0) idx = 0;
                else if (idx >= (int)useFrames) idx = (int)useFrames - 1;
                acc += mono[idx] * h[k + 3];
            }
            sig[i] = acc;
        }
        workSr = sampleRate * 0.5;
    }
    else
    {
        sig.assign(mono, mono + useFrames);
    }

    static constexpr size_t kFftSize = 2048;
    static constexpr size_t kHop = 512;
    if (sig.size() < kFftSize) return out;

    const size_t nFrames = 1 + (sig.size() - kFftSize) / kHop;
    const size_t nBins = kFftSize / 2;

    // 2. Precompute Hann window + Gaussian pitch-class mapping tables (full chroma + bass chroma)
    std::vector<double> win(kFftSize);
    for (size_t i = 0; i < kFftSize; ++i)
        win[i] = 0.5 * (1.0 - std::cos(2.0 * key_detail::kPi * (double)i / (double)(kFftSize - 1)));

    struct BinWeight { int bin; int pc; float w; bool isBass; };
    std::vector<BinWeight> binMap;
    binMap.reserve(512);
    for (size_t k = 2; k < nBins; ++k)
    {
        const double hz = (double)k * workSr / (double)kFftSize;
        if (hz < 40.0 || hz > 2400.0) continue;
        const double midi = 69.0 + 12.0 * std::log2(hz / 440.0);
        const int nearest = (int)std::llround(midi);
        const double dist = midi - (double)nearest;
        const float gauss = (float)std::exp(-0.5 * (dist / 0.30) * (dist / 0.30));
        if (gauss < 0.05f) continue;
        const int pc = key_detail::wrapPc(nearest);
        // Gentle mid-register emphasis (120..1200 Hz carries clearest harmonic voicing)
        const float regW = (hz >= 110.0 && hz <= 1400.0) ? 1.0f : 0.70f;
        binMap.push_back({ (int)k, pc, gauss * regW, hz <= 240.0 });
    }

    // 3. STFT -> frame-level Chroma & Bass-Chroma
    std::vector<std::array<double, 12>> frameChroma(nFrames);
    std::vector<std::array<double, 12>> frameBass(nFrames);
    std::vector<double> frameEnergy(nFrames, 0.0);
    std::vector<double> re(kFftSize), im(kFftSize);

    double totalChroma[12]{};
    double totalBass[12]{};
    double cadenceBass[12]{}; // first 15% + last 15% bass roots (strongest relative Maj/Min cue!)
    double totalEnergy = 0.0;
    const size_t cadEdge = std::max<size_t>(1, nFrames / 6);

    for (size_t f = 0; f < nFrames; ++f)
    {
        const size_t off = f * kHop;
        for (size_t i = 0; i < kFftSize; ++i)
        {
            re[i] = (double)sig[off + i] * win[i];
            im[i] = 0.0;
        }
        key_detail::fftRadix2(re, im);

        auto& fc = frameChroma[f];
        auto& fb = frameBass[f];
        fc.fill(0.0);
        fb.fill(0.0);

        double eSum = 0.0;
        constexpr double kInvFftScale = 4.0 / (double)kFftSize; // unit-amplitude sine -> ~1.0
        for (const auto& bw : binMap)
        {
            const double mag = std::sqrt(re[bw.bin] * re[bw.bin] + im[bw.bin] * im[bw.bin]) * kInvFftScale;
            // Mild compression after FFT scaling keeps Hann sidelobes near 0 instead of inflating noise floor!
            const double comp = std::log1p(mag * 6.0) * (double)bw.w;
            fc[bw.pc] += comp;
            eSum += comp;
            if (bw.isBass) fb[bw.pc] += mag * mag * (double)bw.w;
        }
        frameEnergy[f] = eSum;
        totalEnergy += eSum;
        const bool inCadence = (f < cadEdge || f + cadEdge >= nFrames);
        for (int c = 0; c < 12; ++c)
        {
            totalChroma[c] += fc[c];
            totalBass[c]   += fb[c];
            if (inCadence) cadenceBass[c] += fb[c];
        }
    }

    if (totalEnergy < 1e-3) return out;

    // Normalize global chroma, bass & cadence bass
    double maxC = 1e-9, maxB = 1e-9, maxCad = 1e-9;
    for (int c = 0; c < 12; ++c)
    {
        if (totalChroma[c] > maxC) maxC = totalChroma[c];
        if (totalBass[c]   > maxB) maxB = totalBass[c];
        if (cadenceBass[c] > maxCad) maxCad = cadenceBass[c];
    }
    for (int c = 0; c < 12; ++c)
    {
        totalChroma[c] /= maxC;
        totalBass[c]   /= maxB;
        cadenceBass[c] /= maxCad;
        out.globalChroma[c] = (float)totalChroma[c];
    }

    // 4. Key Detection: Blended Temperley (2007) + Krumhansl-Schmuckler (1990) + Pop/Aeolian Minor
    //    + Bass-Root & Start/End Cadence Tie-Breaking
    static constexpr double kKsMaj[12]   = { 6.35, 2.23, 3.48, 2.33, 4.38, 4.09, 2.52, 5.19, 2.39, 3.66, 2.29, 2.88 };
    static constexpr double kKsMin[12]   = { 6.33, 2.68, 3.52, 5.38, 2.60, 3.53, 2.54, 4.75, 3.98, 2.69, 3.85, 2.45 };
    static constexpr double kTempMaj[12] = { 5.00, 2.00, 3.50, 2.00, 4.50, 4.00, 2.00, 4.50, 2.00, 3.50, 1.50, 4.00 };
    static constexpr double kTempMin[12] = { 5.00, 2.00, 3.50, 4.20, 2.00, 3.50, 2.00, 4.20, 3.50, 2.00, 3.60, 2.00 };

    double profMaj[12], profMin[12];
    for (int i = 0; i < 12; ++i)
    {
        profMaj[i] = 0.55 * (kTempMaj[i] / 5.0) + 0.45 * (kKsMaj[i] / 6.35);
        profMin[i] = 0.55 * (kTempMin[i] / 5.0) + 0.45 * (kKsMin[i] / 6.33);
    }

    double bestScore = -1e9, secondScore = -1e9;
    int bestRoot = 0;
    bool bestMinor = false;

    for (int root = 0; root < 12; ++root)
    {
        double rotMaj[12], rotMin[12];
        for (int j = 0; j < 12; ++j)
        {
            rotMaj[(j + root) % 12] = profMaj[j];
            rotMin[(j + root) % 12] = profMin[j];
        }
        // Bass-root + start/end cadence tonic bonus breaks relative Major/Minor ties accurately!
        const double bassBonus = 0.16 * totalBass[root] + 0.14 * cadenceBass[root] + 0.04 * totalBass[(root + 7) % 12];
        const double scoreMaj = key_detail::pearson12(totalChroma, rotMaj) + bassBonus;
        const double scoreMin = key_detail::pearson12(totalChroma, rotMin) + bassBonus;

        auto consider = [&](double sc, bool isMin) {
            if (sc > bestScore)
            {
                secondScore = bestScore;
                bestScore = sc;
                bestRoot = root;
                bestMinor = isMin;
            }
            else if (sc > secondScore)
            {
                secondScore = sc;
            }
        };
        consider(scoreMaj, false);
        consider(scoreMin, true);
    }

    out.valid = (bestScore > 0.25);
    out.keyRootPc = bestRoot;
    out.isMinor = bestMinor;
    const double margin = std::max(0.0, bestScore - secondScore);
    out.keyConfidence = (float)std::clamp(0.45 * bestScore + 2.2 * margin, 0.0, 1.0);

    // 5. Beat-Synchronous 72-Template Chord Recognition + Viterbi Transition Smoothing
    const double durationSec = (double)sig.size() / workSr;
    std::vector<double> segStarts;
    if (beatTimesSec.size() >= 2)
    {
        segStarts = beatTimesSec;
    }
    else
    {
        // Fallback: uniform 0.5 s chord segments
        for (double t = 0.0; t < durationSec; t += 0.5)
            segStarts.push_back(t);
    }

    struct ChordTpl
    {
        int root;
        ChordQuality q;
        std::array<double, 12> w;
    };
    std::vector<ChordTpl> templates;
    templates.reserve(72);

    auto addTpl = [&](int root, ChordQuality q, std::initializer_list<std::pair<int, double>> notes) {
        ChordTpl t{};
        t.root = root;
        t.q = q;
        t.w.fill(-0.22); // mild out-of-chord penalty so 7th chords don't beat clean triads unnecessarily
        double norm2 = 0.0;
        for (auto& kv : notes)
        {
            const int pc = key_detail::wrapPc(root + kv.first);
            t.w[pc] = kv.second;
            norm2 += kv.second * kv.second;
        }
        const double inv = 1.0 / std::sqrt(std::max(norm2, 1e-6));
        for (int c = 0; c < 12; ++c) t.w[c] *= inv;
        templates.push_back(t);
    };

    for (int r = 0; r < 12; ++r)
    {
        addTpl(r, ChordQuality::Major, { {0, 1.15}, {4, 0.95}, {7, 0.95} });
        addTpl(r, ChordQuality::Minor, { {0, 1.15}, {3, 0.95}, {7, 0.95} });
        addTpl(r, ChordQuality::Dom7,  { {0, 1.10}, {4, 0.90}, {7, 0.85}, {10, 0.80} });
        addTpl(r, ChordQuality::Maj7,  { {0, 1.10}, {4, 0.90}, {7, 0.85}, {11, 0.80} });
        addTpl(r, ChordQuality::Min7,  { {0, 1.10}, {3, 0.90}, {7, 0.85}, {10, 0.80} });
        addTpl(r, ChordQuality::Sus4,  { {0, 1.15}, {5, 0.92}, {7, 0.95} });
    }

    const size_t S = segStarts.size();
    const size_t T = templates.size();
    if (S == 0) return out;

    const double hopSec = (double)kHop / workSr;
    std::vector<std::vector<double>> emit(S, std::vector<double>(T, -1e9));
    std::vector<bool> segQuiet(S, false);

    for (size_t s = 0; s < S; ++s)
    {
        const double t0 = segStarts[s];
        const double t1 = (s + 1 < S) ? segStarts[s + 1] : durationSec;
        size_t f0 = (size_t)std::max(0.0, std::floor(t0 / hopSec));
        size_t f1 = (size_t)std::min((double)nFrames, std::ceil(t1 / hopSec));
        if (f1 <= f0) f1 = std::min(nFrames, f0 + 1);
        if (f0 >= nFrames) { segQuiet[s] = true; continue; }

        double sc[12]{}, sb[12]{};
        double se = 0.0;
        const double inv = 1.0 / (double)(f1 - f0);
        for (size_t f = f0; f < f1; ++f)
        {
            se += frameEnergy[f] * inv;
            for (int c = 0; c < 12; ++c)
            {
                sc[c] += frameChroma[f][c] * inv;
                sb[c] += frameBass[f][c] * inv;
            }
        }
        if (se < (totalEnergy / (double)nFrames) * 0.12)
        {
            segQuiet[s] = true;
            continue;
        }

        double scNorm = 1e-9, sbMax = 1e-9;
        for (int c = 0; c < 12; ++c)
        {
            scNorm += sc[c] * sc[c];
            if (sb[c] > sbMax) sbMax = sb[c];
        }
        scNorm = std::sqrt(scNorm);
        for (int c = 0; c < 12; ++c) { sc[c] /= scNorm; sb[c] /= sbMax; }

        for (size_t t = 0; t < T; ++t)
        {
            double dot = 0.0;
            for (int c = 0; c < 12; ++c) dot += sc[c] * templates[t].w[c];
            // Bass root weight + gentle diatonic key prior
            dot += 0.18 * sb[templates[t].root];
            if (out.valid && key_detail::isDiatonicChord(templates[t].root, templates[t].q, bestRoot, bestMinor))
                dot += 0.08;
            // Slight simplicity tie-breaker favoring triads unless 7th clearly present
            if (templates[t].q == ChordQuality::Major || templates[t].q == ChordQuality::Minor)
                dot += 0.03;
            emit[s][t] = dot;
        }
    }

    // Viterbi DP across segments (self-transition bonus prevents spurious 1-beat glitches)
    std::vector<std::vector<double>> dp(S, std::vector<double>(T, -1e9));
    std::vector<std::vector<int>> prev(S, std::vector<int>(T, 0));

    for (size_t t = 0; t < T; ++t) dp[0][t] = emit[0][t];
    for (size_t s = 1; s < S; ++s)
    {
        // Precompute global best of previous step -> O(S * T) instead of O(S * T^2)!
        double bestPrevVal = -1e9;
        int bestPrevIdx = 0;
        for (size_t t = 0; t < T; ++t)
        {
            if (dp[s - 1][t] > bestPrevVal) { bestPrevVal = dp[s - 1][t]; bestPrevIdx = (int)t; }
        }
        static constexpr double kSwitchPenalty = 0.14;
        for (size_t t = 0; t < T; ++t)
        {
            const double stayVal = dp[s - 1][t];
            const double swVal   = bestPrevVal - kSwitchPenalty;
            if (stayVal >= swVal)
            {
                dp[s][t] = stayVal + emit[s][t];
                prev[s][t] = (int)t;
            }
            else
            {
                dp[s][t] = swVal + emit[s][t];
                prev[s][t] = bestPrevIdx;
            }
        }
    }

    int curT = 0;
    double bestEnd = -1e9;
    for (size_t t = 0; t < T; ++t)
    {
        if (dp[S - 1][t] > bestEnd) { bestEnd = dp[S - 1][t]; curT = (int)t; }
    }

    std::vector<int> path(S, 0);
    for (int s = (int)S - 1; s >= 0; --s)
    {
        path[s] = curT;
        curT = prev[s][curT];
    }

    out.chords.reserve(S);
    for (size_t s = 0; s < S; ++s)
    {
        BeatChordEvent ev;
        ev.timeSec = segStarts[s];
        if (!segQuiet[s])
        {
            const auto& tpl = templates[path[s]];
            ev.rootPc = tpl.root;
            ev.quality = tpl.q;
            ev.confidence = (float)std::clamp(emit[s][path[s]], 0.0, 1.0);
        }
        out.chords.push_back(ev);
    }

    return out;
}

// Convenience overload reading directly from an interleaved stereo int16 circular ring buffer
inline KeyChordResult analyzeKeyAndChordsInt16(const int16_t* interleaved, size_t ringCapFrames,
                                               uint64_t startAbs, size_t numFrames, double sampleRate,
                                               const std::vector<double>& beatTimesSec = {})
{
    if (!interleaved || ringCapFrames == 0 || numFrames < 2048) return {};
    const size_t maxFrames = (size_t)(sampleRate * 24.0);
    const size_t useFrames = std::min(numFrames, maxFrames);
    std::vector<float> mono(useFrames);
    constexpr float kScale = 0.5f / 32768.0f;
    for (size_t i = 0; i < useFrames; ++i)
    {
        const size_t idx = (size_t)((startAbs + (uint64_t)i) % (uint64_t)ringCapFrames);
        mono[i] = ((float)interleaved[idx * 2] + (float)interleaved[idx * 2 + 1]) * kScale;
    }
    return analyzeKeyAndChords(mono.data(), useFrames, sampleRate, beatTimesSec);
}

} // namespace dsp
} // namespace mpc

#endif // MPC_DSP_KEY_CHORD_DETECTOR_H
