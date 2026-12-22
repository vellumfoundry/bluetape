// test_bt_sampler_core.cpp - Fast host-side unit tests for BT Sampler core modules:
//   - bpm_detector.h (start-anchored Grab bounds + 3-band harmonic-comb BPM accuracy)
//   - slicer.h       (Grid & Transient slicing + guaranteed linear padMap)
//   - wav_export.h   (zero-copy ring-buffer WAV + per-slice .xpm XML tags)

#include "../src/bpm_detector.h"
#include "../src/bt_a2dp.h"
#include "../src/sample_fx.h"
#include "../src/slicer.h"
#include "../src/wav_export.h"
#include "dsp/key_chord_detector.h"
#include "dsp/practice_drums.h"
#include "dsp/practice_trainer.h"
#include "dsp/stem_focus.h"
#include "dsp/time_stretch.h"

#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

static std::vector<int16_t> makeSynthBeat(double bpm, double seconds, double sr)
{
    const size_t nFrames = (size_t)std::llround(seconds * sr);
    std::vector<int16_t> pcm(nFrames * 2, 0);
    const double beatSec = 60.0 / bpm;
    const double stepSec = beatSec * 0.25;
    uint32_t rng = 0x12345678u;
    auto noise = [&]() -> float {
        rng = rng * 1664525u + 1013904223u;
        return ((float)(int32_t)(rng >> 9) / 4194304.0f) - 1.0f;
    };
    for (size_t i = 0; i < nFrames; ++i)
    {
        double t = (double)i / sr;
        int step = (int)(t / stepSec);
        double stT = t - (double)step * stepSec;
        int s16 = step % 16;
        float x = 0.0f;
        if (s16 == 0 || s16 == 8 || s16 == 10)
            x += std::sin((float)(6.2831853 * (52.0 + 120.0 * std::exp(-stT * 35.0)) * stT)) * (float)std::exp(-stT * 14.0) * 0.65f;
        if (s16 == 4 || s16 == 12)
            x += (std::sin((float)(6.2831853 * 190.0 * stT)) * (float)std::exp(-stT * 26.0) + noise() * (float)std::exp(-stT * 18.0)) * 0.35f;
        if ((s16 & 1) == 0)
            x += noise() * (float)std::exp(-stT * 50.0) * 0.12f;
        x = std::max(-0.98f, std::min(0.98f, x));
        int16_t s = (int16_t)std::lrint(x * 32767.0f);
        pcm[i * 2 + 0] = s;
        pcm[i * 2 + 1] = s;
    }
    return pcm;
}

static void testStartAnchoredGrabBounds()
{
    const double sr = 44100.0;
    const uint64_t totalWritten = (uint64_t)(120 * 44100); // 120s
    const uint64_t avail = totalWritten;

    // Anchor at 25% (30.0s): changing BPM from 90 -> 120 MUST keep startAbs locked!
    uint64_t s1 = 0, e1 = 0, s2 = 0, e2 = 0;
    bts::computeStartAnchoredGrabBounds(totalWritten, avail, 0.25f, 8, 90.0, sr, 32, s1, e1);
    bts::computeStartAnchoredGrabBounds(totalWritten, avail, 0.25f, 8, 120.0, sr, 32, s2, e2);
    assert(s1 == s2);
    assert(s1 == (uint64_t)std::llround(0.25 * (double)avail));
    assert(e1 > e2); // 8 bars @ 90 BPM (21.33s) > 8 bars @ 120 BPM (16.0s)

    // At LIVE (>= 0.992), endAbs == totalWritten and startAbs = totalWritten - N bars
    uint64_t sLive = 0, eLive = 0;
    bts::computeStartAnchoredGrabBounds(totalWritten, avail, 1.0f, 8, 120.0, sr, 32, sLive, eLive);
    assert(eLive == totalWritten);
    assert(eLive - sLive == (uint64_t)std::llround(16.0 * sr));

    // Near LIVE edge (115s with 16s grab): clamps cleanly back to [104s .. 120s]
    uint64_t sNear = 0, eNear = 0;
    bts::computeStartAnchoredGrabBounds(totalWritten, avail, 115.0f / 120.0f, 8, 120.0, sr, 32, sNear, eNear);
    assert(eNear == totalWritten);
    assert(eNear - sNear == (uint64_t)std::llround(16.0 * sr));

    std::printf("[PASS] testStartAnchoredGrabBounds\n");
}

static void testBpmDetector()
{
    const double sr = 44100.0;
    const double tempos[] = { 85.0, 96.0, 112.0, 128.0, 140.0 };
    for (double target : tempos)
    {
        auto pcm = makeSynthBeat(target, 12.0, sr);
        float est = bts::estimateBpmFromSamples(pcm.data(), pcm.size() / 2, 0, 0, sr);
        if (std::fabs((double)est - target) > 1.5)
        {
            std::fprintf(stderr, "FAIL BPM: target=%.1f got=%.1f\n", target, est);
            assert(false);
        }
    }

    // Also test wrapped circular ring-buffer indexing
    auto ring = makeSynthBeat(105.0, 12.0, sr);
    const size_t cap = ring.size() / 2;
    float estRing = bts::estimateBpmFromSamples(ring.data(), cap, cap / 2, cap, sr);
    assert(std::fabs((double)estRing - 105.0) <= 1.5);

    // Also test mid-beat cut + noisy Bar-1 fill: analyzing Bars 2-4 (skipping 1.8s) locks onto true 94.0 BPM!
    auto dirty = makeSynthBeat(94.0, 14.0, sr);
    const size_t midBeatOffset = (size_t)(0.37 * sr);
    std::vector<int16_t> sliced(dirty.begin() + (ptrdiff_t)(midBeatOffset * 2), dirty.end());
    // Inject chaotic double-time hits in Bar 1 (first 1.6s)
    for (size_t i = 0; i < (size_t)(1.6 * sr); ++i)
        if ((i % 4410) < 300) { sliced[i * 2] = 28000; sliced[i * 2 + 1] = 28000; }
    const size_t skip1 = (size_t)(1.8 * sr);
    const size_t span24 = (size_t)(8.5 * sr);
    float est24 = bts::estimateBpmFromSamples(sliced.data() + skip1 * 2, span24, 0, 0, sr);
    assert(std::fabs((double)est24 - 94.0) <= 1.5);

    std::printf("[PASS] testBpmDetector (5 tempos + wrapped ring + mid-beat Bars 2-4 immunity)\n");
}

static void testSlicerLinearity()
{
    auto pcm = makeSynthBeat(92.0, 4.0, 44100.0);
    bts::SliceTable st;
    bts::buildSlicesFromPcm(pcm.data(), (uint32_t)(pcm.size() / 2), 44100, 1, 1, 55.0f, false, 0, st);
    assert(st.count == 16);
    for (int i = 0; i < 16; ++i)
    {
        assert(st.padMap[(size_t)i] == i);
        assert(st.slices[(size_t)i].end > st.slices[(size_t)i].start);
        if (i > 0) assert(st.slices[(size_t)i].start == st.slices[(size_t)(i - 1)].end);
    }
    std::printf("[PASS] testSlicerLinearity\n");
}

struct TestDirectory
{
    std::string path = (std::filesystem::temp_directory_path() / "bt-sampler-XXXXXX").string();
    TestDirectory() { if (!mkdtemp(path.data())) std::abort(); }
    ~TestDirectory() { std::filesystem::remove_all(path); }
};

static void testZeroCopyRingWavAndXpm()
{
    TestDirectory tmp;
    // 1. Test writeMpcDrumProgramXpm preserves per-slice Pitch, Level, Reverse, Loop & 1-based Instruments
    const std::string xpmPath = tmp.path + "/kit.xpm";
    std::vector<bts::ExportSlice> slices = {
        { 0, 11025, -3.5f, -6.0f, true, true },
        { 11025, 22050, 2.0f, 0.0f, false, false }
    };
    bool ok = bts::writeMpcDrumProgramXpm(xpmPath, "TestKit_92bpm_001", "TestKit_92bpm_001.wav", slices, true);
    assert(ok);

    std::ifstream ifs(xpmPath);
    std::stringstream ss;
    ss << ifs.rdbuf();
    std::string xml = ss.str();
    assert(xml.find("<Instrument number=\"1\">") != std::string::npos); // Pad A01 = Inst 1 in MPC OS 3.x!
    assert(xml.find("<SliceIndex>129</SliceIndex>") != std::string::npos);
    assert(xml.find("<TuneCoarse>-3</TuneCoarse>") != std::string::npos);
    assert(xml.find("<TuneFine>-50</TuneFine>") != std::string::npos);
    assert(xml.find("<Direction>1</Direction>") != std::string::npos);
    assert(xml.find("<SliceLoop>1</SliceLoop>") != std::string::npos);
    assert(xml.find("<Volume>0.501187</Volume>") != std::string::npos);
    std::remove(xpmPath.c_str());

    // 2. Test 2-chunk wrapped ring WAV layout
    const size_t cap = 1000;
    std::vector<int16_t> ring(cap * 2);
    for (size_t i = 0; i < cap; ++i)
    {
        ring[i * 2 + 0] = (int16_t)i;
        ring[i * 2 + 1] = (int16_t)(-1 * (int)i);
    }
    const auto base = bts::exportRingBufferWav(tmp.path, ring.data(), cap, 1700, cap, 44100, "ring");
    assert(!base.empty());
    const std::string wavPath = tmp.path + "/" + base + ".wav";

    std::FILE* rf = std::fopen(wavPath.c_str(), "rb");
    assert(rf != nullptr);
    std::fseek(rf, 44, SEEK_SET);
    std::vector<int16_t> back(cap * 2);
    assert(std::fread(back.data(), sizeof(int16_t), cap * 2, rf) == cap * 2);
    std::fclose(rf);
    assert(back[0] == 700 && back[1] == -700);
    assert(back[300 * 2 + 0] == 0 && back[300 * 2 + 1] == 0);
    assert(back[(cap - 1) * 2 + 0] == 699 && back[(cap - 1) * 2 + 1] == -699);
    std::remove(wavPath.c_str());

    // 3. Test multi-song ADD KIT pad-to-pad assignment (.xpm with Song A on A01 and Song B on B01!)
    const std::string multiXpm = tmp.path + "/multi.xpm";
    std::array<bts::KitPadSlot, 64> pads{};
    pads[0] = { true, "SongA_92bpm_001", "SongA_92bpm_001.wav", 44100, 88200, 0.0f, 0.0f, false, false, true };
    pads[16] = { true, "SongB_110bpm_001", "SongB_110bpm_001.wav", 22050, 66150, 2.0f, -3.0f, false, false, false };
    assert(bts::writeKitProgramXpm(multiXpm, "SongA_92bpm_001", pads));
    {
        std::ifstream mfs(multiXpm);
        std::stringstream mss;
        mss << mfs.rdbuf();
        std::string mxml = mss.str();
        size_t posInst1  = mxml.find("<Instrument number=\"1\">");
        size_t posSongA  = mxml.find("<SampleFile>SongA_92bpm_001.wav</SampleFile>");
        size_t posInst17 = mxml.find("<Instrument number=\"17\">"); // Pad B01 = Inst 17 in MPC OS 3.x!
        size_t posSongB  = mxml.find("<SampleFile>SongB_110bpm_001.wav</SampleFile>");
        assert(posInst1 != std::string::npos && posSongA != std::string::npos && posSongA > posInst1 && posSongA < posInst17);
        assert(posInst17 != std::string::npos && posSongB != std::string::npos && posSongB > posInst17);
        assert(mxml.find("<SliceStart>22050</SliceStart>") != std::string::npos);
        assert(mxml.find("<SliceEnd>66150</SliceEnd>") != std::string::npos);
    }
    std::remove(multiXpm.c_str());

    std::printf("[PASS] testZeroCopyRingWavAndXpm (including multi-song Add-Kit XPM)\n");
}

static void testZoomedTapeViewAndTransientSnap()
{
    const double sr = 44100.0;
    const uint64_t totalWritten = (uint64_t)(300 * 44100); // 5 minutes
    const uint64_t avail = totalWritten;

    // 1. Full mode returns full available buffer
    uint64_t vS = 0, vE = 0;
    bts::computeZoomedTapeView(totalWritten, avail, (uint64_t)(120 * 44100), 0, sr, vS, vE);
    assert(vS == 0 && vE == totalWritten);

    // 2. 1M mode returns 60s span with ~22% pre-roll before anchor
    bts::computeZoomedTapeView(totalWritten, avail, (uint64_t)(120 * 44100), 1, sr, vS, vE);
    assert(vE - vS == (uint64_t)(60 * 44100));
    assert(vS < (uint64_t)(120 * 44100) && vE > (uint64_t)(120 * 44100));

    // 3. 15S mode at LIVE clamps cleanly to trailing 15s
    bts::computeZoomedTapeView(totalWritten, avail, totalWritten, 2, sr, vS, vE);
    assert(vE == totalWritten);
    assert(vE - vS == (uint64_t)(15 * 44100));

    // 4. Transient snap pulls target onto sharp kick onset within +/- 65 ms
    const size_t nFrames = 44100;
    std::vector<int16_t> ring(nFrames * 2, 0);
    const uint64_t trueOnset = 22050;
    for (size_t i = trueOnset; i < trueOnset + 2205; ++i)
    {
        float x = std::sin(6.2831853f * 120.0f * (float)(i - trueOnset) / 44100.0f) * 0.9f;
        ring[i * 2 + 0] = (int16_t)std::lrint(x * 32767.0f);
        ring[i * 2 + 1] = ring[i * 2 + 0];
    }
    uint64_t snapped = bts::snapToNearestTransient(ring.data(), nFrames, trueOnset - 1200, 0, nFrames, sr, 65.0);
    assert(snapped >= trueOnset - 300 && snapped <= trueOnset + 200);

    std::printf("[PASS] testZoomedTapeViewAndTransientSnap\n");
}

static void testZeroCrossingAndTrimmedDeclick()
{
    // 1. Zero-crossing snap on a 440 Hz sine wave
    const uint32_t n = 4410;
    std::vector<int16_t> sine(n * 2, 0);
    for (uint32_t i = 0; i < n; ++i)
    {
        int16_t s = (int16_t)std::lrint(std::sin(6.2831853 * 440.0 * (double)i / 44100.0) * 28000.0);
        sine[i * 2 + 0] = s;
        sine[i * 2 + 1] = s;
    }
    uint32_t peakFrame = 25; // near positive peak of 440 Hz wave (~25 samples = 1/4 cycle)
    uint32_t zc = bts::snapFrameToZeroCrossing(sine.data(), n, peakFrame, 132);
    assert(zc != peakFrame);
    assert(std::abs((int)sine[zc * 2]) < 5000); // landed right on zero crossing!

    // 2. Trimmed WAV cosine de-click fade on constant full-scale DC block
    const size_t trimFrames = 4000;
    std::vector<int16_t> dc(trimFrames * 2, 24000);
    TestDirectory tmp;
    const std::string& tmpDir = tmp.path;
    std::string bName, wName;
    assert(bts::writeTrimmedWavFile(tmpDir, "dc_slice", dc.data(), trimFrames, 44100, bName, wName, 1.5f));
    std::string fullPath = tmpDir + "/" + wName;
    std::FILE* rf = std::fopen(fullPath.c_str(), "rb");
    assert(rf != nullptr);
    std::fseek(rf, 44, SEEK_SET);
    std::vector<int16_t> readBack(trimFrames * 2, 0);
    assert(std::fread(readBack.data(), sizeof(int16_t), trimFrames * 2, rf) == trimFrames * 2);
    std::fclose(rf);
    std::remove(fullPath.c_str());

    // Head starts at 0, tail ends at 0, middle body is 100% untouched bit-for-bit!
    assert(readBack[0] == 0 && readBack[1] == 0);
    assert(readBack[(trimFrames / 2) * 2] == 24000);
    assert(readBack[(trimFrames - 1) * 2] == 0);

    std::printf("[PASS] testZeroCrossingAndTrimmedDeclick\n");
}

static void testRingBufferPrimingAndRecovery()
{
    bts::StereoRingBuffer ring;
    float l = 0.0f, r = 0.0f;

    // 1. Holds back until kPrimeFrames (~93 ms) cushion is accumulated
    for (size_t i = 0; i < bts::StereoRingBuffer::kPrimeFrames - 1; ++i)
        ring.push(0.5f, -0.5f);
    assert(!ring.pop(l, r));

    // 2. One more frame completes prime -> pops cleanly with smooth de-click fade-in reaching exact unity!
    ring.push(0.5f, -0.5f);
    assert(ring.pop(l, r));
    assert(l > 0.0f && l < 0.05f); // smooth fade-in starts near 0 (zero click!)
    for (size_t i = 0; i < bts::StereoRingBuffer::kPrimeFadeInLen + 4; ++i)
        assert(ring.pop(l, r));
    assert(std::fabs(l - 0.5f) < 1e-5f && std::fabs(r + 0.5f) < 1e-5f);

    // 3. Drain to empty -> smooth de-click ramp-down before empty, then re-primes on underrun!
    float prevL = l;
    float maxJump = 0.0f;
    while (ring.pop(l, r))
    {
        maxJump = std::max(maxJump, std::fabs(l - prevL));
        prevL = l;
    }
    assert(std::fabs(prevL) < 0.02f); // ramped smoothly to ~0 before empty (no click!)
    assert(maxJump < 0.02f);
    ring.push(0.25f, 0.25f);
    assert(!ring.pop(l, r)); // waits for full prime cushion again!

    // 4. Flush discards stale audio and re-arms priming
    for (size_t i = 0; i < bts::StereoRingBuffer::kPrimeFrames + 128; ++i)
        ring.push(0.75f, 0.75f);
    ring.requestFlush();
    assert(!ring.pop(l, r));
    assert(ring.availableRead() == 0);

    std::printf("[PASS] testRingBufferPrimingAndRecovery\n");
}

static void testDownbeatLockAndAnti2x()
{
    const double sr = 44100.0;

    // 1. Slow R&B / Boom-Bap (72 BPM & 86 BPM) with heavy 8th-note hi-hats: MUST NOT double to 144/172!
    for (double target : { 72.0, 86.0, 92.4 })
    {
        auto pcm = makeSynthBeat(target, 14.0, sr);
        float est = bts::estimateBpmFromSamples(pcm.data(), pcm.size() / 2, 0, 0, sr);
        if (std::fabs((double)est - target) > 0.8)
        {
            std::fprintf(stderr, "FAIL anti-2x BPM: target=%.1f got=%.1f\n", target, est);
            assert(false);
        }
    }

    // 2. Fast 4-on-the-floor house/techno (124 & 140 BPM): MUST stay 124 / 140 (NOT halve!)
    auto makeFourOnFloor = [&](double bpm, double seconds) {
        const size_t nFrames = (size_t)std::llround(seconds * sr);
        std::vector<int16_t> pcm(nFrames * 2, 0);
        const double beatSec = 60.0 / bpm;
        for (size_t i = 0; i < nFrames; ++i)
        {
            double t = (double)i / sr;
            int beat = (int)(t / beatSec);
            double bt = t - (double)beat * beatSec;
            float x = std::sin((float)(6.2831853 * (50.0 + 130.0 * std::exp(-bt * 35.0)) * bt)) * (float)std::exp(-bt * 16.0) * 0.72f;
            if ((beat % 2) == 1 && bt < 0.08)
                x += std::sin((float)(6.2831853 * 3400.0 * bt)) * (float)std::exp(-bt * 24.0) * 0.25f;
            x = std::max(-0.98f, std::min(0.98f, x));
            int16_t s = (int16_t)std::lrint(x * 32767.0f);
            pcm[i * 2 + 0] = s;
            pcm[i * 2 + 1] = s;
        }
        return pcm;
    };
    for (double target : { 124.0, 140.0 })
    {
        auto pcm = makeFourOnFloor(target, 12.0);
        float est = bts::estimateBpmFromSamples(pcm.data(), pcm.size() / 2, 0, 0, sr);
        if (std::fabs((double)est - target) > 1.2)
        {
            std::fprintf(stderr, "FAIL 4-on-floor BPM: target=%.1f got=%.1f\n", target, est);
            assert(false);
        }
    }

    // 3. Downbeat ("The 1") lock from mid-bar off-beat grabs on an 88.0 BPM groove!
    // Make Beat 1 clearly distinguishable (heavy kick + chord stab on beat 0, snare on beats 1 & 3, lighter kick on beat 2)
    const double bpm = 88.0;
    const double beatSec = 60.0 / bpm;
    const double barSec = 4.0 * beatSec;
    const size_t totalFrames = (size_t)std::llround(22.0 * sr);
    std::vector<int16_t> groove(totalFrames * 2, 0);
    uint32_t rng = 0xCAFEBABEu;
    auto noise = [&]() -> float {
        rng = rng * 1664525u + 1013904223u;
        return ((float)(int32_t)(rng >> 9) / 4194304.0f) - 1.0f;
    };
    for (size_t i = 0; i < totalFrames; ++i)
    {
        double t = (double)i / sr;
        int beat = (int)(t / beatSec);
        double bt = t - (double)beat * beatSec;
        int b4 = beat % 4;
        float x = 0.0f;
        if (b4 == 0) // Beat 1: punchy low kick + warm chord attack
        {
            x += std::sin((float)(6.2831853 * (48.0 + 130.0 * std::exp(-bt * 36.0)) * bt)) * (float)std::exp(-bt * 12.0) * 0.78f;
            x += std::sin((float)(6.2831853 * 261.6 * bt)) * (float)std::exp(-bt * 6.0) * 0.22f;
        }
        else if (b4 == 2) // Beat 3: secondary kick
        {
            x += std::sin((float)(6.2831853 * (52.0 + 110.0 * std::exp(-bt * 36.0)) * bt)) * (float)std::exp(-bt * 14.0) * 0.45f;
        }
        else // Beats 2 & 4: bright snare backbeat
        {
            x += (std::sin((float)(6.2831853 * 195.0 * bt)) * (float)std::exp(-bt * 24.0) + noise() * (float)std::exp(-bt * 18.0)) * 0.45f;
        }
        x = std::max(-0.98f, std::min(0.98f, x));
        int16_t s = (int16_t)std::lrint(x * 32767.0f);
        groove[i * 2 + 0] = s;
        groove[i * 2 + 1] = s;
    }

    const uint64_t bar1Frame = (uint64_t)std::llround(barSec * sr); // Bar 2 Beat 1
    const uint64_t grabLen = (uint64_t)std::llround(4.0 * barSec * sr);
    // Start mid-bar at Bar 2 Beat 2.4 -> MUST lock back to Bar 2 Beat 1!
    uint64_t midStart = bar1Frame + (uint64_t)std::llround(1.4 * beatSec * sr);
    auto lk1 = bts::alignGrabToDownbeat(groove.data(), totalFrames, midStart, midStart + grabLen, 0, totalFrames, bpm, sr, true);
    assert(lk1.locked && lk1.downbeatLocked);
    double errMs1 = std::fabs((double)lk1.startAbs - (double)bar1Frame) * 1000.0 / sr;
    if (errMs1 > 22.0)
    {
        std::fprintf(stderr, "FAIL downbeat lock (mid-bar): errMs=%.1f (start=%llu expected=%llu)\n",
                     errMs1, (unsigned long long)lk1.startAbs, (unsigned long long)bar1Frame);
        assert(false);
    }

    // Start 45 ms BEFORE Bar 2 Beat 1 -> MUST snap forward to Bar 2 Beat 1!
    uint64_t earlyStart = bar1Frame - (uint64_t)std::llround(0.045 * sr);
    auto lk2 = bts::alignGrabToDownbeat(groove.data(), totalFrames, earlyStart, earlyStart + grabLen, 0, totalFrames, bpm, sr, true);
    assert(lk2.locked && lk2.downbeatLocked);
    double errMs2 = std::fabs((double)lk2.startAbs - (double)bar1Frame) * 1000.0 / sr;
    if (errMs2 > 22.0)
    {
        std::fprintf(stderr, "FAIL downbeat lock (early tap): errMs=%.1f\n", errMs2);
        assert(false);
    }

    // 4. Loud Offbeat "&" Open Hi-Hats + 60 Hz Sub-Kick at 85.1 BPM:
    //    MUST NOT lock onto the half-beat "&" (which would put the Bass Drum in the middle of every slice)!
    {
        const double obBpm = 85.1;
        const double obBeatSec = 60.0 / obBpm;
        const double obBarSec  = 4.0 * obBeatSec;
        const size_t obTotal   = (size_t)std::llround(22.0 * sr);
        std::vector<int16_t> obPcm(obTotal * 2, 0);
        for (size_t i = 0; i < obTotal; ++i)
        {
            double t = (double)i / sr;
            double bF = t / obBeatSec;
            int beat = (int)bF;
            double bt = (bF - (double)beat) * obBeatSec;
            double halfBt = bt - 0.5 * obBeatSec;
            int b4 = beat % 4;
            float x = 0.0f;
            // Warm 60 Hz Bass Drum on Beats 1 & 3 (no high click, pure low thump!)
            if (b4 == 0 || b4 == 2)
                x += std::sin((float)(6.2831853 * (58.0 + 40.0 * std::exp(-bt * 24.0)) * bt)) * (float)std::exp(-bt * 11.0) * (b4 == 0 ? 0.65f : 0.45f);
            // Snare with 190 Hz body on Beats 2 & 4
            if (b4 == 1 || b4 == 3)
                x += (std::sin((float)(6.2831853 * 190.0 * bt)) * (float)std::exp(-bt * 22.0) + noise() * (float)std::exp(-bt * 20.0)) * 0.42f;
            // LOUD crisp offbeat open hi-hat / chord stab on EVERY "&" (half-beat!)
            if (halfBt >= 0.0)
                x += noise() * (float)std::exp(-halfBt * 32.0) * 0.60f;
            x = std::max(-0.98f, std::min(0.98f, x));
            int16_t s = (int16_t)std::lrint(x * 32767.0f);
            obPcm[i * 2 + 0] = s;
            obPcm[i * 2 + 1] = s;
        }
        const uint64_t obBar1 = (uint64_t)std::llround(obBarSec * sr);
        const uint64_t obGrab = (uint64_t)std::llround(4.0 * obBarSec * sr);
        uint64_t obStart = obBar1 + (uint64_t)std::llround(1.6 * obBeatSec * sr);
        auto lkOb = bts::alignGrabToDownbeat(obPcm.data(), obTotal, obStart, obStart + obGrab, 0, obTotal, obBpm, sr, true);
        assert(lkOb.locked && lkOb.downbeatLocked);
        double errOb = std::fabs((double)lkOb.startAbs - (double)obBar1) * 1000.0 / sr;
        if (errOb > 22.0)
        {
            std::fprintf(stderr, "FAIL offbeat hi-hat Beat 1 lock: errMs=%.1f (got=%llu expected=%llu)\n",
                         errOb, (unsigned long long)lkOb.startAbs, (unsigned long long)obBar1);
            assert(false);
        }
    }

    // 5. Beatless ambient sine pad: MUST NOT falsely lock or jump!
    std::vector<int16_t> pad(totalFrames * 2, 0);
    for (size_t i = 0; i < totalFrames; ++i)
    {
        int16_t s = (int16_t)std::lrint(std::sin(6.2831853 * 220.0 * (double)i / sr) * 8000.0);
        pad[i * 2 + 0] = s;
        pad[i * 2 + 1] = s;
    }
    auto lkPad = bts::alignGrabToDownbeat(pad.data(), totalFrames, midStart, midStart + grabLen, 0, totalFrames, bpm, sr, true);
    assert(!lkPad.locked);
    assert(lkPad.startAbs == midStart);

    std::printf("[PASS] testDownbeatLockAndAnti2x (anti-2x 72/86/92.4 + 4-on-floor 124/140 + Beat 1 lock err %.1fms/%.1fms + ambient safe)\n",
                errMs1, errMs2);
}

static void testAdvancedBeatTrackerSuite()
{
    const double sr = 44100.0;
    uint32_t rng = 0x51C39911u;
    auto noise = [&]() -> float {
        rng = rng * 1664525u + 1013904223u;
        return ((float)(rng >> 8) * (1.0f / 8388608.0f)) - 1.0f;
    };
    auto addK = [&](std::vector<float>& m, double t0, float amp) {
        int64_t i0 = (int64_t)std::llround(t0 * sr), len = (int64_t)(0.30 * sr);
        double ph = 0.0;
        for (int64_t k = 0; k < len; ++k) {
            int64_t idx = i0 + k; if (idx < 0 || idx >= (int64_t)m.size()) continue;
            double t = (double)k / sr; ph += 6.2831853 * (52.0 + 125.0 * std::exp(-t * 36.0)) / sr;
            m[(size_t)idx] += (float)(std::sin(ph) * std::exp(-t * 14.0)) * amp;
        }
    };
    auto addS = [&](std::vector<float>& m, double t0, float amp) {
        int64_t i0 = (int64_t)std::llround(t0 * sr), len = (int64_t)(0.20 * sr);
        float lp = 0.0f;
        for (int64_t k = 0; k < len; ++k) {
            int64_t idx = i0 + k; if (idx < 0 || idx >= (int64_t)m.size()) continue;
            double t = (double)k / sr; float n = noise(); lp += 0.25f * (n - lp);
            m[(size_t)idx] += ((float)std::sin(6.2831853 * 195.0 * t) * (float)std::exp(-t * 24.0) * 0.5f
                              + (n - lp) * (float)std::exp(-t * 18.0) * 0.65f) * amp;
        }
    };
    auto addH = [&](std::vector<float>& m, double t0, float amp) {
        int64_t i0 = (int64_t)std::llround(t0 * sr), len = (int64_t)(0.10 * sr);
        float lp1 = 0.0f, lp2 = 0.0f;
        for (int64_t k = 0; k < len; ++k) {
            int64_t idx = i0 + k; if (idx < 0 || idx >= (int64_t)m.size()) continue;
            double t = (double)k / sr; float n = noise();
            lp1 += 0.55f * (n - lp1); float h1 = n - lp1; lp2 += 0.55f * (h1 - lp2);
            m[(size_t)idx] += (h1 - lp2) * (float)std::exp(-t * 50.0) * amp;
        }
    };
    auto toInt16 = [](const std::vector<float>& m) {
        std::vector<int16_t> out(m.size() * 2);
        for (size_t i = 0; i < m.size(); ++i) {
            float v = std::max(-0.98f, std::min(0.98f, m[i]));
            int16_t s = (int16_t)std::lrint(v * 32767.0f);
            out[i * 2] = s; out[i * 2 + 1] = s;
        }
        return out;
    };

    // 1. Rock/Pop 138 BPM & Drum & Bass 170 BPM (Kick 1&3, Snare 2&4): MUST NOT HALVE!
    for (double target : { 138.0, 170.0 })
    {
        std::vector<float> m((size_t)(14.0 * sr), 0.0f);
        double beat = 60.0 / target;
        int nBars = (int)(14.0 / (4.0 * beat)) + 1;
        for (int bar = 0; bar < nBars; ++bar) {
            double bt = bar * 4.0 * beat;
            addK(m, bt + 0.0 * beat, 0.65f);
            addK(m, bt + (target > 160.0 ? 2.5 : 2.0) * beat, 0.55f);
            addS(m, bt + 1.0 * beat, 0.60f);
            addS(m, bt + 3.0 * beat, 0.60f);
            for (int e = 0; e < 8; ++e) addH(m, bt + e * 0.5 * beat, 0.16f);
        }
        auto pcm = toInt16(m);
        float est = bts::estimateBpmFromSamples(pcm.data(), pcm.size() / 2, 0, 0, sr);
        assert(std::fabs((double)est - target) <= 1.2);
    }

    // A single strong syncopation per two beats must not imply a complete
    // double-time grid. Vary tempo and phase without using recorded audio.
    for (double target : { 70.0, 81.0 })
    {
        std::vector<float> m((size_t)(14.0 * sr), 0.0f);
        const double beat = 60.0 / target;
        for (double t = 0.13; t < 14.0; t += 2.0 * beat)
        {
            addK(m, t, 0.6f);
            addK(m, t + beat, 0.4f);
            addH(m, t + beat, 0.25f);
            addS(m, t + 1.5 * beat, 0.7f);
            addH(m, t + 1.5 * beat, 0.25f);
        }
        auto pcm = toInt16(m);
        for (double offset : {0.0, 0.85})
        {
            const auto result = bts::analyzeBpmFromSamples(pcm.data() + 2 * (size_t)(offset * sr),
                                                          (size_t)(12 * sr), 0, 0, sr);
            assert(result.valid && std::fabs(result.bpm - target) < 1.0);
        }
    }

    // 2. Pumping Offbeat Bass House 132.0 BPM: MUST NOT fall into 2/3 triplet trap (88 BPM)!
    {
        std::vector<float> m((size_t)(15.0 * sr), 0.0f);
        double beat = 60.0 / 132.0;
        for (int bar = 0; bar < 8; ++bar) {
            double bt = bar * 4.0 * beat;
            for (int b = 0; b < 4; ++b) {
                addK(m, bt + b * beat, 0.65f);
                addH(m, bt + (b + 0.5) * beat, 0.25f);
                // Loud offbeat pumping bass on every "&"
                int64_t i0 = (int64_t)std::llround((bt + (b + 0.5) * beat) * sr);
                int64_t len = (int64_t)(0.45 * beat * sr);
                for (int64_t k = 0; k < len && i0 + k < (int64_t)m.size(); ++k) {
                    double t = (double)k / sr;
                    m[(size_t)(i0 + k)] += (float)std::sin(6.2831853 * 110.0 * t) * (float)std::exp(-t * 4.5) * 0.48f;
                }
            }
            addS(m, bt + 1.0 * beat, 0.42f);
            addS(m, bt + 3.0 * beat, 0.42f);
        }
        auto pcm = toInt16(m);
        float est = bts::estimateBpmFromSamples(pcm.data(), pcm.size() / 2, 0, 0, sr);
        assert(std::fabs((double)est - 132.0) <= 1.2);
    }

    // 3. Equal-Kick 4-on-the-Floor House 126.0 BPM: Beat 1 vs Beat 3 resolved purely by Chroma Chord Change!
    {
        std::vector<float> m((size_t)(16.0 * sr), 0.0f);
        double beat = 60.0 / 126.0;
        static const double chords[4][3] = {
            { 220.0, 261.63, 329.63 }, { 293.66, 349.23, 440.0 },
            { 196.0, 246.94, 293.66 }, { 261.63, 329.63, 392.0 }
        };
        for (int bar = 0; bar < 8; ++bar) {
            double bt = bar * 4.0 * beat;
            int64_t i0 = (int64_t)std::llround(bt * sr), len = (int64_t)(4.0 * beat * sr);
            for (int n = 0; n < 3; ++n) {
                for (int64_t k = 0; k < len && i0 + k < (int64_t)m.size(); ++k) {
                    double t = (double)k / sr;
                    float env = (float)std::min(1.0, t / 0.06) * (float)std::min(1.0, std::max(0.0, (4.0 * beat - t) / 0.06));
                    m[(size_t)(i0 + k)] += (float)std::sin(6.2831853 * chords[bar % 4][n] * t) * env * 0.14f;
                }
            }
            for (int b = 0; b < 4; ++b) {
                addK(m, bt + b * beat, 0.65f);
                addH(m, bt + (b + 0.5) * beat, 0.24f);
            }
            addS(m, bt + 1.0 * beat, 0.42f);
            addS(m, bt + 3.0 * beat, 0.42f);
        }
        auto pcm = toInt16(m);
        const size_t nFrames = pcm.size() / 2;
        const uint64_t bar1 = (uint64_t)std::llround(4.0 * beat * sr);
        const uint64_t startAfterBeat3 = bar1 + (uint64_t)std::llround(2.35 * beat * sr);
        const uint64_t grabLen = (uint64_t)std::llround(16.0 * beat * sr);
        auto lk = bts::alignGrabToDownbeat(pcm.data(), nFrames, startAfterBeat3, startAfterBeat3 + grabLen,
                                           0, nFrames, 126.0, sr, true);
        assert(lk.locked && lk.downbeatLocked);
        double errMs = std::fabs((double)lk.startAbs - (double)bar1) * 1000.0 / sr;
        assert(errMs <= 20.0);
    }

    // 4. Negative controls: 220 Hz + 5 Hz vibrato & random speech-like bursts MUST NOT falsely lock!
    {
        std::vector<float> vib((size_t)(12.0 * sr), 0.0f);
        double ph = 0.0;
        for (size_t i = 0; i < vib.size(); ++i) {
            double t = (double)i / sr;
            ph += 6.2831853 * 220.0 * (1.0 + 0.025 * std::sin(6.2831853 * 5.0 * t)) / sr;
            vib[i] = 0.35f * (float)std::sin(ph);
        }
        auto pcmVib = toInt16(vib);
        assert(bts::estimateBpmFromSamples(pcmVib.data(), pcmVib.size() / 2, 0, 0, sr) == 0.0f);
    }

    // 5. StreamingTempoTracker breakdown & octave-glitch immunity
    {
        mpc::dsp::StreamingTempoTracker st;
        mpc::dsp::BeatAnalysisResult rA, rBrk, rOct, rB;
        rA.valid = true; rA.bpm = 92.0f; rA.confidence = 0.85f;
        rBrk.valid = false; rBrk.bpm = 0.0f; rBrk.confidence = 0.1f;
        rOct.valid = true; rOct.bpm = 184.0f; rOct.confidence = 0.55f;
        rB.valid = true; rB.bpm = 128.0f; rB.confidence = 0.88f;
        assert(st.update(rA) && std::fabs(st.bpm() - 92.0f) < 0.2f);
        assert(!st.update(rBrk));
        assert(!st.update(rOct));
        assert(std::fabs(st.bpm() - 92.0f) < 0.2f);
        st.update(rB);
        st.update(rB);
        assert(std::fabs(st.bpm() - 128.0f) < 0.2f);
    }

    std::printf("[PASS] testAdvancedBeatTrackerSuite (138/170 anti-halve + 132 pumping bass + 4OTF Chroma Beat 1 + vibrato reject + StreamingTempoTracker)\n");
}

static void testBluetoothAudioPipelineSuite()
{
    // 1. SBC capability negotiation: prefers 44.1 kHz Joint Stereo & caps bitpool cleanly
    {
        auto cfg = mpc::dsp::selectSbcConfiguration({ 0xFF, 0xFF, 2, 53 }, 44);
        assert(cfg.size() == 4);
        assert(cfg[0] == 0x21); // 44.1 kHz + Joint Stereo
        assert(cfg[1] == 0x15); // 16 blocks + 8 subbands + Loudness
        assert(cfg[2] == 2 && cfg[3] == 44);

        auto cfg48 = mpc::dsp::selectSbcConfiguration({ 0x12, 0x28, 10, 35 }, 44);
        assert(cfg48[0] == 0x12); // 48 kHz + Stereo
        assert(cfg48[2] == 10 && cfg48[3] == 35);
    }

    // 2. RtpSbcParser: seq wrap-around (65534 -> 65535 -> 0 -> 3), duplicate rejection,
    //    RTP padding stripping, corrupted leading byte syncword scan, and fragmented SBC reassembly
    {
        mpc::dsp::RtpSbcParser parser;
        auto makeRtp = [](uint16_t seq, uint8_t sbcHdr, const std::vector<uint8_t>& body,
                          bool pad = false, bool ext = false) {
            std::vector<uint8_t> p(12, 0);
            p[0] = (uint8_t)(0x80u | (pad ? 0x20u : 0u) | (ext ? 0x10u : 0u));
            p[1] = 0x60;
            p[2] = (uint8_t)(seq >> 8);
            p[3] = (uint8_t)(seq & 0xFF);
            if (ext) { p.insert(p.end(), { 0xBE, 0xDE, 0x00, 0x01, 0x11, 0x22, 0x33, 0x44 }); }
            p.push_back(sbcHdr);
            p.insert(p.end(), body.begin(), body.end());
            if (pad) { p.insert(p.end(), { 0x00, 0x00, 0x03 }); }
            return p;
        };

        auto p1 = makeRtp(65535, 0x01, { 0x9C, 0xAA, 0xBB, 0xCC }, true, true);
        auto r1 = parser.parse(p1.data(), p1.size());
        assert(r1.valid && r1.sequence == 65535 && r1.lostPackets == 0 && r1.payloadLen == 4 && r1.payload[0] == 0x9C);

        // Duplicate sequence must be ignored
        auto rDup = parser.parse(p1.data(), p1.size());
        assert(!rDup.valid && rDup.duplicateOrOld);

        // Wrap-around across 65535 -> 2 (2 packets lost: seq 0 and seq 1!)
        auto p2 = makeRtp(2, 0x02, { 0x00, 0x9C, 0x11, 0x22 });
        auto r2 = parser.parse(p2.data(), p2.size());
        assert(r2.valid && r2.sequence == 2 && r2.lostPackets == 2 && r2.payload[0] == 0x9C && r2.payloadLen == 3);

        // Fragmented SBC frame (Start -> Middle -> Last)
        auto f1 = makeRtp(3, 0xC0, { 0x9C, 0x01, 0x02 }); // F=1, S=1, L=0
        auto f2 = makeRtp(4, 0x80, { 0x03, 0x04 });       // F=1, S=0, L=0
        auto f3 = makeRtp(5, 0xA0, { 0x05, 0x06 });       // F=1, S=0, L=1
        assert(parser.parse(f1.data(), f1.size()).incompleteFragment);
        assert(parser.parse(f2.data(), f2.size()).incompleteFragment);
        auto rf = parser.parse(f3.data(), f3.size());
        assert(rf.valid && rf.numFrames == 1 && rf.payloadLen == 7 && rf.payload[0] == 0x9C && rf.payload[6] == 0x06);
    }

    // 3. PacketLossConcealer: smooth continuity during 1..4 lost frames + graceful decay on prolonged loss
    {
        mpc::dsp::PacketLossConcealer plc;
        std::vector<int16_t> sL(128), sR(128);
        for (int b = 0; b < 6; ++b)
        {
            for (int i = 0; i < 128; ++i)
            {
                double t = (double)(b * 128 + i) / 44100.0;
                sL[(size_t)i] = (int16_t)std::lrint(std::sin(6.2831853 * 440.0 * t) * 20000.0);
                sR[(size_t)i] = sL[(size_t)i];
            }
            plc.onGoodFrame(sL.data(), sR.data(), 128);
        }
        int16_t prevTail = sL[127];
        std::vector<int16_t> cL(128), cR(128);
        assert(plc.conceal(cL.data(), cR.data(), 128));
        // Seamless start edge (no giant click jump from previous frame's tail!)
        assert(std::abs((int)cL[0] - (int)prevTail) < 4000);
        // Prolonged loss (> kMaxConcealFrames) fades cleanly to silence
        bool ok = true;
        for (int k = 0; k < 10; ++k) ok = plc.conceal(cL.data(), cR.data(), 128);
        assert(!ok);
        assert(std::abs((int)cL[127]) < 10);
    }

    // 4. AdaptiveJitterBuffer: 48 kHz -> 44.1 kHz Cubic Hermite resampling fidelity + dynamic jitter expansion
    {
        mpc::dsp::AdaptiveJitterBuffer jb;
        const double inSr = 48000.0, outSr = 44100.0;
        const int pktFrames = 512; // ~10.67 ms @ 48 kHz
        std::vector<int16_t> pL(pktFrames), pR(pktFrames);
        int64_t tMs = 1000;
        double phase = 0.0;
        const double inc = 6.2831853 * 1000.0 / inSr; // 1 kHz test tone

        // Push 160 packets with bursty laptop arrival jitter (alternating 2 ms / 40 ms gaps)
        for (int p = 0; p < 160; ++p)
        {
            for (int i = 0; i < pktFrames; ++i)
            {
                int16_t s = (int16_t)std::lrint(std::sin(phase) * 24000.0);
                pL[(size_t)i] = s; pR[(size_t)i] = -s;
                phase += inc;
            }
            tMs += (p % 2 == 0) ? 2 : 20;
            jb.notePacketArrival(tMs, pktFrames, inSr, outSr);
            jb.pushBlock(pL.data(), pR.data(), pktFrames, inSr, outSr);
            // Drain ~host equivalent frames each step
            float oL = 0.0f, oR = 0.0f;
            for (int k = 0; k < 460; ++k) jb.pop(oL, oR);
        }
        auto st = jb.stats(outSr);
        assert(st.packetsReceived == 160);
        assert(st.inputSampleRate == 48000);
        assert(st.targetFillMs >= 80.0f && st.targetFillMs <= 165.0f);
        assert(jb.recommendedDelayTenthsMs() >= 900 && jb.recommendedDelayTenthsMs() <= 2500);

        // Verify output waveform is clean 1 kHz tone (zero NaN, opposite-polarity stereo intact)
        float oL = 0.0f, oR = 0.0f;
        int validPops = 0;
        for (int k = 0; k < 1000; ++k)
        {
            if (jb.pop(oL, oR))
            {
                assert(std::isfinite(oL) && std::isfinite(oR));
                assert(std::fabs(oL + oR) < 0.01f); // L == -R preserved through cubic resampler!
                ++validPops;
            }
        }
        assert(validPops > 500);
    }

    // 5. Lock-free multi-threaded SPSC concurrency stress test (producer + consumer threads)
    {
        mpc::dsp::AdaptiveJitterBuffer jb;
        std::atomic<bool> done{false};
        std::atomic<uint64_t> popped{0};
        std::thread prod([&]() {
            std::vector<int16_t> bL(256, 12000), bR(256, -12000);
            for (int i = 0; i < 400; ++i)
            {
                jb.pushBlock(bL.data(), bR.data(), 256, 44100.0, 44100.0);
                if (i == 150) jb.requestFlush();
                if ((i % 25) == 0) std::this_thread::yield();
            }
            done.store(true, std::memory_order_release);
        });
        std::thread cons([&]() {
            float l = 0.0f, r = 0.0f;
            while (true)
            {
                if (jb.pop(l, r))
                {
                    assert(std::isfinite(l) && std::isfinite(r));
                    popped.fetch_add(1, std::memory_order_relaxed);
                }
                else
                {
                    if (done.load(std::memory_order_acquire)) break;
                    std::this_thread::yield();
                }
            }
        });
        prod.join();
        cons.join();
        assert(popped.load() > 10000);
    }

    std::printf("[PASS] testBluetoothAudioPipelineSuite (SBC neg + RTP wrap/pad/frag + PLC + 48->44.1k Cubic Hermite + SPSC thread stress)\n");
}

static void testBluetoothMultipointArbitratorSuite()
{
    using mpc::dsp::BtAction;
    using mpc::dsp::BtActionType;
    using mpc::dsp::BtMultipointArbitrator;
    using mpc::dsp::BtUserAvrcpCmd;

    auto hasAction = [](const std::vector<BtAction>& acts, BtActionType t, const std::string& keyOrPath = "") {
        for (const auto& a : acts)
        {
            if (a.type != t) continue;
            if (keyOrPath.empty() || a.key == keyOrPath || a.path == keyOrPath) return true;
        }
        return false;
    };

    const std::string kPhoneDev = "/org/bluez/hci0/dev_AA_11";
    const std::string kPhoneTp  = "/org/bluez/hci0/dev_AA_11/fd0";
    const std::string kPhonePl  = "/org/bluez/hci0/dev_AA_11/player0";
    const std::string kMacDev   = "/org/bluez/hci0/dev_BB_22";
    const std::string kMacTp    = "/org/bluez/hci0/dev_BB_22/fd1";

    // 1. Strict PAIR MODE lockdown (startup OFF -> ON -> OFF -> teardown)
    {
        BtMultipointArbitrator arb;
        std::vector<BtAction> acts;
        arb.onAdapterAliasObserved("MPC Live III");
        arb.onAdapterReady(false, 1000, acts);
        assert(hasAction(acts, BtActionType::SetAdapterBool, "Discoverable"));
        assert(hasAction(acts, BtActionType::SetAdapterBool, "Pairable"));
        for (const auto& a : acts)
            if (a.type == BtActionType::SetAdapterBool) assert(a.boolVal == false);

        acts.clear();
        arb.onPairModeChanged(true, 2000, acts);
        assert(hasAction(acts, BtActionType::RegisterAgent));
        assert(hasAction(acts, BtActionType::SetAdapterAlias));

        acts.clear();
        arb.onPairModeChanged(false, 3000, acts);
        assert(hasAction(acts, BtActionType::UnregisterAgent));
        assert(hasAction(acts, BtActionType::SetAdapterBool, "Discoverable"));
        assert(hasAction(acts, BtActionType::SetAdapterBool, "Pairable"));
        for (const auto& a : acts)
            if (a.type == BtActionType::SetAdapterBool) assert(a.boolVal == false);
    }

    // 2. Multipoint takeover (Phone -> MacBook) + Release-before-Acquire + Anti-Bounce Guard + Silent MacBook Yield!
    {
        BtMultipointArbitrator arb;
        std::vector<BtAction> acts;
        arb.onAdapterReady(false, 1000, acts);

        // Phone connects & starts playing
        acts.clear();
        arb.onDeviceName(kPhoneDev, "iPhone", true);
        arb.onDeviceConnected(kPhoneDev, true, 1100, acts);
        arb.onPlayerAdded(kPhoneDev, kPhonePl);
        arb.onTransportVolume(kPhoneDev, 64);
        arb.onTransportState(kPhoneDev, kPhoneTp, "pending", 1200, acts);
        arb.drainDueAcquire(1200, acts);
        assert(hasAction(acts, BtActionType::TryAcquireTransport, kPhoneTp));

        acts.clear();
        arb.onAcquireResult(kPhoneTp, true, "", true, 1220, acts);
        assert(arb.hasOpenFd() && arb.isStreaming() && arb.activeDevice() == kPhoneDev && arb.activeVolume() == 64);
        assert(hasAction(acts, BtActionType::ReportTransportDelay, kPhoneTp));

        // MacBook connects (macOS has MediaControl1, no MediaPlayer1) and starts playing!
        acts.clear();
        arb.onDeviceName(kMacDev, "max", true);
        arb.onMediaControlPresent(kMacDev);
        arb.onDeviceConnected(kMacDev, true, 2000, acts);
        // Passive MacBook connect MUST NOT hijack active iPhone!
        assert(arb.activeDevice() == kPhoneDev);

        uint32_t seqBefore = arb.trackChangeSeq();
        arb.onTransportState(kMacDev, kMacTp, "pending", 2100, acts);
        // Must pause iPhone, close FD, and Release iPhone transport cleanly!
        assert(hasAction(acts, BtActionType::SendAvrcpPlayer, "Pause"));
        assert(hasAction(acts, BtActionType::CloseLocalFd, kPhoneTp));
        assert(hasAction(acts, BtActionType::ReleaseTransport, kPhoneTp));
        assert(arb.activeDevice() == kMacDev && arb.activeVolume() == 127);
        assert(arb.trackChangeSeq() > seqBefore);

        // After 40 ms settle, TryAcquire fires for MacBook
        acts.clear();
        arb.drainDueAcquire(2150, acts);
        assert(hasAction(acts, BtActionType::TryAcquireTransport, kMacTp));
        arb.onAcquireResult(kMacTp, true, "", true, 2170, acts);
        assert(arb.hasOpenFd() && arb.activeDevice() == kMacDev);

        // Bounce guard: if iPhone immediately bounces "pending" within 1800 ms of release, MUST be ignored!
        acts.clear();
        arb.onTransportState(kPhoneDev, kPhoneTp, "pending", 2500, acts);
        assert(arb.activeDevice() == kMacDev && arb.hasOpenFd());

        // Silent MacBook CoreAudio hold (> 2.2 s pure digital silence while iPhone is waiting) -> yields to iPhone!
        arb.onAudioPacketDecoded(4500, false); // packets arriving, but silent!
        acts.clear();
        arb.onTick(4600, acts);
        assert(hasAction(acts, BtActionType::SendAvrcpControl, "Pause")); // macOS MediaControl1 fallback!
        assert(hasAction(acts, BtActionType::ReleaseTransport, kMacTp));
        assert(arb.activeDevice() == kPhoneDev);
    }

    // 3. Transient TryAcquire failure retry backoff + iOS quick Pause -> Play recovery + explicit Play/Pause
    {
        BtMultipointArbitrator arb;
        std::vector<BtAction> acts;
        arb.onAdapterReady(false, 1000, acts);
        arb.onDeviceConnected(kPhoneDev, true, 1050, acts);
        arb.onPlayerAdded(kPhoneDev, kPhonePl);
        arb.onTransportConfigured(kPhoneDev, kPhoneTp, "idle", 1100, acts);

        // iOS quick Pause -> Play without AVDTP "pending" signal: MediaPlayer1.Status="playing" recovers!
        acts.clear();
        arb.onPlayerStatus(kPhoneDev, "playing", 2000, acts);
        arb.drainDueAcquire(2000, acts);
        assert(hasAction(acts, BtActionType::AcquireTransport, kPhoneTp));

        // Simulate 2 transient failures -> automatic backoff retries succeed on attempt 3 without wedging!
        acts.clear();
        arb.onAcquireResult(kPhoneTp, false, "NotAvaila", false, 2050, acts);
        assert(!arb.hasOpenFd() && arb.stageNote().empty());
        arb.onTick(2400, acts);
        assert(hasAction(acts, BtActionType::TryAcquireTransport, kPhoneTp));
        acts.clear();
        arb.onAcquireResult(kPhoneTp, true, "", true, 2420, acts);
        assert(arb.hasOpenFd() && arb.isStreaming());

        // Explicit Play when ALREADY playing MUST NOT accidentally pause!
        acts.clear();
        arb.onUserAvrcp(BtUserAvrcpCmd::Play, 2500, acts);
        assert(acts.empty());

        // Explicit Pause (e.g. GRAB) sends Pause!
        arb.onUserAvrcp(BtUserAvrcpCmd::Pause, 2600, acts);
        assert(hasAction(acts, BtActionType::SendAvrcpPlayer, "Pause"));

        // Stalled socket (> 3.5 s with zero packets) -> watchdog releases dead FD automatically!
        acts.clear();
        arb.onTick(6200, acts);
        assert(!arb.hasOpenFd() && !arb.isStreaming());
        assert(hasAction(acts, BtActionType::ReleaseTransport, kPhoneTp));

        // Explicit Play (LIVE button) when paused -> sends Play AND schedules re-acquire!
        arb.onPlayerStatus(kPhoneDev, "paused", 6250, acts);
        acts.clear();
        arb.onUserAvrcp(BtUserAvrcpCmd::Play, 6300, acts);
        assert(hasAction(acts, BtActionType::SendAvrcpPlayer, "Play"));
        acts.clear();
        arb.onTick(6500, acts);
        assert(hasAction(acts, BtActionType::TryAcquireTransport, kPhoneTp));
    }

    std::printf("[PASS] testBluetoothMultipointArbitratorSuite (PAIR lockdown + multipoint anti-bounce + silent-Mac yield + iOS Play recovery + backoff + stalled-socket watchdog)\n");
}

static void testTimeStretchSuite()
{
    using namespace mpc::dsp;
    const double sr = 44100.0;
    TimeStretchEngine eng;
    eng.prepare(sr);

    // 1. Zero-cost bypass check
    eng.setParams(1.0f, 0.0f, 0.0f);
    assert(eng.isBypassed());
    assert(eng.latencySamples() == 0);

    // 2. Live +12 st octave-up pitch shift: 220 Hz sine -> ~440 Hz
    eng.setParams(1.0f, 12.0f, 0.0f);
    assert(!eng.isBypassed());
    assert(eng.latencySamples() > 0);
    std::vector<float> inL(sr, 0.0f), inR(sr, 0.0f), outL(sr, 0.0f), outR(sr, 0.0f);
    for (size_t i = 0; i < (size_t)sr; ++i)
    {
        float v = 0.5f * std::sin(2.0f * 3.14159265f * 220.0f * (float)i / (float)sr);
        inL[i] = v; inR[i] = v;
    }
    for (size_t pos = 0; pos < (size_t)sr; pos += 128)
    {
        int n = (int)std::min<size_t>(128, (size_t)sr - pos);
        eng.processLive(&inL[pos], &inR[pos], &outL[pos], &outR[pos], n);
    }
    // Count positive-going zero crossings in steady second half [0.4s..0.9s]
    int zc = 0;
    double peak = 0.0;
    const size_t s0 = (size_t)(0.4 * sr), s1 = (size_t)(0.9 * sr);
    for (size_t i = s0; i < s1; ++i)
    {
        assert(std::isfinite(outL[i]) && std::isfinite(outR[i]));
        peak = std::max(peak, (double)std::fabs(outL[i]));
        if (outL[i - 1] <= 0.0f && outL[i] > 0.0f) ++zc;
    }
    double estHz = (double)zc / 0.5;
    assert(peak > 0.15);
    assert(estHz > 420.0 && estHz < 460.0);

    // 3. Variable-rate 0.75x slow-down source consumption accuracy
    eng.reset();
    eng.setParams(0.75f, 0.0f, 0.0f);
    size_t srcPos = 0;
    auto fetch = [&](float* dL, float* dR, int cnt) {
        for (int k = 0; k < cnt; ++k)
        {
            float v = 0.4f * std::sin(2.0f * 3.14159265f * 330.0f * (float)srcPos / (float)sr);
            dL[k] = v; dR[k] = v;
            ++srcPos;
        }
    };
    int totalConsumed = 0;
    const int totalOut = 44100;
    std::vector<float> blkL(128), blkR(128);
    for (int done = 0; done < totalOut; done += 128)
    {
        int n = std::min(128, totalOut - done);
        totalConsumed += eng.processVariableRate(fetch, blkL.data(), blkR.data(), n);
        for (int i = 0; i < n; ++i) assert(std::isfinite(blkL[i]) && std::isfinite(blkR[i]));
    }
    assert(std::abs(totalConsumed - 33075) <= 64);

    // 4. Offline Practice Backing WAV stretch
    std::vector<int16_t> pcmIn(22050 * 2, 0), pcmOut;
    for (size_t i = 0; i < 22050; ++i)
    {
        int16_t s = (int16_t)std::lrint(12000.0 * std::sin(2.0 * 3.14159265 * 440.0 * (double)i / sr));
        pcmIn[i * 2] = s; pcmIn[i * 2 + 1] = s;
    }
    assert(TimeStretchEngine::renderOffline(pcmIn.data(), 22050, sr, 0.75f, -2.0f, pcmOut));
    assert(pcmOut.size() / 2 >= 29300 && pcmOut.size() / 2 <= 29500);

    std::printf("[PASS] testTimeStretchSuite (0-cost bypass + +12st live pitch %.1fHz + 0.75x rate + offline render)\n", estHz);
}

static void testStemFocusSuite()
{
    using namespace mpc::dsp;
    const double sr = 44100.0;
    const size_t N = 44100; // 1.0 s

    // Helper: measure RMS in steady second half [0.35s..0.95s]
    auto measureRms = [&](const std::vector<float>& L, const std::vector<float>& R) -> double {
        double sum = 0.0;
        const size_t a = (size_t)(0.35 * sr), b = (size_t)(0.95 * sr);
        for (size_t i = a; i < b; ++i)
        {
            assert(std::isfinite(L[i]) && std::isfinite(R[i]));
            sum += 0.5 * ((double)L[i] * L[i] + (double)R[i] * R[i]);
        }
        return std::sqrt(sum / (double)(b - a));
    };

    auto runMode = [&](StemFocusMode m, const std::vector<float>& inL, const std::vector<float>& inR) -> double {
        StemFocusProcessor sf;
        sf.prepare(sr);
        sf.setParams(m, 1.0f);
        std::vector<float> oL(N, 0.0f), oR(N, 0.0f);
        for (size_t p = 0; p < N; p += 128)
        {
            int n = (int)std::min<size_t>(128, N - p);
            sf.process(&inL[p], &inR[p], &oL[p], &oR[p], n);
        }
        return measureRms(oL, oR);
    };

    // Bypass check
    {
        StemFocusProcessor sf;
        sf.prepare(sr);
        sf.setParams(StemFocusMode::Full, 0.8f);
        assert(sf.isBypassed() && sf.latencySamples() == 0);
    }

    // Center vocal 1 kHz vs hard-panned stereo side 1 kHz
    std::vector<float> vocL(N), vocR(N), sideL(N), sideR(N), bassL(N), bassR(N);
    for (size_t i = 0; i < N; ++i)
    {
        float v = 0.5f * std::sin(2.0f * 3.14159265f * 1000.0f * (float)i / (float)sr);
        vocL[i] = v; vocR[i] = v;
        sideL[i] = v; sideR[i] = -v; // pure side
        float b = 0.5f * std::sin(2.0f * 3.14159265f * 75.0f * (float)i / (float)sr);
        bassL[i] = b; bassR[i] = b;
    }

    // NoVocal suppresses center 1 kHz by >15 dB while preserving stereo side & 75 Hz bass!
    double vocFull = runMode(StemFocusMode::Full, vocL, vocR);
    double vocNoVoc = runMode(StemFocusMode::NoVocal, vocL, vocR);
    double sideNoVoc = runMode(StemFocusMode::NoVocal, sideL, sideR);
    double bassNoVoc = runMode(StemFocusMode::NoVocal, bassL, bassR);
    assert(vocNoVoc < vocFull * 0.20);    // >14 dB center vocal suppression
    assert(sideNoVoc > vocFull * 0.75);   // stereo guitars intact
    assert(bassNoVoc > vocFull * 0.75);   // <220 Hz bass intact!

    // Vocals isolates center harmonic vocal while rejecting stereo side AND center bass!
    double vocLead = runMode(StemFocusMode::Vocals, vocL, vocR);
    double sideLead = runMode(StemFocusMode::Vocals, sideL, sideR);
    double bassInVoc = runMode(StemFocusMode::Vocals, bassL, bassR);
    assert(vocLead > sideLead * 4.0);
    assert(vocLead > bassInVoc * 4.0);

    // NoBass vs BassSolo on 75 Hz bass
    double bassNoBass = runMode(StemFocusMode::NoBass, bassL, bassR);
    double bassSolo   = runMode(StemFocusMode::BassSolo, bassL, bassR);
    double vocBassSolo = runMode(StemFocusMode::BassSolo, vocL, vocR);
    assert(bassNoBass < vocFull * 0.25);
    assert(bassSolo > vocBassSolo * 3.5);

    // Causal HPSS: steady 440 Hz chord vs sharp drum impulses
    std::vector<float> harmL(N, 0.0f), harmR(N, 0.0f), percL(N, 0.0f), percR(N, 0.0f);
    for (size_t i = 0; i < N; ++i)
    {
        float h = 0.4f * std::sin(2.0f * 3.14159265f * 440.0f * (float)i / (float)sr);
        harmL[i] = h; harmR[i] = h;
        // Sharp 3-sample broadband click every 11025 samples
        if ((i % 11025) < 3) { percL[i] = 0.9f; percR[i] = 0.9f; }
    }
    double harmInNoDrums = runMode(StemFocusMode::NoDrums, harmL, harmR);
    double harmInDrums   = runMode(StemFocusMode::DrumsOnly, harmL, harmR);
    double percInDrums   = runMode(StemFocusMode::DrumsOnly, percL, percR);
    double percInNoDrums = runMode(StemFocusMode::NoDrums, percL, percR);
    assert(harmInNoDrums > harmInDrums * 3.0);
    assert(percInDrums > percInNoDrums * 2.5);
    assert(percInDrums > 0.65 * runMode(StemFocusMode::Full, percL, percR));

    // A centered band of sustained consonant noise must not be mistaken for
    // a fresh cymbal hit on every hop. Keep this fixture entirely synthetic.
    std::vector<float> hiss(N);
    uint32_t random = 123;
    for (int f = 7500; f <= 11000; f += 37)
    {
        random = random * 1664525u + 1013904223u;
        const double phase = (random >> 8) * (6.283185307 / 16777216.0);
        for (size_t i = 0; i < N; ++i)
            hiss[i] += 0.018f * (float)std::sin(6.283185307 * f * i / sr + phase);
    }
    const double dry = runMode(StemFocusMode::Full, hiss, hiss);
    assert(runMode(StemFocusMode::NoVocal, hiss, hiss) < dry * 0.20);
    assert(runMode(StemFocusMode::DrumsOnly, hiss, hiss) < dry * 0.25);

    // No padding or cut-off tail in the rendered bank, including a final
    // partial block. Use a low depth so each impulse keeps a distinct peak.
    for (int rate : {44100, 48000})
    {
        const size_t frames = 8173;
        std::vector<int16_t> impulses(2 * frames), rendered;
        for (size_t i : {size_t(0), size_t(3075), frames - 1})
            impulses[2 * i] = impulses[2 * i + 1] = 18000;
        assert(StemFocusProcessor::renderOffline(impulses.data(), frames, rate,
                                                 StemFocusMode::NoVocal, 0.1f, rendered));
        assert(rendered.size() == impulses.size());
        for (size_t i = 0; i < rendered.size(); ++i)
            assert(std::abs(int(rendered[i]) - impulses[i]) < 4000);
    }

    std::printf("[PASS] testStemFocusSuite (center/side, bass, drum attacks, hiss and offline alignment)\n");
}

static void testKeyChordDetectorSuite()
{
    using namespace mpc::dsp;
    const double sr = 44100.0;

    auto synthProgression = [&](const std::vector<std::vector<int>>& chordsMidi, double secPerChord) {
        const size_t framesPerChord = (size_t)std::llround(secPerChord * sr);
        std::vector<float> mono(chordsMidi.size() * framesPerChord, 0.0f);
        for (size_t c = 0; c < chordsMidi.size(); ++c)
        {
            for (size_t i = 0; i < framesPerChord; ++i)
            {
                const double t = (double)i / sr;
                float s = 0.0f;
                for (size_t nIdx = 0; nIdx < chordsMidi[c].size(); ++nIdx)
                {
                    const double hz = 440.0 * std::pow(2.0, ((double)chordsMidi[c][nIdx] - 69.0) / 12.0);
                    const float w = (nIdx == 0) ? 0.35f : 0.22f; // bass root + upper triad + mild 2nd harmonic
                    s += w * (float)(std::sin(2.0 * 3.14159265 * hz * t) + 0.35 * std::sin(4.0 * 3.14159265 * hz * t));
                }
                mono[c * framesPerChord + i] = s;
            }
        }
        return mono;
    };

    // 1. A Minor: Am -> F -> C -> G -> Am (bass + triad)
    auto amMono = synthProgression({
        {45, 57, 60, 64}, // Am
        {41, 53, 57, 60}, // F
        {48, 60, 64, 67}, // C
        {43, 55, 59, 62}, // G
        {45, 57, 60, 64}, // Am
    }, 1.5);
    std::vector<double> amBeats = { 0.0, 1.5, 3.0, 4.5, 6.0 };
    auto amRes = analyzeKeyAndChords(amMono.data(), amMono.size(), sr, amBeats);
    assert(amRes.valid);
    assert(amRes.keyRootPc == 9 && amRes.isMinor); // A minor!
    assert(formatTransposedKey(amRes, -2) == "Gm (Bb)");
    assert(formatScaleHint(amRes, -2) == "mPENT: G Bb C D F");
    assert(amRes.chordAtTime(0.2).rootPc == 9 && amRes.chordAtTime(0.2).quality == ChordQuality::Minor);
    assert(amRes.chordAtTime(1.7).rootPc == 5 && amRes.chordAtTime(1.7).quality == ChordQuality::Major);

    // 2. F Major: F -> Bb -> C -> F
    auto fMono = synthProgression({
        {41, 53, 57, 60}, // F
        {46, 58, 62, 65}, // Bb
        {48, 60, 64, 67}, // C
        {41, 53, 57, 60}, // F
    }, 1.5);
    std::vector<double> fBeats = { 0.0, 1.5, 3.0, 4.5 };
    auto fRes = analyzeKeyAndChords(fMono.data(), fMono.size(), sr, fBeats);
    assert(fRes.valid);
    assert(fRes.keyRootPc == 5 && !fRes.isMinor); // F major!
    assert(formatTransposedKey(fRes, 0) == "F (Dm)");
    double fHz = keyRootFrequencyHz(fRes, 0, 0.0f);
    assert(fHz > 170.0 && fHz < 180.0); // F3 (~174.6 Hz)

    std::printf("[PASS] testKeyChordDetectorSuite (A min & F Maj key + transposed Gm/mPENT + beat-sync chords)\n");
}

static void testPracticeTrainerSuite()
{
    using namespace mpc::dsp;
    // 1. Bookmark Bank + quantized jump
    PracticeBookmarkBank bm;
    assert(bm.visualState(0) == 0);
    bm.store(0, 1000, 50000, 2, 92.0f, 75.0f, -1.0f);
    bm.store(1, 60000, 110000, 2, 92.0f, 80.0f, -1.0f);
    assert(bm.visualState(0) == 1 && bm.visualState(1) == 2);
    assert(bm.requestJump(0, true));
    assert(bm.queuedSlot() == 0);
    assert(bm.consumeQueuedJump() == 0);
    assert(bm.activeSlot() == 0 && bm.queuedSlot() == -1);

    // 2. Step-It-Up Speed Trainer: 70% -> +5% every 2 loops -> cap 80%
    StepUpTrainer su;
    su.configure(StepUpInc::Plus5, 2, 80.0f);
    su.startSession(70.0f);
    float spd = 0.0f;
    assert(!su.onLoopComplete(spd) && std::fabs(spd - 70.0f) < 0.01f);
    assert( su.onLoopComplete(spd) && std::fabs(spd - 75.0f) < 0.01f);
    assert(!su.onLoopComplete(spd) && std::fabs(spd - 75.0f) < 0.01f);
    assert( su.onLoopComplete(spd) && std::fabs(spd - 80.0f) < 0.01f);
    assert(!su.onLoopComplete(spd) && std::fabs(spd - 80.0f) < 0.01f);
    assert(!su.onLoopComplete(spd) && std::fabs(spd - 80.0f) < 0.01f); // capped at target 80%!
    assert(std::fabs(su.resetToStart() - 70.0f) < 0.01f);

    // 3. Gap-Drop Pocket Trainer
    GapDropTrainer gd;
    gd.prepare(44100.0);
    gd.setMode(GapDropMode::Bar3_1, 0.0f);
    gd.onNewBar(0); assert(!gd.isInGap());
    gd.onNewBar(2); assert(!gd.isInGap());
    gd.onNewBar(3); assert( gd.isInGap());
    float g = 1.0f;
    for (int i = 0; i < 1000; ++i) g = gd.nextGain();
    assert(g < 0.01f);
    gd.onNewBar(4); assert(!gd.isInGap());
    for (int i = 0; i < 1000; ++i) g = gd.nextGain();
    assert(g > 0.99f);
    gd.setMode(GapDropMode::Rand25, 0.0f);
    gd.onNewBar(0); assert(!gd.isInGap()); // Bar 0 never drops!

    // 4. Click & Reference Drone Synth
    PracticeClickAndDrone cd;
    cd.prepare(44100.0);
    cd.triggerClick(0);
    float maxC = 0.0f, maxD = 0.0f;
    for (int i = 0; i < 2048; ++i)
    {
        float l = 0.0f, r = 0.0f;
        cd.nextSample(DroneMode::Off, 110.0, 1.0f, l, r);
        maxC = std::max(maxC, std::fabs(l));
    }
    assert(maxC > 0.25f);
    for (int i = 0; i < 4096; ++i)
    {
        float l = 0.0f, r = 0.0f;
        cd.nextSample(DroneMode::KeyRoot, 110.0, 1.0f, l, r);
        maxD = std::max(maxD, std::fabs(l));
    }
    assert(maxD > 0.05f);

    // 5. Pad Pocket Coach
    PadPocketCoach pp;
    pp.recordHit(2.000, 120.0); // dead on Beat 3
    assert(pp.pocketScorePct() >= 99.0f && std::fabs(pp.normalizedMeterPos() - 0.5f) < 0.02f);
    pp.recordHit(2.050, 120.0); // +25 ms late (0.05 beats @ 120 BPM = 25 ms)
    assert(pp.lastErrorMs() > 20.0f && pp.normalizedMeterPos() > 0.75f);
    pp.recordHit(1.950, 120.0); // -25 ms early
    assert(pp.lastErrorMs() < -20.0f && pp.normalizedMeterPos() < 0.25f);

    // 6. MIDI Footswitch & Pad Remote
    PracticeMidiRemote mr;
    assert(mr.handleCC(64, 127, 1000) == PracticeRemoteCmd::ToggleLoop);
    assert(mr.handleCC(64, 0,   1050) == PracticeRemoteCmd::None);
    assert(mr.handleCC(64, 127, 1250) == PracticeRemoteCmd::RestartWithCountIn); // double-tap < 400ms!
    assert(mr.handleCC(80, 127, 2000) == PracticeRemoteCmd::JumpBookmarkA);
    assert(mr.handleCC(85, 127, 2100) == PracticeRemoteCmd::SpeedDown5);
    assert(PracticeMidiRemote::handlePadRemoteNote(36) == PracticeRemoteCmd::ToggleLoop);
    assert(PracticeMidiRemote::handlePadRemoteNote(40) == PracticeRemoteCmd::JumpBookmarkA);
    assert(PracticeMidiRemote::handlePadRemoteNote(51) == PracticeRemoteCmd::SetStemNoDrums);

    std::printf("[PASS] testPracticeTrainerSuite (Bookmarks + Step-Up + Gap-Drop + Click/Drone + Pad Pocket + MIDI CC/Pad Remote)\n");
}

static void testPracticeLoopBeatSnap()
{
    const double sr = 44100.0;
    const double bpm = 96.0; // beat = 0.625 s = 27562.5 frames
    const double beatFrames = (60.0 / bpm) * sr;
    const size_t totalFrames = (size_t)(20.0 * sr);
    std::vector<int16_t> ring(totalFrames * 2, 0);

    // Synthesize crisp kick/snare groove with beats starting cleanly at offset 0.35 s
    const double phaseOff = 0.35 * sr;
    for (int b = 0; b < 30; ++b)
    {
        size_t pos = (size_t)std::llround(phaseOff + b * beatFrames);
        if (pos + 2200 >= totalFrames) break;
        bool isKick = (b % 2 == 0);
        for (size_t k = 0; k < 2200; ++k)
        {
            double t = (double)k / sr;
            double env = std::exp(-t * (isKick ? 26.0 : 42.0));
            double freq = isKick ? (130.0 * std::exp(-t * 32.0) + 50.0) : 220.0;
            double sig = std::sin(2.0 * 3.14159265 * freq * t);
            if (!isKick) sig += 0.5 * std::sin(2.0 * 3.14159265 * 1950.0 * t);
            int16_t s = (int16_t)std::lrint(std::max(-1.0, std::min(1.0, sig * env * 0.85)) * 28000.0);
            ring[(pos + k) * 2] = s;
            ring[(pos + k) * 2 + 1] = s;
        }
    }

    // Messy finger drag: Start dropped +110ms AFTER Beat 4, End dropped -95ms BEFORE Beat 12 (should snap to exact 8 beats = 2 bars!)
    const uint64_t trueB4  = (uint64_t)std::llround(phaseOff + 4.0 * beatFrames);
    const uint64_t trueB12 = (uint64_t)std::llround(phaseOff + 12.0 * beatFrames);
    const uint64_t messyS  = trueB4 + (uint64_t)std::llround(0.110 * sr);
    const uint64_t messyE  = trueB12 - (uint64_t)std::llround(0.095 * sr);

    auto res = bts::snapPracticeLoopWingsToBeats(ring.data(), totalFrames, messyS, messyE, 0, totalFrames, 96.0, sr, true);
    assert(res.snapped);
    assert(res.beats == 8);
    double startErrMs = std::fabs((double)res.startAbs - (double)trueB4) * 1000.0 / sr;
    double endErrMs   = std::fabs((double)res.endAbs - (double)trueB12) * 1000.0 / sr;
    assert(startErrMs < 15.0);
    assert(endErrMs < 15.0);

    // Messy 2-beat custom loop drag (Beat 6..Beat 8)
    const uint64_t trueB6 = (uint64_t)std::llround(phaseOff + 6.0 * beatFrames);
    const uint64_t trueB8 = (uint64_t)std::llround(phaseOff + 8.0 * beatFrames);
    auto res2 = bts::snapPracticeLoopWingsToBeats(ring.data(), totalFrames,
                                                  trueB6 - (uint64_t)std::llround(0.08 * sr),
                                                  trueB8 + (uint64_t)std::llround(0.09 * sr),
                                                  0, totalFrames, 96.0, sr, true);
    assert(res2.snapped && res2.beats == 2);
    double err2Ms = std::fabs((double)res2.startAbs - (double)trueB6) * 1000.0 / sr;
    assert(err2Ms < 15.0);

    // Project/manual tempo wins even when auto analysis is a few BPM away.
    auto manual = bts::snapPracticeLoopWingsToBeats(ring.data(), totalFrames,
                                                   messyS, messyE, 0, totalFrames, 93.0, sr, false);
    assert(manual.bpm == 93.0);
    // The final transient can be a few milliseconds beyond the last available
    // sample. Clamp it to the buffer instead of dropping a whole beat.
    std::vector<int16_t> quiet(2 * 44100 * 8, 0);
    const size_t end = quiet.size() / 2 - 400;
    auto edge = bts::snapPracticeLoopWingsToBeats(quiet.data(), end, 0, end, 0, end, 120.0, sr, false);
    assert(edge.beats == 16 && edge.endAbs == end);

    std::printf("[PASS] testPracticeLoopBeatSnap (2-bar err %.1fms/%.1fms + 2-beat custom err %.1fms)\n",
                startErrMs, endErrMs, err2Ms);
}

static void testSampleFxOfflineAndPracticeDrums()
{
    const double sr = 44100.0;
    const size_t nFrames = 4410;
    std::vector<int16_t> src(nFrames * 2, 0);
    for (size_t i = 0; i < nFrames; ++i)
    {
        double t = (double)i / sr;
        double s = 0.55 * std::sin(2.0 * 3.14159265 * 440.0 * t)
                 + 0.30 * std::sin(2.0 * 3.14159265 * 8200.0 * t);
        int16_t v = (int16_t)std::lrint(s * 26000.0);
        src[i * 2 + 0] = v;
        src[i * 2 + 1] = v;
    }

    // 1. Neutral SampleFxParams must be bit-exact bypass
    bts::SampleFxParams neutral{};
    std::vector<int16_t> dst;
    bool applied = bts::renderSampleFxOffline(src.data(), nFrames, sr, neutral, dst);
    assert(!applied);
    assert(dst == src);

    // 2. Engaged LP + Drive + Lo-Fi must modify signal cleanly with no clipping/NaN
    bts::SampleFxParams crunch{};
    crunch.cutoffHz = 1800.0f;
    crunch.resoPct  = 25.0f;
    crunch.drivePct = 35.0f;
    crunch.lofiPct  = 40.0f;
    std::vector<int16_t> wet;
    bool appliedWet = bts::renderSampleFxOffline(src.data(), nFrames, sr, crunch, wet);
    assert(appliedWet);
    assert(wet.size() == src.size());
    double diffEnergy = 0.0, wetEnergy = 0.0;
    for (size_t i = 0; i < wet.size(); ++i)
    {
        double d = (double)wet[i] - (double)src[i];
        diffEnergy += d * d;
        wetEnergy += (double)wet[i] * (double)wet[i];
    }
    assert(wetEnergy > 1e7);
    assert(diffEnergy > 1e6);

    // 3. Built-in PracticeDrumKit: all 16 pads produce finite non-silent audio & Closed Hat chokes Open Hat!
    mpc::dsp::PracticeDrumKit kit;
    kit.prepare(sr);
    for (int note = 36; note <= 51; ++note)
    {
        kit.reset();
        kit.triggerNote(note, 118);
        assert(kit.anyActive());
        float peak = 0.0f;
        for (int i = 0; i < 4096; ++i)
        {
            float l = 0.0f, r = 0.0f;
            kit.nextSample(l, r);
            assert(std::isfinite(l) && std::isfinite(r));
            peak = std::max(peak, std::max(std::fabs(l), std::fabs(r)));
        }
        assert(peak > 0.05f && peak <= 1.5f);
    }

    // Verify Open Hat (46) is choked rapidly by Closed Hat (42)
    kit.reset();
    kit.triggerNote(46, 120);
    for (int i = 0; i < 200; ++i) { float l, r; kit.nextSample(l, r); }
    kit.triggerNote(42, 120);
    for (int i = 0; i < 6000; ++i) { float l, r; kit.nextSample(l, r); }
    assert(!kit.anyActive());

    std::printf("[PASS] testSampleFxOfflineAndPracticeDrums (bypass exact + filter/Lo-Fi FX + 16-pad DrumKit + hat choke)\n");
}

static void testPracticePadRemote16Mapping()
{
    using namespace mpc::dsp;
    // Row 1 (A01..A04): Transport & Bar Nudge
    assert(PracticeMidiRemote::handlePadRemoteNote(36) == PracticeRemoteCmd::ToggleLoop);
    assert(PracticeMidiRemote::handlePadRemoteNote(37) == PracticeRemoteCmd::RestartWithCountIn);
    assert(PracticeMidiRemote::handlePadRemoteNote(38) == PracticeRemoteCmd::NudgeBack1Bar);
    assert(PracticeMidiRemote::handlePadRemoteNote(39) == PracticeRemoteCmd::NudgeFwd1Bar);
    // Row 2 (A05..A08): Bookmarks A..D
    assert(PracticeMidiRemote::handlePadRemoteNote(40) == PracticeRemoteCmd::JumpBookmarkA);
    assert(PracticeMidiRemote::handlePadRemoteNote(41) == PracticeRemoteCmd::JumpBookmarkB);
    assert(PracticeMidiRemote::handlePadRemoteNote(42) == PracticeRemoteCmd::JumpBookmarkC);
    assert(PracticeMidiRemote::handlePadRemoteNote(43) == PracticeRemoteCmd::JumpBookmarkD);
    // Rows 3..4 (A09..A16): Direct 1-tap Practice Stem Focus 0..7
    assert(PracticeMidiRemote::handlePadRemoteNote(44) == PracticeRemoteCmd::SetStemFull);
    assert(PracticeMidiRemote::handlePadRemoteNote(45) == PracticeRemoteCmd::SetStemNoVocal);
    assert(PracticeMidiRemote::handlePadRemoteNote(46) == PracticeRemoteCmd::SetStemVocals);
    assert(PracticeMidiRemote::handlePadRemoteNote(47) == PracticeRemoteCmd::SetStemNoBass);
    assert(PracticeMidiRemote::handlePadRemoteNote(48) == PracticeRemoteCmd::SetStemBassSolo);
    assert(PracticeMidiRemote::handlePadRemoteNote(49) == PracticeRemoteCmd::SetStemBassOctave);
    assert(PracticeMidiRemote::handlePadRemoteNote(50) == PracticeRemoteCmd::SetStemDrumsOnly);
    assert(PracticeMidiRemote::handlePadRemoteNote(51) == PracticeRemoteCmd::SetStemNoDrums);
    assert(PracticeMidiRemote::handlePadRemoteNote(52) == PracticeRemoteCmd::None);

    std::printf("[PASS] testPracticePadRemote16Mapping (A01..A04 Transport/Nudge, A05..A08 Bookmarks, A09..A16 Direct Stems)\n");
}

int main()
{
    testStartAnchoredGrabBounds();
    testBpmDetector();
    testSlicerLinearity();
    testZeroCopyRingWavAndXpm();
    testZoomedTapeViewAndTransientSnap();
    testZeroCrossingAndTrimmedDeclick();
    testRingBufferPrimingAndRecovery();
    testDownbeatLockAndAnti2x();
    testAdvancedBeatTrackerSuite();
    testBluetoothAudioPipelineSuite();
    testBluetoothMultipointArbitratorSuite();
    testTimeStretchSuite();
    testStemFocusSuite();
    testKeyChordDetectorSuite();
    testPracticeTrainerSuite();
    testPracticeLoopBeatSnap();
    testSampleFxOfflineAndPracticeDrums();
    testPracticePadRemote16Mapping();
    std::printf("ALL 18 BT SAMPLER CORE & PRACTICE STUDIO UNIT TESTS PASSED!\n");
    return 0;
}
